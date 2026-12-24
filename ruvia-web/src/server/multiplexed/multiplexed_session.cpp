#include "server/multiplexed/multiplexed_stream_state.h"

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

#include "context/context_access.h"
#include "context/http_request_admission.h"
#include "routing/route_stream_dispatch.h"
#include "ruvia/byte_view.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "server/connection/inbound_buffer_ops.h"
#include "server/multiplexed/multiplexed_session_dispatch.h"
#include "server/server_options.h"

namespace ruvia::detail {
namespace {

// Unpacks one DATA event into either the body-limited request stream or an
// unlimited tunnel queue, adopting already-owned bytes when the queue is empty.
[[nodiscard]] multiplexed_body_store_status store_multiplexed_data_event(multiplexed_request_stream_state& stream, http_stream_data_event& event, std::size_t backlog_limit, bool enforce_body_limit) {
    if (stream.body_queue().queued_bytes() == 0 && event.owns_bytes()) {
        auto owned = std::move(event).take_bytes();
        auto credit = std::move(event).take_credit();
        return enforce_body_limit ? stream.store_body(std::move(owned), std::move(credit), backlog_limit) : stream.body_queue().enqueue_bounded(std::move(owned), std::move(credit), backlog_limit);
    }
    const auto bytes = event.text();
    auto credit = std::move(event).take_credit();
    return enforce_body_limit ? stream.store_body(bytes, std::move(credit), backlog_limit) : stream.body_queue().enqueue_bounded(bytes, std::move(credit), backlog_limit);
}

}  // namespace

multiplexed_dispatch_turn::multiplexed_dispatch_turn(const worker_ref& worker_value) :
    worker_(worker_value) {
    if (!worker_.valid()) {
        throw std::invalid_argument("multiplexed dispatch requires a worker");
    }
}

bool multiplexed_dispatch_turn::await_ready() {
    if (std::exchange(started_, true)) {
        throw std::logic_error("multiplexed dispatch turn already awaited");
    }
    if (!worker_.is_current()) {
        throw std::logic_error("multiplexed dispatch requires its worker");
    }
    return false;
}

void multiplexed_dispatch_turn::await_suspend(std::coroutine_handle<> continuation) noexcept {
    worker_.defer_resume(continuation);
}

connection_scanner::phase multiplexed_inactivity_phase(multiplexed_inactivity_state state) noexcept {
    if (!state.peer_settings_received_ || state.header_block_in_progress_) {
        return connection_scanner::phase::reading_initial;
    }
    if (state.tunnel_active_) {
        return connection_scanner::phase::long_lived;
    }
    return state.stream_active_ ? connection_scanner::phase::idle : connection_scanner::phase::awaiting_stream;
}

void update_multiplexed_inactivity_phase(std::optional<connection_scanner::phase>& cached_phase, connection_scanner::entry& scanner_entry, multiplexed_inactivity_state state) noexcept {
    const auto next_phase = multiplexed_inactivity_phase(state);
    if (cached_phase == next_phase) {
        return;
    }
    cached_phase = next_phase;
    scanner_entry.set_phase(next_phase);
}

void multiplexed_request_body_deadline::open(std::int64_t now_ms) noexcept {
    open_ = true;
    opened_ms_ = now_ms;
    progress_ms_ = now_ms;
}

void multiplexed_request_body_deadline::progress(std::int64_t now_ms) noexcept {
    progress_ms_ = now_ms;
}

void multiplexed_request_body_deadline::close() noexcept {
    open_ = false;
}

bool multiplexed_request_body_deadline::overdue(std::int64_t now_ms, const std::optional<timeout_duration>& inactivity, const std::optional<timeout_duration>& completion) const noexcept {
    return open_ && ((inactivity.has_value() && now_ms - progress_ms_ >= ceil_milliseconds(inactivity->value()).count()) || (completion.has_value() && now_ms - opened_ms_ >= ceil_milliseconds(completion->value()).count()));
}

bool multiplexed_drain_timer::needed(bool terminated, bool final_boundary) const noexcept {
    return !timer_.registered() && !terminated && (!final_boundary || timeout_drain_);
}

void multiplexed_drain_timer::cancel() noexcept {
    timer_.cancel();
}

void multiplexed_drain_timer::arm(const worker_ref& worker_value, std::chrono::milliseconds bound, void* context, drain_callback on_expired, drain_callback on_failure) noexcept {
    try {
        const bool scheduled = timer_.schedule(worker_value, deadline_after(bound), [context, on_expired](worker_timer_status outcome) noexcept {
            // Cancellation belongs to worker shutdown, which closes the session.
            if (outcome == worker_timer_status::expired) {
                on_expired(context);
            }
        });
        if (!scheduled) {
            on_expired(context);
        }
    } catch (...) {
        on_failure(context);
    }
}

void multiplexed_drain_timer::request_timeout_drain(function_ref<void() noexcept> begin_drain, function_ref<void() noexcept> finish_if_ready) noexcept {
    request_timeout();
    begin_drain();
    finish_if_ready();
}

void multiplexed_drain_timer::arm_if_needed(const worker_ref& worker_value, bool terminated, bool final_boundary, std::chrono::milliseconds bound, void* context, drain_callback on_expired, drain_callback on_failure) noexcept {
    if (!needed(terminated, final_boundary)) {
        return;
    }
    arm(worker_value, bound, context, on_expired, on_failure);
}

void multiplexed_drain_timer::finish_expired_drain(bool open, bool terminated, function_ref<bool() noexcept> finish_protocol, function_ref<void() noexcept> wake_writer, function_ref<void() noexcept> finish_if_ready) noexcept {
    if (!open || terminated) {
        return;
    }
    if (!finish_protocol()) {
        return;
    }
    mark_expired();
    wake_writer();
    finish_if_ready();
}

void multiplexed_drain_timer::finish_if_ready(bool ready_to_finish, bool all_drained, function_ref<void() noexcept> on_clean_finish, function_ref<void() noexcept> on_timeout_finish) noexcept {
    if (!ready_to_finish) {
        return;
    }
    if (all_drained) {
        on_clean_finish();
    } else if (expired()) {
        on_timeout_finish();
    }
}

bool multiplexed_session_termination::terminate(std::error_code error) noexcept {
    if (terminated()) {
        return false;
    }
    error_ = error ? error : std::make_error_code(std::errc::connection_aborted);
    if (stop_source_) {
        stop_source_->request_stop();
    }
    return true;
}

stop_token multiplexed_session_termination::token() {
    if (!stop_source_) {
        stop_source_.emplace();
        if (terminated()) {
            stop_source_->request_stop();
        }
    }
    return stop_source_->token();
}

multiplexed_stream_signal::output_wait_guard::output_wait_guard(multiplexed_stream_signal& signal) noexcept :
    signal_(signal),
    elapsed_(signal.tracker().backpressure()) {
    signal_.set_waiting_output(true);
}

multiplexed_stream_signal::output_wait_guard::~output_wait_guard() noexcept {
    signal_.set_waiting_output(false);
}

multiplexed_stream_signal::output_operation_guard::output_operation_guard(multiplexed_stream_signal& signal) noexcept :
    signal_(signal) {
    signal_.output_operation_started_ms_ = steady_stamp_ms();
}

multiplexed_stream_signal::output_operation_guard::~output_operation_guard() noexcept {
    signal_.output_operation_started_ms_.reset();
}

multiplexed_stream_signal::multiplexed_stream_signal(const worker_ref& worker_value, multiplexed_session_termination& termination) :
    signal_(worker_value),
    termination_(termination) {}

void multiplexed_stream_signal::wake() noexcept {
    signal_.notify();
}

void multiplexed_stream_signal::stop() noexcept {
    stopped_ = true;
    if (stop_source_) {
        stop_source_->request_stop();
    }
    wake();
}

const stop_token& multiplexed_stream_signal::combined_stop_token(const stop_token& base_token) noexcept {
    if (!combined_token_) {
        try {
            if (!stop_source_) {
                stop_source_.emplace();
            }
            if (stopped()) {
                stop_source_->request_stop();
            }
            if (base_token.stoppable()) {
                auto* const source = &*stop_source_;
                base_token.register_callback(parent_stop_, [source]() noexcept {
                    source->request_stop();
                });
            }
            combined_token_.emplace(stop_source_->token());
        } catch (...) {
            ruvia::report_unhandled_failure("multiplexed stream stop token", std::current_exception());
            return base_token;
        }
    }
    return *combined_token_;
}

const stop_token* multiplexed_stream_signal::resolve_combined_stop_token(void* raw, const stop_token& base_token) noexcept {
    return &static_cast<multiplexed_stream_signal*>(raw)->combined_stop_token(base_token);
}

void multiplexed_stream_signal::set_waiting_output(bool waiting) noexcept {
    waiting_output_ = waiting;
    output_wait_observed_ms_.reset();
    output_wait_expired_ = false;
}

bool multiplexed_stream_signal::output_wait_expired(std::int64_t now_ms, const std::optional<timeout_duration>& inactivity, const std::optional<timeout_duration>& completion) noexcept {
    if (!waiting_output_ || output_wait_expired_) {
        return false;
    }
    if (!output_wait_observed_ms_.has_value()) {
        output_wait_observed_ms_ = now_ms;
    }
    const auto operation_started_ms = output_operation_started_ms_.value_or(*output_wait_observed_ms_);
    output_wait_expired_ = (inactivity.has_value() && now_ms - *output_wait_observed_ms_ >= ceil_milliseconds(inactivity->value()).count()) || (completion.has_value() && now_ms - operation_started_ms >= ceil_milliseconds(completion->value()).count());
    return output_wait_expired_;
}

multiplexed_request_body_queue::charged_chunk::charged_chunk(inbound_buffer_account* inbound) noexcept :
    reservation_(inbound) {}

bool multiplexed_request_body_queue::charged_chunk::empty() const noexcept {
    return size() == 0;
}

std::size_t multiplexed_request_body_queue::charged_chunk::size() const noexcept {
    if (const auto* text = std::get_if<std::string>(&storage_)) {
        return text->size();
    }
    return std::get<std::vector<std::byte>>(storage_).size();
}

std::string_view multiplexed_request_body_queue::charged_chunk::view() const& noexcept {
    if (const auto* text = std::get_if<std::string>(&storage_)) {
        return *text;
    }
    return as_chars(byte_view(std::get<std::vector<std::byte>>(storage_)));
}

void multiplexed_request_body_queue::charged_chunk::append(std::string_view bytes) {
    if (auto* text = std::get_if<std::string>(&storage_)) {
        inbound_append(*text, reservation_, bytes);
        return;
    }
    inbound_append_bytes(std::get<std::vector<std::byte>>(storage_), reservation_, as_bytes(bytes));
}

void multiplexed_request_body_queue::charged_chunk::merge_credit(http_received_data_credit&& incoming) {
    if (!incoming.valid()) {
        return;
    }
    if (credit_.has_value()) {
        credit_->merge(std::move(incoming));
    } else {
        credit_.emplace(std::move(incoming));
    }
}

void multiplexed_request_body_queue::charged_chunk::clear_retaining_small() noexcept {
    if (auto* text = std::get_if<std::string>(&storage_)) {
        inbound_clear_retaining_small(*text, reservation_);
        return;
    }
    auto& raw = std::get<std::vector<std::byte>>(storage_);
    raw.clear();
    if (raw.capacity() > http_retained_string_bytes) {
        storage_.emplace<std::string>();
        reservation_.clear();
    } else {
        reservation_.shrink_to(raw.capacity());
    }
}

void multiplexed_request_body_queue::charged_chunk::discard_bytes() noexcept {
    storage_.emplace<std::string>();
    reservation_.clear();
}

multiplexed_request_body_queue::multiplexed_request_body_queue(inbound_buffer_account* inbound) noexcept :
    queued_(inbound),
    active_(inbound) {}

multiplexed_body_store_status multiplexed_request_body_queue::enqueue_bounded(std::string_view bytes, http_received_data_credit&& credit, std::size_t backlog_limit) {
    const auto current_bytes = queued_.size();
    if (current_bytes > backlog_limit || bytes.size() > backlog_limit - current_bytes) {
        return multiplexed_body_store_status::backlog_overflow;
    }
    if (bytes.empty()) {
        queued_.merge_credit(std::move(credit));
        return multiplexed_body_store_status::stored;
    }
    try {
        queued_.append(bytes);
    } catch (const inbound_buffer_limit_error&) {
        return multiplexed_body_store_status::buffer_limit;
    }
    queued_.merge_credit(std::move(credit));
    return multiplexed_body_store_status::stored;
}

multiplexed_body_store_status multiplexed_request_body_queue::enqueue_bounded(std::vector<std::byte>&& owned_bytes, http_received_data_credit&& credit, std::size_t backlog_limit) {
    if (!queued_.empty()) {
        return enqueue_bounded(as_chars(byte_view(owned_bytes)), std::move(credit), backlog_limit);
    }
    if (owned_bytes.size() > backlog_limit) {
        return multiplexed_body_store_status::backlog_overflow;
    }
    if (owned_bytes.empty()) {
        queued_.merge_credit(std::move(credit));
        return multiplexed_body_store_status::stored;
    }
    queued_.discard_bytes();
    try {
        queued_.reservation_.resize_to(owned_bytes.capacity());
    } catch (const inbound_buffer_limit_error&) {
        return multiplexed_body_store_status::buffer_limit;
    }
    queued_.storage_.emplace<std::vector<std::byte>>(std::move(owned_bytes));
    queued_.merge_credit(std::move(credit));
    return multiplexed_body_store_status::stored;
}

bool multiplexed_request_body_queue::release_active() noexcept {
    active_.clear_retaining_small();
    const bool returned = active_.credit_.has_value();
    active_.credit_.reset();
    return returned;
}

std::string_view multiplexed_request_body_queue::pop() & {
    (void)release_active();
    if (queued_.empty()) {
        return {};
    }
    active_.storage_.swap(queued_.storage_);
    active_.reservation_.swap(queued_.reservation_);
    if (queued_.credit_.has_value()) {
        active_.credit_.emplace(std::move(*queued_.credit_));
        queued_.credit_.reset();
    }
    queued_.clear_retaining_small();
    return active_.view();
}

bool multiplexed_request_body_queue::append_queued(http_io_buffer& buffer, inbound_buffer_reservation* reservation, function_ref<void() noexcept> wake_writer) {
    if (queued_.empty()) {
        return false;
    }
    const auto bytes = queued_.view();
    if (reservation != nullptr) {
        inbound_append_retiring(buffer, *reservation, bytes, queued_.reservation_, [this](bool reclaim_source) noexcept {
            if (reclaim_source) {
                queued_.discard_bytes();
            } else {
                queued_.clear_retaining_small();
            }
        });
    } else {
        buffer.append(bytes);
        queued_.clear_retaining_small();
    }
    if (queued_.credit_) {
        queued_.credit_.reset();
        wake_writer();
    }
    return true;
}

std::size_t multiplexed_request_body_queue::queued_bytes() const noexcept {
    return queued_.size();
}

bool multiplexed_request_body_queue::transfer_queued(std::string& target, inbound_buffer_reservation& reservation, function_ref<void() noexcept> wake_writer) {
    if (release_active()) {
        wake_writer();
    }
    if (queued_.empty()) {
        return false;
    }
    if (auto* queued_text = std::get_if<std::string>(&queued_.storage_); queued_text != nullptr && target.empty() && reservation.account() == queued_.reservation_.account()) {
        target.swap(*queued_text);
        reservation.swap(queued_.reservation_);
        queued_.clear_retaining_small();
    } else {
        inbound_append_retiring(target, reservation, queued_.view(), queued_.reservation_, [this](bool reclaim_source) noexcept {
            if (reclaim_source) {
                queued_.discard_bytes();
            } else {
                queued_.clear_retaining_small();
            }
        });
    }
    if (queued_.credit_) {
        queued_.credit_.reset();
        wake_writer();
    }
    return true;
}

std::string multiplexed_request_body_queue::take_queued() {
    std::string taken;
    if (auto* text = std::get_if<std::string>(&queued_.storage_)) {
        taken.swap(*text);
    } else {
        taken.assign(queued_.view());
    }
    queued_.discard_bytes();
    queued_.credit_.reset();
    return taken;
}

void multiplexed_request_body_queue::discard_unread() noexcept {
    queued_.discard_bytes();
    queued_.credit_.reset();
    active_.credit_.reset();
}

bool multiplexed_request_body_queue::discard() noexcept {
    const bool returned = queued_.credit_.has_value() || active_.credit_.has_value();
    discard_unread();
    active_.discard_bytes();
    return returned;
}

multiplexed_request_stream_state::multiplexed_request_stream_state(inbound_buffer_account* inbound) noexcept :
    body_queue_(inbound) {}

bool multiplexed_request_stream_state::select_route(const route_table& routes, bool request_stream, const http_stream_request_head_event& head) noexcept {
    if (route_selected_ || head.method().empty()) {
        return false;
    }
    const auto method = classify_http_method(head.method());
    if (request_stream) {
        resolution_ = resolve_request_stream_route(method == http_known_method::connect);
    } else {
        const auto target = head.path();
        const auto path = target.substr(0, target.find('?'));
        const auto protocol = http_canonical_extended_connect_protocol(head.protocol());
        resolution_ = routes.resolve(route_request_view{method, head.method(), path, head.authority(), protocol});
    }
    route_selected_ = true;
    return true;
}

bool multiplexed_request_stream_state::allows_tunnel_data(bool request_stream) const noexcept {
    if (!route_selected_) {
        return false;
    }
    if (request_stream) {
        return true;
    }
    const auto* resolved = resolution_.resolved();
    return resolved != nullptr && (resolved->route().endpoint().tunnel() != nullptr || resolved->route().endpoint().websocket() != nullptr);
}

void multiplexed_request_stream_state::prepare_request_body(const http_stream_request_snapshot& head, const http_request_admission_policy& policy, std::int64_t now_ms) noexcept {
    remaining_body_bytes_ = http_request_body_limit(resolution_, policy).read_ceiling();
    if (head.declared_content_length_ && *head.declared_content_length_ > remaining_body_bytes_ && resolution_.resolved() != nullptr) {
        mark_body_failure(http_request_body_failure::too_large);
    }
    if (head.body_open_) {
        request_body_deadline_.open(now_ms);
    } else {
        body_queue_.mark_ended();
    }
}

multiplexed_body_store_status multiplexed_request_stream_state::store_body(std::string_view data, http_received_data_credit&& credit, std::size_t backlog_limit) {
    if (data.size() > remaining_body_bytes_) {
        return multiplexed_body_store_status::too_large;
    }
    if (const auto status = body_queue_.enqueue_bounded(data, std::move(credit), backlog_limit); status != multiplexed_body_store_status::stored) {
        return status;
    }
    remaining_body_bytes_ -= data.size();
    return multiplexed_body_store_status::stored;
}

multiplexed_body_store_status multiplexed_request_stream_state::store_body(std::vector<std::byte>&& owned_data, http_received_data_credit&& credit, std::size_t backlog_limit) {
    const auto byte_count = owned_data.size();
    if (byte_count > remaining_body_bytes_) {
        return multiplexed_body_store_status::too_large;
    }
    if (const auto status = body_queue_.enqueue_bounded(std::move(owned_data), std::move(credit), backlog_limit); status != multiplexed_body_store_status::stored) {
        return status;
    }
    remaining_body_bytes_ -= byte_count;
    return multiplexed_body_store_status::stored;
}

void multiplexed_request_stream_state::discard_unread_body() noexcept {
    body_queue_.discard_unread();
}

bool multiplexed_request_stream_state::discard_body() noexcept {
    return body_queue_.discard();
}

multiplexed_stream_signal* multiplexed_request_stream_state::begin_dispatch(const worker_ref& worker_value, multiplexed_session_termination& termination) {
    if (!route_selected_ || signal_) {
        return nullptr;
    }
    signal_.emplace(worker_value, termination);
    return &*signal_;
}

void multiplexed_request_stream_state::wake_output_waiter() noexcept {
    if (signal_.has_value() && signal_->waiting_output()) {
        signal_->wake();
    }
}

void multiplexed_request_stream_state::note_request_body_progress(std::int64_t now_ms) noexcept {
    request_body_deadline_.progress(now_ms);
}

void multiplexed_request_stream_state::mark_request_body_closed() noexcept {
    request_body_deadline_.close();
}

bool multiplexed_request_stream_state::request_body_overdue(std::int64_t now_ms, const std::optional<timeout_duration>& inactivity, const std::optional<timeout_duration>& completion) const noexcept {
    return request_body_deadline_.overdue(now_ms, inactivity, completion);
}

multiplexed_stream_deadline_expiry check_multiplexed_stream_deadlines(multiplexed_request_stream_state& stream, std::int64_t now_ms, const server_config& server) noexcept {
    if (stream.request_body_overdue(now_ms, server.request_body_timeout_, server.body_completion_timeout_)) {
        return multiplexed_stream_deadline_expiry::request_body;
    }
    if (auto* signal = stream.signal(); signal != nullptr && signal->output_wait_expired(now_ms, server.write_timeout_, server.write_completion_timeout_)) {
        return multiplexed_stream_deadline_expiry::output_wait;
    }
    return multiplexed_stream_deadline_expiry::none;
}

multiplexed_file_read_limiter::slot::slot(slot&& other) noexcept :
    owner_(std::exchange(other.owner_, nullptr)) {}

multiplexed_file_read_limiter::slot::~slot() noexcept {
    if (owner_ != nullptr) {
        auto* const owner = std::exchange(owner_, nullptr);
        --owner->active_;
        owner->wake_next();
    }
}

// Wait on the stream's own signal so reset and shutdown also end a slot
// wait, even if every slot is held by another flow-controlled stream.
struct multiplexed_file_read_limiter::waiter final {
    multiplexed_file_read_limiter& owner_;
    multiplexed_stream_signal& signal_;
    waiter* previous_{};
    waiter* next_{};
    bool queued_{};

