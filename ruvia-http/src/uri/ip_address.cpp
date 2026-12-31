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

std::string_view ip_address::format_to(std::span<char, max_text_size> output) const noexcept {
    char* const end = output.data() + output.size();
    char* cursor = output.data();
    if (family_ == ip_address_family::ipv4) {
        cursor = append_ipv4(cursor, end, bytes_.data());
    } else {
        bool mapped = bytes_[10] == 0xffU && bytes_[11] == 0xffU;
        for (std::size_t i = 0; mapped && i < 10; ++i) {
            mapped = bytes_[i] == 0;
        }
        if (mapped) {
            const std::string_view prefix = "::ffff:";
            cursor = std::copy(prefix.begin(), prefix.end(), cursor);
            cursor = append_ipv4(cursor, end, bytes_.data() + 12);
        } else {
            std::array<std::uint16_t, 8> groups{};
            for (std::size_t i = 0; i < groups.size(); ++i) {
                groups[i] = static_cast<std::uint16_t>(bytes_[2 * i] << 8 | bytes_[2 * i + 1]);
            }
            // RFC 5952 §4.2: compress the first longest run of two or more
            // zero groups.
            std::size_t best_begin = groups.size();
            std::size_t best_size = 1;
            for (std::size_t i = 0; i < groups.size();) {
                if (groups[i] != 0) {
                    ++i;
                    continue;
                }
                std::size_t run_end = i;
                while (run_end < groups.size() && groups[run_end] == 0) {
                    ++run_end;
                }
                if (run_end - i > best_size) {
                    best_begin = i;
                    best_size = run_end - i;
                }
                i = run_end;
            }
            for (std::size_t i = 0; i < groups.size();) {
                if (i == best_begin) {
                    *cursor++ = ':';
                    *cursor++ = ':';
                    i += best_size;
                    continue;
                }
                if (i != 0 && i != best_begin + best_size) {
                    *cursor++ = ':';
                }
                cursor = std::to_chars(cursor, end, groups[i], 16).ptr;
                ++i;
            }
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
    std::array<char, ip_address::max_text_size> addr_buf;
    const auto addr = address_.format_to(addr_buf);
    cursor = std::copy(addr.begin(), addr.end(), cursor);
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

std::optional<ip_cidr> ip_cidr::try_build(const ip_address& address, std::uint8_t prefix_length) noexcept {
    if (address.scope_id() != 0) {
        return std::nullopt;
    }
    const auto family = address.family();
    const auto max_bits = max_prefix_bits(family);
    if (prefix_length > max_bits) {
        return std::nullopt;
    }
    const bool was_v4 = family == ip_address_family::ipv4;
    ip_cidr result;
    const auto bytes = address.bytes();
    if (was_v4) {
        result.network_[10] = 0xff;
        result.network_[11] = 0xff;
    }
    std::copy(bytes.begin(), bytes.end(), result.network_.begin() + (was_v4 ? 12 : 0));
    const unsigned mapped_bits = was_v4 ? prefix_length + 96U : prefix_length;
    for (unsigned index = mapped_bits / 8U; index < result.network_.size(); ++index) {
        const auto host_mask = static_cast<std::uint8_t>(index == mapped_bits / 8U && mapped_bits % 8U != 0 ? 0xffU >> (mapped_bits % 8U) : 0xffU);
        if ((result.network_[index] & host_mask) != 0) {
            return std::nullopt;
        }
    }
    result.prefix_length_ = prefix_length;
    result.family_ = family;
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
    auto bytes = network_;
    const unsigned bits = family_ == ip_address_family::ipv4 ? prefix_length_ + 96U : prefix_length_;
    for (unsigned index = bits / 8U; index < bytes.size(); ++index) {
        bytes[index] |= static_cast<std::uint8_t>(index == bits / 8U && bits % 8U != 0 ? 0xffU >> (bits % 8U) : 0xffU);
    }
    return family_ == ip_address_family::ipv4 ? ip_address::ipv4({bytes[12], bytes[13], bytes[14], bytes[15]}) : ip_address::ipv6(bytes);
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
    const auto addr = network_address().format_to(std::span<char, ip_address::max_text_size>(output.data(), ip_address::max_text_size));
    char* cursor = output.data() + addr.size();
    char* const end = output.data() + output.size();
    *cursor++ = '/';
    cursor = std::to_chars(cursor, end, static_cast<unsigned>(prefix_length_), 10).ptr;
    return {output.data(), static_cast<std::size_t>(cursor - output.data())};
}

std::string ip_cidr::to_string() const {
    std::array<char, max_text_size> buffer;
    return std::string(format_to(buffer));
}

namespace {

[[nodiscard]] constexpr std::uint8_t host_bit_mask(std::size_t byte_index, unsigned prefix_bits) noexcept {
    const std::size_t boundary = prefix_bits / 8U;
    const unsigned remainder = prefix_bits % 8U;
    if (byte_index < boundary) {
        return 0U;
    }
    if (byte_index == boundary && remainder != 0U) {
        return static_cast<std::uint8_t>(0xffU >> remainder);
    }
    return 0xffU;
}

}  // namespace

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
    const auto bytes = address_.bytes();
    if (address_.family() == ip_address_family::ipv4) {
        std::array<std::uint8_t, 4> last_bytes{};
        for (std::size_t index = 0; index < last_bytes.size(); ++index) {
            last_bytes[index] = static_cast<std::uint8_t>(bytes[index] | host_bit_mask(index, prefix_length_));
        }
        return ip_address::ipv4(last_bytes);
    }
    std::array<std::uint8_t, 16> last_bytes{};
    for (std::size_t index = 0; index < last_bytes.size(); ++index) {
        last_bytes[index] = static_cast<std::uint8_t>(bytes[index] | host_bit_mask(index, prefix_length_));
    }
    return ip_address::ipv6(last_bytes);
}

bool ip_prefix::has_host_bits() const noexcept {
    const auto bytes = address_.bytes();
    for (std::size_t index = prefix_length_ / 8U; index < bytes.size(); ++index) {
        if ((bytes[index] & host_bit_mask(index, prefix_length_)) != 0U) {
            return true;
        }
    }
    return false;
}

ip_prefix ip_prefix::masked() const noexcept {
    const auto bytes = address_.bytes();
    if (address_.family() == ip_address_family::ipv4) {
        std::array<std::uint8_t, 4> masked_bytes{};
        for (std::size_t index = 0; index < masked_bytes.size(); ++index) {
            masked_bytes[index] = static_cast<std::uint8_t>(bytes[index] & ~host_bit_mask(index, prefix_length_));
        }
        return ip_prefix(ip_address::ipv4(masked_bytes), prefix_length_, checked_tag{});
    }
    std::array<std::uint8_t, 16> masked_bytes{};
    for (std::size_t index = 0; index < masked_bytes.size(); ++index) {
        masked_bytes[index] = static_cast<std::uint8_t>(bytes[index] & ~host_bit_mask(index, prefix_length_));
    }
    return ip_prefix(ip_address::ipv6(masked_bytes), prefix_length_, checked_tag{});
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
    const auto addr = address_.format_to(std::span<char, ip_address::max_text_size>(output.data(), ip_address::max_text_size));
    char* cursor = output.data() + addr.size();
    char* const end = output.data() + output.size();
    *cursor++ = '/';
    cursor = std::to_chars(cursor, end, static_cast<unsigned>(prefix_length_), 10).ptr;
    return {output.data(), static_cast<std::size_t>(cursor - output.data())};
}

std::string ip_prefix::to_string() const {
    std::array<char, max_text_size> buffer;
    return std::string(format_to(buffer));
}

}  // namespace ruvia
