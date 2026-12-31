#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <cstdint>
#include <exception>
#include <optional>
#include <string_view>

#include "client/exchange/http_client_multiplexed.h"
#include "client/http3/http3_client_connection.h"
#include "client/pool/http_client_idle_lru.h"
#include "ruvia/detail/http3_quic_output_access.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/task.h"

namespace ruvia {
class http3_datagram_event;
class http3_transport_action_event;
}  // namespace ruvia

namespace ruvia::detail {

struct http_client_alt_svc_selection;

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
    void receive(const http_stream_closed_event<http3_error_code>& event);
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
    [[nodiscard]] task<bool> flush_output(http_stream_end end);
    void packet_sent(const http3_quic_output_access::packet_write& write);
    [[nodiscard]] bool request_end_flushed() const noexcept {
        return output_ == output_phase::finished;
    }

    http3_client_connection::session& owner_;
    intrusive_list_link<http3_client_stream> unassigned_link_{};
    // Borrowed from the execution that owns this attempt, never from the mutable cache.
    const http_client_alt_svc_selection* alternative_{};
    bool early_{};
    bool retry_425_{};
    bool reset_requested_{};
    std::optional<http3_error_code> stop_sending_error_;

private:
    enum class output_phase : std::uint8_t {
        idle,
        flushing,
        finishing,
        finished,
    };
    [[nodiscard]] bool request_end_submitted() const noexcept {
        return output_ == output_phase::finishing || request_end_flushed();
    }

    output_phase output_{output_phase::idle};
};

}  // namespace ruvia::detail

#endif
