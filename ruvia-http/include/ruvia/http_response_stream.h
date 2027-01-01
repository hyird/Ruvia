#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <utility>
#include <variant>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_head_error.h"
#include "ruvia/http_status.h"

namespace ruvia {

class http_response_trailer_section;

// Borrowed proof that the complete terminal section passed the shared response
// trailer rules. The descriptors and referenced bytes must stay valid and
// unchanged until the protocol consumes the proof.
class http_response_trailer_section final {
public:
    constexpr http_response_trailer_section() noexcept = default;

    [[nodiscard]] constexpr std::span<const http_header_view> fields() const noexcept {
        return fields_;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return fields_.empty();
    }

    // An ETag cannot repeat an initial header (RFC 9110 §5.3).
    [[nodiscard]] constexpr bool has_etag() const noexcept {
        return has_etag_;
    }

private:
    friend http_response_trailer_section validate_http_response_trailers(std::span<const http_header_view> trailers RUVIA_LIFETIMEBOUND, http_field_list_role role);
    friend void append_http1_response_trailers(std::string& output, const http_response_trailer_section& trailers);
    friend void append_http1_final_chunk(std::string& output, const http_response_trailer_section& trailers);

    http_response_trailer_section(std::span<const http_header_view> fields_value, std::uint32_t http1_field_bytes, bool has_etag) noexcept :
        fields_(fields_value),
        http1_field_bytes_(http1_field_bytes),
        has_etag_(has_etag) {}

    std::span<const http_header_view> fields_;
    std::uint32_t http1_field_bytes_{0};
    bool has_etag_{false};
};

// Validate a complete response trailer section and return a borrowed proof for
// synchronous protocol submission. Use recipient only to forward received
// values unchanged; field names, byte syntax and budgets remain mandatory.
[[nodiscard]] http_response_trailer_section validate_http_response_trailers(std::span<const http_header_view> trailers RUVIA_LIFETIMEBOUND, http_field_list_role role = http_field_list_role::sender);

template <detail::temporary_owning_contiguous_range<http_header_view> headers_type>
http_response_trailer_section validate_http_response_trailers(headers_type&&, http_field_list_role = http_field_list_role::sender) = delete;
http_response_trailer_section validate_http_response_trailers(std::initializer_list<http_header_view>, http_field_list_role = http_field_list_role::sender) = delete;

// HTTP/2 (RFC 9113 §8.1) and HTTP/3 (RFC 9114 §4.1) delimit content with DATA
// frames and carry a trailer section in a trailing HEADERS frame.
struct http_multiplexed_frames final {
    [[nodiscard]] friend constexpr bool operator==(const http_multiplexed_frames&, const http_multiplexed_frames&) noexcept = default;
};

// How a streamed response body is delimited: by one HTTP/1 framing kind, or by
// the frames of a multiplexed stream. For HTTP/1:
// - chunked is the HTTP/1.1 default.
// - close_delimited serves HTTP/1.0. RFC 9112 6.1: a server MUST NOT send
//   Transfer-Encoding to a client that did not indicate HTTP/1.1, so the body
//   is delimited by the connection close (RFC 9112 6.3); the stream also
//   announces Connection: close and the session shuts the socket afterwards.
// - known_length (RFC 9112 6.3) is a valid Content-Length the response itself
//   declares, with no Transfer-Encoding. It delimits the stream on HTTP/1.1
//   and HTTP/1.0 alike, so the connection stays reusable. Selected at head
//   commit, never planned.
using http_response_stream_framing = std::variant<http1_framing_kind, http_multiplexed_frames>;
// A trailer section is terminal message metadata, not an independently queued
// side channel. The caller declares whether this head commit is reserving a
// terminal trailer section. Trailers are optional metadata a recipient may
// discard (RFC 9110 6.5), so framing that cannot carry them (HTTP/1.0
// close-delimited, known length, or a suppressed body) drops them; only a
// status that can never carry content rejects the intent before the head.
enum class http_response_trailer_intent : std::uint8_t { none,
    present };

// Whether a validated trailer section commits the response to sending trailers.
// An empty section is not "no decision": it is the decision to send none, which
// the head must state before any body byte goes out.
[[nodiscard]] inline http_response_trailer_intent response_trailer_intent(const http_response_trailer_section& section) noexcept {
    return section.empty() ? http_response_trailer_intent::none : http_response_trailer_intent::present;
}

// Authoritative phase immediately after the initial response head is submitted.
// Body-suppressed responses (HEAD / 304) complete at the initial head
// (message_ended) and discard trailers.
enum class http_response_stream_head_disposition : std::uint8_t { body_open,
    message_ended };

class http_response_stream_commit_plan final {
public:
    [[nodiscard]] http_response_stream_framing framing() const noexcept {
        return framing_;
    }

