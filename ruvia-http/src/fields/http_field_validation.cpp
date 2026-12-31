#include "fields/http_field_validation.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>

#include "fields/http_advertisement_payload.h"
#include "fields/http_content_range_wire.h"
#include "fields/http_date_parts.h"
#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_negotiation_common.h"
#include "message/http_message_framing_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_capsule.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/http_uri.h"
#include "ruvia/url_encoding.h"
#include "uri/http_forwarded.h"
#include "uri/http_uri_syntax.h"

namespace ruvia::detail {
namespace {

template <typename forbidden_name_type>
[[nodiscard]] bool is_valid_http_trailer_field_value(std::string_view value, http_field_list_role role, forbidden_name_type&& forbidden_name) noexcept {
    // RFC 9110 section 5.6.1.1: senders must not generate empty list elements,
    // but `#field-name` itself can represent an empty list.
    const auto list_role = http_trim_ows(value).empty() ? http_field_list_role::recipient : role;
    return http_visit_token_list(value, list_role, [&forbidden_name](std::string_view name) noexcept {
        return !forbidden_name(name);
    }) == http_field_list_parse_status::ok;
}

[[nodiscard]] bool is_valid_http_request_trailer_field_value(std::string_view value, http_field_list_role role) noexcept {
    return is_valid_http_trailer_field_value(value, role, is_forbidden_http_request_trailer_field_name);
}

[[nodiscard]] bool is_valid_http_cors_request_header_names(std::string_view value) noexcept {
    http_field_name_list names(value);
    bool saw_name = false;
    while (names.next()) {
        saw_name = true;
    }
    // Access-Control-Request-Headers requires at least one field name, unlike
    // the general #field-name grammar.
    return saw_name && names.valid();
}

// RFC 4647 §2.1: only a complete "*" is a wildcard. The first subtag
// contains letters only; subsequent subtags can also contain digits.
[[nodiscard]] bool valid_basic_language_range(std::string_view range) noexcept {
    if (range == "*") {
        return true;
    }
    std::size_t length = 0;
    bool first = true;
    for (const char c : range) {
        if (c == '-') {
            if (length == 0) {
                return false;
            }
            first = false;
            length = 0;
        } else if (++length > 8 || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (!first && c >= '0' && c <= '9'))) {
            return false;
        }
    }
    return length != 0;
}

[[nodiscard]] std::string_view take_language_subtag(std::string_view& rest) noexcept {
    const auto part = rest.substr(0, rest.find('-'));
    rest.remove_prefix(part.size() < rest.size() ? part.size() + 1 : part.size());
    return part;
}

// RFC 5646 §§2.1, 2.2.2: only these grandfathered tags need exceptions
// to the normal structure, including the reserved second extlang in zh-min-nan.
[[nodiscard]] bool grandfathered_language_tag(std::string_view tag) noexcept {
    for (const auto name : {"en-GB-oed", "i-ami", "i-bnn", "i-default", "i-enochian", "i-hak", "i-klingon", "i-lux", "i-mingo", "i-navajo", "i-pwn", "i-tao", "i-tay", "i-tsu", "sgn-BE-FR", "sgn-BE-NL", "sgn-CH-DE", "zh-min-nan"}) {
        if (http_ascii_equals_ignore_case(tag, name)) {
            return true;
        }
    }
    return false;
}

// Content-Language uses tags, not Accept-Language's broader ranges.
// Check structure and uniqueness without consulting a dated IANA registry.
[[nodiscard]] bool valid_language_tag(std::string_view tag) noexcept {
    if (tag == "*" || !valid_basic_language_range(tag)) {
        return false;
    }
    auto rest = tag;
    const auto language = take_language_subtag(rest);
    if (language.size() == 1) {
        return http_ascii_equals_ignore_case(language, "x") ? !rest.empty() : grandfathered_language_tag(tag);
    }
    if (rest.empty()) {
        return true;
    }

    // The range check established 1..8 ASCII alphanumerics per subtag.
    const auto digit = [](char c) noexcept {
        return c >= '0' && c <= '9';
    };
    auto part = take_language_subtag(rest);
    if (language.size() <= 3 && part.size() == 3 && std::ranges::none_of(part, digit)) {
        part = take_language_subtag(rest);
    }
    if (part.size() == 4 && std::ranges::none_of(part, digit)) {
        part = take_language_subtag(rest);
    }
    if ((part.size() == 2 && std::ranges::none_of(part, digit)) || (part.size() == 3 && std::ranges::all_of(part, digit))) {
        part = take_language_subtag(rest);
    }

    // Only revisit earlier variants on a bucket collision. A variant is
    // either 5..8 characters or four starting with a digit (§2.2.5).
    const auto variants = tag.substr(static_cast<std::size_t>(part.data() - tag.data()));
    std::uint64_t buckets = 0;
    while (part.size() >= 5 || (part.size() == 4 && digit(part.front()))) {
        const auto bit = std::uint64_t{1} << (http_ascii_case_insensitive_hash(part) % 64);
        if ((buckets & bit) != 0) {
            auto earlier = variants;
            while (earlier.data() != part.data()) {
                if (http_ascii_equals_ignore_case(take_language_subtag(earlier), part)) {
                    return false;
                }
            }
        }
        buckets |= bit;
        part = take_language_subtag(rest);
    }

    std::uint64_t singletons = 0;
    while (!part.empty()) {
        if (part.size() != 1) {
            return grandfathered_language_tag(tag);
        }
        const auto key = http_ascii_to_lower(static_cast<unsigned char>(part.front()));
        if (key == 'x') {
            return !rest.empty();
        }
        // ASCII digits and lowercase letters fit in a 64-bit set when
        // indexed modulo 64; their residues are disjoint.
        const auto bit = std::uint64_t{1} << (key % 64);
        if ((singletons & bit) != 0) {
            return false;
        }
        singletons |= bit;
        part = take_language_subtag(rest);
        if (part.size() < 2) {
            return false;
        }
        do {
            part = take_language_subtag(rest);
        } while (part.size() >= 2);
    }
    return true;
}

[[nodiscard]] bool valid_generated_content_language(std::string_view value) noexcept {
    return value.empty() || http_visit_token_list(value, http_field_list_role::sender, valid_language_tag) == http_field_list_parse_status::ok;
}

[[nodiscard]] bool consume_product(std::string_view& value) noexcept {
    const auto name = http_token_prefix_size(value);
    if (name == 0) {
        return false;
    }
    value.remove_prefix(name);
    if (!value.starts_with('/')) {
        return true;
    }
    value.remove_prefix(1);
    const auto version = http_token_prefix_size(value);
    value.remove_prefix(version);
    return version != 0;
}

// RFC 9110 §5.6.5. The field-byte check already excludes illegal controls.
// Count nested comments without recursion; a quoted-pair never changes depth.
[[nodiscard]] bool consume_comment(std::string_view& value) noexcept {
    value.remove_prefix(1);
    std::size_t depth = 1;
    while (!value.empty()) {
        const auto ch = value.front();
        value.remove_prefix(1);
        if (ch == '\\') {
            if (value.empty()) {
                return false;
            }
            value.remove_prefix(1);
        } else if (ch == '(') {
            ++depth;
        } else if (ch == ')' && --depth == 0) {
            return true;
        }
    }
    return false;
}

// Via comments can contain commas and nested comments, so splitting the
// field as a quoted-string list would lose member boundaries (§7.6.3).
[[nodiscard]] bool valid_generated_via(std::string_view value) noexcept {
    if (value.empty()) {
        return true;
    }
    for (;;) {
        if (!consume_product(value) || value.empty() || !is_http_ows_char(value.front())) {
            return false;
        }
        value = http_trim_ows(value);
        const auto by = value.substr(0, value.find_first_of(" \t,"));
        std::string_view host;
        std::string_view port;
        bool has_port;
        if (!split_uri_host_port(by, host, port, has_port) ||
            !(host.starts_with('[') ? is_valid_http_host(host) : is_valid_http_header_name(host)) ||
            (has_port && port.find_first_not_of("0123456789") != std::string_view::npos)) {
            return false;
        }
        value = http_trim_ows(value.substr(by.size()));
        if (value.starts_with('(')) {
            if (!consume_comment(value)) {
                return false;
            }
            value = http_trim_ows(value);
        }
        if (value.empty()) {
            return true;
        }
        if (!value.starts_with(',')) {
            return false;
        }
        value = http_trim_ows(value.substr(1));
    }
}

[[nodiscard]] bool valid_generated_auth_params(std::string_view value) noexcept {
    return value.empty() || http_visit_list_members(value, http_field_list_role::sender, [](std::string_view member) noexcept {
        return http_auth_param_name(member, http_field_list_role::sender).empty() ? http_field_list_parse_status::malformed : http_field_list_parse_status::ok;
    }) == http_field_list_parse_status::ok;
}

[[nodiscard]] bool valid_generated_credentials(std::string_view value) noexcept {
    // RFC 9110 §11.4: exactly one scheme, with either token68 or a parameter list.
    const auto scheme = http_token_prefix_size(value);
    if (scheme == 0 || scheme == value.size()) {
        return scheme != 0;
    }
    if (value[scheme] != ' ') {
        return false;
    }
    const auto start = value.find_first_not_of(' ', scheme);
    if (start == std::string_view::npos || value[start] == '\t') {
        return false;
    }
    value.remove_prefix(start);
    return is_valid_http_token68(value) || valid_generated_auth_params(value);
}

// User-Agent and Server share product *( RWS ( product / comment ) )
// (RFC 9110 §§10.1.5, 10.2.4).
[[nodiscard]] bool valid_generated_product_list(std::string_view value) noexcept {
    if (!consume_product(value)) {
        return false;
    }
    while (!value.empty()) {
        if (!is_http_ows_char(value.front())) {
            return false;
        }
        do {
            value.remove_prefix(1);
        } while (!value.empty() && is_http_ows_char(value.front()));
        if (!(value.starts_with('(') ? consume_comment(value) : consume_product(value))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool negotiation_field(http_field_kind kind) noexcept {
    return kind == http_field_kind::accept || kind == http_field_kind::accept_charset || kind == http_field_kind::accept_encoding || kind == http_field_kind::accept_language;
}

enum class uri_field { location,
    content_location,
    referer };

// RFC 9110 §§8.7, 10.1.3, 10.2.2: only Location can carry a
// fragment, and Referer excludes userinfo even for non-HTTP schemes.
[[nodiscard]] bool valid_generated_uri_field(std::string_view value, uri_field field) noexcept {
    const auto ref = parse_uri_reference(value, http_request_target_policy::strict_rfc3986);
    return ref && (field == uri_field::location || !ref->has_fragment_) &&
        (field != uri_field::referer || !ref->authority_ || ref->authority_->find('@') == std::string_view::npos) &&
        is_valid_uri_reference_for_scheme(*ref);
}

// RFC 9111 §§5.2.2.4, 5.2.2.7: check #field-name after unescaping,
// without imposing the recipient's storage limits on generated names.
[[nodiscard]] bool valid_cache_field_names(std::string_view arg) noexcept {
    if (!arg.starts_with('"')) {
        return is_valid_http_header_name(arg);
    }
    http_quoted_string_cursor cursor(arg);
    unsigned char byte = 0;
    bool in_name = false;
    bool trailing_ows = false;
    while (cursor.next(byte)) {
        if (byte == ',') {
            if (!in_name) {
                return false;
            }
            in_name = false;
            trailing_ows = false;
        } else if (is_http_ows_char(static_cast<char>(byte))) {
            trailing_ows = in_name;
        } else if (!trailing_ows && is_http_token_char(byte)) {
            in_name = true;
        } else {
            return false;
        }
    }
    return cursor.closed() && cursor.consumed() == arg.size() && (in_name || arg.size() == 2);
}

enum class cache_message {
    request,
    response,
};

[[nodiscard]] bool valid_cache_directive(std::string_view member, cache_message message) noexcept {
    const auto size = http_token_prefix_size(member);
    if (size == 0 || (size != member.size() && member[size] != '=')) {
        return false;
    }
    const auto name = member.substr(0, size);
    const bool has_arg = size != member.size();
    const auto arg = has_arg ? member.substr(size + 1) : std::string_view{};
    const bool request = message == cache_message::request;
    const auto is = [name](std::string_view token) noexcept {
        return http_ascii_equals_ignore_case(name, token);
    };
    // RFC 9111 §5.2 and RFC 5861 §§3–4: delta-seconds is 1*DIGIT,
    // not a quoted-string. Only max-stale may omit the number.
    if (is("max-age") || is("stale-if-error") || (request ? is("min-fresh") || (has_arg && is("max-stale")) : is("s-maxage") || is("stale-while-revalidate"))) {
        return !arg.empty() && std::ranges::all_of(arg, is_decimal_digit);
    }
    if (!has_arg) {
        return true;
    }
    if (!request && (is("private") || is("no-cache"))) {
        return valid_cache_field_names(arg);
    }
    if (is("no-store") || is("no-transform") || is("immutable") ||
        (request ? is("no-cache") || is("only-if-cached") : is("public") || is("must-revalidate") || is("must-understand") || is("proxy-revalidate"))) {
        return false;
    }
    return is_http_token_or_quoted_string(arg);
}

[[nodiscard]] bool valid_generated_cache_control(std::string_view value, cache_message message) noexcept {
    return value.empty() || http_visit_list_members(value, http_field_list_role::sender, [message](std::string_view member) noexcept {
        return valid_cache_directive(member, message) ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
    }) == http_field_list_parse_status::ok;
}

[[nodiscard]] bool valid_generated_http_date(std::string_view value) noexcept {
    return value.size() == http_imf_fixdate_size && parse_http_date(value).has_value();
}

[[nodiscard]] bool valid_generated_content_range(std::string_view value) noexcept {
    return valid_partial_content_range(value, std::nullopt, http_field_list_role::sender) || valid_unsatisfied_content_range(value);
}

[[nodiscard]] bool valid_generated_negotiation_field(http_field_kind kind, std::string_view value) noexcept {
    if (value.empty()) {
        return true;
    }
    return http_visit_list_members(value, http_field_list_role::sender, [kind](std::string_view member) noexcept {
        if (kind == http_field_kind::accept) {
            return parse_http_media_range(member) ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
        }
        const auto [range, suffix] = split_http_field_parameters(member);
        const bool valid = kind == http_field_kind::accept_language ? valid_basic_language_range(range) : is_valid_http_header_name(range);
        return valid && parse_http_weight_parameter(suffix) ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
    }) == http_field_list_parse_status::ok;
}

// Host is a once-only field (RFC 9112 section 3.2) without a cached singleton
// bit; use the same slot mapping as cached singleton fields.
[[nodiscard]] constexpr std::uint64_t once_only_bit(http_field_kind kind) noexcept {
    return kind == http_field_kind::host ? http_field_kind_known_bit(kind) : singleton_request_header_bit(kind);
}

[[nodiscard]] bool http_expectation_item(std::string_view item) noexcept {
    item = http_trim_ows(item);
    const auto name_size = http_token_prefix_size(item);
    if (name_size == 0) {
        return false;
    }
    item.remove_prefix(name_size);
    if (item.empty()) {
        return true;
    }
    // Only an expectation with a value can have parameters (RFC 9110 §10.1.1).
    if (item.front() != '=') {
        return false;
    }
    item.remove_prefix(1);
    return !consume_http_parameter_value(item).empty() && consume_http_parameters(item, [](std::string_view, std::string_view& remaining) noexcept {
        return !consume_http_parameter_value(remaining).empty();
    });
}

// Recipient-side Expect grammar. Empty list members are ignored, but every
// non-empty member still has to be a syntactically valid expectation before
// product policy decides whether unsupported extensions are rejected with 417
// or ignored.
[[nodiscard]] bool is_valid_received_http_expect_field_value(std::string_view value) noexcept {
    return http_visit_list_members(value, http_field_list_role::recipient, [](std::string_view item) noexcept {
        return http_expectation_item(item) ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
    }) == http_field_list_parse_status::ok;
}

}  // namespace

http_etag_list_match_result http_parse_etag_list(std::string_view values, http_field_list_role role, std::string_view expected, bool strong) noexcept {
    // An opaque-tag can contain commas and treats backslash as data, not
    // a quoted-pair escape. Only a comma outside the tag separates members.
    bool matched = false;
    while (!values.empty()) {
        if (values.front() == ',') {
            if (role == http_field_list_role::sender) {
                return {false, false};
            }
        } else {
            const auto length = http_scan_etag_prefix(values);
            if (length == 0) {
                return {false, false};
            }
            if (role == http_field_list_role::recipient && !matched) {
                const auto tag = values.substr(0, length);
                matched = strong ? http_strong_etag_equals(tag, expected) : http_weak_etag_equals(tag, expected);
            }
            values.remove_prefix(length);
            values = http_trim_ows(values);
            if (values.empty()) {
                break;
            }
            if (values.front() != ',') {
                return {false, false};
            }
        }
        values.remove_prefix(1);
        values = http_trim_ows(values);
        if (values.empty() && role == http_field_list_role::sender) {
            return {false, false};
        }
    }
    return {true, matched};
}

std::string_view http_auth_param_name(std::string_view member, http_field_list_role role) noexcept {
    const auto size = http_token_prefix_size(member);
    auto suffix = member.substr(size);
    // Only recipients strip BWS around '=' (RFC 9110 §§5.6.3, 11.2).
    if (role == http_field_list_role::recipient) {
        suffix = http_trim_ows(suffix);
    }
    if (size == 0 || !suffix.starts_with('=')) {
        return {};
    }
    suffix.remove_prefix(1);
    if (role == http_field_list_role::recipient) {
        suffix = http_trim_ows(suffix);
    }
    return is_http_token_or_quoted_string(suffix) ? member.substr(0, size) : std::string_view{};
}

bool is_valid_http_origin_field_value(std::string_view value, http_field_list_role role) noexcept {
    value = http_trim_ows(value);
    if (value == "null") {
        return true;
    }
    std::string_view previous;
    for (;;) {
        const auto separator = value.find(' ');
        const auto origin = value.substr(0, separator);
        if (!is_valid_http_serialized_origin(origin) || (role == http_field_list_role::sender && origin == previous)) {
            return false;
        }
        if (separator == std::string_view::npos) {
            return true;
        }
        previous = origin;
        value.remove_prefix(separator + 1);
    }
}

bool request_field_state::valid_value(http_field_kind kind, std::string_view value) const noexcept {
    if (negotiation_field(kind)) {
        return application_role_ == http_field_list_role::recipient || valid_generated_negotiation_field(kind, value);
    }
    switch (kind) {
        case http_field_kind::authorization:
        case http_field_kind::proxy_authorization:
            return application_role_ == http_field_list_role::recipient || valid_generated_credentials(value);
        case http_field_kind::max_forwards:
            return application_role_ == http_field_list_role::recipient || parse_http_max_forwards_value(value).has_value();
        case http_field_kind::via:
            return application_role_ == http_field_list_role::recipient || valid_generated_via(value);
        case http_field_kind::alt_used:
            return application_role_ == http_field_list_role::recipient || parse_http_authority(value).has_value();
        case http_field_kind::early_data:
            // RFC 8470 §5.1: any received instance signals early data,
            // but a sender, including an intermediary, can emit only "1".
            return role_ == http_field_list_role::recipient || value == "1";
        case http_field_kind::alt_svc:
        case http_field_kind::authentication_info:
        case http_field_kind::proxy_authentication_info:
            return application_role_ == http_field_list_role::recipient;
        case http_field_kind::cache_control:
            return application_role_ == http_field_list_role::recipient || valid_generated_cache_control(value, cache_message::request);
        case http_field_kind::user_agent:
            return application_role_ == http_field_list_role::recipient || valid_generated_product_list(value);
        case http_field_kind::forwarded:
            return application_role_ == http_field_list_role::recipient || is_valid_forwarded_field(value);
        case http_field_kind::referer:
            return application_role_ == http_field_list_role::recipient || valid_generated_uri_field(value, uri_field::referer);
        case http_field_kind::content_language:
            return application_role_ == http_field_list_role::recipient || valid_generated_content_language(value);
        case http_field_kind::content_location:
            return application_role_ == http_field_list_role::recipient || valid_generated_uri_field(value, uri_field::content_location);
        case http_field_kind::content_range:
            return application_role_ == http_field_list_role::recipient || valid_generated_content_range(value);
        case http_field_kind::capsule_protocol:
            return application_role_ == http_field_list_role::recipient || parse_http_capsule_protocol(value).has_value();
        case http_field_kind::if_match:
        case http_field_kind::if_none_match:
            return application_role_ == http_field_list_role::recipient || value == "*" || http_parse_etag_list(value, application_role_).valid_;
        case http_field_kind::if_range:
            if (application_role_ == http_field_list_role::sender && value.starts_with('"')) {
                return is_strong_http_entity_tag(value);
            }
            [[fallthrough]];
        case http_field_kind::date:
        case http_field_kind::if_modified_since:
        case http_field_kind::if_unmodified_since:
            return application_role_ == http_field_list_role::recipient || valid_generated_http_date(value);
        case http_field_kind::range:
            return application_role_ == http_field_list_role::recipient || valid_generated_range(value);
        case http_field_kind::origin:
            return application_role_ == http_field_list_role::recipient || is_valid_http_origin_field_value(value, application_role_);
        case http_field_kind::access_control_request_method:
            return application_role_ == http_field_list_role::recipient || is_valid_http_method_token(value);
        case http_field_kind::access_control_request_headers:
            return application_role_ == http_field_list_role::recipient || is_valid_http_cors_request_header_names(value);
        case http_field_kind::content_type:
            // Recipients interpret media types at the application boundary.
            return application_role_ == http_field_list_role::recipient || is_valid_http_content_type_field_value(value);
        case http_field_kind::content_encoding:
            // Admission leaves received metadata to the decoder. Forwarding
            // validates the recipient list grammar, not arbitrary nonempty text.
            return role_ == http_field_list_role::recipient || is_valid_http_content_encoding_field_value(value, application_role_);
        case http_field_kind::trailer:
            // The declaration neither frames content nor authorizes actual trailers.
            return role_ == http_field_list_role::recipient || is_valid_http_request_trailer_field_value(value, role_);
        case http_field_kind::te:
            return framing_ == request_field_framing::binary ? is_valid_binary_http_te_field_value(value, role_) : is_valid_http_te_field_value(value, role_);
        case http_field_kind::expect:
            // Binary field semantics feed the existing 417/ignore policy, not malformed-message rejection.
            return framing_ == request_field_framing::binary || is_valid_received_http_expect_field_value(value);
        case http_field_kind::host:
            return is_valid_host_header(value);
        default:
            return true;
    }
}

bool request_field_state::seen(http_field_kind kind) const noexcept {
    return (seen_ & once_only_bit(kind)) != 0;
}

request_field_status request_field_state::validate_known(http_field_kind kind, std::string_view value) noexcept {
    if (role_ == http_field_list_role::sender && (kind == http_field_kind::expect || kind == http_field_kind::content_length)) {
        return request_field_status::managed_by_sender;
    }
    // RFC 9110 §§2.2, 9.3.8: never generate credentials in a reflected request.
    if ((generating_trace_ && is_request_credential_field(kind)) || !valid_value(kind, value)) {
        return request_field_status::invalid;
    }
    // Empty #lists and the "*" alternative to #entity-tag must stand
    // alone across field lines (RFC 9110 §§5.2, 5.6.1.1, 13.1.1–2).
    const bool etag_list = kind == http_field_kind::if_match || kind == http_field_kind::if_none_match;
    const bool application_list = etag_list || negotiation_field(kind) || kind == http_field_kind::content_language || kind == http_field_kind::content_encoding || kind == http_field_kind::via || kind == http_field_kind::cache_control;
    if ((role_ == http_field_list_role::sender && (kind == http_field_kind::te || kind == http_field_kind::trailer)) || (application_role_ == http_field_list_role::sender && application_list)) {
        const auto bit = http_field_kind_known_bit(kind);
        const bool exclusive = value.empty() || (etag_list && value == "*");
        if ((exclusive_lists_ & bit) != 0 || (exclusive && (seen_ & bit) != 0)) {
            return request_field_status::invalid;
        }
        if (exclusive) {
            exclusive_lists_ |= bit;
        }
        seen_ |= bit;
        return request_field_status::ok;
    }
    // Invalid date conditions, including repeated field lines, are ignored
    // rather than rejecting the request (RFC 9110 sections 13.1.3 and 13.1.4).
    // Received metadata is interpreted by its consumer. Repeated
    // Capsule-Protocol is equivalent to absence (RFC 9297 §3.4).
    if (role_ == http_field_list_role::recipient) {
        switch (kind) {
            case http_field_kind::alt_used:
            case http_field_kind::early_data:
            case http_field_kind::if_modified_since:
            case http_field_kind::if_unmodified_since:
            case http_field_kind::date:
            case http_field_kind::user_agent:
            case http_field_kind::max_forwards:
            case http_field_kind::referer:
            case http_field_kind::content_location:
            case http_field_kind::content_range:
            case http_field_kind::capsule_protocol:
                return request_field_status::ok;
            default:
                break;
        }
    }
    if (const auto bit = once_only_bit(kind); bit != 0) {
        if ((seen_ & bit) != 0) {
            return request_field_status::invalid;
        }
        seen_ |= bit;
    }
    return request_field_status::ok;
}

}  // namespace ruvia::detail

namespace ruvia {

bool is_valid_http_token68(std::string_view value) noexcept {
    while (value.ends_with('=')) {
        value.remove_suffix(1);
    }
    for (const unsigned char byte : value) {
        if (!is_uri_unreserved_byte(byte) && byte != '+' && byte != '/') {
            return false;
        }
    }
    return !value.empty();
}

bool is_http_protocol_managed_request_field(std::string_view name) noexcept {
    return detail::classify_http_field_name(name).managed_by_request_writer();
}

bool is_valid_http_request_application_field(std::string_view name, std::string_view value) noexcept {
    const auto& field = detail::classify_http_field_name(name);
    if (!field.valid_name(name) || !is_valid_http_header_value(value) || field.managed_by_request_writer()) {
        return false;
    }
    // TE 是唯一按 HTTP 版本区分的请求字段语义，已由托管字段边界排除。
    // 每次只检查一个字段；重复检测由调用方持有的字段集合负责。
    detail::request_field_state state(detail::request_field_framing::http1, http_field_list_role::sender);
    return state.validate(field.kind_, value) == detail::request_field_status::ok;
}

void http_request_expectations::update(std::string_view value) noexcept {
    detail::http_visit_comma_separated_quoted(value, [this](std::string_view member) noexcept {
        if (http_ascii_equals_ignore_case(member, detail::http_continue_expectation_token)) {
            flags_ |= continue_flag;
        } else {
            flags_ |= unsupported_flag;
        }
        return true;
    });
}

std::optional<std::uint64_t> parse_http_content_length(std::string_view field_value) noexcept {
    detail::http_content_length_state state;
    if (state.parse_field(field_value) != detail::http_content_length_parse_status::ok) {
        return std::nullopt;
    }
    return state.value();
}
}  // namespace ruvia

namespace ruvia::detail {
namespace {

// Shared request/response restrictions (RFC 9110 section 6.5.1): fields that
// control framing, routing, authentication or representation interpretation.
// Direction-specific permissions are composed below and by response policy.
bool is_forbidden_trailer_name_in_either_direction(std::string_view name, const http_field_classification& field) noexcept {
    switch (field.kind_) {
        case http_field_kind::host:
        case http_field_kind::content_length:
        case http_field_kind::transfer_encoding:
        case http_field_kind::connection:
        case http_field_kind::content_encoding:
        case http_field_kind::content_language:
        case http_field_kind::content_type:
        case http_field_kind::cookie:
        case http_field_kind::early_data:
        case http_field_kind::expect:
        case http_field_kind::if_match:
        case http_field_kind::if_modified_since:
        case http_field_kind::if_none_match:
        case http_field_kind::if_range:
        case http_field_kind::if_unmodified_since:
        case http_field_kind::range:
        case http_field_kind::upgrade:
        case http_field_kind::authorization:
        case http_field_kind::te:
        case http_field_kind::trailer:
        case http_field_kind::proxy_authorization:
        case http_field_kind::date:
        case http_field_kind::max_forwards:
        case http_field_kind::alt_svc:
        case http_field_kind::alt_used:
        case http_field_kind::accept:
        case http_field_kind::accept_charset:
        case http_field_kind::accept_encoding:
        case http_field_kind::accept_language:
        case http_field_kind::user_agent:
        case http_field_kind::forwarded:
        case http_field_kind::via:
        case http_field_kind::referer:
        case http_field_kind::content_location:
        case http_field_kind::content_range:
        case http_field_kind::cache_control:
        case http_field_kind::capsule_protocol:
            return true;
        case http_field_kind::other:
        case http_field_kind::authentication_info:
        case http_field_kind::proxy_authentication_info:
        case http_field_kind::access_control_request_headers:
        case http_field_kind::access_control_request_method:
        case http_field_kind::origin:
        case http_field_kind::sec_websocket_key:
        case http_field_kind::sec_websocket_protocol:
        case http_field_kind::sec_websocket_version:
        case http_field_kind::x_forwarded_for:
        case http_field_kind::x_forwarded_proto:
        case http_field_kind::sec_websocket_extensions:
            break;
    }

    constexpr auto forbidden = response_header_keep_alive | response_header_set_cookie | response_header_proxy_connection;
    return (field.response_bit_ & forbidden) != 0 || http_ascii_equals_ignore_case(name, "Proxy-Authenticate") || is_header_only_end_to_end_extension(name);
}

}  // namespace

// Accept-Ranges and authentication information are response-only trailers.
bool forbidden_request_trailer(std::string_view name, const http_field_classification& field) noexcept {
    return is_forbidden_trailer_name_in_either_direction(name, field) || field.kind_ == http_field_kind::access_control_request_headers || field.kind_ == http_field_kind::access_control_request_method ||
        field.kind_ == http_field_kind::origin || field.kind_ == http_field_kind::authentication_info || field.kind_ == http_field_kind::proxy_authentication_info || field.response_bit_ == response_header_accept_ranges;
}

bool forbidden_response_trailer(std::string_view name, const http_field_classification& field) noexcept {
    // Of our managed response fields, only ETag (RFC 9110 §8.8.3) and
    // Accept-Ranges (§14.3) are permitted in trailers.
    if (field.response_bit_ != 0 && field.response_bit_ != response_header_etag && field.response_bit_ != response_header_accept_ranges) {
        return true;
    }

    if (is_forbidden_trailer_name_in_either_direction(name, field)) {
        return true;
    }

    switch (name.size()) {
        case 6:
            return http_ascii_equals_ignore_case(name, "Pragma");
        case 7:
            return http_ascii_equals_ignore_case(name, "Warning");
        case 15:
            return http_ascii_equals_ignore_case(name, "X-Frame-Options") || http_ascii_equals_ignore_case(name, "Referrer-Policy") || http_ascii_equals_ignore_case(name, "Clear-Site-Data");
        case 16:
            return http_ascii_equals_ignore_case(name, "X-XSS-Protection") || http_ascii_equals_ignore_case(name, "WWW-Authenticate");
        case 18:
            return http_ascii_equals_ignore_case(name, "Permissions-Policy");
        case 19:
            return http_ascii_equals_ignore_case(name, "Content-Disposition");
        case 22:
            return http_ascii_equals_ignore_case(name, "X-Content-Type-Options");
        case 23:
            return http_ascii_equals_ignore_case(name, "Content-Security-Policy");
        case 25:
            return http_ascii_equals_ignore_case(name, "Strict-Transport-Security");
        case 35:
            return http_ascii_equals_ignore_case(name, "Content-Security-Policy-Report-Only");
        default:
            return false;
    }
}

}  // namespace ruvia::detail

namespace ruvia {

bool is_forbidden_http_request_trailer_field_name(std::string_view name) noexcept {
    return detail::forbidden_request_trailer(name, detail::classify_http_field_name(name));
}

bool is_forbidden_http_response_trailer_field_name(std::string_view name) noexcept {
    return detail::forbidden_response_trailer(name, detail::classify_http_field_name(name));
}

}  // namespace ruvia

namespace ruvia::detail {

namespace {

[[nodiscard]] bool is_valid_http_response_trailer_field_value(std::string_view value, http_field_list_role role) noexcept {
    return is_valid_http_trailer_field_value(value, role, is_forbidden_http_response_trailer_field_name);
}

}  // namespace

bool response_metadata_state::accept(std::uint32_t bit, std::string_view value, http_field_list_role role) noexcept {
    const bool repeated = (seen_ & bit) != 0;
    if (repeated && response_header_append_forbidden(bit)) {
        return false;
    }
    seen_ |= bit;
    // Forwarding received metadata does not generate it (RFC 9110 §2.2).
    const bool received = role == http_field_list_role::recipient;
    switch (bit) {
        case response_header_date:
        case response_header_expires:
        case response_header_last_modified:
            return received || valid_generated_http_date(value);
        case response_header_retry_after:
            return received || parse_saturating_decimal(value).has_value() || valid_generated_http_date(value);
        case response_header_age:
            return received || parse_saturating_decimal(value).has_value();
        case response_header_content_range:
            return received || valid_generated_content_range(value);
        case response_header_server:
            return received || valid_generated_product_list(value);
        case response_header_etag:
            return is_valid_http_entity_tag(value);
        case response_header_accept:
        case response_header_accept_encoding:
        case response_header_allow:
        case response_header_cache_control:
        case response_header_vary:
        case response_header_trailer:
            break;
        case response_header_accept_ranges:
            // RFC 9110 §14.3: generate "none" only as a standalone
            // indication, including when extending a forwarded field.
            if (!received) {
                generated_ |= bit;
            }
            // Count actual units across all lines: a received line can be
            // empty, but the combined 1#range-unit cannot.
            return http_visit_token_list(value, role, [this, bit, repeated](std::string_view unit) noexcept {
                if (http_ascii_equals_ignore_case(unit, "none")) {
                    exclusive_lists_ |= bit;
                }
                if ((repeated || has_range_unit_) && (generated_ & exclusive_lists_ & bit) != 0) {
                    return false;
                }
                has_range_unit_ = true;
                return true;
            }) == http_field_list_parse_status::ok;
        default:
            return true;
    }
    // A generated empty #list must stand alone, including when adding a
    // line to a forwarded list (§§5.2, 5.3, 5.6.1.1).
    const bool negotiation = bit == response_header_accept || bit == response_header_accept_encoding;
    if (!received || bit == response_header_trailer) {
        generated_ |= bit;
    }
    if (value.empty()) {
        exclusive_lists_ |= bit;
    }
    if (repeated && (generated_ & exclusive_lists_ & bit) != 0) {
        return false;
    }
    if (negotiation) {
        return received || valid_generated_negotiation_field(response_known_header(bit).kind_, value);
    }
    if (bit == response_header_cache_control) {
        return received || valid_generated_cache_control(value, cache_message::response);
    }
    // Trailer names were checked on insertion. The other lists contain
    // methods or field names (including '*'), all tokens.
    return value.empty() || bit == response_header_trailer || http_visit_token_list(value, role, [](std::string_view) noexcept {
        return true;
    }) == http_field_list_parse_status::ok;
}

bool valid_response_field_value(const http_field_classification& field, std::string_view value, http_field_list_role role) noexcept {
    switch (field.kind_) {
        case http_field_kind::forwarded:
        case http_field_kind::early_data:
            return false;  // RFC 7239 §4, RFC 8470 §5.1: requests only, even at proxies.
        case http_field_kind::via:
            return role == http_field_list_role::recipient || valid_generated_via(value);
        case http_field_kind::alt_svc:
            return role == http_field_list_role::recipient || is_valid_generated_alt_svc(value);
        case http_field_kind::alt_used:
            return role == http_field_list_role::recipient;
        case http_field_kind::authentication_info:
        case http_field_kind::proxy_authentication_info:
            // RFC 9110 §§11.6.3, 11.7.3: only auth-param, no scheme or token68.
            return role == http_field_list_role::recipient || valid_generated_auth_params(value);
        case http_field_kind::content_type:
            return is_valid_http_content_type_field_value(value);
        case http_field_kind::content_encoding:
            return is_valid_http_content_encoding_field_value(value, role);
        case http_field_kind::trailer:
            return is_valid_http_response_trailer_field_value(value, http_field_list_role::sender);
        case http_field_kind::capsule_protocol:
            return role == http_field_list_role::recipient || parse_http_capsule_protocol(value).has_value();
        case http_field_kind::content_language:
            return role == http_field_list_role::recipient || valid_generated_content_language(value);
        case http_field_kind::content_location:
            return role == http_field_list_role::recipient || valid_generated_uri_field(value, uri_field::content_location);
        default:
            return field.response_bit_ != response_header_location || role == http_field_list_role::recipient || valid_generated_uri_field(value, uri_field::location);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

bool is_valid_http_response_field(std::string_view name, std::string_view value) noexcept {
    const auto& field = detail::classify_http_field_name(name);
    return field.valid_name(name) && is_valid_http_header_value(value) && detail::valid_response_field_value(field, value) && detail::response_metadata_state{}.accept(field.response_bit_, value);
}

http_response_trailer_section validate_http_response_trailers(std::span<const http_header_view> trailers, http_field_list_role role) {
    if (role != http_field_list_role::sender && role != http_field_list_role::recipient) {
        throw std::invalid_argument("invalid HTTP response trailer role");
    }
    auto section_size = http_trailer_section_budget();
    const auto empty_section_bytes = section_size.bytes();
    detail::response_metadata_state metadata;
    detail::generated_response_lists lists;
    for (const auto& trailer : trailers) {
        const auto name = trailer.name();
        const auto value = trailer.value();
        const auto& field = detail::classify_http_field_name(name);
        if (!field.valid_name(name) || detail::forbidden_response_trailer(name, field) || !is_valid_http_header_value(value) ||
            !detail::valid_response_field_value(field, value, role) || !metadata.accept(field.response_bit_, value, role) ||
            (role == http_field_list_role::sender && !lists.accept(field.kind_, value)) || !section_size.add_field(name, value)) {
            throw std::invalid_argument("invalid HTTP response trailer section");
        }
    }
    if (!metadata.valid_range_units()) {
        throw std::invalid_argument("empty HTTP Accept-Ranges trailer");
    }
    static_assert(max_http_header_bytes <= UINT32_MAX);
    return http_response_trailer_section(trailers, static_cast<std::uint32_t>(section_size.bytes() - empty_section_bytes), metadata.has_etag());
}

namespace detail {

http_request_trailer_status charge_http_request_trailer_field(http_field_section_budget& budget, std::string_view name, std::string_view value) noexcept {
    if (!is_valid_http_header_name(name) || !is_valid_http_header_value(value)) {
        return http_request_trailer_status::invalid_field;
    }
    if (is_forbidden_http_request_trailer_field_name(name)) {
        return http_request_trailer_status::forbidden_field;
    }
    if (!budget.add_field(name, value)) {
        return http_request_trailer_status::section_too_large;
    }
    return http_request_trailer_status::accepted;
}

const http_field_classification* http_unframed_response_sender_validator::validate(std::string_view name, std::string_view value) noexcept {
    const auto& field = classify_http_field_name(name);
    if (!field.valid_name(name) || !is_valid_http_header_value(value)) {
        return nullptr;
    }
    const auto kind = field.kind_;
    if (kind == http_field_kind::content_length || kind == http_field_kind::transfer_encoding || kind == http_field_kind::trailer) {
        return nullptr;
    }
    if (!valid_response_field_value(field, value) || !metadata_.accept(field.response_bit_, value)) {
        return nullptr;
    }
    if (field.response_bit_ == 0) {
        metadata_.observe_generated_extension(name);
    }
    if (kind == http_field_kind::content_location) {
        if (content_location_seen_) {
            return nullptr;
        }
        content_location_seen_ = true;
    }
    if (!lists_.accept(kind, value)) {
        return nullptr;
    }
    if (kind == http_field_kind::date) {
        date_ = value;
    }
    return &field;
}

const http_field_classification* http_unframed_response_sender_validator::validate_interim(std::string_view name, std::string_view value) noexcept {
    // 101 goes through the dedicated upgrade path, never an interim head.
    const auto* field = validate(name, value);
    return field && field->kind_ == http_field_kind::capsule_protocol ? nullptr : field;
}

std::string_view http_unframed_response_sender_validator::wire_value(const http_header_view& field, std::string_view generated_date) const noexcept {
    return http_ascii_equals_ignore_case(field.name(), "Last-Modified") ? limit_http_last_modified(field.value(), date_.empty() ? generated_date : date_) : field.value();
}

std::size_t http_scan_etag_prefix(std::string_view value) noexcept {
    const std::size_t quote = http_is_weak_etag(value) ? 2 : 0;
    if (quote >= value.size() || value[quote] != '"') {
        return 0;
    }
    for (std::size_t i = quote + 1; i < value.size(); ++i) {
        const auto byte = static_cast<unsigned char>(value[i]);
        if (byte == '"') {
            return i + 1;
        }
        if (byte != 0x21 && !(byte >= 0x23 && byte <= 0x7e) && byte < 0x80) {
            return 0;
        }
    }
    return 0;
}

}  // namespace detail

}  // namespace ruvia
