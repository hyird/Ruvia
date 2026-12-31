#pragma once

#ifdef RUVIA_ENABLE_HTTP2

#include <exception>
#include <optional>
#include <string_view>

#include "client/exchange/http_client_multiplexed.h"
#include "client/pool/http_client_idle_lru.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/task.h"
#include "transport/tcp/client_tcp_transport.h"

namespace ruvia::detail {

class http_client_connection;

// Registered by the request coroutine or by the driver of an accepted push.
struct http2_client_stream final : multiplexed_client_stream {
    http2_client_stream(http_client_connection& connection, http_client_response_state& response, const client_exchange_deadline_tracker& deadlines, std::optional<http_stream_id> promised = std::nullopt);
    ~http2_client_stream();

    using multiplexed_client_stream::receive;
    void receive(const http_stream_closed_event<http2_error_code>& event);
    void receive(const http_stream_request_unprocessed_event& event) noexcept;
    [[nodiscard]] bool exchange_complete() const noexcept;
    void wake() noexcept;
    void wake_writer() noexcept;
    void timeout() noexcept;
    void abandon(bool malformed) noexcept;
    void cancel(client_abort_reason reason, http2_error_code error = http2_error_code::cancel) noexcept;
    void fail(std::exception_ptr failure, client_stream_failure source) noexcept;
    void reset(http2_error_code error = http2_error_code::cancel) noexcept;
    void reprioritize(http_priority priority);
    [[nodiscard]] bool release_content() noexcept;
    [[nodiscard]] task<bool> send_body(std::string_view bytes, http_stream_end end = http_stream_end::keep_open);
    [[nodiscard]] task<bool> finish_upload();

    http_client_connection& connection_;
    intrusive_list_link<http2_client_stream> unassigned_link_{};
    bool request_body_pending_{};
    bool tunnel_end_submitted_{};
    bool http11_required_{};
    bool reset_requested_{};
};

}  // namespace ruvia::detail

#endif
