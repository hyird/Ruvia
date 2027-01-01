#include "ruvia/ip_address.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/decimal_text.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {
namespace {

[[nodiscard]] std::optional<std::uint32_t> parse_zone(std::string_view text) noexcept {
    // RFC 4007 §11.2: explicit %0 and an omitted default zone are equivalent.
    if (text.size() > 1 && text.front() == '0') {
        return std::nullopt;
    }
    return parse_integer<std::uint32_t>(text);
}

[[nodiscard]] char* append_ipv4(char* cursor, char* end, const std::uint8_t* bytes) noexcept {
    for (std::size_t i = 0; i < 4; ++i) {
        if (i != 0) {
            *cursor++ = '.';
        }
        cursor = std::to_chars(cursor, end, bytes[i]).ptr;
    }
    return cursor;
}

[[nodiscard]] std::string_view format_ip_prefix(const ip_address& address, std::uint8_t bits, std::span<char, ip_prefix::max_text_size> output) noexcept {
    const auto addr = address.format_to(output.first<ip_address::max_text_size>());
    char* cursor = output.data() + addr.size();
    *cursor++ = '/';
    cursor = std::to_chars(cursor, output.data() + output.size(), bits).ptr;
    return {output.data(), static_cast<std::size_t>(cursor - output.data())};
}

[[nodiscard]] constexpr unsigned max_prefix_bits(ip_address_family family) noexcept {
    return family == ip_address_family::ipv4 ? 32U : 128U;
}

enum class prefix_length_policy : std::uint8_t { optional,
    required };

struct parsed_ip_prefix final {
    ip_address address_;
    std::uint8_t bits_;
};

[[nodiscard]] std::optional<parsed_ip_prefix> parse_ip_prefix(std::string_view text, prefix_length_policy length) noexcept {
    const auto slash = text.find('/');
    if (slash == std::string_view::npos && length == prefix_length_policy::required) {
        return std::nullopt;
    }
    const auto address_text = text.substr(0, slash);
    if (address_text.find('%') != std::string_view::npos) {
        return std::nullopt;
    }
    const auto address = ip_address::try_parse(address_text);
    if (!address) {
        return std::nullopt;
    }
    const auto max_bits = max_prefix_bits(address->family());
    if (slash == std::string_view::npos) {
        return parsed_ip_prefix{*address, static_cast<std::uint8_t>(max_bits)};
    }
    const auto prefix_text = text.substr(slash + 1);
    if (prefix_text.empty() || prefix_text.size() > 3 || (prefix_text.size() > 1 && prefix_text.front() == '0')) {
        return std::nullopt;
    }
    const auto bits = parse_integer<unsigned>(prefix_text);
    if (!bits || *bits > max_bits) {
        return std::nullopt;
    }
    return parsed_ip_prefix{*address, static_cast<std::uint8_t>(*bits)};
}

}  // namespace

std::optional<ip_address> ip_address::try_parse(std::string_view text) noexcept {
    if (text.find(':') == std::string_view::npos) {
        const auto octets = detail::parse_ipv4_address(text);
        if (!octets) {
            return std::nullopt;
        }
        return ip_address::ipv4(*octets);
    }
    std::uint32_t scope_id = 0;
    const auto zone = text.find('%');
    if (zone != std::string_view::npos) {
        const auto parsed_zone = parse_zone(text.substr(zone + 1));
        if (!parsed_zone) {
            return std::nullopt;
        }
        scope_id = *parsed_zone;
        text = text.substr(0, zone);
    }
    const auto groups = detail::parse_ipv6_address(text);
    if (!groups) {
        return std::nullopt;
    }
    std::array<std::uint8_t, 16> bytes{};
    for (std::size_t i = 0; i < groups->size(); ++i) {
        bytes[2 * i] = static_cast<std::uint8_t>((*groups)[i] >> 8);
        bytes[2 * i + 1] = static_cast<std::uint8_t>((*groups)[i] & 0xffU);
    }
    return ip_address::ipv6(bytes, scope_id);
}

ip_address::ip_address(std::string_view text) {
    const auto parsed = try_parse(text);
    if (!parsed.has_value()) {
        throw std::invalid_argument("invalid IP address literal");
    }
    *this = *parsed;
}

bool ip_address::is_loopback() const noexcept {
    if (family_ == ip_address_family::ipv4 || is_ipv4_mapped()) {
        return bytes_[family_ == ip_address_family::ipv4 ? 0 : 12] == 127;
    }
    return std::ranges::all_of(std::span(bytes_).first<15>(), [](auto byte) {
        return byte == 0;
    }) &&
        bytes_[15] == 1;
}

