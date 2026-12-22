#pragma once

#include <chrono>
#include <compare>
#include <span>
#include <string_view>

namespace ruvia::detail {

// Compares an already validated RFC 7519 NumericDate to now + offset without narrowing.
[[nodiscard]] std::strong_ordering jwt_compare_numeric_date(std::string_view date, std::chrono::system_clock::time_point now, std::chrono::seconds offset) noexcept;

// Formats now + offset as a whole-second NumericDate.
// A validated nonnegative offset rounds up; zero rounds down.
[[nodiscard]] std::string_view jwt_signing_date(std::span<char, 21> output, std::chrono::system_clock::time_point now, std::chrono::seconds offset) noexcept;

}  // namespace ruvia::detail
