#include "ruvia/http_response_stream.h"

#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include <variant>

#include "fields/http_field_kind.h"
#include "message/http_message_access.h"
#include "message/http_response_framing.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_head_error.h"

namespace ruvia {

tl::expected<http_response_stream_head, http_response_head_error> prepare_http_response_stream_head(http_response response, http_response_stream_commit_plan commit_plan) {
    const auto fields = detail::prepare_stream_response_fields(response, commit_plan);
    if (!fields) {
        return tl::unexpected(fields.error());
    }
    return http_response_stream_head(std::move(response), commit_plan);
}

detail::http_framed_response_head_plan_result detail::prepare_stream_response_fields(http_response& response, const http_response_stream_commit_plan& commit_plan) {
    const auto body = commit_plan.body_plan();
    const auto framing = commit_plan.framing();
    const auto* http1 = std::get_if<http1_framing_kind>(&framing);
    if (response.status() != body.response_status() || (http1 && *http1 == http1_framing_kind::no_content && !body.body_suppressed())) {
        return tl::unexpected(http_response_head_error::response_plan_mismatch);
    }
    if (!commit_plan.trailer_intent_allowed() || (http1 ? !response_transfer_encoding_replaceable(response) : !valid_http_binary_response_control(response))) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    // RFC 9112 §6.3: a fixed-length stream needs an actual delimiter, even
    // for zero bytes. Only inspect lengths the selected framing will keep.
    const bool fixed = http1 && *http1 == http1_framing_kind::known_length && !body.body_suppressed();
    const auto fields = http1 ? plan_http1_streaming_response_fields(body, response, *http1) : plan_framed_streaming_response_fields(body, response);
    if (!fields) {
        return tl::unexpected(fields.error());
    }
    if (fixed && !fields->streaming_content_length()) {
        return tl::unexpected(http_response_head_error::response_plan_mismatch);
    }
    if (!has_required_response_fields(response, fields->content_length(), body.request_method())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    normalize_stream_response_headers(response, commit_plan, fields->content_length());
    return fields;
}

void detail::normalize_stream_response_headers(http_response& response, const http_response_stream_commit_plan& commit_plan, std::optional<std::uint64_t> content_length) {
    const auto framing = commit_plan.framing();
    const auto body_plan = commit_plan.body_plan();
    const auto fields = response_known_header_bits(response);
    const bool writer_owns_http1_chunked = framing == http_response_stream_framing(http1_framing_kind::chunked) && body_plan.transfer_encoding_allowed() && !body_plan.body_suppressed();

    // Keep the prepared response metadata consistent with the wire plan. The
    // framework's chunk writer is the only Transfer-Encoding producer, so the
    // handler's chunked hint survives only as that writer's own field; HTTP/2
    // and HTTP/3 frames and an HTTP/1.0 close-delimited body carry none.
    if (!writer_owns_http1_chunked && (fields & response_header_transfer_encoding) != 0) {
        response.remove_header("Transfer-Encoding");
    }
    // The field plan already distinguishes HEAD/304 metadata, omitted
    // lengths (including 204) and a canonical zero for 205.
    if (content_length) {
        std::array<char, max_decimal_size> digits;
        const auto value = format_decimal(digits, *content_length);
        if (response.header("Content-Length") != value) {
            response.header("Content-Length", value);
        }
    } else if ((fields & response_header_content_length) != 0) {
        response.remove_header("Content-Length");
    }
    // Without a chunked body the trailer section is discarded, so the head must
    // not announce trailer fields that will never follow (RFC 9110 6.6.2).
    if ((fields & response_header_trailer) != 0 && !commit_plan.trailers_available()) {
        response.remove_header("Trailer");
    }
    if (writer_owns_http1_chunked) {
        response.header("Transfer-Encoding", "chunked");
    }
}

}  // namespace ruvia
