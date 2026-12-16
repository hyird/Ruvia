#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "http2_client_session.h"
#include "http_client_deadlines.h"
#include "http_client_idle_lru.h"
#include "http_client_request_storage.h"
#include "indexed_stream_table.h"
#include "ruvia/client_tcp_transport.h"
#include "ruvia/client_tls.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_priority.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#endif

namespace ruvia::detail {

class http_client_connection;
class http_client_output_queue;
class http_client_pool;
class http_client_response_state;
struct http_client_websocket_handshake;

#ifdef RUVIA_ENABLE_HTTP2
// One registered HTTP/2 request or push stream; a stack or driver record
// that unregisters before its response state can be released.
struct http2_client_stream final {
    http2_client_stream(http_client_connection& connection_value, const worker_ref& worker_value, http_client_response_state& state_value, client_exchange_deadline_tracker deadlines) :
        connection_(connection_value),
        signal_(worker_value),
        state_(&state_value),
        deadlines_(deadlines) {}
    http2_client_stream(http_client_connection&, worker_ref&&, http_client_response_state&, client_exchange_deadline_tracker) = delete;
    http2_client_stream(http_client_connection&, const worker_ref&&, http_client_response_state&, client_exchange_deadline_tracker) = delete;

    http_client_connection& connection_;
    worker_signal signal_;
    http_client_response_state* state_;
    http_client_websocket_handshake* websocket_{};
    std::optional<std::error_code> error_;
    std::exception_ptr failure_;
    std::size_t registry_index_{0};
    std::uint64_t request_id_{0};
    // The session's input_reads() when the head was submitted or the push
    // promised. A stream timeout without a read since then evicts the
    // session instead of only resetting the stream.
    std::uint64_t input_mark_{0};
    http_stream_id stream_id_{0};
    client_exchange_deadline_tracker deadlines_;
    std::string_view request_target_;
    http_client_stream_timer timer_;
    bool complete_{false};
    bool request_body_pending_{false};
    bool tunnel_end_submitted_{false};
    bool retry_{false};
    bool http11_required_{false};
    bool addresses_origin_{true};

    [[nodiscard]] bool failed() const noexcept {
        return error_.has_value() || failure_ != nullptr;
    }
};
#endif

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

#ifdef RUVIA_ENABLE_HTTP2
    using http2_client_stream = detail::http2_client_stream;
#endif

