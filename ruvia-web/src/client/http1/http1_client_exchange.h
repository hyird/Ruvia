#pragma once

#include <chrono>
#include <cstddef>
#include <exception>
#include <span>

#include <asio/buffer.hpp>

#include "client/exchange/http_client_deadlines.h"
#include "client/exchange/http_client_request_storage.h"
#include "client/pool/http_client_connection.h"
#include "client/pool/http_client_pool.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_timer.h"
#include "transport/tcp/client_tcp_transport.h"

namespace ruvia {
class http1_request_content_writer;
}  // namespace ruvia

namespace ruvia::detail {

class client_tcp_tunnel;
class http_client_output_queue;
class http_client_response_state;

// One serialized HTTP/1 exchange on a connected http_client_connection: the
// request head and content, a full-duplex streaming upload, the response head,
// body and Content-Encoding, or an accepted CONNECT/Upgrade byte tunnel. The caller holds
// the connection's pool lease, and its cancellation, for the whole run.
class http1_client_exchange final {
public:
    http1_client_exchange(http_client_pool& pool, http_client_connection& connection) noexcept :
        pool_(pool),
        connection_(connection) {}

    http1_client_exchange(const http1_client_exchange&) = delete;
    http1_client_exchange& operator=(const http1_client_exchange&) = delete;

    [[nodiscard]] task<void> run(const http_client_request_storage& request, const client_exchange_deadline_tracker& initial_deadlines, stop_token stop_token_value, http_client_response_state& state_value);

private:
    [[nodiscard]] task<void> receive(const http_client_request_storage& request, http_client_response_state& state_value, http1_client_response_parser& parser);
    [[nodiscard]] task<http1_parsed_client_response_head> receive_response_head(const http_client_request_storage& request, http_client_response_state& state_value, http1_client_response_parser& parser, std::size_t& head_bytes);
    [[nodiscard]] bool publish_response_head(const http_client_request_storage& request, http_client_response_state& state_value, http1_parsed_client_response_head& head, std::size_t head_bytes);
    [[nodiscard]] task<void> receive_response_body(const http_client_request_storage& request, http_client_response_state& state_value, const http1_client_response_plan& plan, bool& head_notified);
    [[nodiscard]] task<void> wait_for_body_space(http_client_response_state& state_value);
    void arm_abort_timer(worker_timer_registration& timer, std::chrono::steady_clock::time_point deadline);
    [[nodiscard]] task<void> write_tunnel_output(http_client_output_queue& output, client_tcp_tunnel& tunnel, std::exception_ptr& failure);
    [[nodiscard]] task<void> run_tunnel(http_client_response_state& state_value);
    [[nodiscard]] task<void> write_immediate(std::span<const asio::const_buffer> parts, http1_client_response_parser& parser, bool& completed, std::exception_ptr& failure);
    [[nodiscard]] task<void> write_upload(http_client_response_state& state_value, http1_request_content_writer writer, http1_client_response_parser& parser, std::exception_ptr& failure);
    [[nodiscard]] task<void> write(std::span<const asio::const_buffer> parts);
    void note_send_progress();
    void restart_inactivity();
    void stop_inactivity() noexcept;
    [[nodiscard]] task<client_transport_result> read_append(http_io_buffer& target, std::size_t max_bytes, bool apply_read_inactivity = true);

    http_client_pool& pool_;
    http_client_connection& connection_;
    http_client_response_state* response_{};
    client_exchange_deadline_tracker deadlines_{};
    bool shared_inactivity_armed_{false};
    // Last: destroyed first, so its expiry never sees a retiring exchange.
    worker_timer_registration inactivity_timer_;
};

}  // namespace ruvia::detail
