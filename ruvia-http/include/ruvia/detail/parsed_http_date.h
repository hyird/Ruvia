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

enum class http_date_context : bool {
    message,
    cache,
};

[[nodiscard]] std::optional<parsed_http_date> parse_http_date_fields(std::string_view value, std::optional<std::time_t> rfc850_reference, http_date_context context = http_date_context::message) noexcept;

}  // namespace ruvia::detail
