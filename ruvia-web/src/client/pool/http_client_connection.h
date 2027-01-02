#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "client/exchange/http_client_execution.h"
#include "client/exchange/http_client_multiplexed.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/http2/http2_client_session.h"
#include "client/http2/http2_client_stream.h"
#include "client/pool/http_client_idle_lru.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "transport/tcp/client_tcp_transport.h"
#include "transport/tls/client_tls.h"

#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#endif

namespace ruvia::detail {

class http_client_pool;
class http_client_response_state;

// One physical connection owner of an http_client_pool for one route: its
// transport, the HTTP/1 parse buffers and the HTTP/2 session with its stream
// registry. Reconnects keep the route. HTTP/1 exchanges run through
// http1_client_exchange; the pool owns admission, policy and reclamation.
// Worker-affine and address-stable.
class http_client_connection final {
public:
    enum class protocol_type : std::uint8_t {
        unknown,
        http1,
        http2,
    };

    http_client_connection(http_client_pool& pool, std::size_t index, std::uint64_t serial, std::string_view dial_host, std::uint16_t dial_port, std::string_view server_name, bool alias_route, client_alpn alpn);
    void capture_connection_info(http_client_response_state& response, bool reused) const;
    void retire_addresses() noexcept;
    [[nodiscard]] std::uint64_t connection_id() const noexcept {
        return connected_ && !retired_ ? connection_id_ : 0;
    }
    ~http_client_connection();
    http_client_connection(const http_client_connection&) = delete;
    http_client_connection& operator=(const http_client_connection&) = delete;

    [[nodiscard]] std::size_t index() const noexcept {
        return index_;
    }
    [[nodiscard]] std::uint64_t serial() const noexcept {
        return serial_;
    }
    [[nodiscard]] bool alias_route() const noexcept {
        return alias_route_;
    }
    [[nodiscard]] bool serves(std::string_view dial_host, std::uint16_t dial_port, std::string_view server_name, client_alpn alpn) const noexcept;
    [[nodiscard]] bool retiring() const noexcept;
    [[nodiscard]] bool reclaimable() const noexcept;
    [[nodiscard]] std::uint64_t idle_order() const noexcept {
        return idle_node_.order_;
    }
#ifdef RUVIA_ENABLE_HTTP2
    [[nodiscard]] std::size_t available_http2_request_streams() const noexcept;
#endif
    [[nodiscard]] bool idle_unconnected() const noexcept {
        if (connected_) {
            return false;
        }
#ifdef RUVIA_ENABLE_HTTP2
        if (http2_.running() || !http2_streams_.empty()) {
            return false;
        }
#endif
        return true;
    }

    [[nodiscard]] task<bool> ensure_connected(client_request_execution& execution);
    void close() noexcept;
    void on_idle_if_unused() noexcept;
    void end_idle() noexcept;
    void close_idle() noexcept;
    void retain_idle_buffers() noexcept;
    void shutdown() noexcept;
    void cancel(std::uint64_t generation, client_abort_reason reason) noexcept;
    void abort_http1_response() noexcept;
    void throw_if_aborted() const;

#ifdef RUVIA_ENABLE_HTTP2
    [[nodiscard]] task<client_attempt_result> execute_http2(const client_request_execution& execution);

    // http2_client_session handler.
    void on_http2_event(http2_event& event);
    [[nodiscard]] std::optional<timeout_duration> http2_write_timeout() noexcept;
    void on_http2_failure(const client_transport_result& transport, std::exception_ptr failure) noexcept;
    void on_http2_draining() noexcept;
    void on_http2_capacity() noexcept;
    void on_http2_stopped() noexcept;
#endif

private:
    [[nodiscard]] client_tcp_endpoint endpoint(http_client_pool& pool, std::uint16_t dial_port, client_alpn alpn) noexcept;
    std::string dial_host_;
    std::string server_name_;
    const client_request_execution* dialing_{};

public:
    client_tcp_transport transport_;
    http_io_buffer read_buffer_;
    http_io_buffer write_buffer_;
#ifdef RUVIA_ENABLE_HTTP2
    http2_client_session http2_;
#endif
    http_client_response_state* http1_response_{nullptr};
    std::uint64_t generation_{0};
    protocol_type protocol_{protocol_type::unknown};
    bool connected_{false};
    bool retired_{false};
    bool address_retired_{false};
    bool fresh_{false};
    client_alpn alpn_;
    // Exclusive for TCP negotiation and HTTP/1; shared only after h2 starts.
    std::size_t users_{0};
    http_client_idle_node idle_node_{};

private:
    static void evict_idle_callback(void* owner) noexcept;

#ifdef RUVIA_ENABLE_HTTP2
    friend struct http2_client_stream;
    struct pending_http2_head;
    [[nodiscard]] http_submit_status submit_http2_head(const http_client_request_storage& request, http2_client_stream& stream, std::optional<pending_http2_head>& pending);
    void close_http2_session() noexcept;
#endif
    [[nodiscard]] task<void> watch_idle_http1();

    http_client_pool& pool_;
    std::size_t index_;
    std::uint64_t serial_;
    bool alias_route_;
    std::uint64_t connection_id_{};
    ip_address peer_ip_{};
#ifdef RUVIA_ENABLE_HTTP2
    multiplexed_client_streams<http2_client_stream> http2_streams_;
    std::size_t http2_session_requests_{0};
    client_attempt_status http2_unprocessed_{client_attempt_status::unprocessed};
#endif
    worker_signal idle_watch_signal_;
    std::uint64_t idle_period_{0};
    bool idle_watch_wanted_{false};
    bool idle_wait_pending_{false};
    bool idle_watcher_started_{false};
};

}  // namespace ruvia::detail
