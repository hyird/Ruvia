#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "fields/http_field_kind.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_status.h"

namespace ruvia::detail {

// RFC 9297 §3.2: these successful responses cannot start the Capsule Protocol.
[[nodiscard]] constexpr bool forbids_capsule_protocol(http_status_code status) noexcept {
    return status == http_status::no_content || status == http_status::reset_content || status == http_status::partial_content;
}

enum class response_field_status : std::uint8_t {
    ok,
    invalid,
    repeated_singleton,
};

// One state per generated response header section. Content-Type's single media
// type cannot be combined into a list (RFC 9110 section 5.3).
class response_field_state final {
private:
    friend response_field_status validate_response_field(http_field_kind kind, std::string_view value, response_field_state& state) noexcept;

    bool content_type_seen_{false};
};

// Sender-only response metadata semantics. Callers validate field-name/value bytes
// and retain protocol-specific framing, connection, and forbidden-field rules.
// A fresh state also validates one value before an http_response setter commits
// its replacement; the setter owns the separate append/replace policy.
[[nodiscard]] response_field_status validate_response_field(http_field_kind kind, std::string_view value, response_field_state& state) noexcept;

// The single rule for one generated request trailer field: valid field syntax
// (RFC 9110 section 5), a name a sender may place in request trailers (RFC 9110
// section 6.5.1), and a charge to the section `budget`, which is unchanged on
// failure.
[[nodiscard]] http_request_trailer_status charge_http_request_trailer_field(http_field_section_budget& budget, std::string_view name, std::string_view value) noexcept;

[[nodiscard]] bool forbidden_request_trailer(std::string_view name, const http_field_classification& field) noexcept;
[[nodiscard]] bool forbidden_response_trailer(std::string_view name, const http_field_classification& field) noexcept;

// Validate a section at the point of emission, after any representation
// transforms have replaced or removed staged metadata.
class response_metadata_state final {
public:
    [[nodiscard]] bool accept(std::uint32_t bit, std::string_view value) noexcept;
    [[nodiscard]] bool has_etag() const noexcept {
        return (seen_ & response_header_etag) != 0;
    }

private:
    std::uint32_t seen_{0};
    std::uint32_t empty_lists_{0};
};

// Interim and WebSocket handshake responses share the same unframed
// sender rules. Recipients apply their version's message-boundary rules:
// framing advertisements on a 1xx do not establish content.
class http_unframed_response_sender_validator final {
public:
    [[nodiscard]] const http_field_classification* validate(std::string_view name, std::string_view value) noexcept;

private:
    response_field_state fields_;
    response_metadata_state metadata_;
};

[[nodiscard]] inline bool http_is_weak_etag(std::string_view value) noexcept {
    return value.starts_with("W/");
}

[[nodiscard]] inline std::string_view http_trim_weak_etag_prefix(std::string_view value) noexcept {
    if (http_is_weak_etag(value)) {
        value.remove_prefix(2);
    }
    return value;
}

template <http_temporary_owning_char_string value_type>
std::string_view http_trim_weak_etag_prefix(value_type&&) = delete;

// RFC 9110 §8.8.3: return the prefix length, including both quotes, or zero on failure.
[[nodiscard]] std::size_t http_scan_etag_prefix(std::string_view value) noexcept;

[[nodiscard]] inline bool http_strong_etag_equals(std::string_view left, std::string_view right) noexcept {
    return !http_is_weak_etag(left) && !http_is_weak_etag(right) && left == right;
}

[[nodiscard]] inline bool http_weak_etag_equals(std::string_view left, std::string_view right) noexcept {
    return http_trim_weak_etag_prefix(left) == http_trim_weak_etag_prefix(right);
}

struct http_etag_list_match_result final {
    bool valid_;
    bool matched_;
};

[[nodiscard]] inline http_etag_list_match_result http_parse_etag_list_matches(std::string_view values, std::string_view expected, bool strong) noexcept {
    bool matched = false;
    std::size_t offset = 0;

    while (offset < values.size()) {
        while (offset < values.size() && (is_http_ows_char(values[offset]) || values[offset] == ',')) {
            ++offset;
        }
        if (offset == values.size()) {
            break;
        }

        const auto length = http_scan_etag_prefix(values.substr(offset));
        if (length == 0) {
            return {false, false};
        }
        const auto entity_tag = values.substr(offset, length);
        offset += length;
        matched = matched || (strong ? http_strong_etag_equals(entity_tag, expected) : http_weak_etag_equals(entity_tag, expected));

        while (offset < values.size() && is_http_ows_char(values[offset])) {
            ++offset;
        }
        if (offset < values.size() && values[offset] != ',') {
            return {false, false};
        }
    }
    return {true, matched};
}

// RFC 6454 section 7.1 permits either `null` or a space-delimited list of
// serialized origins. Fetch-generated CORS requests currently send one item,
// but the HTTP protocol primitive must retain the complete field grammar.
[[nodiscard]] inline bool is_valid_http_origin_field_value(std::string_view value) noexcept {
    value = http_trim_ows(value);
    if (value == "null") {
        return true;
    }
    std::size_t offset = 0;
    for (;;) {
        const auto separator = value.find(' ', offset);
        const auto end = separator == std::string_view::npos ? value.size() : separator;
        if (!is_valid_http_serialized_origin(value.substr(offset, end - offset))) {
            return false;
        }
        if (separator == std::string_view::npos) {
            return true;
        }
        offset = separator + 1;
    }
}

[[nodiscard]] constexpr bool is_valid_http_request_field_source(http_request_field_source source) noexcept {
    return source == http_request_field_source::generated || source == http_request_field_source::forwarded;
}

// The only version-dependent request-field semantics: HTTP/1.1 negotiates
// transfer codings through TE, while HTTP/2 permits only "trailers".
enum class request_field_framing : std::uint8_t { http1,
    binary };

enum class request_field_status : std::uint8_t {
    ok,
    // Grammar violation, or a second instance of a field that may occur once.
    invalid,
    // A client generated the field itself. Expect and Content-Length are
    // derived from the request plan on every HTTP version, so a raw field
    // would be a second source of truth for the body gate or the framing.
    managed_by_sender,
};

// One policy and one set of singleton bits per request header section.
// Writers check the source before starting the section, even for zero fields.
class request_field_state final {
public:
    explicit request_field_state(request_field_framing framing, http_field_list_role role, http_request_field_source source = http_request_field_source::generated, std::string_view method = {}) noexcept :
        framing_(framing),
        role_(role),
        application_role_(source == http_request_field_source::forwarded ? http_field_list_role::recipient : role),
        generating_trace_(application_role_ == http_field_list_role::sender && method == "TRACE") {}