    [[nodiscard]] http_response_body_plan body_plan() const noexcept {
        return body_plan_;
    }

    // HTTP/1.1 requires chunked framing for trailers (RFC 9112 7.1.2).
    // HTTP/2 and HTTP/3 carry them in a trailing field section. A body-suppressed
    // response (HEAD / 304) ends at its initial head and discards trailers.
    [[nodiscard]] bool trailers_available() const noexcept {
        return !body_plan_.body_suppressed() && (framing_ == http_response_stream_framing(http1_framing_kind::chunked) || std::holds_alternative<http_multiplexed_frames>(framing_));
    }

    [[nodiscard]] http_response_stream_head_disposition head_disposition() const noexcept {
        return body_plan_.body_suppressed() ? http_response_stream_head_disposition::message_ended : http_response_stream_head_disposition::body_open;
    }

    // A status that can never carry content (1xx/204/205/304) has no message
    // body to terminate with a trailer section; asking for one is a handler
    // error. Every other unavailable framing discards the trailers instead.
    [[nodiscard]] bool status_permits_trailers() const noexcept {
        return body_plan_.status_allows_body();
    }

    [[nodiscard]] bool trailer_intent_allowed() const noexcept {
        return !trailer_intent_present_ || status_permits_trailers();
    }

private:
    friend http_response_stream_commit_plan plan_http_response_stream_commit(http_response_stream_framing, http_known_method, http_status_code, http_response_trailer_intent) noexcept;

    http_response_stream_commit_plan(http_response_stream_framing framing, http_response_body_plan body_plan, bool trailer_intent_present) noexcept :
        framing_(framing),
        body_plan_(body_plan),
        trailer_intent_present_(trailer_intent_present) {}

    http_response_stream_framing framing_;
    http_response_body_plan body_plan_;
    bool trailer_intent_present_{false};
};

[[nodiscard]] inline http_response_stream_commit_plan plan_http_response_stream_commit(http_response_stream_framing framing, http_known_method request_method, http_status_code response_status, http_response_trailer_intent trailer_intent) noexcept {
    const auto body_plan = plan_http_response_body(request_method, response_status);
    return http_response_stream_commit_plan(framing, body_plan, trailer_intent == http_response_trailer_intent::present);
}

// Preparation normalizes the initial response metadata to the supplied commit
// plan. The prepared response is read-only to preserve the verified invariant;
// move it out via take_response() if ownership must transfer.
class http_response_stream_head final {
public:
    [[nodiscard]] const http_response& response() const& noexcept RUVIA_LIFETIMEBOUND {
        return response_;
    }
    [[nodiscard]] const http_response& response() const&& = delete;
    [[nodiscard]] http_response take_response() && noexcept {
        return std::move(response_);
    }

    [[nodiscard]] const http_response_stream_commit_plan& commit_plan() const& noexcept RUVIA_LIFETIMEBOUND {
        return commit_plan_;
    }
    [[nodiscard]] const http_response_stream_commit_plan& commit_plan() const&& = delete;

private:
    friend tl::expected<http_response_stream_head, http_response_head_error> prepare_http_response_stream_head(http_response, http_response_stream_commit_plan);

    http_response_stream_head(http_response response, http_response_stream_commit_plan commit_plan) noexcept :
        response_(std::move(response)),
        commit_plan_(commit_plan) {}

    http_response response_;
    http_response_stream_commit_plan commit_plan_;
};

// An application Transfer-Encoding must be exactly the `chunked` coding (OWS
// and ASCII case aside): it is a hint the framework's writer replaces with its
// own framing. Returns http_response_head_error::response_plan_mismatch when
// the response status disagrees with commit_plan, or
// http_response_head_error::invalid_message for invalid trailer intent,
// Transfer-Encoding, method/status combinations (206/304/416), metadata or
// required fields, before the response changes. Byte ranges use the length
// kept by the writer.
[[nodiscard]] tl::expected<http_response_stream_head, http_response_head_error> prepare_http_response_stream_head(http_response response, http_response_stream_commit_plan commit_plan);

}  // namespace ruvia
