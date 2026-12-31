#pragma once

#include <ctime>
#include <optional>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_head_error.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/websocket_handshake_common.h"

namespace ruvia::detail {

// The connection owns the stream table. No caller can retain a stream pointer
// across a reset or supply the method of a different request at head commit.
template <typename connection_type>
class http_stream_submission {
public:
    [[nodiscard]] http_request_content_release_status release_request_content(http_stream_id stream_id) noexcept;
    [[nodiscard]] http_finish_status finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers = {});

    [[nodiscard]] tl::expected<void, http_response_head_error> submit_interim_response_head(http_stream_id stream_id, const http_interim_response_head& response);
    [[nodiscard]] tl::expected<http_buffered_response_write_plan, http_response_head_error> submit_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] tl::expected<http_response_stream_commit_plan, http_response_head_error> submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent = http_response_trailer_intent::none, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] tl::expected<void, http_response_head_error> submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] websocket_handshake_validation_result validate_websocket_handshake(http_stream_id stream_id, const http_request& request, websocket_handshake_validation_options options = {}) const noexcept;
    [[nodiscard]] tl::expected<websocket_extended_connect_negotiation, http_response_head_error> submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options = {}, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] http_finish_status finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers);
    [[nodiscard]] http_finish_status finish_stream(http_stream_id stream_id);

private:
    friend connection_type;
    http_stream_submission() = default;
    ~http_stream_submission() = default;
    [[nodiscard]] auto& engine() const noexcept;
};

}  // namespace ruvia::detail
