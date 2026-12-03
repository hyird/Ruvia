#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/checked_integer.h"

namespace ruvia {

namespace detail {
struct http_content_length_policy final {
    static constexpr std::uint64_t default_value = 0;
    static constexpr bool implicit_conversion = true;
    static constexpr const char* invalid_value_message = "HTTP Content-Length must be in 0..18446744073709551615";

    template <std::integral integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return std::in_range<std::uint64_t>(+value);
    }
};
}  // namespace detail

// Outbound Content-Length in 0..UINT64_MAX. Checked before narrowing so
// negative inputs cannot wrap into huge finite lengths.
class http_content_length final : public checked_integer<http_content_length, std::uint64_t, detail::http_content_length_policy> {
public:
    using checked_integer::checked_integer;
};

static_assert(std::is_trivially_copyable_v<http_content_length>);
static_assert(sizeof(http_content_length) == sizeof(std::uint64_t));

// A received Content-Length field value (RFC 9110 section 8.6): a comma list
// of decimal lengths, as left by combining repeated field lines, that must all
// agree. An empty member, a non-digit, overflow or disagreeing lengths yield
// no value. Every protocol version frames messages with this same rule.
[[nodiscard]] std::optional<std::uint64_t> parse_http_content_length(std::string_view field_value) noexcept;

}  // namespace ruvia
