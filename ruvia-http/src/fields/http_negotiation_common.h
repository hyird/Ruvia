#pragma once

#include <cstddef>
#include <optional>
#include <string_view>

#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"

namespace ruvia::detail {

inline constexpr std::size_t offer_batch_size = 8;

enum class http_media_type_use { syntax,
    content_type };

[[nodiscard]] bool valid_http_media_type(std::string_view value, http_media_type_use use) noexcept;
[[nodiscard]] bool valid_generated_accept_query(std::string_view value) noexcept;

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

// Only negotiation accepts an omitted leading zero. Syntax validators and
// generated fields still require the RFC 9110 §12.4.2 integer part.
[[nodiscard]] inline std::optional<int> parse_quality(std::string_view value, http_field_list_role role) noexcept {
    const bool one = value.starts_with('1');
    if (one || value.starts_with('0')) {
        value.remove_prefix(1);
        if (value.empty()) {
            return one ? 1000 : 0;
        }
    } else if (role == http_field_list_role::sender || value.size() < 2) {
        return std::nullopt;
    }
    if (value.size() > 4 || value.front() != '.') {
        return std::nullopt;
    }
    int quality = one ? 1000 : 0;
    int scale = 100;
    for (const char digit : value.substr(1)) {
        if (digit < '0' || digit > (one ? '0' : '9')) {
            return std::nullopt;
        }
        quality += (digit - '0') * scale;
        scale /= 10;
    }
    return quality;
}

// Token-based Accept fields allow one optional weight, not media parameters.
// Distinguish malformed weights from a valid explicit exclusion (q=0).
[[nodiscard]] inline std::optional<int> parse_http_weight_parameter(std::string_view suffix, http_field_list_role role) noexcept {
    if (suffix.empty()) {
        return 1000;
    }
    const auto weight = http_trim_ows(suffix.substr(1));
    if (weight.size() < 3 || http_ascii_to_lower(static_cast<unsigned char>(weight[0])) != 'q' || weight[1] != '=') {
        return std::nullopt;
    }
    return parse_quality(weight.substr(2), role);
}

[[nodiscard]] inline int http_weight_parameter(std::string_view suffix) noexcept {
    return parse_http_weight_parameter(suffix, http_field_list_role::recipient).value_or(0);
}

}  // namespace ruvia::detail