    // RFC 9110 §§2.2, 5.6.1: forwarding reuses received value grammar,
    // not recipient rules for protocol ownership or repeated fields.
    [[nodiscard]] http_field_list_role application_role() const noexcept {
        return application_role_;
    }

    // Callers check wire syntax and connection-specific rules. A field with
    // no request identity needs neither a value parser nor a singleton bit.
    [[nodiscard]] request_field_status validate(http_field_kind kind, std::string_view value) noexcept {
        return kind == http_field_kind::other ? request_field_status::ok : validate_known(kind, value);
    }

    // True once a field that may occur only once (Host and every
    // singleton_request_header_bit() kind) has been validated.
    [[nodiscard]] bool seen(http_field_kind kind) const noexcept;

private:
    [[nodiscard]] bool valid_value(http_field_kind kind, std::string_view value) const noexcept;
    [[nodiscard]] request_field_status validate_known(http_field_kind kind, std::string_view value) noexcept;

    enum class list_state : std::uint8_t { absent,
        empty,
        nonempty };

    std::uint32_t seen_{0};
    request_field_framing framing_;
    http_field_list_role role_;
    http_field_list_role application_role_;
    bool generating_trace_;
    list_state te_{list_state::absent};
    list_state trailer_{list_state::absent};
};

}  // namespace ruvia::detail
