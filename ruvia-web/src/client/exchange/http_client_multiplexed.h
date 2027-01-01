#pragma once

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string_view>
#include <system_error>

#include "client/exchange/http_client_deadlines.h"
#include "client/exchange/http_client_execution.h"
#include "ruvia/detail/indexed_stream_table.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/intrusive_list.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

class http_client_response_state;
struct http_client_websocket_handshake;

enum class client_stream_failure : std::uint8_t {
    operation,
    response,
};

// Address-stable for one exchange. Only the protocol driver owns the stream;
// the response's live attempt borrows it until detach(), including on retry.
class multiplexed_client_stream {
public:
    [[nodiscard]] bool failed() const noexcept {
        return error_.has_value() || failure_ != nullptr;
    }
    [[nodiscard]] bool pending() const noexcept;
    [[nodiscard]] bool peer_stalled(std::uint64_t session_inputs) const noexcept;
    void begin_exchange(std::uint64_t session_inputs, bool arm_read = false);
    void schedule();
    void read_progress();
    void begin_write();
    void write_progress();
    void end_write();
    void release_credit() noexcept;
    void detach() noexcept;

    void receive(http_stream_informational_head_event& event);
    void receive(http_stream_response_head_event& event);
    void receive(http_stream_data_event& event);
    void receive(http_stream_message_end_event& event);
    void receive(const http_stream_tunnel_end_event& event);
    void complete_websocket() noexcept;

    http_client_response_state& response_;
    client_exchange_deadline_tracker deadlines_;
    worker_signal signal_;
    std::optional<std::string_view> origin_target_;
    http_client_websocket_handshake* websocket_{};
    std::optional<std::error_code> error_;
    std::exception_ptr failure_;
    std::optional<http_stream_id> id_;
    std::uint64_t connection_generation_{};
    bool done_{};
    // A later connection shutdown must not turn a stream reset into a lost connection.
    bool connection_lost_{};
    std::optional<client_attempt_status> retry_;

protected:
    multiplexed_client_stream(http_client_response_state& response, const client_exchange_deadline_tracker& deadlines);
    ~multiplexed_client_stream() = default;

private:
    [[nodiscard]] bool read_suppressed() const noexcept;
    void on_timer(worker_timer_status outcome) noexcept;
    void return_credit() noexcept;

    std::uint64_t input_mark_{};
    std::optional<http_received_data_credit> credit_;
    std::optional<client_exchange_deadline_tracker::time_point> timer_at_;
    worker_timer_registration timer_;
};

// Each driver owns its registration. While waiting for peer capacity it has
// no wire ID (zero is a valid QUIC ID). Only assigned streams receive events.
template <typename stream_type>
struct multiplexed_client_streams final {
    void attach(stream_type& stream, std::optional<http_stream_id> promised = std::nullopt) {
        auto& attempt = stream.response_.exchange_control()->attempt_.emplace();
        if (promised) {
            assign_id(stream, *promised);
        } else {
            waiting_.push_back(stream);
        }
        // Publish only after all throwing setup, including a push's index.
        attempt.flow_ = &stream;
    }

    void assign(stream_type& stream, http_stream_id id) {
        (void)waiting_.remove(stream);
        assign_id(stream, id);
    }

    void revoke(stream_type& stream) noexcept {
        (void)active_.erase(*stream.id_);
        stream.id_.reset();
        waiting_.push_back(stream);
    }

    void detach(stream_type& stream) noexcept {
        stream.detach();
        if (stream.id_) {
            (void)active_.erase(*stream.id_);
        } else {
            (void)waiting_.remove(stream);
        }
    }

    [[nodiscard]] bool empty() const noexcept {
        return active_.empty() && waiting_.empty();
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return active_.size() + waiting_.size();
    }
    template <typename visitor_type>
    void for_each(visitor_type&& visit) {
        waiting_.for_each(visit);
        active_.for_each(visit);
    }

    indexed_stream_table<http_stream_id, stream_type&> active_;
    intrusive_list<stream_type, &stream_type::unassigned_link_> waiting_;

private:
    void assign_id(stream_type& stream, http_stream_id id) {
        // Already allocated on the wire: reset it even if growing the index
        // throws. Two live owners for one ID would corrupt both exchanges.
        stream.id_ = id;
        if (!active_.try_emplace(id, stream).second) {
            std::terminate();
        }
    }
};

// Transport-only events use the same lookup, failure boundary and wakeup as
// common response events. A closed stream can still settle a pending FIN.
template <typename table_type, typename event_type>
void dispatch_client_stream_event(table_type& streams, event_type& event) {
    auto* stream = streams.find(event.stream_id());
    if (!stream || stream->failed()) {
        return;
    }
    try {
        stream->receive(event);
    } catch (...) {
        stream->fail(std::current_exception(), client_stream_failure::response);
        return;
    }
    stream->signal_.notify();
}

template <typename table_type, typename event_type>
[[nodiscard]] bool dispatch_client_response(table_type& streams, event_type& event) {
    if (auto* interim = event.informational_head()) {
        dispatch_client_stream_event(streams, *interim);
    } else if (auto* head = event.response_head()) {
        dispatch_client_stream_event(streams, *head);
    } else if (auto* data = event.data()) {
        dispatch_client_stream_event(streams, *data);
    } else if (auto* end = event.message_end()) {
        dispatch_client_stream_event(streams, *end);
    } else if (const auto* tunnel_end = event.tunnel_end()) {
        dispatch_client_stream_event(streams, *tunnel_end);
    } else if (const auto* closed = event.stream_closed()) {
        dispatch_client_stream_event(streams, *closed);
    } else if (const auto* unprocessed = event.request_unprocessed()) {
        dispatch_client_stream_event(streams, *unprocessed);
    } else {
        return false;
    }
    return true;
}

}  // namespace ruvia::detail

#endif
