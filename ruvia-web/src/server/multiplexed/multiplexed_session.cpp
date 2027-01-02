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
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "server/connection/inbound_buffer_ops.h"
#include "server/multiplexed/multiplexed_response_output.h"
#include "server/multiplexed/multiplexed_session_dispatch.h"
#include "server/server_options.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] route_resolution resolve_multiplexed_route(const http_stream_request_head_event& head, const multiplexed_session& session) noexcept {
    if (session.request_stream_) {
        return resolve_request_stream_route(head.connect());
    }
    const auto target = head.path();
    const auto path = target.substr(0, target.find('?'));
    return session.routes_.resolve(route_request_view{classify_http_method(head.method()), head.method(), path, head.authority(), head.connect_protocol()});
}

}  // namespace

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

multiplexed_session::multiplexed_session(const worker_ref& worker, const stop_token& stop, const route_table& routes, const http_server_options& options, connection_scanner::entry& scanner_entry, bool request_stream, inbound_buffer_account* inbound_buffers) :
    routes_(routes),
    options_(options),
    scanner_entry_(scanner_entry),
    request_stream_(request_stream),
    admission_policy_(http_request_admission_policy::server(options)),
    fallback_inbound_buffers_(inbound_buffers != nullptr ? std::nullopt : std::optional<inbound_buffer_account>(std::in_place, *options.inbound_budget_, options.server_.max_inbound_buffer_bytes_per_connection_)),
    inbound_buffers_(inbound_buffers != nullptr ? *inbound_buffers : *fallback_inbound_buffers_),
    file_reads_({worker, stop, options.server_.write_timeout_}),
    tasks_(worker) {}

bool multiplexed_session::note_request_head() noexcept {
    ++accepted_request_heads_;
    const auto limit = options_.server_.max_requests_per_connection_;
    return limit && accepted_request_heads_ >= *limit;
}

bool multiplexed_session::terminate(std::error_code error) noexcept {
    if (terminated()) {
        return false;
    }
    error_ = error ? error : std::make_error_code(std::errc::connection_aborted);
    tasks_.request_stop();
    return true;
}

multiplexed_stream_signal::output_wait_guard::output_wait_guard(multiplexed_stream_signal& signal) noexcept :
    signal_(signal),
    elapsed_(signal.tracker().backpressure()) {
    signal_.set_waiting_output(true);
}

multiplexed_stream_signal::output_wait_guard::~output_wait_guard() noexcept {
    signal_.set_waiting_output(false);
}

multiplexed_stream_signal::output_operation_guard::output_operation_guard(multiplexed_stream_signal& signal) noexcept {
    if (!signal.output_operation_started_ms_) {
        owner_ = &signal;
        signal.output_operation_started_ms_ = steady_stamp_ms();
    }
}

multiplexed_stream_signal::output_operation_guard::~output_operation_guard() noexcept {
    if (owner_) {
        owner_->output_operation_started_ms_.reset();
    }
}

multiplexed_stream_signal::multiplexed_stream_signal(const worker_ref& worker_value, multiplexed_session& session) :
    signal_(worker_value),
    session_(session) {}

void multiplexed_stream_signal::wake() noexcept {
    signal_.notify();
}

void multiplexed_stream_signal::stop() noexcept {
    if (!std::exchange(stopped_, true)) {
        stop_source_.request_stop();
        wake();
    }
}

