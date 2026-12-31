#include "ruvia/http_response_stream.h"

#include <cstdint>
#include <optional>
#include <utility>
#include <variant>

#include "fields/http_field_kind.h"
#include "message/http_message_access.h"
#include "message/http_response_framing.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_head_error.h"

namespace ruvia {

tl::expected<http_response_stream_head, http_response_head_error> prepare_http_response_stream_head(http_response response, http_response_stream_commit_plan commit_plan) {
    if (response.status() != commit_plan.body_plan().response_status()) {
        return tl::unexpected(http_response_head_error::response_plan_mismatch);
    }
    const auto body = commit_plan.body_plan();
    const auto framing = commit_plan.framing();
    std::optional<std::uint64_t> length;
    if (response.status() == http_status::partial_content && (body.body_suppressed() || std::holds_alternative<http_multiplexed_frames>(framing) || framing == http_response_stream_framing(http1_framing_kind::known_length))) {
        const auto fields = detail::plan_framed_streaming_response_fields(body, response);
        if (!fields) {
            return tl::unexpected(fields.error());
        }
        length = fields->content_length();
    }
    if (!commit_plan.trailer_intent_allowed() || !detail::response_transfer_encoding_replaceable(response) || !detail::has_required_response_fields(response, length, body.content_semantics() == http_response_content_semantics::connect_tunnel)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    detail::normalize_stream_response_headers(response, commit_plan);
    return http_response_stream_head(std::move(response), commit_plan);
}

void detail::normalize_stream_response_headers(http_response& response, const http_response_stream_commit_plan& commit_plan) {
    const auto framing = commit_plan.framing();
    const auto body_plan = commit_plan.body_plan();
    const auto fields = response_known_header_bits(response);
    const bool writer_owns_http1_chunked = framing == http_response_stream_framing(http1_framing_kind::chunked) && body_plan.transfer_encoding_allowed() && !body_plan.body_suppressed();

    // Keep the prepared response metadata consistent with the wire plan. The
    // framework's chunk writer is the only Transfer-Encoding producer, so the
    // handler's chunked hint survives only as that writer's own field; HTTP/2
    // and HTTP/3 frames and an HTTP/1.0 close-delimited body carry none. An HTTP/1.0
    // close-delimited body cannot retain Content-Length either. HEAD/304 may
    // retain Content-Length metadata because their body is suppressed.
    if (!writer_owns_http1_chunked && (fields & response_header_transfer_encoding) != 0) {
        response.remove_header("Transfer-Encoding");
    }
    if ((fields & response_header_content_length) != 0 && (writer_owns_http1_chunked || (framing == http_response_stream_framing(http1_framing_kind::close_delimited) && !body_plan.body_suppressed()))) {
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