bool ip_address::is_multicast() const noexcept {
    return family_ == ip_address_family::ipv4 || is_ipv4_mapped() ? (bytes_[family_ == ip_address_family::ipv4 ? 0 : 12] & 0xf0) == 0xe0 : bytes_[0] == 0xff;
}

bool ip_address::is_link_local() const noexcept {
    if (family_ == ip_address_family::ipv4 || is_ipv4_mapped()) {
        const auto* bytes = bytes_.data() + (family_ == ip_address_family::ipv4 ? 0 : 12);
        return bytes[0] == 169 && bytes[1] == 254;
    }
    return bytes_[0] == 0xfe && (bytes_[1] & 0xc0) == 0x80;
}

bool ip_address::is_public_unicast() const noexcept {
    if (scope_id_ != 0) {
        return false;
    }
    const bool mapped = is_ipv4_mapped();
    const auto* b = bytes_.data() + (mapped ? 12 : 0);
    if (family_ == ip_address_family::ipv4 || mapped) {
        if (b[0] == 0 || b[0] == 10 || b[0] == 127 || b[0] >= 224 || (b[0] == 100 && (b[1] & 0xc0) == 64) || (b[0] == 169 && b[1] == 254) || (b[0] == 172 && (b[1] & 0xf0) == 16) || (b[0] == 192 && b[1] == 168) || (b[0] == 198 && (b[1] & 0xfe) == 18)) {
            return false;
        }
        if (b[0] == 192 && b[1] == 0 && b[2] == 0) {
            return b[3] == 9 || b[3] == 10;
        }
        return !(b[0] == 192 && b[1] == 0 && b[2] == 2) && !(b[0] == 192 && b[1] == 88 && b[2] == 99) && !(b[0] == 198 && b[1] == 51 && b[2] == 100) && !(b[0] == 203 && b[1] == 0 && b[2] == 113);
    }
    return (b[0] & 0xe0) == 0x20 && !(b[0] == 0x20 && b[1] == 0x01 && b[2] < 2) && !(b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == 0xb8) && !(b[0] == 0x20 && b[1] == 0x02) && !(b[0] == 0x3f && b[1] == 0xfe) && !(b[0] == 0x3f && b[1] == 0xff && (b[2] & 0xf0) == 0);
}

std::size_t detail::format_ipv6_hex(const std::array<std::uint16_t, 8>& groups, std::span<char, ipv6_hex_capacity> output) noexcept {
    // RFC 5952 §4.2: compress the first longest run of at least two zeros.
    std::size_t begin = groups.size();
    std::size_t length = 1;
    std::size_t run = 0;
    for (std::size_t i = 0; i < groups.size(); ++i) {
        run = groups[i] == 0 ? run + 1 : 0;
        if (run > length) {
            begin = i + 1 - run;
            length = run;
        }
    }
    auto* cursor = output.data();
    for (std::size_t i = 0; i < groups.size();) {
        if (i == begin) {
            *cursor++ = ':';
            *cursor++ = ':';
            i += length;
        } else {
            if (i != 0 && i != begin + length) {
                *cursor++ = ':';
            }
            cursor = std::to_chars(cursor, output.data() + output.size(), groups[i], 16).ptr;
            ++i;
        }
    }
    return static_cast<std::size_t>(cursor - output.data());
}

std::string_view ip_address::format_to(std::span<char, max_text_size> output) const noexcept {
    char* const end = output.data() + output.size();
    char* cursor = output.data();
    if (family_ == ip_address_family::ipv4) {
        cursor = append_ipv4(cursor, end, bytes_.data());
    } else {
        // RFC 5952 §5: use mixed notation only for known IPv4 embeddings.
        constexpr std::array<std::uint8_t, 12> mapped{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        constexpr std::array<std::uint8_t, 12> nat64{0, 0x64, 0xff, 0x9b};
        std::string_view prefix;
        if (std::equal(mapped.begin(), mapped.end(), bytes_.begin())) {
            prefix = "::ffff:";
        } else if (std::equal(nat64.begin(), nat64.end(), bytes_.begin())) {
            prefix = "64:ff9b::";
        }
        if (!prefix.empty()) {
            cursor = std::copy(prefix.begin(), prefix.end(), cursor);
            cursor = append_ipv4(cursor, end, bytes_.data() + 12);
        } else {
            std::array<std::uint16_t, 8> groups{};
            for (std::size_t i = 0; i < groups.size(); ++i) {
                groups[i] = static_cast<std::uint16_t>(bytes_[2 * i] << 8 | bytes_[2 * i + 1]);
            }
            cursor += detail::format_ipv6_hex(groups, output.first<detail::ipv6_hex_capacity>());
        }
        if (scope_id_ != 0) {
            *cursor++ = '%';
            cursor = std::to_chars(cursor, end, scope_id_).ptr;
        }
    }
    return {output.data(), static_cast<std::size_t>(cursor - output.data())};
}

std::string ip_address::to_string() const {
    std::array<char, max_text_size> buffer;
    return std::string(format_to(buffer));
}

std::optional<ip_endpoint> ip_endpoint::try_parse(std::string_view text) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    std::string_view address_text;
    std::string_view port_text;
    bool bracketed = false;
    if (text.front() == '[') {
        const auto close = text.find(']');
        if (close == std::string_view::npos || close + 2 > text.size() || text[close + 1] != ':') {
            return std::nullopt;
        }
        address_text = text.substr(1, close - 1);
        port_text = text.substr(close + 2);
        bracketed = true;
    } else {
        const auto colon = text.find(':');
        if (colon == std::string_view::npos || text.find(':', colon + 1) != std::string_view::npos) {
            return std::nullopt;
        }
        address_text = text.substr(0, colon);
        port_text = text.substr(colon + 1);
    }
    if (port_text.empty() || port_text.size() > 5 || (port_text.size() > 1 && port_text.front() == '0')) {
        return std::nullopt;
    }
    const auto parsed_port = parse_integer<std::uint16_t>(port_text);
    const auto parsed_address = ip_address::try_parse(address_text);
    if (!parsed_port || !parsed_address || (parsed_address->family() == ip_address_family::ipv6) != bracketed) {
        return std::nullopt;
    }
    return ip_endpoint(*parsed_address, port_number(*parsed_port));
}

