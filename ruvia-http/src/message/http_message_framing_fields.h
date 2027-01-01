#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_transfer_coding.h"

namespace ruvia::detail {

[[nodiscard]] constexpr bool is_http_compress_coding_token(std::string_view token) noexcept {
    return http_ascii_equals_ignore_case(token, "compress") || http_ascii_equals_ignore_case(token, "x-compress");
}

// RFC 9110 §§8.4.1.1, 8.4.1.3: only these complete tokens are aliases.
[[nodiscard]] constexpr bool is_legacy_coding_token(std::string_view token) noexcept {
    return http_ascii_equals_ignore_case(token, "x-gzip") || http_ascii_equals_ignore_case(token, "x-compress");
}

[[nodiscard]] constexpr std::string_view canonical_coding(std::string_view token) noexcept {
    return is_legacy_coding_token(token) ? token.substr(2) : token;
}

struct http_content_coding_field_result_access final {
    [[nodiscard]] static http_content_coding_field_result coding(const http_content_codings& values) noexcept {
        return http_content_coding_field_result(values);
    }

    [[nodiscard]] static constexpr http_content_coding_field_result unsupported(bool depth_exceeded = false) noexcept {
        return http_content_coding_field_result(http_unsupported_content_coding(depth_exceeded));
    }

    [[nodiscard]] static constexpr http_content_coding_field_result invalid() noexcept {
        return http_content_coding_field_result(http_invalid_content_coding_field{});
    }
};

// Shared token walk for decoding and outbound acceptance. The caller decides
// whether an unknown extension requires a decoder or only a quality check.
template <typename visitor_type>
[[nodiscard]] inline http_field_list_parse_status visit_http_content_coding_field(std::string_view value, http_field_list_role role, visitor_type&& visitor) {
    return http_visit_token_list(value, role, [&visitor](std::string_view token) {
        return visitor(token, parse_http_content_coding_token(token));
    });
}

// Accumulates recipient list grammar across every Content-Encoding field line;
// empty list members are ignored.
class http_content_coding_field_parser final {
public:
    constexpr http_content_coding_field_parser() noexcept = default;

    void update(std::string_view value) noexcept;

    [[nodiscard]] http_content_coding_field_result finish() const noexcept;

private:
    http_content_codings codings_{};
    std::uint8_t members_{0};
    bool unknown_coding_{false};
    bool depth_exceeded_{false};
    bool invalid_{false};
};

// Validate list grammar without selecting decoders. Recipients/forwarders may
// retain empty members, but every nonempty member must still be a coding token.
[[nodiscard]] bool is_valid_http_content_encoding_field_value(std::string_view value, http_field_list_role role) noexcept;

enum class http_content_length_parse_status : std::uint8_t { ok,
    invalid,
    conflicting };

// Incremental Content-Length accumulator. Accepts comma-combined values with
// OWS and commits only when every repeated value agrees.
class http_content_length_state final {
public:
    [[nodiscard]] http_content_length_parse_status parse_field(std::string_view field_value) noexcept {
        if (field_value.empty()) {
            return http_content_length_parse_status::invalid;
        }
        const auto* const end = field_value.data() + field_value.size();
        const auto skip_ows = [end](const char* cursor) noexcept {
            while (cursor != end && is_http_ows_char(*cursor)) {
                ++cursor;
            }
            return cursor;
        };
        auto parsed_value = value_;
        auto* cursor = skip_ows(field_value.data());
        for (;;) {
            std::uint64_t member{};
            const auto [digits_end, error] = std::from_chars(cursor, end, member);
            if (error != std::errc{}) {
                return http_content_length_parse_status::invalid;
            }
            const auto* const next = skip_ows(digits_end);
            if (next != end && *next != ',') {
                return http_content_length_parse_status::invalid;
            }
            if (parsed_value && *parsed_value != member) {
                return http_content_length_parse_status::conflicting;
            }
            if (next == end) {
                value_ = member;
                return http_content_length_parse_status::ok;
            }
            parsed_value = member;
            cursor = skip_ows(next + 1);
        }
    }

