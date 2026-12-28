#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include "multiplexed/http_binary_message.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_request_expectation.h"

namespace ruvia::detail {

enum class http2_push_reservation : std::uint8_t { none,
    local,
    remote };

enum class http2_send_phase : std::uint8_t {
    head_pending,
    request_content,
    response_content,
    connect_pending,
    connect_fin_pending,
    tunnel,
    ended,
    aborted,
};

enum class http2_receive_phase : std::uint8_t {
    head_pending,
    head_end_pending,
    content,
    connect_pending,
    rejected_connect,
    tunnel,
    ended,
    tunnel_ended,
};

// nghttp2 owns wire admission. Commit each accepted head or FIN here, so a
// CONNECT decision changes both halves together and has no third lifecycle.
class http2_stream_state final {
public:
    explicit http2_stream_state(std::uint32_t stream_id) noexcept :
        id_(stream_id) {}
    http2_stream_state(const http2_stream_state&) = delete;
    http2_stream_state& operator=(const http2_stream_state&) = delete;
    http2_stream_state(http2_stream_state&&) = delete;
    http2_stream_state& operator=(http2_stream_state&&) = delete;

    [[nodiscard]] std::uint32_t id() const noexcept {
        return id_;
    }
    [[nodiscard]] http_known_method request_known_method() const noexcept {
        return known_method_;
    }
    [[nodiscard]] http2_send_phase local_send() const noexcept {
        return send_;
    }
    [[nodiscard]] http2_receive_phase remote_receive() const noexcept {
        return receive_;
    }
    [[nodiscard]] bool local_data_open() const noexcept {
        return send_ == http2_send_phase::request_content || send_ == http2_send_phase::response_content || send_ == http2_send_phase::tunnel;
    }
    [[nodiscard]] bool remote_head_pending() const noexcept {
        return receive_ == http2_receive_phase::head_pending || receive_ == http2_receive_phase::head_end_pending;
    }
    [[nodiscard]] bool peer_half_closed() const noexcept {
        return receive_ == http2_receive_phase::head_end_pending || receive_ == http2_receive_phase::ended || receive_ == http2_receive_phase::tunnel_ended;
    }
    [[nodiscard]] bool is_aborted() const noexcept {
        return send_ == http2_send_phase::aborted;
    }
    // Protocol closure releases concurrency, not outstanding DATA credit.
    [[nodiscard]] bool closed() const noexcept {
        return is_aborted() || (send_ == http2_send_phase::ended && peer_half_closed());
    }
    void abort() noexcept {
        send_ = http2_send_phase::aborted;
        receive_ = http2_receive_phase::ended;
    }

    void reserve_push(http2_push_reservation reservation, http_known_method method) noexcept {
        push_reservation_ = reservation;
        known_method_ = method;
        if (reservation == http2_push_reservation::local) {
            receive_ = http2_receive_phase::ended;
        } else {
            send_ = http2_send_phase::ended;
        }
    }
    void activate_push() noexcept {
        push_reservation_ = http2_push_reservation::none;
    }
    [[nodiscard]] http2_push_reservation push_reservation() const noexcept {
        return push_reservation_;
    }

    // HEADERS can close the peer half before the last CONTINUATION arrives.
    void record_remote_head_end_stream() noexcept {
        receive_ = http2_receive_phase::head_end_pending;
    }
    [[nodiscard]] bool receive_request_head(const binary_request_head_decoder& decoder) noexcept {
        const auto& head = decoder.head();
        const auto length = head.declared_content_length();
        if (length && !std::in_range<std::size_t>(*length)) {
            return false;
        }
        known_method_ = decoder.known_method();
        if (is_connect()) {
            websocket_requested_ = head.connect_protocol() == "websocket";
        } else if (length) {
            remote_content_ = http_remote_content_state(length);
        }
        if (peer_half_closed()) {
            receive_ = http2_receive_phase::ended;
        } else {
            receive_ = is_connect() ? http2_receive_phase::connect_pending : http2_receive_phase::content;
        }
        return true;
    }
    void receive_response_content(const http_remote_content_state& content) noexcept {
        remote_content_ = content;
        receive_ = peer_half_closed() ? http2_receive_phase::ended : http2_receive_phase::content;
        if (send_ == http2_send_phase::connect_pending) {
            // A non-2xx response leaves the client owing an empty DATA FIN.
            send_ = http2_send_phase::connect_fin_pending;
        }
    }
    void finish_remote_data() noexcept {
        receive_ = receive_ == http2_receive_phase::tunnel ? http2_receive_phase::tunnel_ended : http2_receive_phase::ended;
    }
    // A stream awaiting trailers may have already received its entire body.
    [[nodiscard]] bool request_content_pending() const noexcept {
        return receive_ == http2_receive_phase::content && remote_content_.can_deliver_more();
    }
    [[nodiscard]] http_remote_content_state& remote_content() & noexcept RUVIA_LIFETIMEBOUND {
        return remote_content_;
    }

