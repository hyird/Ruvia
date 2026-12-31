#pragma once

#include <compare>
#include <ctime>
#include <optional>
#include <string_view>

namespace ruvia::detail {

struct parsed_http_date final {
    // time_t normalizes :60 into the following minute; keep its wire identity.
    std::time_t seconds_;
    bool leap_second_{false};

    friend bool operator==(const parsed_http_date&, const parsed_http_date&) = default;

    friend constexpr std::strong_ordering operator<=>(const parsed_http_date& left, const parsed_http_date& right) noexcept {
        if (const auto order = left.seconds_ <=> right.seconds_; order != 0) {
            return order;
        }
        return right.leap_second_ <=> left.leap_second_;
    }
};

enum class http_date_case : bool {
    exact,
    ascii_insensitive,
};

// Cache freshness accepts ASCII case variations (RFC 9111 section 4.2).
[[nodiscard]] std::optional<parsed_http_date> parse_http_date_fields(std::string_view value, std::optional<std::time_t> rfc850_reference, http_date_case casing = http_date_case::exact) noexcept;

}  // namespace ruvia::detail