    http_client_connection(http_client_pool& pool, std::size_t index, std::uint64_t serial, std::string_view dial_host, std::uint16_t dial_port, std::string_view server_name, bool alias_route, client_alpn alpn);
    void capture_connection_info(http_client_response_state& response, bool reused) const;
    void retire_addresses() noexcept;
    [[nodiscard]] std::uint64_t connection_id() const noexcept {
        return connection_id_;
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
    [[nodiscard]] bool idle() const noexcept;
    [[nodiscard]] bool reclaimable() const noexcept;
    [[nodiscard]] std::uint64_t idle_order() const noexcept {
        return idle_node_.order_;
    }
#ifdef RUVIA_ENABLE_HTTP2
    [[nodiscard]] std::size_t available_http2_request_streams() const noexcept;
#endif
    [[nodiscard]] bool idle_unconnected() const noexcept {
        if (connected_ || http1_operations_ != 0) {
            return false;
        }
#ifdef RUVIA_ENABLE_HTTP2
        if (http2_.running() || !http2_streams_.empty()) {
            return false;
        }
#endif
        return true;
    }

    [[nodiscard]] task<bool> ensure_connected(client_exchange_deadline_tracker& deadlines, const operation_deadline& acquire_timeout, stop_token stop_token_value, http_client_response_state& response);
    void close() noexcept;
    void begin_idle() noexcept;
    void on_idle_if_unused() noexcept;
    void end_idle() noexcept;
    void close_idle() noexcept;
    void retain_idle_buffers() noexcept;
    void shutdown() noexcept;
    void cancel(std::uint64_t generation, client_abort_reason reason) noexcept;
    void abort_http1_response() noexcept;
    void throw_if_aborted() const;

#ifdef RUVIA_ENABLE_HTTP2
    [[nodiscard]] task<bool> execute_http2(const http_client_request_storage& request, const client_exchange_deadline_tracker& initial_deadlines, const operation_deadline& acquire_timeout, stop_token stop_token_value, http_client_response_state& state_value);
    void register_http2_stream(http2_client_stream& stream);
    void bind_http2_stream_id(http2_client_stream& stream, http_stream_id stream_id);
    void remove_http2_stream(http2_client_stream& stream) noexcept;
    void cancel_http2_stream(http2_client_stream& stream, client_abort_reason reason, http2_error_code error = http2_error_code::cancel) noexcept;
    [[nodiscard]] std::uint64_t next_http2_request_id() noexcept;
    void reprioritize(http_client_response_state& state_value, http_priority priority);
    void release_response_data(http_client_response_state& state_value) noexcept;

    // http2_client_session handler.
    void on_http2_event(http2_event& event);
    [[nodiscard]] std::optional<timeout_duration> http2_write_timeout() const noexcept;
    void on_http2_failure(const client_transport_result& transport, std::exception_ptr failure) noexcept;
    void on_http2_draining() noexcept;
    void on_http2_capacity() noexcept;
    void on_http2_stopped() noexcept;
#endif

private:
    std::string dial_host_;
    std::string server_name_;

public:
    client_tcp_transport transport_;
    http_io_buffer read_buffer_;
    http_io_buffer write_buffer_;
#ifdef RUVIA_ENABLE_HTTP2
    http2_client_session http2_;
#endif
    pool_lease_scheduler connect_scheduler_;
    pool_lease_scheduler http1_scheduler_;
    std::size_t http1_operations_{0};
    http_client_response_state* http1_response_{nullptr};
    std::uint64_t generation_{0};
    protocol_type protocol_{protocol_type::unknown};
    bool connected_{false};
    bool retired_{false};
    bool address_retired_{false};
    bool fresh_{false};
    const client_alpn alpn_;
    std::size_t users_{0};
    http_client_idle_node idle_node_{};

private:
    static void evict_idle_callback(void* owner) noexcept;

#ifdef RUVIA_ENABLE_HTTP2
    struct pending_http2_head;
    // False only while waiting for capacity. All terminal outcomes are on stream.
    [[nodiscard]] bool submit_http2_head(const http_client_request_storage& request, http2_client_stream& stream, const operation_deadline& acquire, std::optional<pending_http2_head>& pending);
    [[nodiscard]] bool http2_exchange_complete(const http2_client_stream& stream) noexcept;
    void fail_http2_stream(http2_client_stream& stream, std::exception_ptr failure, bool reset_stream) noexcept;
    void wake_http2_stream(http2_client_stream& stream) noexcept;
    void restart_http2_stream_read(http2_client_stream& stream);
    void schedule_http2_stream_timer(http2_client_stream& stream);
    void arm_http2_write_timer(worker_timer_registration& write_timer, http2_client_stream& stream);
    void close_http2_session() noexcept;
#endif
    [[nodiscard]] task<void> watch_idle_http1();
#ifdef RUVIA_ENABLE_HTTP2
    void publish_http2_head(http2_client_stream& stream, http_stream_response_head_event& event);
    void consume_http2_data(http_stream_data_event& event);
    void finish_http2_message(http_stream_id stream_id, http_stream_message_end_event& end);
    [[nodiscard]] task<bool> send_http2_request_data(http2_client_stream& stream, std::string_view bytes, http_stream_end end_stream, const http_client_output_queue* upload = nullptr);
    [[nodiscard]] task<bool> finish_http2_upload(http2_client_stream& stream, const http_client_output_queue& output);
    [[nodiscard]] task<void> stream_http2_upload(http2_client_stream& stream);
    [[nodiscard]] task<void> wait_for_http2_session_stop(const operation_deadline& timeout, stop_token stop_token_value, http_client_response_state& response);
#endif

    http_client_pool& pool_;
    std::size_t index_;
    std::uint64_t serial_;
    bool alias_route_;
    std::uint64_t connection_id_{};
    ip_address peer_ip_{};
#ifdef RUVIA_ENABLE_HTTP2
    std::vector<http2_client_stream*> http2_streams_;
    indexed_stream_table<http_stream_id, http2_client_stream&> http2_active_streams_;
    std::uint64_t next_http2_request_id_{0};
    std::size_t http2_session_requests_{0};
    std::size_t state_waiter_count_{0};
    std::size_t borrowed_operations_{0};
#endif
    worker_signal idle_watch_signal_;
    std::uint64_t idle_period_{0};
    bool idle_watch_wanted_{false};
    bool idle_wait_pending_{false};
    bool idle_watcher_started_{false};
    // Last: destroyed first, so its completion never sees a retiring connection.
    worker_timer_registration idle_timer_;
};

}  // namespace ruvia::detail
