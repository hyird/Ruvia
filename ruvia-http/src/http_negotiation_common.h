#pragma once

#include <cstddef>
#include <optional>
#include <string_view>

#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"

namespace ruvia::detail {

inline constexpr std::size_t offer_batch_size = 8;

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

// Token-based Accept fields allow one optional weight, not media parameters.
// An invalid weight is unacceptable; an absent one defaults to full quality.
[[nodiscard]] inline int http_weight_parameter(std::string_view suffix) noexcept {
    if (suffix.empty()) {
        return 1000;
    }
    const auto weight = http_trim_ows(suffix.substr(1));
    if (weight.size() < 3 || http_ascii_to_lower(static_cast<unsigned char>(weight[0])) != 'q' || weight[1] != '=') {
        return 0;
    }
    return parse_http_quality_value(weight.substr(2)).value_or(0);
}

}  // namespace ruvia::detail
