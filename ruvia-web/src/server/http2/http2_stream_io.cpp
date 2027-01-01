#include "server/http2/http2_session_internal.h"

#if defined(RUVIA_ENABLE_HTTP2)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <ranges>
#include <string_view>
#include <system_error>
#include <utility>

#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia::detail {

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
    for (auto* waiter = write_waiters_.front(); waiter != nullptr; waiter = waiter->link_.next()) {
        if (waiter->stream_id_ == stream_id) {
            (void)write_waiters_.remove(*waiter);
            waiter->signal_.wake();
            return;
        }
    }
}

bool http2_data_output_budget::admission_wait::ready(http_stream_id stream_id) noexcept {
    if (budget_.eligible(stream_id, waiting_) && budget_.admission_order_size_ < budget_.held_.size()) {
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
        if (budget_.waiting_streams_ == 1 && budget_.admission_order_size_ < budget_.held_.size()) {
            budget_.changed_.notify();
        }
    }
}

bool http2_data_output_budget::eligible(http_stream_id stream_id, bool counted_waiter) const noexcept {
    return waiting_streams_ <= static_cast<std::size_t>(counted_waiter) || std::ranges::find(held_, stream_id) == held_.end();
}

std::size_t http2_data_output_budget::try_acquire_up_to(http_stream_id stream_id, std::size_t max_slots) noexcept {
    if (!eligible(stream_id, false)) {
        return 0;
    }
    if (waiting_streams_ != 0) {
        max_slots = 1;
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
            (void)write_waiters_.try_pop_front();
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

std::size_t http2_sans_io_session_engine::dispatch_adapter::available_send_capacity() const noexcept {
    const auto window = codec().send_window_state(stream_.id());
    return window ? window->available_ : 0;
}

task<std::size_t> http2_sans_io_session_engine::dispatch_adapter::await_send_capacity(bool payload) const {
    auto& signal = *stream_.signal();
    auto& budget = engine_.output_budget_;
    std::optional<multiplexed_stream_signal::output_wait_guard> waiting;
    while (!stream_aborted()) {
        const auto window = codec().send_window_state(stream_.id());
        if (!window) {
            break;
        }
        if (window->available_ == 0) {
            if (!waiting) {
                waiting.emplace(signal);
            }
            co_await signal.wait();
            continue;
        }
        // nghttp2 requires a positive window even for empty END_STREAM,
        // but only actual payload competes for serialized DATA slots.
        if (!payload) {
            co_return window->available_;
        }
        http2_data_output_budget::admission_wait admission(budget);
        if (admission.ready(stream_.id())) {
            co_return (std::min<std::size_t>)(window->available_, http2_data_output_credit_bytes);
        }
        if (!waiting) {
            waiting.emplace(signal);
        }
        do {
            co_await budget.wait();
            if (stream_aborted()) {
                co_return std::size_t{0};
            }
        } while (!admission.ready(stream_.id()));
        // Credit may have moved to another stream while waiting for a slot.
        // Recheck both windows without retaining a reservation.
    }
    co_return std::size_t{0};
}

http_data_submit_result http2_sans_io_session_engine::dispatch_adapter::submit_data(const multiplexed_data& data) const {
    auto& budget = engine_.output_budget_;
    const auto id = stream_.id();
    std::size_t slots = 0;
    if (!data.bytes_.empty()) {
        const auto sendable = (std::min)(available_send_capacity(), data.bytes_.size());
        if (sendable == 0) {
            return {.status_ = http_data_submit_status::backpressured};
        }
        slots = budget.try_acquire_up_to(id, 1 + (sendable - 1) / http2_data_output_credit_bytes);
        if (slots == 0) {
            return {.status_ = http_data_submit_status::backpressured};
        }
    }
    // Only the encoded prefix stays charged, up to socket completion. An
    // exception returns the entire reservation and wakes the session writer.
    struct submission final {
        http2_sans_io_session_engine& engine_;
        http2_data_output_budget& budget_;
        http_stream_id id_;
        std::size_t slots_;
        std::size_t consumed_{};
        ~submission() {
            budget_.commit_acquired_slots(id_, slots_, consumed_);
            engine_.wake_writer();
        }
    } charged{engine_, budget, id, slots};
    const auto result = codec().submit_data(id, data.bytes_, data.end_, slots * http2_data_output_credit_bytes);
    charged.consumed_ = result.consumed_bytes_;
    return result;
}

task<void> http2_sans_io_session_engine::dispatch_adapter::await_response_write() const {
    // END_STREAM is serialized synchronously. Capture its position on this
    // worker before yielding, so later submissions cannot extend the wait.
    auto& signal = *stream_.signal();
    http2_data_output_budget::response_write_wait wait(engine_.output_budget_, codec(), stream_.id(), signal);
    const multiplexed_stream_signal::output_wait_guard guard(signal);
    while (wait.pending() && !signal.stopped()) {
        co_await signal.wait();
    }
    if (!wait.written()) {
        if (!signal.stopped()) {
            // A late reset detached the waiter in a codec receive callback.
            // Run stop callbacks only after returning to the handler.
            signal.stop();
        }
        throw_multiplexed_reset(signal);
    }
}

http2_sans_io_request_body_reader::http2_sans_io_request_body_reader(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_request_stream_state& state, multiplexed_stream_signal& signal, worker_signal& write_signal, http_interim_response_output* continue_output) noexcept :
    multiplexed_request_body_reader_base(state, signal, continue_output),
    connection_(connection),
    stream_id_(stream_id),
    write_signal_(write_signal) {}

bool http2_sans_io_request_body_reader::stream_aborted() const noexcept {
    return !state_.body_queue().ended() && connection_.stream_receive_status(stream_id_) == http2_stream_receive_status::closed;
}

void http2_sans_io_request_body_reader::on_credit_returned() noexcept {
    if (connection_.wants_write()) {
        write_signal_.notify();
    }
}

http2_sans_io_tunnel_transport::http2_sans_io_tunnel_transport(http2_sans_io_session_engine::dispatch_adapter& io) noexcept :
    multiplexed_tunnel_transport_base(*io.stream_.signal(), io.stream_.body_queue()),
    io_(io) {}

void http2_sans_io_tunnel_transport::require_live() const {
    if (aborted_ || signal_.terminated()) {
        throw inbound_transport_error(aborted_ ? std::make_error_code(std::errc::operation_canceled) : signal_.terminal_error(), "HTTP/2 tunnel read");
    }
    if (signal_.stopped() || (!body_queue_.ended() && io_.codec().stream_receive_status(io_.stream_.id()) == http2_stream_receive_status::closed)) {
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), "HTTP/2 tunnel read");
    }
}

}  // namespace ruvia::detail

#endif