ip_endpoint::ip_endpoint(std::string_view text) {
    const auto parsed = try_parse(text);
    if (!parsed.has_value()) {
        throw std::invalid_argument("invalid IP endpoint literal");
    }
    *this = *parsed;
}

std::string_view ip_endpoint::format_to(std::span<char, max_text_size> output) const noexcept {
    char* cursor = output.data();
    char* const end = output.data() + output.size();
    const bool ipv6 = address_.family() == ip_address_family::ipv6;
    if (ipv6) {
        *cursor++ = '[';
    }
    cursor += address_.format_to(std::span<char, ip_address::max_text_size>(cursor, ip_address::max_text_size)).size();
    if (ipv6) {
        *cursor++ = ']';
    }
    *cursor++ = ':';
    cursor = std::to_chars(cursor, end, static_cast<unsigned>(port_.value()), 10).ptr;
    return {output.data(), static_cast<std::size_t>(cursor - output.data())};
}

std::string ip_endpoint::to_string() const {
    std::array<char, max_text_size> buffer;
    return std::string(format_to(buffer));
}

namespace {

[[nodiscard]] bool host_bits_set(std::span<const std::uint8_t> bytes, unsigned bits) noexcept {
    const auto whole = bits / 8U;
    const auto partial = bits % 8U;
    if (partial != 0 && (bytes[whole] & (0xffU >> partial)) != 0) {
        return true;
    }
    return std::ranges::any_of(bytes.subspan((bits + 7U) / 8U), [](auto byte) {
        return byte != 0;
    });
}

[[nodiscard]] ip_address prefix_boundary(std::span<const std::uint8_t> bytes, unsigned bits, std::uint8_t fill) noexcept {
    std::array<std::uint8_t, 16> result;
    const auto whole = bits / 8U;
    std::copy_n(bytes.begin(), whole, result.begin());
    std::fill(result.begin() + whole, result.begin() + bytes.size(), fill);
    if (const auto partial = bits % 8U; partial != 0) {
        const auto mask = 0xffU >> partial;
        result[whole] = static_cast<std::uint8_t>((bytes[whole] & ~mask) | (fill & mask));
    }
    return bytes.size() == 4 ? ip_address::ipv4({result[0], result[1], result[2], result[3]}) : ip_address::ipv6(result);
}

}  // namespace

std::optional<ip_cidr> ip_cidr::try_build(const ip_address& address, std::uint8_t prefix_length) noexcept {
    const auto bytes = address.bytes();
    if (address.scope_id() != 0 || prefix_length > max_prefix_bits(address.family()) || host_bits_set(bytes, prefix_length)) {
        return std::nullopt;
    }
    const bool was_v4 = address.family() == ip_address_family::ipv4;
    ip_cidr result;
    if (was_v4) {
        result.network_[10] = 0xff;
        result.network_[11] = 0xff;
    }
    std::copy(bytes.begin(), bytes.end(), result.network_.begin() + (was_v4 ? 12 : 0));
    result.prefix_length_ = prefix_length;
    result.family_ = address.family();
    return result;
}

std::optional<ip_cidr> ip_cidr::try_parse(std::string_view text) noexcept {
    const auto parsed = parse_ip_prefix(text, prefix_length_policy::optional);
    if (!parsed) {
        return std::nullopt;
    }
    return try_build(parsed->address_, parsed->bits_);
}

