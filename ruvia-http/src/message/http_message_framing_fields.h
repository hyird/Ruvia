#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

#include "ruvia/http_content_coding.h"
#include "ruvia/http_field_syntax.h"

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

// The standardized Expect field member is defined once so parsers and writers
// cannot drift on its wire spelling.
inline constexpr std::string_view http_continue_expectation_token = "100-continue";

}  // namespace ruvia::detail
