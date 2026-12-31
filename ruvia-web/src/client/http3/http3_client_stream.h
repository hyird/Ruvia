#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <exception>
#include <optional>
#include <string_view>

#include "client/exchange/http_client_multiplexed.h"
#include "client/http3/http3_client_connection.h"
#include "client/pool/http_client_idle_lru.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/task.h"

namespace ruvia {
class http3_datagram_event;
class http3_transport_action_event;
}  // namespace ruvia

namespace ruvia::detail {

struct http3_client_stream final : multiplexed_client_stream {
    http3_client_stream(http3_client_connection::session& owner, http_client_response_state& response, const client_exchange_deadline_tracker& deadlines);
    ~http3_client_stream();

    void receive(http_stream_informational_head_event& event);
    void receive(http_stream_response_head_event& event);
    void receive(http_stream_data_event& event);
    void receive(http_stream_message_end_event& event);
    void receive(const http_stream_tunnel_end_event& event);
    void receive(const http3_transport_action_event& event);
    void receive(const http_stream_request_unprocessed_event& event);
    void receive(const http_stream_closed_event& event);
    void receive(http3_datagram_event& event);
    void fail_closed(http3_error_code error) noexcept;
    void wake_writer() noexcept;
    void timeout() noexcept;
    void abandon(bool malformed) noexcept;
    void fail(std::exception_ptr failure, client_stream_failure source) noexcept;
    void reprioritize(http_priority priority);
    [[nodiscard]] bool release_content() noexcept;
    [[nodiscard]] task<bool> send_body(std::string_view bytes);
    [[nodiscard]] task<bool> finish_upload();

    http3_client_connection::session& owner_;
    intrusive_list_link<http3_client_stream> unassigned_link_{};
    intrusive_list_link<http3_client_stream> fin_flush_link_{};
    bool early_{};
    bool retry_425_{};
    bool rejected_{};
    bool reset_requested_{};
    bool write_stopped_{};
    bool request_end_submitted_{};
    bool request_end_flushed_{};
    std::optional<http3_error_code> stop_sending_error_;
};

}  // namespace ruvia::detail

#endif
