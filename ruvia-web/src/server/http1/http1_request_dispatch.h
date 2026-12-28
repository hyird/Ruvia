#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string_view>
#include <variant>

#include "context/http_request_admission.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_error.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "server/connection/connection_scanner.h"
#include "server/connection/worker_connections.h"
#include "server/http1/http1_session_internal.h"
#include "server/http1/http1_session_state.h"

namespace ruvia::detail {

using http1_unbuffered_dispatch_outcome = std::variant<http1_session_request_completion, http_connection_close>;

struct fast_http1_buffered_write final {
    http1_response_head_plan plan_;
    http1_response_write_start start_;
};

struct http1_head_failure final {
    std::exception_ptr exception_{};
    std::optional<http_error_view> error_{};

    [[nodiscard]] explicit operator bool() const noexcept {
        return exception_ != nullptr || error_.has_value();
    }
};

struct slow_http1_buffered_write final {
    std::optional<http_response_preparation> preparation_{};
    http1_head_failure head_failure_{};
};

struct http1_request_header_lifetime final {
    http1_server_request_parser& parsed_;
    ~http1_request_header_lifetime() {
        parsed_.reset();
    }
};

[[nodiscard]] std::optional<http_request_body_failure> content_length_limit_failure(const http1_request_body_plan& body_plan, protocol_byte_limit limit) noexcept;
[[nodiscard]] bool http1_request_follows_held_output(const http1_server_request_parser& parsed_value, const route_resolution& resolution) noexcept;
[[nodiscard]] http_connection_close http1_request_head_read_close(const std::error_code& error, const connection_scanner::entry& scanner_entry) noexcept;
[[nodiscard]] task<http1_unbuffered_dispatch_outcome> dispatch_http1_unbuffered_request(http1_connection_session& session, connection_work_set& work_set, const route_table& routes_value, const http_server_options& options, const http_request_admission& admission, const context_services& services, http_response_tail& tail, http_response& response, std::string_view buffer_view, std::size_t request_head_bytes, bool request_pipelined);
[[nodiscard]] task<http1_session_request_completion> recover_http1_request_failure(http1_connection_session& session, connection_work_set& work_set, const route_table& routes_value, const context_services& services, http_response_tail& tail, protocol_byte_limit body_limit, const std::optional<http_request_rejection>& request_rejection, std::optional<http1_session_request_completion>& request_completion, std::size_t request_head_bytes, http_response& response);
[[nodiscard]] std::variant<fast_http1_buffered_write, slow_http1_buffered_write> prepare_http1_buffered_response_write(connection_work_set& work_set, const http_server_options& options, const http_server_worker_state& worker_state, const context_services& services, const http_response_tail& tail, http_response& response, const http1_session_request_completion& request_completion, const http1_request_connection_plan& connection_plan, bool coalesce_for_tls);
void defer_held_http1_response(http_response_tail& tail, const access_log_sink& access_log, http1_deferred_access_log& deferred_access, connection_scanner::entry& scanner_entry, const http1_response_head_plan& plan, const http1_response_write_start& start);
[[nodiscard]] bool start_http1_response_output(http1_response_output& response_output, std::string_view body, const http1_request_connection_plan& connection_plan, const stop_token& stop_token_value) noexcept;
[[nodiscard]] bool complete_http1_response_output(http1_response_output& response_output, http_response_tail& tail, const access_log_sink& access_log, connection_scanner::entry& scanner_entry, const http1_response_head_plan& plan, std::size_t head_bytes) noexcept;
[[nodiscard]] task<bool> write_slow_http1_buffered_response(http1_connection_session& session, connection_work_set& work_set, const route_table& routes_value, const http_server_options& options, const http_server_worker_state& worker_state, const stop_token& stop_token_value, http1_response_output& response_output, const context_services& services, http_response_tail& tail, slow_http1_buffered_write slow_write, http_response& response, std::optional<http1_session_request_completion>& request_completion, http1_request_connection_plan& connection_plan);
[[nodiscard]] bool seed_http1_read_buffer(connection_read_buffer& read_buffer, server_byte_stream& stream, std::string_view initial_input, bool plain_tcp);
[[nodiscard]] http_request_admission admit_http1_request_head(http1_server_request_parser& parsed_value, const route_resolution& route_resolution_value, const http_request_admission_policy& admission_policy, http_response_tail& tail, context_services& request_services, context_request_transport& request_transport, connection_scanner::entry& scanner_entry);
void evaluate_http1_auto_https_redirect(const http1_server_request_parser& parsed_value, const http_request_admission& admission, const http_response_tail& tail, std::uint16_t https_port, http_response& response, std::optional<http1_session_request_completion>& request_completion, std::optional<http_request_rejection>& request_rejection, connection_scanner::entry& scanner_entry);
[[nodiscard]] task<std::optional<http_connection_close>> read_more_http1_head_bytes(connection_read_buffer& read_buffer, server_byte_stream& stream, const http_server_worker_state& state_value, const http1_request_sequence& request_sequence, connection_scanner::entry& scanner_entry, std::optional<http_request_rejection>& request_rejection);
[[nodiscard]] bool prepare_next_http1_request_buffer(connection_read_buffer& read_buffer, http1_session_request_completion& request_completion, server_byte_stream& stream, const http1_request_sequence& request_sequence, connection_scanner::entry& scanner_entry, bool& input_limited, bool& request_pipelined);

}  // namespace ruvia::detail