    [[nodiscard]] std::optional<std::uint64_t> value() const noexcept {
        return value_;
    }

private:
    std::optional<std::uint64_t> value_;
};

[[nodiscard]] inline bool http_is_client_supported_te_transfer_coding(std::string_view coding) noexcept {
    const auto transfer_coding = parse_http_content_coding_token(coding);
    return transfer_coding.has_value() && is_http_transfer_coding(*transfer_coding);
}

// RFC 9110 §§5.2, 5.5, 5.6.4: inside a quoted-string even the comma
// joining field lines is data. The list walker tracks whether the quote
// is still open; the grammar can resume at the next line without copying.
[[nodiscard]] inline bool consume_http_list_quoted_tail(std::string_view& input) noexcept {
    std::size_t position = 0;
    unsigned char byte = 0;
    quoted_text_step step;
    do {
        step = read_quoted_text(input, position, byte);
    } while (step == quoted_text_step::byte);
    input.remove_prefix(position);
    return step != quoted_text_step::invalid;
}

[[nodiscard]] inline bool consume_http_list_parameter_value(std::string_view& input) noexcept {
    if (input.starts_with('"')) {
        input.remove_prefix(1);
        return consume_http_list_quoted_tail(input);
    }
    const auto size = http_token_prefix_size(input);
    input.remove_prefix(size);
    return size != 0;
}

[[nodiscard]] inline bool is_valid_http_te_field_item(std::string_view item, http_field_list_role role, http1_te_field_state& state, bool continued) noexcept {
    if (continued) {
        if (!consume_http_list_quoted_tail(item)) {
            return false;
        }
        item = http_trim_ows(item);
        if (!item.empty() && !item.starts_with(';')) {
            return false;
        }
    } else {
        state.quality_seen_ = false;
        const auto [coding, suffix] = split_http_field_parameters(item);
        if (!is_valid_http_header_name(coding)) {
            return false;
        }
        if (http_ascii_equals_ignore_case(coding, "trailers")) {
            return suffix.empty();
        }
        // RFC 9112 §7.4: chunked is implicit, never advertised by a sender.
        if (role == http_field_list_role::sender && !http_is_client_supported_te_transfer_coding(coding)) {
            return false;
        }
        item = suffix;
    }

    // Validate transfer-parameter syntax and TE's weight in the same walk.
    // Unlike other parameters, q permits neither BWS around '=' nor a quoted
    // value. Recipients accept extension parameters; clients advertise only
    // the codings they can decode, with an optional weight.
    return http_all_parameters(item, [&state, role](std::string_view parameter) noexcept {
        const auto equals = parameter.find('=');
        if (equals == std::string_view::npos) {
            return false;
        }
        const auto raw_name = parameter.substr(0, equals);
        const auto raw_value = parameter.substr(equals + 1);
        const auto name = http_trim_ows(raw_name);
        auto value = http_trim_ows(raw_value);
        if (http_ascii_equals_ignore_case(name, "q")) {
            if (state.quality_seen_ || raw_name != name || raw_value != value || !parse_http_quality_value(value)) {
                return false;
            }
            state.quality_seen_ = true;
            return true;
        }
        return role == http_field_list_role::recipient && is_valid_http_header_name(name) && consume_http_list_parameter_value(value) && value.empty();
    });
}

[[nodiscard]] inline bool is_valid_http_te_field_value(std::string_view value, http_field_list_role role, http1_te_field_state& state) noexcept {
    if (role == http_field_list_role::recipient) {
        return visit_http_list_line(value, state.quoted_, [&](std::string_view item, bool continued) noexcept {
            return is_valid_http_te_field_item(item, role, state, continued);
        });
    }
    // RFC 9112 section 7.4 explicitly permits an empty TE field. It advertises
    // no optional transfer coding; chunked remains implicitly acceptable.
    if (http_trim_ows(value).empty()) {
        return true;
    }

    // A client generating TE is held to the sender's no-empty-member rule.
    return http_visit_list_members(value, role, [role, &state](std::string_view item) noexcept {
        return is_valid_http_te_field_item(item, role, state, false) ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
    }) == http_field_list_parse_status::ok;
}

// HTTP/2 carries no transfer codings, so TE may only advertise
// "trailers" (RFC 9113 section 8.2.2). The member is an
// unprefixed ABNF literal and therefore case-insensitive (RFC 7405 section
// 2.1); list members are OWS-trimmed (RFC 9110 section 5.6.1). Recipients
// ignore empty members and accept empty lists (RFC 9110 section 10.1.4).
// This sender API requires a nonempty list without empty members.
[[nodiscard]] inline bool is_valid_binary_http_te_field_value(std::string_view value, http_field_list_role role) noexcept {
    bool has_member = false;
    const auto status = http_visit_list_members(value, role, [&has_member](std::string_view member) noexcept {
        has_member = true;
        return http_ascii_equals_ignore_case(member, "trailers") ? http_field_list_parse_status::ok : http_field_list_parse_status::malformed;
    });
    return status == http_field_list_parse_status::ok && (role == http_field_list_role::recipient || has_member);
}

// The standardized Expect field member is defined once so parsers and writers
// cannot drift on its wire spelling.
inline constexpr std::string_view http_continue_expectation_token = "100-continue";

}  // namespace ruvia::detail
