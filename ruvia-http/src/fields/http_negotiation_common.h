#pragma once

#include <cstddef>
#include <optional>
#include <string_view>

#include "fields/http_field_text.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"

namespace ruvia::detail {

inline constexpr std::size_t offer_batch_size = 8;
inline constexpr std::size_t max_media_parameters = 64;

enum class message_count;

struct http_media_type_parts final {
    std::string_view type_;
    std::string_view subtype_;

    [[nodiscard]] bool equals(std::string_view type, std::string_view subtype) const noexcept {
        return http_ascii_equals_ignore_case(type_, type) && http_ascii_equals_ignore_case(subtype_, subtype);
    }

    [[nodiscard]] bool folds_parameter(std::string_view name, std::string_view access_type) const noexcept;
    [[nodiscard]] std::optional<message_count> count_parameter(std::string_view name) const noexcept;
};

enum class http_media_type_use { syntax,
    range_syntax,
    received_accept,
    content_type,
    generated_content_type,
    generated_accept_patch,
    generated_accept };

[[nodiscard]] bool valid_http_media_type(std::string_view value, http_media_type_use use, std::string_view enclosing_boundary = {}) noexcept;
[[nodiscard]] bool valid_generated_accept_query(std::string_view value) noexcept;
[[nodiscard]] bool valid_basic_language_range(std::string_view range) noexcept;
// A stable token for a registered charset; local negotiation aliases are not cache equivalences.
[[nodiscard]] std::string_view registered_charset_token(std::string_view value) noexcept;

struct offer_selection final {
    std::optional<std::string_view> best_;
    int quality_{0};

    void consider(std::string_view offer, int quality) noexcept {
        // Only a strictly higher quality can displace an earlier server choice.
        if (quality > quality_) {
            best_ = offer;
            quality_ = quality;
        }
    }
};

[[nodiscard]] std::optional<int> parse_negotiation_quality(std::string_view value, http_field_list_role role) noexcept;

// A continued quoted string cannot start a token. Leave weight parsing
// to the consumer so unmatched members need no numeric conversion.
inline bool visit_accept_tokens(std::string_view line, bool& quoted, auto&& visit) noexcept {
    return visit_http_list_line(line, quoted, [&visit](std::string_view item, bool continued) noexcept {
        if (continued) {
            return true;
        }
        const auto [token, suffix] = split_http_field_parameters(item);
        return visit(token, suffix);
    });
}

// Token-based Accept fields allow one optional weight, not media parameters.
// Distinguish malformed weights from a valid explicit exclusion (q=0).
[[nodiscard]] inline std::optional<int> parse_http_weight_parameter(std::string_view suffix, http_field_list_role role) noexcept {
    if (suffix.empty()) {
        return 1000;
    }
    auto weight = http_trim_ows(suffix.substr(1));
    if (weight.empty() || http_ascii_to_lower(static_cast<unsigned char>(weight.front())) != 'q') {
        return std::nullopt;
    }
    weight.remove_prefix(1);
    if (!consume_parameter_equals(weight, role == http_field_list_role::recipient)) {
        return std::nullopt;
    }
    return parse_negotiation_quality(weight, role);
}

[[nodiscard]] inline int http_weight_parameter(std::string_view suffix) noexcept {
    return parse_http_weight_parameter(suffix, http_field_list_role::recipient).value_or(0);
}

}  // namespace ruvia::detail