    void send_request_head(const binary_request_plan& plan) noexcept {
        known_method_ = plan.method_;
        if (is_connect()) {
            send_ = http2_send_phase::connect_pending;
        } else if (plan.ends_with_head_) {
            send_ = http2_send_phase::ended;
        } else {
            local_content_ = http_local_content_state(plan.declared_length_);
            request_continue_gate_.begin(plan.request_.expectation_);
            send_ = http2_send_phase::request_content;
        }
    }
    void send_response_head(http_stream_end end, std::optional<std::uint64_t> length) noexcept {
        if (receive_ == http2_receive_phase::connect_pending) {
            receive_ = http2_receive_phase::rejected_connect;
        }
        if (http_stream_ends(end)) {
            send_ = http2_send_phase::ended;
        } else {
            local_content_ = http_local_content_state(length);
            send_ = http2_send_phase::response_content;
        }
    }
    void commit_local_end_stream() noexcept {
        send_ = http2_send_phase::ended;
    }
    [[nodiscard]] http_local_content_state& local_content() & noexcept RUVIA_LIFETIMEBOUND {
        return local_content_;
    }
    [[nodiscard]] http_request_continue_gate& request_continue_gate() & noexcept RUVIA_LIFETIMEBOUND {
        return request_continue_gate_;
    }

    [[nodiscard]] bool is_connect() const noexcept {
        return known_method_ == http_known_method::connect;
    }
    // The server still owes a decision even after optimistic DATA carried FIN.
    [[nodiscard]] bool connect_response_pending() const noexcept {
        return is_connect() && send_ == http2_send_phase::head_pending;
    }
    void mark_remote_connect_tunnel_data() noexcept {
        saw_tunnel_data_ = true;
    }
    [[nodiscard]] bool websocket_connect_ready() const noexcept {
        return connect_response_pending() && websocket_requested_ && (!peer_half_closed() || saw_tunnel_data_);
    }
    void accept_connect() noexcept {
        send_ = http2_send_phase::tunnel;
        receive_ = peer_half_closed() ? http2_receive_phase::tunnel_ended : http2_receive_phase::tunnel;
    }
    [[nodiscard]] bool tunnel_established() const noexcept {
        return receive_ == http2_receive_phase::tunnel || receive_ == http2_receive_phase::tunnel_ended;
    }

    void add_window_debt(std::uint32_t bytes) noexcept {
        window_debt_ += bytes;
    }
    [[nodiscard]] std::uint32_t window_debt() const noexcept {
        return window_debt_;
    }
    [[nodiscard]] bool take_window_debt(std::uint32_t bytes) noexcept {
        if (bytes > window_debt_) {
            return false;
        }
        window_debt_ -= bytes;
        return true;
    }
    [[nodiscard]] bool hold_peer_concurrency_slot() noexcept {
        const bool held = peer_concurrency_slot_held_;
        peer_concurrency_slot_held_ = true;
        return !held;
    }
    [[nodiscard]] bool release_peer_concurrency_slot() noexcept {
        const bool held = peer_concurrency_slot_held_;
        peer_concurrency_slot_held_ = false;
        return held;
    }
    [[nodiscard]] bool hold_local_concurrency_slot() noexcept {
        const bool held = local_concurrency_slot_held_;
        local_concurrency_slot_held_ = true;
        return !held;
    }
    [[nodiscard]] bool release_local_concurrency_slot() noexcept {
        const bool held = local_concurrency_slot_held_;
        local_concurrency_slot_held_ = false;
        return held;
    }
    [[nodiscard]] bool has_informational_response() const noexcept {
        return has_informational_response_;
    }
    void mark_informational_response() noexcept {
        has_informational_response_ = true;
    }
    [[nodiscard]] bool owner_reset_pending() const noexcept {
        return owner_reset_pending_;
    }
    void mark_owner_reset_pending() noexcept {
        owner_reset_pending_ = true;
    }
    [[nodiscard]] bool take_owner_reset_pending() noexcept {
        const bool pending = owner_reset_pending_;
        owner_reset_pending_ = false;
        return pending;
    }

private:
    std::uint32_t id_;
    std::uint32_t window_debt_{0};
    http_remote_content_state remote_content_;
    http_local_content_state local_content_;
    http_request_continue_gate request_continue_gate_;
    http_known_method known_method_{http_known_method::unknown};
    http2_send_phase send_{http2_send_phase::head_pending};
    http2_receive_phase receive_{http2_receive_phase::head_pending};
    http2_push_reservation push_reservation_{http2_push_reservation::none};
    bool peer_concurrency_slot_held_ : 1 {false};
    bool local_concurrency_slot_held_ : 1 {false};
    bool websocket_requested_ : 1 {false};
    bool saw_tunnel_data_ : 1 {false};
    bool has_informational_response_ : 1 {false};
    bool owner_reset_pending_ : 1 {false};
};

}  // namespace ruvia::detail
