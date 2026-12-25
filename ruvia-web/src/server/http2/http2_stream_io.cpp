#include "server/http2/http2_session_internal.h"

#if defined(RUVIA_ENABLE_HTTP2)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include "context/response_coding_policy.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "transport/tcp/server_socket_stream.h"

namespace ruvia::detail {
namespace {

struct http2_stream_data_submit_result final {
    http_data_submit_result progress_{};
    // Only invalid_state or content_length_exceeded; no bytes were consumed.
    std::optional<http2_stream_data_write_status> failure_{};
};

[[nodiscard]] http2_stream_data_write_status classify_aborted_write(const multiplexed_stream_signal* signal, const bool* aborted) noexcept {
    if (aborted != nullptr && *aborted) {
        return http2_stream_data_write_status::local_aborted;
    }
    if (signal != nullptr && signal->terminated()) {
        return http2_stream_data_write_status::session_terminated;
    }
    return http2_stream_data_write_status::peer_closed;
}

http2_stream_data_submit_result submit_http2_stream_data_multi(ruvia::http2_connection& connection, http_stream_id stream_id, worker_signal& write_signal, http2_data_output_budget& output_budget, std::size_t acquired_slots, std::string_view bytes, http_stream_end end_stream) {
    struct multi_submission_completion final {
        http2_data_output_budget& budget_;
        worker_signal& write_signal_;
        http_stream_id stream_id_;
        std::size_t uncommitted_slots_;
        ~multi_submission_completion() noexcept {
            if (uncommitted_slots_ != 0) {
                budget_.commit_acquired_slots(stream_id_, uncommitted_slots_, 0);
            }
            write_signal_.notify();
        }
    } completion{output_budget, write_signal, stream_id, acquired_slots};
    try {
        const auto max_bytes = acquired_slots != 0 ? acquired_slots * http2_data_output_credit_bytes : http2_data_output_credit_bytes;
        const auto progress = connection.submit_data(stream_id, bytes, end_stream, max_bytes);
        output_budget.commit_acquired_slots(stream_id, acquired_slots, progress.consumed_bytes_);
        completion.uncommitted_slots_ = 0;
        if (progress.status_ == http_data_submit_status::invalid_message) {
            return {.failure_ = http2_stream_data_write_status::content_length_exceeded};
        }
        return {.progress_ = progress};
    } catch (const std::logic_error&) {
        return {.failure_ = http2_stream_data_write_status::invalid_state};
    }
}

[[nodiscard]] bool data_write_failed(http2_stream_data_write_status status) noexcept {
    switch (status) {
        case http2_stream_data_write_status::completed:
        case http2_stream_data_write_status::local_aborted:
        case http2_stream_data_write_status::session_terminated:
        case http2_stream_data_write_status::peer_closed:
            return false;
        case http2_stream_data_write_status::invalid_state:
        case http2_stream_data_write_status::content_length_exceeded:
            return true;
    }
    return true;
}

}  // namespace

http2_data_output_budget::http2_data_output_budget(const worker_ref& worker_value) :
    changed_(worker_value) {}

http2_data_output_budget::response_write_wait::response_write_wait(http2_data_output_budget& budget, const ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_stream_signal& signal) noexcept :
    budget_(budget),
    signal_(signal),
    stream_id_(stream_id),
    end_offset_(budget.written_bytes_ + budget.in_flight_bytes_ + http_multiplex_progress_access::pending_output_bytes(connection)) {
    budget_.write_waiters_.push_back(*this);
}

http2_data_output_budget::response_write_wait::~response_write_wait() {
    (void)budget_.write_waiters_.remove(*this);
}

void http2_data_output_budget::reset_pending_write(http_stream_id stream_id) noexcept {
    // Only late peer resets need this lookup. Detach before notifying so a
    // later batch completion cannot turn this failure into success.
    for (auto* waiter = write_waiters_.front(); waiter != nullptr; waiter = waiter->next_) {
        if (waiter->stream_id_ == stream_id) {
            (void)write_waiters_.remove(*waiter);
            waiter->signal_.wake();
            return;
        }
    }
}

bool http2_data_output_budget::admission_wait::try_acquire(http_stream_id stream_id) noexcept {
    if (budget_.try_acquire(stream_id, waiting_)) {
        leave_wait();
        return true;
    }
    if (!std::exchange(waiting_, true)) {
        ++budget_.waiting_streams_;
    }
    return false;
}

void http2_data_output_budget::admission_wait::leave_wait() noexcept {
    if (std::exchange(waiting_, false)) {
        --budget_.waiting_streams_;
        // Only the last remaining waiter becomes newly eligible to
        // reuse a held stream's otherwise idle slots.
        if (budget_.waiting_streams_ == 1 && std::ranges::find(budget_.held_, 0) != budget_.held_.end()) {
            budget_.changed_.notify();
        }
    }
}

bool http2_data_output_budget::try_acquire(http_stream_id stream_id, bool counted_waiter) noexcept {
    if (waiting_streams_ > static_cast<std::size_t>(counted_waiter) && std::ranges::find(held_, stream_id) != held_.end()) {
        return false;
    }
    for (std::size_t i = 0; i < held_.size(); ++i) {
        if (held_[i] == 0) {
            held_[i] = stream_id;
            admission_order_[admission_order_size_++] = static_cast<std::uint8_t>(i);
            return true;
        }
    }
    return false;
}

std::size_t http2_data_output_budget::try_acquire_up_to(http_stream_id stream_id, std::size_t max_slots) noexcept {
    if (max_slots == 0) {
        return 0;
    }
    if (waiting_streams_ != 0) {
        return try_acquire(stream_id, false) ? 1 : 0;
    }
    std::size_t acquired = 0;
    for (std::size_t i = 0; i < held_.size() && acquired < max_slots; ++i) {
        if (held_[i] == 0) {
            held_[i] = stream_id;
            admission_order_[admission_order_size_++] = static_cast<std::uint8_t>(i);
            ++acquired;
        }
    }
    return acquired;
}

void http2_data_output_budget::commit_acquired_slots(http_stream_id stream_id, std::size_t acquired_slots, std::size_t consumed_bytes) noexcept {
    if (acquired_slots == 0) {
        return;
    }
    std::array<std::size_t, http2_data_output_credit_slots> slots{};
    std::size_t found = 0;
    for (auto pos = admission_order_size_; pos != 0 && found < acquired_slots; --pos) {
        const auto slot = static_cast<std::size_t>(admission_order_[pos - 1]);
        if (held_[slot] == stream_id && progress_[slot].queued_ == 0 && progress_[slot].in_flight_ == 0) {
            slots[acquired_slots - 1 - found] = slot;
            ++found;
        }
    }
    if (found != acquired_slots) {
        std::terminate();
    }
    std::size_t remaining = consumed_bytes;
    for (std::size_t idx = 0; idx < acquired_slots; ++idx) {
        const auto slot = slots[idx];
        const auto chunk = (std::min)(remaining, http2_data_output_credit_bytes);
        if (chunk != 0) {
            progress_[slot].queued_ = chunk;
            remaining -= chunk;
        } else {
            clear(slot);
        }
    }
    if (remaining != 0) {
        std::terminate();
    }
}

void http2_data_output_budget::release(http_stream_id stream_id) noexcept {
    for (std::size_t i = 0; i < held_.size(); ++i) {
        if (held_[i] == stream_id) {
            cancelled_[i] = true;
            if (progress_[i].queued_ == 0 && progress_[i].in_flight_ == 0) {
                clear(i);
            }
        }
    }
}

void http2_data_output_budget::note_data_output(http_stream_id stream_id, std::size_t bytes_value) noexcept {
    // DATA bytes retain their order within each stream, even when other
    // streams' frames interleave or one batch contains several reservations.
    for (std::size_t position = 0; position < admission_order_size_ && bytes_value != 0; ++position) {
        const auto i = admission_order_[position];
        if (held_[i] == stream_id) {
            const auto emitted = (std::min)(bytes_value, progress_[i].queued_);
            progress_[i].queued_ -= emitted;
            progress_[i].in_flight_ += emitted;
            bytes_value -= emitted;
        }
    }
    if (bytes_value != 0) {
        std::terminate();
    }
}

void http2_data_output_budget::release_and_reconcile(http_stream_id stream_id, const ruvia::http2_connection& connection) noexcept {
    release(stream_id);
    reconcile(connection, false);
}

void http2_data_output_budget::reconcile(const ruvia::http2_connection& connection, bool socket_write_completed) noexcept {
    if (socket_write_completed) {
        // Offsets are in submission order. Unsigned distance stays valid
        // across wrap because outstanding bytes fit in the two live buffers.
        while (auto* waiter = write_waiters_.front()) {
            if (waiter->end_offset_ - written_bytes_ > in_flight_bytes_) {
                break;
            }
            (void)write_waiters_.remove(*waiter);
            if (!waiter->signal_.stopped()) {
                waiter->written_ = true;
                waiter->signal_.wake();
            }
        }
        written_bytes_ += std::exchange(in_flight_bytes_, 0);
    }
    for (std::size_t i = 0; i < held_.size(); ++i) {
        const auto stream_id = held_[i];
        if (stream_id == 0) {
            continue;
        }
        auto& progress = progress_[i];
        if (socket_write_completed) {
            progress.in_flight_ = 0;
        }
        if (cancelled_[i] && progress.queued_ != 0 && connection.pending_data_output_bytes(stream_id) == 0) {
            progress.queued_ = 0;
        }
        if (progress.queued_ == 0 && progress.in_flight_ == 0) {
            clear(i);
        }
    }
}

void http2_data_output_budget::clear(std::size_t i) noexcept {
    held_[i] = 0;
    progress_[i] = {};
    cancelled_[i] = false;
    std::size_t position = 0;
    while (position < admission_order_size_ && admission_order_[position] != i) {
        ++position;
    }
    if (position == admission_order_size_) {
        std::terminate();
    }
    for (; position + 1 < admission_order_size_; ++position) {
        admission_order_[position] = admission_order_[position + 1];
    }
    --admission_order_size_;
    changed_.notify();
}

task<bool> await_http2_send_window(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_stream_signal* signal, const bool* aborted) {
    // Marks the whole wait, across wakes that find no capacity, so the
    // session's write_timeout check sees one continuous stall.
    std::optional<multiplexed_stream_signal::output_wait_guard> wait_guard;
    for (;;) {
        if ((aborted != nullptr && *aborted) || connection.stream_aborted(stream_id) || signal == nullptr || signal->stopped()) {
            co_return false;
        }
        const auto window = connection.send_window_state(stream_id);
        if (!window) {
            co_return false;
        }
        if (window->available_ != 0) {
            co_return true;
        }
        if (!wait_guard.has_value()) {
            wait_guard.emplace(*signal);
        }
        co_await signal->wait();
    }
}

task<http2_stream_data_write_status> write_http2_stream_data(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_stream_signal* signal, worker_signal& write_signal, http2_data_output_budget& output_budget, std::string_view bytes, http_stream_end end_stream, const bool* aborted) {
    // The caller owns the suffix until consumed. Each reservation covers only
    // encoded payload and remains charged through socket write completion.
    std::optional<multiplexed_stream_signal::output_operation_guard> operation;
    if (signal != nullptr) {
        operation.emplace(*signal);
    }
    for (;;) {
        if (aborted != nullptr && *aborted) {
            co_return http2_stream_data_write_status::local_aborted;
        }
        if (signal != nullptr && signal->terminated()) {
            co_return http2_stream_data_write_status::session_terminated;
        }
        if (signal == nullptr || signal->stopped()) {
            co_return http2_stream_data_write_status::peer_closed;
        }
        // Match the protocol engine's nghttp2 backpressure contract, including
        // empty END_STREAM DATA.
        std::size_t available_window = 0;
        if (!bytes.empty() || http_stream_ends(end_stream)) {
            const auto window = connection.send_window_state(stream_id);
            if (!window || connection.stream_aborted(stream_id)) {
                co_return classify_aborted_write(signal, aborted);
            }
            if (window->available_ == 0) {
                if (!(co_await await_http2_send_window(connection, stream_id, signal, aborted))) {
                    co_return classify_aborted_write(signal, aborted);
                }
                const auto refreshed = connection.send_window_state(stream_id);
                available_window = refreshed ? refreshed->available_ : 0;
            } else {
                available_window = window->available_;
            }
        }
        std::size_t acquired_slots = 0;
        if (!bytes.empty()) {
            const auto sendable = available_window != 0 ? (std::min)(bytes.size(), available_window) : bytes.size();
            const auto needed_slots = (std::min)(http2_data_output_credit_slots, (sendable - 1) / http2_data_output_credit_bytes + 1);
            acquired_slots = output_budget.try_acquire_up_to(stream_id, needed_slots);
            if (acquired_slots == 0) {
                http2_data_output_budget::admission_wait admission(output_budget);
                const multiplexed_stream_signal::output_wait_guard waiting(*signal);
                while (!admission.try_acquire(stream_id)) {
                    co_await output_budget.wait();
                    if ((aborted != nullptr && *aborted) || signal->stopped() || connection.stream_aborted(stream_id)) {
                        co_return classify_aborted_write(signal, aborted);
                    }
                }
                acquired_slots = 1;
            }
        }
        const auto submitted = submit_http2_stream_data_multi(connection, stream_id, write_signal, output_budget, acquired_slots, bytes, end_stream);
        if (submitted.failure_) {
            co_return *submitted.failure_;
        }
        const auto& result_value = submitted.progress_;
        bytes.remove_prefix(result_value.consumed_bytes_);
        if (result_value.status_ == http_data_submit_status::complete) {
            co_return http2_stream_data_write_status::completed;
        }
        if (result_value.status_ == http_data_submit_status::closed) {
            co_return http2_stream_data_write_status::peer_closed;
        }
        if (result_value.status_ == http_data_submit_status::expectation_pending) {
            co_await signal->wait();
        }
    }
}

http2_buffered_response_writer::http2_buffered_response_writer(http2_sans_io_session_engine& session, ruvia::http2_connection& connection, http2_stream_table& stream_runtimes, worker_signal& write_signal, http2_data_output_budget& output_budget, response_file_io file_io) :
    session_(session),
    connection_(connection),
    stream_runtimes_(stream_runtimes),
    write_signal_(write_signal),
    output_budget_(output_budget),
    file_io_(std::move(file_io)),
    file_reads_(http2_file_read_slots) {}

void http2_buffered_response_writer::wake_writer() noexcept {
    write_signal_.notify();
}

bool http2_buffered_response_writer::stream_ended(http_stream_id stream_id) const noexcept {
    if (connection_.stream_aborted(stream_id)) {
        return true;
    }
    auto* runtime = stream_runtimes_.find(stream_id);
    auto* signal = runtime != nullptr ? runtime->signal() : nullptr;
    return signal != nullptr && signal->stopped();
}

task<http2_stream_data_write_status> http2_buffered_response_writer::write_data(http_stream_id stream_id, std::string_view chunk, http_stream_end end_stream) {
    auto* runtime = stream_runtimes_.find(stream_id);
    auto* signal = runtime != nullptr ? runtime->signal() : nullptr;
    return write_http2_stream_data(connection_, stream_id, signal, write_signal_, output_budget_, chunk, end_stream);
}

void http2_buffered_response_writer::finish_final_data_write(http_stream_id stream_id, http2_stream_data_write_status result_value) noexcept {
    if (data_write_failed(result_value)) {
        session_.reset_stream_no_throw(stream_id, http2_error_code::internal_error);
    } else if (result_value == http2_stream_data_write_status::completed) {
        if (auto* runtime = stream_runtimes_.find(stream_id)) {
            runtime->mark_response_ended();
        }
    }
}

struct http2_buffered_response_writer::stream_adapter final {
    http2_buffered_response_writer& writer_;
    http_stream_id stream_id_;

