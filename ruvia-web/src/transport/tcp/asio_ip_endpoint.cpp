#include "transport/asio_ip_endpoint.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>

#include <asio/ip/address.hpp>

namespace ruvia {

namespace {

// The lexical shape is checked here because the platform parsers behind
// asio::ip::make_address are not strict validators: Windows accepts
// `a.b.c.d:port`, `[v6]:port`, and fills in missing IPv4 octets. The address
// text must therefore already be a complete literal before it reaches asio.

[[nodiscard]] constexpr bool is_decimal_digit(char value) noexcept {
    return value >= '0' && value <= '9';
}

// Non-empty zone without control/delimiter bytes; numeric zone cannot have a
// leading '0' and must fit asio::ip::scope_id_type.
[[nodiscard]] bool is_valid_ipv6_zone(std::string_view zone_name) noexcept {
    if (zone_name.empty()) {
        return false;
    }
    for (const unsigned char ch : zone_name) {
        if (ch <= 0x20 || ch >= 0x7f || ch == '%' || ch == ':' || ch == '[' || ch == ']') {
            return false;
        }
    }
    if (zone_name.front() == '+' || zone_name.front() == '-') {
        return false;
    }
    if (is_decimal_digit(zone_name.front())) {
        if (zone_name.front() == '0') {
            return false;
        }
        std::uint64_t scope_value = 0;
        for (const char ch : zone_name) {
            if (!is_decimal_digit(ch)) {
                return false;
            }
            scope_value = scope_value * 10 + static_cast<std::uint64_t>(ch - '0');
            if (scope_value > (std::numeric_limits<asio::ip::scope_id_type>::max)()) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace

// Consumes the complete view, including checking for embedded NUL. IPv6
// literals with reasonable scope identifiers fit in the stack buffer; longer
// strings are rejected without heap allocation.
std::optional<asio::ip::address> try_parse_asio_ip_address(std::string_view text) noexcept {
    if (text.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    const auto zone = text.find('%');
    if (zone == std::string_view::npos) {
        const auto parsed = ip_address::try_parse(text);
        if (!parsed) {
            return std::nullopt;
        }
        return to_asio_address(*parsed);
    }
    const auto address_part = text.substr(0, zone);
    const auto parsed = ip_address::try_parse(address_part);
    if (!parsed || parsed->family() != ip_address_family::ipv6 || !is_valid_ipv6_zone(text.substr(zone + 1))) {
        return std::nullopt;
    }
    std::array<char, 128> terminated;
    if (text.size() >= terminated.size()) {
        return std::nullopt;
    }
    std::memcpy(terminated.data(), text.data(), text.size());
    terminated[text.size()] = '\0';
    std::error_code error;
    const auto address = asio::ip::make_address_v6(terminated.data(), error);
    if (error || address.scope_id() == 0) {
        return std::nullopt;
    }
    return asio::ip::address(address);
}

}  // namespace ruvia
