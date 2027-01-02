#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include <tl/expected.hpp>

#include "fields/http_content_range_wire.h"
#include "fields/http_date_parts.h"
#include "fields/http_field_kind.h"
#include "message/http_connection_fields.h"
#include "message/http_message_access.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"

// Final-response control and Content-Length framing decided before any wire
// encoding: the HTTP/1 Connection/Upgrade commit, the HTTP/2 and HTTP/3
// connection-specific field ban, and the shared framed head plan.
namespace ruvia::detail {

// The protocol writer alone frames a response (RFC 9112 section 6.1, RFC 9113
// section 8.2.2), so an application Transfer-Encoding is accepted only as a
// hint that names exactly the single `chunked` coding, which every writer
// replaces with its own framing. Any other value claims a coding the writer
// never applies and fails closed on both protocols.
[[nodiscard]] inline bool response_transfer_encoding_replaceable(const http_response& response) noexcept {
    if (!response_has_known_header(response, response_header_transfer_encoding)) {
        return true;
    }
    return http_ascii_equals_ignore_case(http_trim_ows(http_response_header_state_access::known_header_value(response.headers(), response_header_transfer_encoding)), "chunked");
}

// The response remains reusable with a different origination date. Only
// local Last-Modified fields are generated here, not forwarded validators.
[[nodiscard]] inline std::string_view response_last_modified_value(const http_response_headers& headers, const http_response_header& modified, std::string_view generated_date, http_date_buffer& storage) noexcept {
    if (http_response_header_access::field_role(modified) == http_field_list_role::recipient) {
        return modified.value();
    }
    const auto date = http_response_header_state_access::known_header(headers, response_header_date);
    return limit_http_last_modified(modified.value(), date ? date->value() : generated_date, storage);
}

[[nodiscard]] bool valid_http_response_metadata(const http_response_headers& headers, http_status_code status = http_status::ok);
[[nodiscard]] bool valid_partial_response_fields(const http_response_headers& headers, std::optional<std::uint64_t> content_length) noexcept;

// RFC 9110 §§13.1.2, 14.2, 15.3.7, 15.4.5, 15.5.17. A writer cannot infer
// extension semantics from `unknown`: QUERY, for example, supports both
// conditional and range responses (RFC 10008 §§2.6, 2.8).
[[nodiscard]] inline bool has_required_response_fields(const http_response& response, std::optional<std::uint64_t> content_length, http_known_method method) {
    if (!valid_http_response_metadata(response.headers(), response.status())) {
        return false;
    }
    // RFC 9297 §3.4 limits the field itself, including a false indication.
    if (response_has_known_header(response, response_header_capsule_protocol) && !response.status().is_successful() && response.status() != http_status::switching_protocols) {
        return false;
    }
    switch (response.status().value()) {
        case http_status::not_modified.value():
            return method == http_known_method::unknown || plan_http_conditional_method(method).uses_not_modified_response_;
        case http_status::partial_content.value():
        case http_status::range_not_satisfiable.value():
            if (method != http_known_method::unknown && !plan_http_conditional_method(method).evaluates_range_) {
                return false;
            }
            if (response.status() == http_status::partial_content) {
                // Use the length the writer will actually emit, not a replaced hint.
                return valid_partial_response_fields(response.headers(), content_length);
            }
            // A 416 need not include Content-Range. If present, it reports
            // the complete length, not the size of the error response.
            return !response_has_known_header(response, response_header_content_range) || valid_content_range(http_response_header_state_access::known_header_value(response.headers(), response_header_content_range), content_range_use::unsatisfied);
        case http_status::method_not_allowed.value():
            return response_has_known_header(response, response_header_allow);
        default:
            return true;
    }
}

class http1_final_response_control final {
public:
    [[nodiscard]] http_connection_options connection_options() const noexcept {
        return connection_options_;
    }

