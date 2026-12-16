#pragma once

#include <cstddef>
#include <deque>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_transfer_coding.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif

namespace ruvia::test {
#ifndef RUVIA_TEST_THROWS_ON_DEFINED
#define RUVIA_TEST_THROWS_ON_DEFINED
template <typename fn_type>
[[nodiscard]] inline bool throws_on(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::exception&) {
        return true;
    }
}
#endif

using ruvia::decode_http_content;
using ruvia::encode_http_content;
using ruvia::http1_chunked_body_decoder;
using ruvia::http1_request_body_plan;
using ruvia::http_content_coding;
using ruvia::http_content_decode_error;
using ruvia::http_transfer_coding_decode_failure;
using ruvia::http_transfer_coding_decode_result;
using ruvia::http_transfer_coding_stack_decoder;
using ruvia::http_unsupported_expectation_policy;
using ruvia::parse_http_content_coding;
using ruvia::protocol_byte_limit;

inline constexpr std::size_t decoded_body_limit = 16 * 1024 * 1024;

std::string deflate_test_bytes(std::string_view wire_bytes, int window_bits);
std::string zlib_deflate_compress(std::string_view wire_bytes);
std::string gzip_compress(std::string_view wire_bytes);

struct transfer_decode_observation final {
    bool failed_{false};
    std::optional<ruvia::http_protocol_error> protocol_error_;
};

transfer_decode_observation append_transfer_decoded(http_transfer_coding_stack_decoder& decoder, std::string_view input, std::string& output);
std::string brotli_compress(std::string_view wire_bytes);
std::string zstd_compress(std::string_view wire_bytes);
std::string zstd_compress_with_window(std::string_view wire_bytes, int window_log);
std::string decoded(http_content_coding coding, std::string_view input, std::size_t max_bytes);
http_content_decode_error decode_error(http_content_coding coding, std::string_view input, std::size_t max_bytes = decoded_body_limit);
std::string chunked(std::string_view body);
std::optional<std::string> zstd_round_trip(std::string_view plain, std::size_t truncate_by);

// One-shot whole-message view of a buffered request over the public server
// contract: the parser frames the head, and the body plan's framing drives
// either a Content-Length slice or http1_chunked_body_decoder over the rest.
struct http1_request_message final {
    http1_server_request_parser state_;
    std::size_t head_bytes_{0};
    std::optional<ruvia::http_parse_error> head_error_{};
    std::optional<std::size_t> message_bytes_{};
    std::string body_{};
    std::optional<http1_chunk_decode_error> chunk_error_{};

    [[nodiscard]] bool head_ready() const noexcept {
        return state_.state() == ruvia::codec_state::finished;
    }
    [[nodiscard]] bool need_head() const noexcept {
        return state_.state() == ruvia::codec_state::active;
    }
    [[nodiscard]] bool complete() const noexcept {
        return message_bytes_.has_value();
    }
    [[nodiscard]] bool need_body() const noexcept {
        return head_ready() && !message_bytes_.has_value() && !chunk_error_.has_value();
    }
};

[[nodiscard]] http1_request_message parse_http1_request_message(std::string_view buffer);

using ruvia::http1_client_request_content_completion_status;
using ruvia::http1_client_request_wire_policy;
using ruvia::http1_client_response_parse_error;
using ruvia::http1_client_response_parse_result;
using ruvia::http1_client_response_parser;
using ruvia::http1_close_policy;
using ruvia::http1_parsed_client_response_head;
using ruvia::http_client_request_content_signal;
using ruvia::http_client_response_head;
using ruvia::http_protocol_version;

using http1_client_request_prepare_result = std::variant<ruvia::prepared_http1_client_request, ruvia::http1_client_request_buffer_too_small, ruvia::http1_client_request_prepare_error>;

http1_client_response_parser exchange_parser(http1_client_request_prepare_result prepared_result);
http1_client_response_parser exchange_parser(const ruvia::http_origin_view& origin, const ruvia::http_request_head_view& request, http1_client_request_wire_policy policy = {});
http1_client_response_parse_result parse_wire(std::string_view method, std::string_view wire, http1_close_policy close_policy = http1_close_policy::allow_reuse, std::span<const ruvia::http_header_view> request_headers = {});
http1_client_response_parse_result parse_result(std::string_view method, std::string_view header_section, http1_close_policy close_policy = http1_close_policy::allow_reuse, std::span<const ruvia::http_header_view> request_headers = {});
http1_parsed_client_response_head parse_head(std::string_view method, std::string_view header_section, http1_close_policy close_policy = http1_close_policy::allow_reuse, std::span<const ruvia::http_header_view> request_headers = {});

struct parsed_response final {
    http_client_response_head head_;
};

parsed_response parse_response(std::string_view method, std::string_view header_section);
bool parse_fails(std::string_view method, std::string_view header_section, http1_close_policy close_policy = http1_close_policy::allow_reuse, std::span<const ruvia::http_header_view> request_headers = {});

const ruvia::http1_message_framing& require_framing(const ruvia::http1_client_response_plan& plan, ruvia::http1_framing_kind kind);
const ruvia::http1_message_framing& require_known_length(const ruvia::http1_client_response_plan& plan);
const ruvia::http1_message_framing& require_chunked(const ruvia::http1_client_response_plan& plan);
const ruvia::http1_message_framing& require_close_delimited(const ruvia::http1_client_response_plan& plan);
const ruvia::http1_message_framing& require_without_content(const ruvia::http1_client_response_plan& plan);
http1_client_response_parse_error parse_failure_error(std::string_view method, std::string_view header_section, std::span<const ruvia::http_header_view> request_headers = {});

[[nodiscard]] std::string multipart_boundary_content_type(std::string_view value);
[[nodiscard]] ruvia::multipart_boundary make_multipart_boundary(std::string_view value);

#if defined(RUVIA_ENABLE_HTTP2)

void drain_output(ruvia::http2_connection& connection, std::string& into);
std::string drain_output(ruvia::http2_connection& connection);

class output_relay final {
public:
    [[nodiscard]] ruvia::http2_feed_status feed(ruvia::http2_connection& from, ruvia::http2_connection& to);
    void transfer(ruvia::http2_connection& from, ruvia::http2_connection& to);

private:
    std::deque<std::string> retained_;
};

#endif

}  // namespace ruvia::test
