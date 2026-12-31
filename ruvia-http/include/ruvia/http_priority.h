#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <tl/expected.hpp>

#include "ruvia/byte_view.h"
#include "ruvia/checked_integer.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_protocol.h"

namespace ruvia {

namespace detail {
struct http_priority_urgency_policy final {
    static constexpr std::uint8_t default_value = 3;
    static constexpr bool implicit_conversion = true;
    static constexpr const char* invalid_value_message = "HTTP priority urgency must be between 0 and 7";

    template <standard_integer integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return std::cmp_greater_equal(value, 0) && std::cmp_less_equal(value, 7);
    }
};
}  // namespace detail

// RFC 9218 section 4.1: urgency is 0..7, defaulting to 3. Local numeric
// inputs are checked before narrowing. Peer fields instead use the tolerant
// parser below, which ignores out-of-range values as required by section 4.
class http_priority_urgency final : public checked_integer<http_priority_urgency, std::uint8_t, detail::http_priority_urgency_policy> {
public:
    using checked_integer::checked_integer;
};

static_assert(std::is_trivially_copyable_v<http_priority_urgency>);
static_assert(sizeof(http_priority_urgency) == sizeof(std::uint8_t));

struct http_priority final {
    http_priority_urgency urgency_{};
    bool incremental_{false};
};
struct http_priority_fields final {
    std::optional<http_priority_urgency> urgency_{};
    std::optional<bool> incremental_{};
    [[nodiscard]] constexpr http_priority request_priority() const noexcept {
        return {urgency_.value_or(http_priority_urgency{}), incremental_.value_or(false)};
    }
};
enum class http_priority_error : std::uint8_t { invalid_syntax,
    invalid_value,
    invalid_frame,
    output_too_small };
struct http_priority_update final {
    std::uint64_t element_id_{0};
    bool push_{false};
    http_priority_fields fields_{};
};

// RFC 9218 / RFC 9651 Dictionary parsing. Unknown members, invalid parameter
// types and out-of-range values are ignored; malformed structured syntax fails.
// Missing response parameters remain absent for intermediary merging.
[[nodiscard]] tl::expected<http_priority_fields, http_priority_error> parse_http_priority(std::string_view value) noexcept;
// Reads all Priority field lines in wire order without allocating. A later
// dictionary member replaces the earlier member, including an invalid value.
[[nodiscard]] tl::expected<http_priority_fields, http_priority_error> parse_http_priority(const http_header_range_view& headers) noexcept;
[[nodiscard]] tl::expected<std::size_t, http_priority_error> encode_http_priority(std::span<char> output, http_priority_fields fields_value) noexcept;
[[nodiscard]] std::string format_http_priority(http_priority_fields fields_value);
[[nodiscard]] tl::expected<http_priority_update, http_priority_error> decode_http2_priority_update(byte_view payload_value) noexcept;
[[nodiscard]] tl::expected<std::size_t, http_priority_error> encode_http2_priority_update(mutable_byte_view output, http_stream_id stream_id, http_priority_fields fields_value) noexcept;
}  // namespace ruvia