ip_cidr::ip_cidr(std::string_view text) {
    const auto parsed = try_parse(text);
    if (!parsed.has_value()) {
        throw std::invalid_argument("invalid IP CIDR block");
    }
    *this = *parsed;
}

ip_address ip_cidr::network_address() const noexcept {
    return family_ == ip_address_family::ipv4 ? ip_address::ipv4({network_[12], network_[13], network_[14], network_[15]}) : ip_address::ipv6(network_);
}

ip_address ip_cidr::last_address() const noexcept {
    return prefix_boundary(std::span(network_).subspan(family_ == ip_address_family::ipv4 ? 12 : 0), prefix_length_, 0xff);
}

bool ip_cidr::contains(const ip_address& address) const noexcept {
    if (family_ == ip_address_family::ipv4 && address.scope_id() != 0) {
        return false;
    }
    const auto peer = address.bytes();
    const bool ipv4 = address.family() == ip_address_family::ipv4;
    const auto peer_byte = [&peer, ipv4](std::size_t index) noexcept -> std::uint8_t {
        if (!ipv4) {
            return peer[index];
        }
        return index >= 12 ? peer[index - 12] : static_cast<std::uint8_t>(index >= 10 ? 0xff : 0);
    };
    const unsigned bits = family_ == ip_address_family::ipv4 ? prefix_length_ + 96U : prefix_length_;
    const std::size_t full_bytes = bits / 8U;
    const std::uint8_t rem_bits = bits % 8U;
    for (std::size_t index = 0; index < full_bytes; ++index) {
        if (network_[index] != peer_byte(index)) {
            return false;
        }
    }
    if (rem_bits == 0) {
        return true;
    }
    const auto mask = static_cast<std::uint8_t>(0xffU << (8U - rem_bits));
    return (network_[full_bytes] & mask) == (peer_byte(full_bytes) & mask);
}

bool ip_cidr::contains(std::string_view address_text) const noexcept {
    const auto parsed = ip_address::try_parse(address_text);
    return parsed.has_value() && contains(*parsed);
}

std::string_view ip_cidr::format_to(std::span<char, max_text_size> output) const noexcept {
    return format_ip_prefix(network_address(), prefix_length_, output);
}

std::string ip_cidr::to_string() const {
    std::array<char, max_text_size> buffer;
    return std::string(format_to(buffer));
}

std::optional<ip_prefix> ip_prefix::try_parse(std::string_view text) noexcept {
    const auto parsed = parse_ip_prefix(text, prefix_length_policy::required);
    if (!parsed) {
        return std::nullopt;
    }
    return ip_prefix(parsed->address_, parsed->bits_, checked_tag{});
}

ip_prefix::ip_prefix(std::string_view text) {
    const auto parsed = try_parse(text);
    if (!parsed.has_value()) {
        throw std::invalid_argument("invalid IP prefix");
    }
    *this = *parsed;
}

ip_address ip_prefix::last_address() const noexcept {
    return prefix_boundary(address_.bytes(), prefix_length_, 0xff);
}

bool ip_prefix::has_host_bits() const noexcept {
    return host_bits_set(address_.bytes(), prefix_length_);
}

ip_prefix ip_prefix::masked() const noexcept {
    return ip_prefix(prefix_boundary(address_.bytes(), prefix_length_, 0), prefix_length_, checked_tag{});
}

bool ip_prefix::contains(const ip_address& address) const noexcept {
    if (address_.family() != address.family()) {
        return false;
    }
    const auto self_bytes = address_.bytes();
    const auto peer_bytes = address.bytes();
    const std::size_t full_bytes = prefix_length_ / 8U;
    const unsigned rem_bits = prefix_length_ % 8U;
    for (std::size_t index = 0; index < full_bytes; ++index) {
        if (self_bytes[index] != peer_bytes[index]) {
            return false;
        }
    }
    if (rem_bits == 0U) {
        return true;
    }
    const auto mask = static_cast<std::uint8_t>(0xffU << (8U - rem_bits));
    return (self_bytes[full_bytes] & mask) == (peer_bytes[full_bytes] & mask);
}

bool ip_prefix::contains(std::string_view address_text) const noexcept {
    const auto parsed = ip_address::try_parse(address_text);
    return parsed.has_value() && contains(*parsed);
}

std::string_view ip_prefix::format_to(std::span<char, max_text_size> output) const noexcept {
    return format_ip_prefix(address_, prefix_length_, output);
}

std::string ip_prefix::to_string() const {
    std::array<char, max_text_size> buffer;
    return std::string(format_to(buffer));
}

}  // namespace ruvia
