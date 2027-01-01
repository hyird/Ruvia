#pragma once

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace ruvia::detail {

[[nodiscard]] inline std::uint16_t read_tls_be16(const std::byte* bytes) noexcept {
    const auto hi = static_cast<std::uint16_t>(std::to_integer<unsigned int>(bytes[0]));
    const auto lo = static_cast<std::uint16_t>(std::to_integer<unsigned int>(bytes[1]));
    return static_cast<std::uint16_t>((hi << 8U) | lo);
}

// Consume one TLS vector, leaving any following fields for the caller.
[[nodiscard]] inline std::optional<std::span<const std::byte>> consume_tls_vector(std::span<const std::byte>& raw, std::size_t prefix_bytes, std::size_t min_length = 0) noexcept {
    if (raw.size() < prefix_bytes) {
        return std::nullopt;
    }
    const std::size_t length = prefix_bytes == 1U ? static_cast<std::size_t>(std::to_integer<unsigned int>(raw[0])) : static_cast<std::size_t>(read_tls_be16(raw.data()));
    if (length < min_length || length > raw.size() - prefix_bytes) {
        return std::nullopt;
    }
    const auto value = raw.subspan(prefix_bytes, length);
    raw = raw.subspan(prefix_bytes + length);
    return value;
}

[[nodiscard]] inline std::optional<std::span<const std::byte>> parse_tls_length_prefixed_list(std::span<const std::byte> raw, std::size_t prefix_bytes, std::size_t min_length = 0) noexcept {
    const auto list = consume_tls_vector(raw, prefix_bytes, min_length);
    return raw.empty() ? list : std::nullopt;
}

template <typename callback_type>
[[nodiscard]] bool for_each_tls_u16(std::span<const std::byte> bytes, callback_type&& callback) {
    if ((bytes.size() % 2U) != 0U) {
        return false;
    }
    for (std::size_t pos = 0; pos < bytes.size(); pos += 2U) {
        callback(read_tls_be16(bytes.data() + pos));
    }
    return true;
}

template <typename callback_type>
[[nodiscard]] bool for_each_tls_alpn(std::span<const std::byte> bytes, callback_type&& callback) {
    while (!bytes.empty()) {
        const auto name = consume_tls_vector(bytes, 1U, 1U);
        if (!name) {
            return false;
        }
        callback(std::string_view(reinterpret_cast<const char*>(name->data()), name->size()));
    }
    return true;
}

// Parses a TLS server_name (0x0000) extension payload (RFC 6066 §3).
// When `strict_single_host` is true (server handshake binding), requires
// exactly one non-empty host_name entry within `max_host_name_length` bytes.
// Otherwise (ClientHello fingerprinting), validates every entry and yields
// the unique host_name entry if present.
[[nodiscard]] inline bool parse_tls_server_name_extension(std::span<const std::byte> ext_data, bool strict_single_host, std::size_t max_host_name_length, std::string_view& host_name_out) noexcept {
    host_name_out = {};
    auto list = parse_tls_length_prefixed_list(ext_data, 2U, 4U);
    if (!list) {
        return false;
    }
    std::bitset<256> seen;
    while (!list->empty()) {
        const auto name_type = std::to_integer<std::uint8_t>(list->front());
        *list = list->subspan(1);
        const auto name = consume_tls_vector(*list, 2U, 1U);
        if (!name || seen[name_type] || (strict_single_host && (name_type != 0U || name->size() > max_host_name_length))) {
            return false;
        }
        seen[name_type] = true;
        if (name_type == 0U) {
            host_name_out = std::string_view(reinterpret_cast<const char*>(name->data()), name->size());
        }
    }
    return true;
}

}  // namespace ruvia::detail