    [[nodiscard]] http_upgrade_protocols upgrade_protocols() const noexcept {
        return upgrade_protocols_;
    }

private:
    friend tl::expected<http1_final_response_control, http_response_head_error> http1_final_response_control_plan(const http_response&) noexcept;

    http1_final_response_control(http_connection_options connection_options, http_upgrade_protocols upgrade_protocols) noexcept :
        connection_options_(connection_options),
        upgrade_protocols_(upgrade_protocols) {}

    http_connection_options connection_options_;
    http_upgrade_protocols upgrade_protocols_;
};

// Validate HTTP/1 control fields before the response mutates Connection state.
// Ordinary commit requires a final status, whereas the Upgrade driver may
// renegotiate an already prepared 101. Both use the same field grammar.
[[nodiscard]] inline tl::expected<http1_final_response_control, http_response_head_error> http1_final_response_control_plan(const http_response& response) noexcept {
    const auto status_code = response.status();
    if (!response_transfer_encoding_replaceable(response)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }

    http_connection_options connection_options;
    http_upgrade_protocols upgrade_protocols;
    if (response_has_known_header(response, response_header_connection | response_header_upgrade)) {
        for (const auto& header : response.headers()) {
            switch (http_response_header_access::known_bit(header)) {
                case response_header_connection:
                    if (connection_options.parse_field(header.value(), http_connection_field_role::sender) != http_field_list_parse_status::ok) {
                        return tl::unexpected(http_response_head_error::invalid_message);
                    }
                    break;
                case response_header_upgrade:
                    if (upgrade_protocols.parse_field(header.value(), http_field_list_role::sender) != http_field_list_parse_status::ok) {
                        return tl::unexpected(http_response_head_error::invalid_message);
                    }
                    break;
                default:
                    break;
            }
        }
    }
    // Ordinary commit can add or remove Keep-Alive, but it never generates
    // a Proxy-Connection option. Reject an unpaired field before mutation.
    if (!connection_options.covers_persistence_fields(response_known_header_bits(response) & ~response_header_keep_alive)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    // RFC 9110 §15.5.22: a 426 response MUST send an Upgrade field.
    if (status_code == http_status::upgrade_required && !upgrade_protocols.has_protocol()) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return http1_final_response_control(connection_options, upgrade_protocols);
}

// Validate HTTP/2 and HTTP/3 control semantics before field encoding or stream
// state is mutated. Success proves that no connection-specific field exists;
// RFC 9113 section 8.2.2 and RFC 9114 section 4.2 require rejection rather than
// silent filtering. A replaceable Transfer-Encoding hint is not application
// metadata but writer-owned framing, so both encoders omit it.
inline constexpr auto binary_connection_fields = response_header_connection | response_header_upgrade | response_header_keep_alive | response_header_proxy_connection;

[[nodiscard]] inline bool valid_http_binary_response_control(const http_response& response) noexcept {
    const auto status = response.status();
    return status.is_final() && status != http_status::upgrade_required && !response_has_known_header(response, binary_connection_fields) && response_transfer_encoding_replaceable(response);
}

// Shared response Content-Length semantics. HTTP/1 adds its chunked and
// close-delimited framing policy; HTTP/2 and HTTP/3 delimit content with DATA
// frames but enforce the same normalized field value.

class http_framed_response_head_plan final {
public:
    [[nodiscard]] http_response_body_plan body_plan() const noexcept {
        return body_plan_;
    }

    // The normalized Content-Length field to encode, if any.
    [[nodiscard]] std::optional<std::uint64_t> content_length() const noexcept {
        return content_length_mode_ == content_length_mode_type::omit ? std::nullopt : std::optional<std::uint64_t>(content_length_);
    }

    // Only an application-declared streaming length constrains subsequent DATA.
    // Framework-generated buffered lengths are already bound to their response
    // representation and therefore do not create a streaming accounting limit.
    [[nodiscard]] std::optional<std::uint64_t> streaming_content_length() const noexcept {
        return content_length_mode_ == content_length_mode_type::explicit_value ? std::optional<std::uint64_t>(content_length_) : std::nullopt;
    }

    [[nodiscard]] static http_framed_response_head_plan canonical(http_response_body_plan body_plan, std::uint64_t value) noexcept {
        return http_framed_response_head_plan(body_plan, content_length_mode_type::canonical, value);
    }

    [[nodiscard]] static tl::expected<http_framed_response_head_plan, http_response_head_error> preserve_explicit(http_response_body_plan body_plan, const http_response& response) noexcept {
        const auto* field = http_response_header_state_access::known_header(response.headers(), response_header_content_length);
        if (field == nullptr) {
            return omit(body_plan);
        }
        const auto length = parse_http_content_length(field->value());
        if (!length) {
            return tl::unexpected(http_response_head_error::invalid_message);
        }
        return http_framed_response_head_plan(body_plan, content_length_mode_type::explicit_value, *length);
    }

    [[nodiscard]] static http_framed_response_head_plan omit(http_response_body_plan body_plan) noexcept {
        return http_framed_response_head_plan(body_plan, content_length_mode_type::omit);
    }

private:
    enum class content_length_mode_type : std::uint8_t {
        omit,
        canonical,
        explicit_value,
    };

    http_framed_response_head_plan(http_response_body_plan body_plan, content_length_mode_type content_length_mode, std::uint64_t content_length = 0) noexcept :
        body_plan_(body_plan),
        content_length_mode_(content_length_mode),
        content_length_(content_length) {}

    http_response_body_plan body_plan_;
    content_length_mode_type content_length_mode_;
    std::uint64_t content_length_{0};
};

static_assert(std::is_trivially_copyable_v<http_framed_response_head_plan>);
static_assert(sizeof(http_framed_response_head_plan) <= 24);

using http_framed_response_head_plan_result = tl::expected<http_framed_response_head_plan, http_response_head_error>;

// Callers first match the plan to the response they are committing.
[[nodiscard]] inline http_framed_response_head_plan_result plan_framed_buffered_response_fields(http_response_body_plan body_plan, std::uint64_t content_length, const http_response& response) noexcept {
    // A HEAD response without a materialized representation can describe the
    // GET representation through an explicit length. File representations and
    // sequences remain authoritative even at zero bytes (RFC 9110 §8.6).
    if (body_plan.body_suppressed() && body_plan.status_allows_body() && body_plan.explicit_content_length_allowed() && content_length == 0 && !http_response_body_access::body(response).has_representation() && (response.has_head_metadata_only() || response_has_known_header(response, response_header_content_length))) {
        return http_framed_response_head_plan::preserve_explicit(body_plan, response);
    }
    if (body_plan.auto_content_length_allowed()) {
        return http_framed_response_head_plan::canonical(body_plan, body_plan.status_allows_body() ? content_length : 0);
    }
    if (body_plan.explicit_content_length_allowed()) {
        return http_framed_response_head_plan::preserve_explicit(body_plan, response);
    }
    return http_framed_response_head_plan::omit(body_plan);
}

struct http_binary_response_head_plan final {
    http_framed_response_head_plan fields_;
    http_stream_end end_stream_;

    // HEAD and 304 may advertise a length without opening DATA. On an open
    // stream the normalized length is the buffered representation size or the
    // explicit streaming limit, including zero when only trailers may follow.
    [[nodiscard]] std::optional<std::uint64_t> data_length() const noexcept {
        return http_stream_ends(end_stream_) ? std::nullopt : fields_.content_length();
    }
};

struct http_binary_buffered_response_head final {
    http_buffered_response_write_plan write_plan_;
    http_binary_response_head_plan plan_;
};

[[nodiscard]] inline tl::expected<http_binary_buffered_response_head, http_response_head_error> plan_http_binary_buffered_response_head(http_known_method request_method, const http_response& response) {
    if (!valid_http_binary_response_control(response)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto write_plan = plan_buffered_http_response_write(request_method, response);
    const auto fields = plan_framed_buffered_response_fields(write_plan.body_plan(), write_plan.content_length(), response);
    if (!fields) {
        return tl::unexpected(fields.error());
    }
    if (!has_required_response_fields(response, fields->content_length(), request_method)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return http_binary_buffered_response_head{write_plan, {*fields, write_plan.send_body() ? http_stream_end::keep_open : http_stream_end::end_stream}};
}

[[nodiscard]] inline http_framed_response_head_plan_result plan_framed_streaming_response_fields(http_response_body_plan body_plan, const http_response& response) noexcept {
    if (body_plan.auto_content_length_allowed() && !body_plan.status_allows_body()) {
        return http_framed_response_head_plan::canonical(body_plan, 0);
    }
    if (body_plan.explicit_content_length_allowed()) {
        return http_framed_response_head_plan::preserve_explicit(body_plan, response);
    }
    return http_framed_response_head_plan::omit(body_plan);
}

// Once the delimiter is selected, only a fixed stream or suppressed
// representation metadata can retain an application length (RFC 9112 §6.3).
[[nodiscard]] inline http_framed_response_head_plan_result plan_http1_streaming_response_fields(http_response_body_plan body, const http_response& response, http1_framing_kind framing) noexcept {
    if (!body.body_suppressed() && framing != http1_framing_kind::known_length) {
        return http_framed_response_head_plan::omit(body);
    }
    return plan_framed_streaming_response_fields(body, response);
}

// A chunked hint replaces the declared length only on HTTP/1, and never
// replaces the representation metadata of a HEAD or 304 response.
[[nodiscard]] inline http_framed_response_head_plan_result plan_http1_streaming_response_fields(http_response_body_plan body, const http_response& response) noexcept {
    if (!body.body_suppressed() && response_has_known_header(response, response_header_transfer_encoding)) {
        return http_framed_response_head_plan::omit(body);
    }
    return plan_framed_streaming_response_fields(body, response);
}

[[nodiscard]] http_framed_response_head_plan_result prepare_stream_response_fields(http_response& response, const http_response_stream_commit_plan& commit_plan);

// The caller has matched the status and checked trailer intent and the
// Transfer-Encoding hint before mutating the response.
void normalize_stream_response_headers(http_response& response, const http_response_stream_commit_plan& commit_plan, std::optional<std::uint64_t> content_length);

struct http_binary_streaming_response_head final {
    http_response_stream_commit_plan commit_plan_;
    http_binary_response_head_plan plan_;
};

[[nodiscard]] inline tl::expected<http_binary_streaming_response_head, http_response_head_error> prepare_http_binary_streaming_response_head(http_known_method request_method, http_response& response, http_response_trailer_intent trailer_intent) {
    const auto commit_plan = plan_http_response_stream_commit(http_multiplexed_frames{}, request_method, response.status(), trailer_intent);
    const auto fields = prepare_stream_response_fields(response, commit_plan);
    if (!fields) {
        return tl::unexpected(fields.error());
    }
    const auto end_stream = commit_plan.head_disposition() == http_response_stream_head_disposition::message_ended ? http_stream_end::end_stream : http_stream_end::keep_open;
    return http_binary_streaming_response_head{commit_plan, {*fields, end_stream}};
}

// A successful CONNECT opens a tunnel and carries no Content-Length (RFC 9110
// §9.3.6); any other outcome must take the generic final-response path.
[[nodiscard]] inline http_framed_response_head_plan_result plan_http_binary_connect_response_head(const http_response& response) {
    if (!response.status().is_successful() || http_response_body_access::body(response).has_representation() || response_has_known_header(response, binary_connection_fields | response_header_content_length | response_header_transfer_encoding | response_header_trailer) || !has_required_response_fields(response, std::nullopt, http_known_method::connect)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return http_framed_response_head_plan::omit(plan_http_response_body(http_known_method::connect, response.status()));
}

}  // namespace ruvia::detail