const stop_token& multiplexed_stream_signal::combined_stop_token(const stop_token& base_token) noexcept {
    if (!combined_token_) {
        try {
            if (base_token.stoppable()) {
                base_token.register_callback(parent_stop_, [this]() noexcept {
                    stop_source_.request_stop();
                });
            }
            combined_token_.emplace(stop_source_.token());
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
    // A single wait for FIN or output capacity can span many successful
    // handoffs. Only this stream's DATA renews inactivity, never completion.
#if defined(_WIN32) && defined(RUVIA_ENABLE_HTTP3)
    // The UDP acceptor publishes receipts through the tracker rather than
    // calling note_response_body_written() on another worker's stream.
    if (inactivity) {
        const auto bytes = tracker().snapshot().body_bytes_;
        if (bytes != observed_body_bytes_) {
            observed_body_bytes_ = bytes;
            output_progress_ = true;
        }
    }
#endif
    if (!output_wait_observed_ms_) {
        output_wait_observed_ms_ = now_ms;
        output_progress_ = true;
    }
    if (std::exchange(output_progress_, false)) {
        output_last_progress_ms_ = now_ms;
    }
    const auto operation_started_ms = output_operation_started_ms_.value_or(*output_wait_observed_ms_);
    output_wait_expired_ = (inactivity.has_value() && now_ms - output_last_progress_ms_ >= ceil_milliseconds(inactivity->value()).count()) || (completion.has_value() && now_ms - operation_started_ms >= ceil_milliseconds(completion->value()).count());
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

multiplexed_body_store_status multiplexed_request_body_queue::enqueue_bounded(http_stream_data_event& event, std::size_t backlog_limit) {
    const auto queued = queued_.size();
    const auto size = event.bytes().size();
    if (size > backlog_limit - queued) {
        return multiplexed_body_store_status::backlog_overflow;
    }
    try {
        if (queued == 0 && event.owns_bytes()) {
            auto owned = std::move(event).take_bytes();
            queued_.discard_bytes();
            queued_.reservation_.resize_to(owned.capacity());
            queued_.storage_.emplace<std::vector<std::byte>>(std::move(owned));
        } else {
            queued_.append(event.text());
        }
    } catch (const inbound_buffer_limit_error&) {
        return multiplexed_body_store_status::buffer_limit;
    }
    queued_.merge_credit(std::move(event).take_credit());
    return multiplexed_body_store_status::stored;
}

bool multiplexed_request_body_queue::release_active() noexcept {
    active_.clear_retaining_small();
    const bool returned = active_.credit_.has_value();
    active_.credit_.reset();
    return returned;
}

std::string_view multiplexed_request_body_queue::pop() & {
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

multiplexed_request_stream_state::multiplexed_request_stream_state(http_stream_request_head_event&& head, multiplexed_session& session) noexcept :
    session_(session),
    head_(std::move(head)),
    resolution_(resolve_multiplexed_route(head_, session)),
    body_queue_(&session.inbound_buffers_),
    reject_unsafe_early_data_(head_.early_data() && !is_http_method_safe(head_.method())) {
    const auto& initial = head_.snapshot();
    if (initial.priority_update_) {
        priority_ = initial.priority_update_->request_priority();
    }
    const auto* resolved = resolution_.resolved();
    if (head_.connect()) {
        accepts_tunnel_data_ = resolved != nullptr && (resolved->route().endpoint().tunnel() != nullptr || resolved->route().endpoint().websocket() != nullptr);
        if (head_.stream_ended()) {
            body_queue_.mark_ended();
        }
        return;
    }
    remaining_body_bytes_ = http_request_body_limit(resolution_, session.admission_policy_).read_ceiling();
    if (initial.declared_content_length_ && *initial.declared_content_length_ > remaining_body_bytes_ && resolved != nullptr) {
        mark_body_failure(http_request_body_failure::too_large);
    }
    if (initial.body_open_) {
        request_body_deadline_.open(session.scanner_entry_.last_active_ms());
    } else {
        body_queue_.mark_ended();
    }
}

multiplexed_request_stream_state::~multiplexed_request_stream_state() {
    if (tunnel_) {
        --session_.tunnel_streams_;
    }
}

void multiplexed_request_stream_state::mark_tunnel() noexcept {
    tunnel_ = true;
    ++session_.tunnel_streams_;
}

multiplexed_body_store_status multiplexed_request_stream_state::store_data(http_stream_data_event& event) {
    const bool tunnel = event.kind() == http_stream_data_kind::tunnel;
    const auto size = event.bytes().size();
    if (size == 0 || body_failure_ || reject_unsafe_early_data_ || (signal_ && signal_->stopped()) || (tunnel && !accepts_tunnel_data_)) {
        return multiplexed_body_store_status::discarded;
    }
    if (!tunnel && size > remaining_body_bytes_) {
        return multiplexed_body_store_status::too_large;
    }
    const auto result = body_queue_.enqueue_bounded(event, session_.options_.server_.max_buffered_body_bytes_);
    if (!tunnel && result == multiplexed_body_store_status::stored) {
        remaining_body_bytes_ -= size;
        request_body_deadline_.progress(session_.scanner_entry_.last_active_ms());
    }
    return result;
}

bool multiplexed_request_stream_state::receive_message_end(http_stream_message_end_event& event) {
    if (trailers_.adopt_validated(std::move(event).take_validated_trailers()) != http_request_trailer_status::accepted) {
        return false;
    }
    mark_request_ended();
    return true;
}

void multiplexed_request_stream_state::mark_request_ended() noexcept {
    request_body_deadline_.close();
    body_queue_.mark_ended();
    if (signal_) {
        signal_->wake();
    }
}

void multiplexed_request_stream_state::discard_unread_body() noexcept {
    request_body_deadline_.close();
    body_queue_.discard_unread();
}

void multiplexed_request_stream_state::wake_output_waiter() noexcept {
    if (signal_ && signal_->waiting_output()) {
        signal_->wake();
    }
}

bool multiplexed_request_stream_state::deadline_expired(std::int64_t now_ms) noexcept {
    if (signal_ ? signal_->stopped() : session_.terminated()) {
        return false;
    }
    const auto& server = session_.options_.server_;
    return request_body_deadline_.overdue(now_ms, server.request_body_timeout_, server.body_completion_timeout_) ||
        (signal_ && signal_->output_wait_expired(now_ms, server.write_timeout_, server.write_completion_timeout_));
}

[[noreturn]] void throw_multiplexed_reset(const multiplexed_stream_signal& signal) {
    if (signal.terminated()) {
        throw inbound_transport_error(signal.terminal_error(), "connection ended during response stream");
    }
    throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), "response stream reset");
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

multiplexed_file_read_limiter::waiter::~waiter() {
    const bool was_front = owner_.waiters_.front() == this;
    (void)owner_.waiters_.remove(*this);
    if (was_front) {
        owner_.wake_next();
    }
}

void multiplexed_file_read_limiter::wake_next() noexcept {
    if (auto* next = waiters_.front(); next != nullptr && active_ < max_slots_) {
        next->signal_.wake();
    }
}

task<std::optional<multiplexed_file_read_limiter::slot>> multiplexed_file_read_limiter::acquire(multiplexed_stream_signal& signal) {
    // Keep the front linked until its slot is counted. Only spare capacity
    // or cancellation of the front can then unblock the next waiter.
    waiter waiting{*this, signal};
    if (active_ >= max_slots_ || !waiters_.empty()) {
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

response_file_source multiplexed_file_read_limiter::source(const http_response& response, multiplexed_stream_signal& signal) const {
    const auto& stop = response.has_external_body() ? signal.combined_stop_token(io_.stop_) : io_.stop_;
    return response_file_source(response, {io_.worker_, stop, io_.timeout_});
}

task<bool> multiplexed_file_read_limiter::open_file_body(response_file_source& source, bool send_body, multiplexed_stream_signal& signal) {
    const auto held = co_await acquire(signal);
    if (!held) {
        co_return false;
    }
    const auto opening = signal.tracker().file_io();
    if (!send_body) {
        // The head ends a zero-length representation. Validate every slice
        // now: there will be no DATA loop after commit.
        co_return (co_await source.next()).kind() == response_body_chunk::kind_type::end;
    }
    co_return co_await source.open_first();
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

bool receive_multiplexed_data(multiplexed_request_stream_state* stream, http_stream_data_event& event, function_ref<void() noexcept> wake_writer) {
    const auto status = stream ? stream->store_data(event) : multiplexed_body_store_status::discarded;
    if (status != multiplexed_body_store_status::stored) {
        // A refund can make WINDOW_UPDATE or MAX_DATA writable immediately.
        const bool refunded = std::move(event).take_credit().valid();
        if (status == multiplexed_body_store_status::discarded) {
            if (refunded) {
                wake_writer();
            }
            return true;
        }
        stream->discard_unread_body();
        if (status == multiplexed_body_store_status::backlog_overflow || event.kind() == http_stream_data_kind::tunnel) {
            return false;
        }
        stream->mark_body_failure(status == multiplexed_body_store_status::buffer_limit ? http_request_body_failure::buffer_limit : http_request_body_failure::too_large);
        if (stream->response_committed()) {
            return false;
        }
        wake_writer();
    }
    // A deferred HTTP/3 request observes the queue and failure at dispatch.
    if (auto* signal = stream->signal()) {
        signal->wake();
    }
    return true;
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

}  // namespace ruvia::detail

#endif
