#pragma once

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

// Validates a 1-byte or 2-byte length-prefixed TLS vector that fills `raw`
// exactly, returning the inner byte span.
[[nodiscard]] inline std::optional<std::span<const std::byte>> parse_tls_length_prefixed_list(std::span<const std::byte> raw, std::size_t prefix_bytes, std::size_t min_length = 0) noexcept {
    if (raw.size() < prefix_bytes) {
        return std::nullopt;
    }
    const std::size_t length = prefix_bytes == 1U ? static_cast<std::size_t>(std::to_integer<unsigned int>(raw[0])) : static_cast<std::size_t>(read_tls_be16(raw.data()));
    if (length < min_length || length != raw.size() - prefix_bytes) {
        return std::nullopt;
    }
    return raw.subspan(prefix_bytes, length);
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
    for (std::size_t pos = 0; pos < bytes.size();) {
        const auto length = static_cast<std::size_t>(std::to_integer<unsigned int>(bytes[pos]));
        if (length == 0U || pos + 1U + length > bytes.size()) {
            return false;
        }
        callback(std::string_view(reinterpret_cast<const char*>(bytes.data() + pos + 1U), length));
        pos += 1U + length;
    }
    return true;
}

// Parses a TLS server_name (0x0000) extension payload (RFC 6066 §3).
// When `strict_single_host` is true (server handshake binding), requires
// exactly one non-empty host_name entry within `max_host_name_length` bytes.
// Otherwise (ClientHello fingerprinting), validates every entry and yields
// the first host_name entry if present.
[[nodiscard]] inline bool parse_tls_server_name_extension(std::span<const std::byte> ext_data, bool strict_single_host, std::size_t max_host_name_length, std::string_view& host_name_out) noexcept {
    host_name_out = {};
    const auto list = parse_tls_length_prefixed_list(ext_data, 2U);
    if (!list) {
        return false;
    }
    if (strict_single_host && list->empty()) {
        return false;
    }
    std::size_t pos = 0;
    std::size_t entry_count = 0;
    while (pos < list->size()) {
        if (pos + 3U > list->size()) {
            return false;
        }
        const auto name_type = std::to_integer<std::uint8_t>((*list)[pos]);
        const std::size_t name_len = read_tls_be16(list->data() + pos + 1U);
        pos += 3U;
        if (name_len == 0U || pos + name_len > list->size()) {
            return false;
        }
        ++entry_count;
        if (strict_single_host) {
            if (entry_count > 1U || name_type != 0U || name_len > max_host_name_length) {
                return false;
            }
            host_name_out = std::string_view(reinterpret_cast<const char*>(list->data() + pos), name_len);
        } else if (name_type == 0U && host_name_out.empty()) {
            host_name_out = std::string_view(reinterpret_cast<const char*>(list->data() + pos), name_len);
        }
        pos += name_len;
    }
    return !strict_single_host || entry_count == 1U;
}

}  // namespace ruvia::detail
