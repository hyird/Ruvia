#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

#include "multiplexed/http_binary_message.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_status.h"

namespace ruvia::detail {

struct http_binary_response_head_plan;

enum class binary_response_result : std::uint8_t {
    invalid_message,
    invalid_datagram,
    accepted,
    submit_empty_fin,
    cancel_request,
};

enum class binary_read_end : std::uint8_t {
    invalid_message,
    message,
    tunnel,
    silent,
};

// HTTP semantics for one request/response pair. The transport owns capacity,
// buffer lifetimes and the gap between submitting a FIN and sending it.
class binary_stream_state final {
public:
    [[nodiscard]] http_known_method request_method() const noexcept {
        return method_;
    }
    [[nodiscard]] bool is_connect() const noexcept {
        return method_ == http_known_method::connect;
    }
    [[nodiscard]] bool head_submitted() const noexcept {
        return send_ != send_phase::head_pending;
    }
    [[nodiscard]] bool send_ended() const noexcept {
        return send_ == send_phase::ended;
    }
    [[nodiscard]] bool data_allowed() const noexcept {
        return send_ == send_phase::content || send_ == send_phase::tunnel;
    }
    [[nodiscard]] bool received_any_response_head() const noexcept {
        return receive_ != receive_phase::head_pending;
    }
    [[nodiscard]] bool received_head() const noexcept {
        return receive_ != receive_phase::head_pending && receive_ != receive_phase::informational;
    }
    [[nodiscard]] bool tunnel_established() const noexcept {
        return receive_ == receive_phase::tunnel;
    }
    [[nodiscard]] bool read_open() const noexcept {
        return read_ == read_state::open;
    }
    [[nodiscard]] bool read_ended() const noexcept {
        return read_ == read_state::ended;
    }
    [[nodiscard]] bool read_aborted() const noexcept {
        return read_ == read_state::aborted;
    }
    void abort_read() noexcept {
        read_ = read_state::aborted;
    }

    void send_request_head(const binary_request_plan& plan) noexcept;
    [[nodiscard]] bool receive_request_head(binary_request_head_decoder& decoder, binary_request_head_decoder::completion_options options);
    // A promised request already ended on the request side of the pair.
    void promise_request(http_known_method method, http_connection_role role) noexcept;

    [[nodiscard]] bool can_respond(http_status_code status) const noexcept {
        return received_head() && !head_submitted() && !(is_connect() && status.is_successful());
    }
    [[nodiscard]] bool can_accept_connect() const noexcept {
        return receive_ == receive_phase::connect_pending && !read_aborted();
    }
    [[nodiscard]] bool websocket_connect_ready() const noexcept {
        return can_accept_connect() && protocol_ == binary_connect_protocol::websocket && (read_open() || saw_tunnel_data_);
    }
    [[nodiscard]] binary_connect_protocol connect_response_protocol(http_status_code status, const http_header_range_view& headers, bool wire_content_length = false) const noexcept;
    [[nodiscard]] bool supports_datagrams() const noexcept {
        return protocol_ == binary_connect_protocol::datagrams || protocol_ == binary_connect_protocol::masque;
    }
    // A custom protocol can first indicate Capsule Protocol in its 2xx.
    // Remember the obligation, not the unreliable payload, across interim heads.
    [[nodiscard]] bool defer_datagram_check() noexcept {
        if (protocol_ != binary_connect_protocol::extension || received_head()) {
            return false;
        }
        datagram_check_pending_ = true;
        return true;
    }
    [[nodiscard]] bool datagram_check_pending() const noexcept {
        return datagram_check_pending_;
    }
    [[nodiscard]] bool can_send_datagram() const noexcept {
        return supports_datagrams() && (send_ == send_phase::connect_pending || send_ == send_phase::tunnel);
    }
    [[nodiscard]] bool connect_rejected() const noexcept {
        // A server discards the remaining request. A client still reads the
        // rejection as an ordinary response, including its body and trailers.
        return is_connect() && (receive_ == receive_phase::rejected_connect || receive_ == receive_phase::content || receive_ == receive_phase::trailers);
    }
    void send_response_head(const http_binary_response_head_plan& plan, bool has_etag) noexcept;
    [[nodiscard]] bool sent_etag() const noexcept {
        return sent_etag_;
    }
    void accept_connect(binary_connect_protocol protocol) noexcept;

    // Decide the signal without releasing the writer until its event is queued.
    [[nodiscard]] std::optional<http_client_request_content_signal> content_signal(http_status_code status) const noexcept;
    void receive_informational(std::optional<http_client_request_content_signal> signal) noexcept;
    [[nodiscard]] binary_response_result receive_final_response(const http_remote_content_state& content, binary_connect_protocol protocol) noexcept;
    [[nodiscard]] http_request_content_release_status release_request_content() noexcept;

    // Check the whole offer before flow control chooses a prefix. A FIN is
    // committed only with the last byte, never with a backpressured prefix.
    [[nodiscard]] http_data_submit_status check_data(std::size_t bytes, http_stream_end end) const;
    [[nodiscard]] http_finish_status check_finish(bool with_trailers) const;
    void commit_data(std::size_t bytes, http_stream_end end) noexcept {
        remaining_ -= bytes;
        if (http_stream_ends(end)) {
            send_ = send_phase::ended;
        }
    }

    [[nodiscard]] bool receiving_content() const noexcept {
        return read_open() && receive_ == receive_phase::content;
    }
    [[nodiscard]] bool request_content_pending() const noexcept {
        return receiving_content() && remote_content_.can_deliver_more();
    }
    [[nodiscard]] binary_data_delivery receive_data(std::size_t bytes) noexcept;
    [[nodiscard]] bool receive_trailers() noexcept;
    [[nodiscard]] binary_read_end finish_read() noexcept;
    [[nodiscard]] http_message_content_semantics content_semantics() const noexcept {
        return remote_content_.message_content_semantics();
    }

private:
    enum class send_phase : std::uint8_t {
        head_pending,
        awaiting_continue,
        canceled,
        content,
        connect_pending,
        tunnel,
        ended,
    };
    enum class receive_phase : std::uint8_t {
        head_pending,
        informational,
        content,
        trailers,
        connect_pending,
        rejected_connect,
        tunnel,
    };
    // FIN or RESET must not erase evidence of a response (including 1xx),
    // the pending CONNECT decision, or the other half of an open tunnel.
    enum class read_state : std::uint8_t { open,
        ended,
        aborted };

    void open_content(std::optional<std::uint64_t> length) noexcept;

    http_remote_content_state remote_content_;
    std::uint64_t remaining_{(std::numeric_limits<std::uint64_t>::max)()};
    http_known_method method_{http_known_method::unknown};
    send_phase send_{send_phase::head_pending};
    receive_phase receive_{receive_phase::head_pending};
    read_state read_{read_state::open};
    bool exact_ : 1 {false};  // UINT64_MAX is a valid declared length.
    binary_connect_protocol protocol_ : 3 {binary_connect_protocol::none};
    bool saw_tunnel_data_ : 1 {false};
    bool datagram_check_pending_ : 1 {false};
    bool sent_etag_ : 1 {false};
};

}  // namespace ruvia::detail