    [[nodiscard]] bool stream_ended() const noexcept {
        return writer_.stream_ended(stream_id_);
    }
    [[nodiscard]] multiplexed_stream_signal& file_signal() const noexcept {
        return *writer_.stream_runtimes_.find(stream_id_)->signal();
    }
    void reset_internal_error() const noexcept {
        writer_.session_.reset_stream_no_throw(stream_id_, http2_error_code::internal_error);
    }
    void on_file_body_start() const noexcept {
        writer_.wake_writer();
    }
    [[nodiscard]] task<bool> await_send_capacity() const {
        auto* runtime = writer_.stream_runtimes_.find(stream_id_);
        return await_http2_send_window(writer_.connection_, stream_id_, runtime != nullptr ? runtime->signal() : nullptr);
    }
    [[nodiscard]] std::optional<std::size_t> available_send_capacity() const noexcept {
        const auto window = writer_.connection_.send_window_state(stream_id_);
        return window ? std::optional(window->available_) : std::nullopt;
    }
    [[nodiscard]] task<void> finish_file_body() const {
        if (co_await writer_.write_data(stream_id_, {}, http_stream_end::end_stream) != http2_stream_data_write_status::completed) {
            reset_internal_error();
        } else if (auto* runtime = writer_.stream_runtimes_.find(stream_id_)) {
            runtime->mark_response_ended();
        }
    }
    [[nodiscard]] bool stream_aborted_before_chunk() const noexcept {
        return writer_.connection_.stream_aborted(stream_id_);
    }
    [[nodiscard]] task<http2_stream_data_write_status> write_file_chunk(std::string_view bytes, const shared_bytes*) const {
        return writer_.write_data(stream_id_, bytes, http_stream_end::keep_open);
    }
    [[nodiscard]] bool file_chunk_written(http2_stream_data_write_status status) const noexcept {
        if (data_write_failed(status)) {
            reset_internal_error();
        }
        return status == http2_stream_data_write_status::completed;
    }
    [[nodiscard]] std::optional<multiplexed_committed_head> submit_head(const http_response& response, http_buffered_response_write_plan write_plan) const {
        const auto head_result = writer_.connection_.submit_response_head(stream_id_, response, std::move(write_plan), detail::current_http_date_seconds());
        if (!head_result) {
            const auto error = head_result.error();
            if (error != http_response_head_error::closed) {
                // Invalid final metadata cannot leave an open peer stream waiting
                // for a response that the transactional head submission rejected.
                writer_.session_.reset_stream_no_throw(stream_id_, error == http_response_head_error::peer_stream_limit_reached ? http2_error_code::cancel : http2_error_code::internal_error);
            }
            return std::nullopt;
        }
        if (auto* runtime = writer_.stream_runtimes_.find(stream_id_)) {
            runtime->mark_response_committed();
        }
        return multiplexed_committed_head{
            .status_ = head_result->body_plan().response_status(),
            .send_body_ = head_result->send_body(),
        };
    }
    void on_bodyless_committed() const noexcept {
        if (auto* runtime = writer_.stream_runtimes_.find(stream_id_)) {
            runtime->mark_response_ended();
        }
        writer_.wake_writer();
    }
    [[nodiscard]] bool try_write_memory_body_sync(http_response& response, std::optional<std::string_view>& remaining_body) const {
        auto body = response.body();
        if (body.empty()) {
            on_bodyless_committed();
            return true;
        }
        if (writer_.try_submit_memory_body_sync(stream_id_, body)) {
            return true;
        }
        remaining_body = body;
        return false;
    }
    [[nodiscard]] task<void> write_memory_body(http_response& response) const {
        auto body = response.body();
        if (body.empty()) {
            on_bodyless_committed();
            co_return;
        }
        if (writer_.try_submit_memory_body_sync(stream_id_, body)) {
            co_return;
        }
        writer_.finish_final_data_write(stream_id_, co_await writer_.write_data(stream_id_, body, http_stream_end::end_stream));
    }
};

bool http2_buffered_response_writer::try_submit_memory_body_sync(http_stream_id stream_id, std::string_view& body) {
    auto* runtime = stream_runtimes_.find(stream_id);
    auto* signal = runtime != nullptr ? runtime->signal() : nullptr;
    if (signal != nullptr && !signal->stopped() && !connection_.stream_aborted(stream_id)) {
        const auto window = connection_.send_window_state(stream_id);
        if (window && window->available_ != 0) {
            const auto sendable = (std::min<std::size_t>)(body.size(), window->available_);
            const auto needed_slots = (std::min)(http2_data_output_credit_slots, (sendable - 1) / http2_data_output_credit_bytes + 1);
            if (const auto acquired_slots = output_budget_.try_acquire_up_to(stream_id, needed_slots); acquired_slots != 0) {
                const auto submitted = submit_http2_stream_data_multi(connection_, stream_id, write_signal_, output_budget_, acquired_slots, body, http_stream_end::end_stream);
                if (submitted.failure_) {
                    session_.reset_stream_no_throw(stream_id, http2_error_code::internal_error);
                    return true;
                }
                body.remove_prefix(submitted.progress_.consumed_bytes_);
                if (submitted.progress_.status_ == http_data_submit_status::complete || submitted.progress_.status_ == http_data_submit_status::closed) {
                    if (submitted.progress_.status_ == http_data_submit_status::complete && runtime != nullptr) {
                        runtime->mark_response_ended();
                    }
                    return true;
                }
                return false;
            }
        }
    }
    wake_writer();
    return false;
}

bool http2_buffered_response_writer::try_write_prepared_sync(http_stream_id stream_id, http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::string_view>& remaining_body, std::optional<http_status_code>& committed_status) {
    return try_write_multiplexed_prepared_sync(stream_adapter{*this, stream_id}, response, std::move(write_plan), remaining_body, committed_status);
}

task<multiplexed_buffered_response_write_result> http2_buffered_response_writer::finish_remaining_body(http_stream_id stream_id, std::string_view remaining_body, http_status_code committed_status) {
    if (!remaining_body.empty()) {
        finish_final_data_write(stream_id, co_await write_data(stream_id, remaining_body, http_stream_end::end_stream));
    }
    co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
}

task<multiplexed_buffered_response_write_result> http2_buffered_response_writer::write(http_stream_id stream_id, http_response& response, http_buffered_response_write_plan write_plan, response_stream_state* state) {
    return write_multiplexed_buffered_response(stream_adapter{*this, stream_id}, file_reads_, file_io_, response, std::move(write_plan), state);
}

http2_sans_io_request_body_reader::http2_sans_io_request_body_reader(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_request_stream_state& state, multiplexed_stream_signal& signal, worker_signal& write_signal, http_interim_response_output* continue_output) noexcept :
    multiplexed_request_body_reader_base(state, signal, continue_output),
    connection_(connection),
    stream_id_(stream_id),
    write_signal_(write_signal) {}

bool http2_sans_io_request_body_reader::stream_aborted() const noexcept {
    return !state_.body_queue().ended() && connection_.stream_receive_status(stream_id_) == http2_stream_receive_status::closed;
}

std::string_view http2_sans_io_request_body_reader::pop_chunk() noexcept {
    const auto chunk = state_.body_queue().pop();
    // pop() returns the previous chunk's receive-window credit; the
    // resulting WINDOW_UPDATE must reach the socket even if this reader
    // now suspends while the peer is blocked on that window.
    on_credit_returned();
    return chunk;
}

void http2_sans_io_request_body_reader::on_credit_returned() noexcept {
    if (connection_.wants_write()) {
        write_signal_.notify();
    }
}

http2_sans_io_response_stream_sink::http2_sans_io_response_stream_sink(ruvia::http2_connection& connection, http_stream_id stream_id, http2_sans_io_stream_runtime& stream_runtime, worker_signal& write_signal, multiplexed_stream_signal& stream_signal, http2_data_output_budget& output_budget, http2_buffered_response_writer& buffered_writer, http_known_method request_method, worker_codecs& codecs, http_response_coding_selection response_coding, const compression_config* compression, const http_cors_policy* cors) noexcept :
    multiplexed_response_stream_sink_base(stream_runtime, stream_signal, request_method, codecs, response_coding, compression, cors),
    connection_(connection),
    stream_id_(stream_id),
    write_signal_(write_signal),
    output_budget_(output_budget),
    buffered_writer_(buffered_writer) {}

task<multiplexed_buffered_response_write_result> http2_sans_io_response_stream_sink::write_response(http_response& response, http_buffered_response_write_plan plan) {
    return buffered_writer_.write(stream_id_, response, std::move(plan), &state_);
}

task<void> http2_sans_io_response_stream_sink::await_response_write() {
    // END_STREAM is serialized synchronously. Capture its position on this
    // worker before yielding, so later submissions cannot extend the wait.
    http2_data_output_budget::response_write_wait wait(output_budget_, connection_, stream_id_, signal_);
    const multiplexed_stream_signal::output_wait_guard guard(signal_);
    // A normal END_STREAM may already have retired the codec's stream.
    while (wait.pending() && stream_.response_ended() && !signal_.stopped()) {
        co_await signal_.wait();
    }
    if (!wait.written()) {
        throw_if_terminated();
        if (!signal_.stopped()) {
            // Run stop callbacks outside the codec's receive callback.
            signal_.stop();
        }
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
    }
}

bool http2_sans_io_response_stream_sink::stream_aborted() const noexcept {
    // The codec also reports retired streams as absent while the response
    // channel is still waiting for the socket to write their final batch.
    return signal_.stopped() || (!stream_.response_ended() && connection_.stream_aborted(stream_id_));
}

void http2_sans_io_response_stream_sink::wake_writer() noexcept {
    write_signal_.notify();
}

http_response_stream_commit_plan http2_sans_io_response_stream_sink::submit_streaming_head(http_response&& response, http_response_trailer_intent trailer_intent) {
    const auto head_result = connection_.submit_streaming_response_head(stream_id_, std::move(response), trailer_intent, detail::current_http_date_seconds());
    if (head_result) {
        if (head_result->head_disposition() == http_response_stream_head_disposition::message_ended) {
            stream_.mark_response_ended();
        }
        return *head_result;
    }
    const auto head_error = head_result.error();
    if (head_error == ruvia::http_response_head_error::peer_stream_limit_reached) {
        // A promised push whose stream the client's concurrency limit
        // cannot admit is cancelled; the connection is unaffected.
        (void)connection_.submit_reset(stream_id_, ruvia::http2_error_code::cancel);
        wake_writer();
    }
    if (head_error == ruvia::http_response_head_error::closed || head_error == ruvia::http_response_head_error::peer_stream_limit_reached) {
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
    }
    throw std::logic_error("HTTP/2 streaming response head submission failed");
}

task<std::size_t> http2_sans_io_response_stream_sink::await_send_capacity() {
    const multiplexed_stream_signal::output_operation_guard operation(signal_);
    while (co_await await_http2_send_window(connection_, stream_id_, &signal_)) {
        http2_data_output_budget::admission_wait admission(output_budget_);
        std::optional<multiplexed_stream_signal::output_wait_guard> waiting;
        while (!admission.try_acquire(stream_id_)) {
            if (!waiting) {
                waiting.emplace(signal_);
            }
            co_await output_budget_.wait();
            throw_if_terminated();
            if (stream_aborted()) {
                throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
            }
        }
        // Probe with the same fairness policy as write(). Never strand a
        // reservation with an application that elects not to produce bytes.
        output_budget_.commit_acquired_slots(stream_id_, 1, 0);
        const auto window = connection_.send_window_state(stream_id_);
        if (window && window->available_ != 0) {
            co_return (std::min<std::size_t>)(window->available_, http2_data_output_credit_bytes);
        }
    }
    throw_if_terminated();
    throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
}

task<http2_stream_data_write_status> http2_sans_io_response_stream_sink::write_encoded_data(std::string_view chunk, const shared_bytes*) {
    return write_http2_stream_data(connection_, stream_id_, &signal_, write_signal_, output_budget_, chunk, http_stream_end::keep_open);
}

void http2_sans_io_response_stream_sink::check_encoded_data_write(http2_stream_data_write_status status) {
    switch (status) {
        case http2_stream_data_write_status::completed:
            return;
        case http2_stream_data_write_status::session_terminated:
            throw inbound_transport_error(signal_.terminal_error(), terminated_error_message);
        case http2_stream_data_write_status::local_aborted:
        case http2_stream_data_write_status::peer_closed:
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
        case http2_stream_data_write_status::invalid_state:
            throw std::logic_error("invalid HTTP/2 response stream DATA state");
        case http2_stream_data_write_status::content_length_exceeded:
            throw std::length_error("HTTP/2 response exceeds Content-Length");
    }
}

task<void> http2_sans_io_response_stream_sink::finish_stream_response(const http_response_trailer_section& trailer_section) {
    // An empty trailer section ends the stream with an empty DATA frame,
    // which needs both send windows open (RFC 9113 §6.9).
    for (;;) {
        http_finish_status result_value{};
        try {
            result_value = connection_.finish_response(stream_id_, trailer_section);
        } catch (...) {
            wake_writer();
            throw;
        }
        wake_writer();
        if (result_value == http_finish_status::accepted) {
            stream_.mark_response_ended();
            co_return;
        }
        if (result_value == http_finish_status::invalid_message) {
            throw std::invalid_argument("HTTP/2 response cannot end: incomplete Content-Length or oversized trailer section");
        }
        if (result_value == http_finish_status::backpressured) {
            if (co_await await_http2_send_window(connection_, stream_id_, &signal_)) {
                continue;
            }
        }
        throw_if_terminated();
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
    }
}

http2_sans_io_tunnel_transport::http2_sans_io_tunnel_transport(http2_sans_io_session_engine& engine, ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_request_body_queue& body_queue, multiplexed_stream_signal& signal, worker_signal& write_signal, http2_data_output_budget& output_budget) noexcept :
    multiplexed_tunnel_transport_base(signal, body_queue),
    engine_(engine),
    connection_(connection),
    stream_id_(stream_id),
    write_signal_(write_signal),
    output_budget_(output_budget) {}

task<std::error_code> http2_sans_io_tunnel_transport::write_bytes(std::string_view bytes_value, http_stream_end disposition) {
    const auto status = co_await write_http2_stream_data(connection_, stream_id_, &signal_, write_signal_, output_budget_, bytes_value, disposition, &aborted_);
    switch (status) {
        case http2_stream_data_write_status::completed:
            if (http_stream_ends(disposition)) {
                engine_.mark_stream_response_ended(stream_id_);
            }
            co_return std::error_code{};
        case http2_stream_data_write_status::local_aborted:
            co_return std::make_error_code(std::errc::operation_canceled);
        case http2_stream_data_write_status::session_terminated:
            co_return signal_.terminal_error();
        case http2_stream_data_write_status::peer_closed:
            co_return std::make_error_code(std::errc::connection_reset);
        case http2_stream_data_write_status::invalid_state:
        case http2_stream_data_write_status::content_length_exceeded:
            co_return std::make_error_code(std::errc::protocol_error);
    }
    co_return std::make_error_code(std::errc::protocol_error);
}

void http2_sans_io_tunnel_transport::abort(duplex_abort_mode mode) noexcept {
    if (aborted_) {
        return;
    }
    aborted_ = true;
    engine_.reset_stream_no_throw(stream_id_, mode == duplex_abort_mode::malformed_payload ? http2_error_code::protocol_error : http2_error_code::cancel);
    signal_.wake();
}

void http2_sans_io_tunnel_transport::require_live() const {
    if (aborted_ || signal_.terminated()) {
        throw inbound_transport_error(aborted_ ? std::make_error_code(std::errc::operation_canceled) : signal_.terminal_error(), "HTTP/2 tunnel read");
    }
    if (signal_.stopped() || (!body_queue_.ended() && connection_.stream_receive_status(stream_id_) == http2_stream_receive_status::closed)) {
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), "HTTP/2 tunnel read");
    }
}

bool http2_sans_io_tunnel_transport::receive_ended() const noexcept {
    return body_queue_.ended();
}

void http2_sans_io_tunnel_transport::wake_writer() noexcept {
    if (connection_.wants_write()) {
        write_signal_.notify();
    }
}

}  // namespace ruvia::detail

#endif