    ~waiter() {
        (void)owner_.waiters_.remove(*this);
        owner_.wake_next();
    }
};

void multiplexed_file_read_limiter::wake_next() noexcept {
    if (auto* next = waiters_.front(); next != nullptr && active_ < max_slots_) {
        next->signal_.wake();
    }
}

task<std::optional<multiplexed_file_read_limiter::slot>> multiplexed_file_read_limiter::acquire(multiplexed_stream_signal& signal) {
    if (active_ >= max_slots_ || waiters_.front() != nullptr) {
        waiter waiting{*this, signal};
        waiters_.push_back(waiting);
        while (!signal.stopped() && (active_ >= max_slots_ || waiters_.front() != &waiting)) {
            co_await signal.wait();
        }
    }
    if (signal.stopped()) {
        co_return std::nullopt;
    }
    ++active_;
    co_return std::optional<slot>(slot(*this));
}

task<std::optional<multiplexed_buffered_response_write_result>> multiplexed_file_read_limiter::open_file_body(std::optional<response_file_source>& source, const http_response& response, bool send_body, const response_file_io& file_io, multiplexed_stream_signal& signal) {
    bool opened = false;
    {
        const auto held = co_await acquire(signal);
        if (!held) {
            co_return multiplexed_buffered_response_write_result{};
        }
        source.emplace(response, response_file_io{file_io.worker_, signal.combined_stop_token(file_io.stop_), file_io.timeout_});
        const auto opening = signal.tracker().file_io();
        if (send_body) {
            auto first = source->open_first();
            const auto* ready = std::get_if<bool>(&first);
            opened = ready != nullptr ? *ready : co_await std::move(std::get<task<bool>>(first));
        } else {
            // The head also ends a zero-length representation. Walk every
            // empty slice now: there will be no DATA loop after commit.
            opened = (co_await source->next()).kind() == response_body_chunk::kind_type::end;
        }
    }
    if (signal.stopped()) {
        co_return multiplexed_buffered_response_write_result{};
    }
    if (!opened) {
        co_return multiplexed_buffered_response_write_result{.file_failure_ = *source->failure()};
    }
    co_return std::nullopt;
}

bool finish_multiplexed_advertisement_submit(http_submit_status status, const char* invalid_message, function_ref<void() noexcept> notify) {
    switch (status) {
        case http_submit_status::accepted:
            notify();
            return true;
        case http_submit_status::invalid_message:
            throw std::invalid_argument(invalid_message);
        case http_submit_status::closed:
        case http_submit_status::invalid_state:
        case http_submit_status::peer_capability_unavailable:
        case http_submit_status::peer_settings_pending:
        case http_submit_status::backpressured:
        case http_submit_status::peer_stream_limit_reached:
        case http_submit_status::local_stream_capacity_reached:
            return false;
    }
    return false;
}

task<http_response> respond_http_request_body_failure(const route_table& routes, const http_request& request, http_request_body_failure failure, const context_services& services, http_response_tail& tail) {
    tail.disable_response_coding();
    return respond_http_request_rejection(routes, request, http_request_rejection::error(make_http_protocol_error(failure)), services);
}

void store_multiplexed_request_body_chunk(multiplexed_request_stream_state& stream, http_stream_data_event& event, std::size_t backlog_limit, function_ref<void() noexcept> cancel_stream, function_ref<void() noexcept> wake_writer) {
    // Credit the stream does not keep returns before store_multiplexed_data_event
    // finishes, so the writer sees returned credit when woken below.
    const auto status = store_multiplexed_data_event(stream, event, backlog_limit, true);
    if (status != multiplexed_body_store_status::stored) {
        stream.discard_unread_body();
        if (status == multiplexed_body_store_status::backlog_overflow) {
            cancel_stream();
            return;
        }
        stream.mark_body_failure(status == multiplexed_body_store_status::buffer_limit ? http_request_body_failure::buffer_limit : http_request_body_failure::too_large);
        if (stream.response_committed()) {
            cancel_stream();
            return;
        }
        wake_writer();
    }
    // A deferred HTTP/3 request observes the queue and failure at dispatch.
    if (auto* signal = stream.signal()) {
        signal->wake();
    }
}

void store_multiplexed_tunnel_bytes(multiplexed_request_stream_state& stream, http_stream_data_event& event, std::size_t backlog_limit, function_ref<void() noexcept> cancel_stream) {
    const auto status = store_multiplexed_data_event(stream, event, backlog_limit, false);
    if (status != multiplexed_body_store_status::stored) {
        stream.discard_unread_body();
        cancel_stream();
    } else if (auto* signal = stream.signal()) {
        signal->wake();
    }
}

bool complete_multiplexed_response_stream_dispatch(response_stream_dispatch_result& result_value, bool request_body_failed, const http_server_options& options, std::string_view remote_address, http_response_tail& tail, http_response& response, bool& body_failure_handled, function_ref<void(bool) noexcept> reset_stream) {
    return std::visit([&](auto& terminal) {
        using terminal_type = std::remove_reference_t<decltype(terminal)>;
        if constexpr (std::is_same_v<terminal_type, response_stream_aborted_before_commit>) {
            return true;
        } else if constexpr (std::is_same_v<terminal_type, response_stream_route_response> || std::is_same_v<terminal_type, response_stream_recovered_failure>) {
            if constexpr (std::is_same_v<terminal_type, response_stream_recovered_failure>) {
                body_failure_handled = request_body_failed;
            }
            response = std::move(terminal.response_);
            return false;
        } else {
            if constexpr (std::is_same_v<terminal_type, response_stream_failed_after_commit>) {
                reset_stream(request_body_failed);
                if (!request_body_failed) {
                    options.connection_failure_.invoke(remote_address, terminal.exception_);
                }
            } else if (request_body_failed || std::is_same_v<terminal_type, response_stream_aborted_after_commit>) {
                reset_stream(request_body_failed);
            }
            tail.record_access(options.access_log_, terminal.status_);
            return true;
        }
    }, result_value);
}
void bind_multiplexed_request_services(context_services& services, context_request_transport& transport, context_request_body_binding& body_binding, multiplexed_request_stream_state& stream, const http_stream_request_snapshot& snapshot, std::optional<bool> initial_end_stream, bool early_data, request_stream_control& stream_control, const context_request_channels& channels) noexcept {
    transport.channels_ = channels;
    transport.stream_control_ = &stream_control;
    transport.body_state_ = {
        .framing_ = snapshot.body_open_ ? request_body_framing::multiplexed : request_body_framing::none,
        .content_length_ = snapshot.declared_content_length_,
        .initial_end_stream_ = initial_end_stream,
    };
    body_binding = {
        .trailers_ = &stream.trailers(),
        .trailers_published_ = &stream.trailers_published(),
    };
    services.io().bind_request_transport(transport);
    services.io().bind_request_body_binding(body_binding);
    services.bind_early_data(early_data);
}

void commit_multiplexed_upgrade_common(multiplexed_request_stream_state& stream, context& context_value, http_response_tail& tail, const access_log_sink& access_log, http_status_code status, function_ref<void() noexcept> set_inactivity_phase, function_ref<void() noexcept> wake_writer) {
    stream.mark_response_committed();
    set_inactivity_phase();
    context_access::commit_upgrade(context_value);
    wake_writer();
    tail.record_access(access_log, status);
}

}  // namespace ruvia::detail

#endif
