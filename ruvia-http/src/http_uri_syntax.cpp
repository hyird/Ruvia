#include "http_uri_syntax.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/url_encoding.h"
#include "ruvia/utf8.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] constexpr bool is_uri_sub_delimiter(unsigned char byte) noexcept {
    switch (byte) {
        case '!':
        case '$':
        case '&':
        case '\'':
        case '(':
        case ')':
        case '*':
        case '+':
        case ',':
        case ';':
        case '=':
            return true;
        default:
            return false;
    }
}

inline constexpr std::array<bool, 256> reg_name_char_table = [] {
    std::array<bool, 256> table_value{};
    for (std::size_t value = 0; value < table_value.size(); ++value) {
        const auto byte = static_cast<unsigned char>(value);
        table_value[value] = is_uri_unreserved_byte(byte) || is_uri_sub_delimiter(byte);
    }
    return table_value;
}();

[[nodiscard]] constexpr bool is_uri_userinfo_literal(unsigned char byte) noexcept {
    return reg_name_char_table[byte] || byte == ':';
}

[[nodiscard]] bool parse_ipv6_hex_group(std::string_view literal, std::size_t& offset, std::uint16_t& group) noexcept {
    group = 0;
    std::size_t digits = 0;
    while (offset < literal.size() && digits < 4) {
        const auto nibble = decode_hex_nibble(literal[offset]);
        if (nibble < 0) {
            break;
        }
        group = static_cast<std::uint16_t>((group << 4) | nibble);
        ++offset;
        ++digits;
    }
    return digits != 0;
}

template <typename is_allowed_type>
[[nodiscard]] bool is_valid_percent_encoded(std::string_view value, is_allowed_type is_allowed, bool reject_encoded_nul = false) noexcept {
    for (std::size_t index = 0; index < value.size(); ++index) {
        const auto byte = static_cast<unsigned char>(value[index]);
        if (byte == '%') {
            const auto decoded = decode_percent_byte(value, index);
            if (!decoded || (reject_encoded_nul && *decoded == 0)) {
                return false;
            }
            index += 2;
        } else if (!is_allowed(byte)) {
            return false;
        }
    }
    return true;
}

}  // namespace

[[nodiscard]] bool is_valid_uri_userinfo(std::string_view value) noexcept {
    return is_valid_percent_encoded(value, [](unsigned char byte) noexcept {
        return is_uri_userinfo_literal(byte);
    });
}

bool is_valid_uri_port(std::string_view value) noexcept {
    return std::ranges::all_of(value, is_decimal_digit);
}

}  // namespace ruvia::detail

namespace ruvia {

bool split_uri_host_port(borrowed_text value_text, std::string_view& host, std::string_view& port, bool& has_port) noexcept {
    const auto value = value_text.view();
    port = {};
    has_port = false;
    if (!value.empty() && value.front() == '[') {
        const auto close = value.find_first_of("[]", 1);
        if (close == std::string_view::npos || value[close] != ']') {
            return false;
        }
        host = value.substr(0, close + 1);
        const auto remainder = value.substr(close + 1);
        if (remainder.empty()) {
            return true;
        }
        if (remainder.front() != ':') {
            return false;
        }
        has_port = true;
        port = remainder.substr(1);
        return port.find_first_of(":[]") == std::string_view::npos;
    }
    const auto delimiter = value.find_first_of(":[]");
    if (delimiter == std::string_view::npos) {
        host = value;
        return true;
    }
    if (value[delimiter] != ':') {
        return false;
    }
    host = value.substr(0, delimiter);
    has_port = true;
    port = value.substr(delimiter + 1);
    return port.find_first_of(":[]") == std::string_view::npos;
}

}  // namespace ruvia

namespace ruvia::detail {

namespace {

inline constexpr std::uint8_t uri_mask_strict_pchar = 1U << 0;
inline constexpr std::uint8_t uri_mask_strict_slash = 1U << 1;
inline constexpr std::uint8_t uri_mask_strict_slash_question = 1U << 2;
inline constexpr std::uint8_t uri_mask_strict_question = 1U << 3;
inline constexpr std::uint8_t uri_mask_proxy_base = 1U << 4;
inline constexpr std::uint8_t uri_mask_proxy_slash = 1U << 5;
inline constexpr std::uint8_t uri_mask_proxy_slash_question = 1U << 6;
inline constexpr std::uint8_t uri_mask_proxy_question = 1U << 7;

inline constexpr std::array<std::uint8_t, 256> uri_component_mask_table = [] {
    std::array<std::uint8_t, 256> table_value{};
    for (std::size_t value = 0; value < table_value.size(); ++value) {
        const auto byte = static_cast<unsigned char>(value);
        std::uint8_t bits = 0;
        const bool pchar = reg_name_char_table[value] || byte == ':' || byte == '@';
        if (pchar) {
            bits |= uri_mask_strict_pchar | uri_mask_strict_slash | uri_mask_strict_slash_question | uri_mask_strict_question;
        } else if (byte == '/') {
            bits |= uri_mask_strict_slash | uri_mask_strict_slash_question;
        } else if (byte == '?') {
            bits |= uri_mask_strict_slash_question | uri_mask_strict_question;
        }
        if (byte > 0x20 && byte < 0x7f && byte != '%' && byte != '#' && byte != '\\') {
            if (byte == '/') {
                bits |= uri_mask_proxy_slash | uri_mask_proxy_slash_question;
            } else if (byte == '?') {
                bits |= uri_mask_proxy_slash_question | uri_mask_proxy_question;
            } else {
                bits |= uri_mask_proxy_base | uri_mask_proxy_slash | uri_mask_proxy_slash_question | uri_mask_proxy_question;
            }
        }
        table_value[value] = bits;
    }
    return table_value;
}();

}  // namespace

[[nodiscard]] bool is_uri_pchar(unsigned char byte) noexcept {
    return (uri_component_mask_table[byte] & uri_mask_strict_pchar) != 0;
}

[[nodiscard]] bool is_valid_uri_component(std::string_view value, bool allow_slash, bool allow_question, bool reject_encoded_nul, http_request_target_policy target_policy) noexcept {
    std::uint8_t mask = 0;
    if (target_policy == http_request_target_policy::strict_rfc3986) {
        mask = allow_slash ? (allow_question ? uri_mask_strict_slash_question : uri_mask_strict_slash) : (allow_question ? uri_mask_strict_question : uri_mask_strict_pchar);
    } else if (target_policy == http_request_target_policy::proxy_preserve_utf8) {
        mask = allow_slash ? (allow_question ? uri_mask_proxy_slash_question : uri_mask_proxy_slash) : (allow_question ? uri_mask_proxy_question : uri_mask_proxy_base);
    } else {
        return false;
    }

    const auto* const data = reinterpret_cast<const unsigned char*>(value.data());
    const std::size_t size = value.size();
    std::size_t index = 0;
    while (size - index >= 8) {
        const std::uint8_t ok = uri_component_mask_table[data[index]] & uri_component_mask_table[data[index + 1]] & uri_component_mask_table[data[index + 2]] & uri_component_mask_table[data[index + 3]] & uri_component_mask_table[data[index + 4]] & uri_component_mask_table[data[index + 5]] & uri_component_mask_table[data[index + 6]] & uri_component_mask_table[data[index + 7]];
        if ((ok & mask) == 0) {
            break;
        }
        index += 8;
    }
    for (; index < size;) {
        const auto byte = data[index];
        if ((uri_component_mask_table[byte] & mask) != 0) {
            ++index;
            continue;
        }
        if (byte == '%') {
            const auto decoded = decode_percent_byte(value, index);
            if (!decoded || (reject_encoded_nul && *decoded == 0)) {
                return false;
            }
            index += 3;
            continue;
        }
        if (target_policy == http_request_target_policy::proxy_preserve_utf8 && byte >= 0x80) {
            const auto sequence = scan_utf8_sequence(value, index);
            if (!sequence.well_formed_) {
                return false;
            }
            index += sequence.length_;
            continue;
        }
        return false;
    }
    return true;
}

std::optional<std::array<std::uint8_t, 4>> parse_ipv4_address(std::string_view value) noexcept {
    std::array<std::uint8_t, 4> octets;
    std::size_t offset = 0;
    for (std::size_t part = 0; part < octets.size(); ++part) {
        if (offset >= value.size() || !is_decimal_digit(value[offset])) {
            return std::nullopt;
        }
        const auto part_begin = offset;
        unsigned int octet = 0;
        std::size_t digits = 0;
        while (offset < value.size() && is_decimal_digit(value[offset])) {
            octet = octet * 10 + static_cast<unsigned int>(value[offset] - '0');
            ++offset;
            ++digits;
            if (digits > 3 || octet > 255) {
                return std::nullopt;
            }
        }
        if (digits > 1 && value[part_begin] == '0') {
            return std::nullopt;
        }
        octets[part] = static_cast<std::uint8_t>(octet);
        if (part + 1 == octets.size()) {
            return offset == value.size() ? std::optional(octets) : std::nullopt;
        }
        if (offset >= value.size() || value[offset] != '.') {
            return std::nullopt;
        }
        ++offset;
    }
    return std::nullopt;
}

std::optional<std::array<std::uint16_t, 8>> parse_ipv6_address(std::string_view literal) noexcept {
    if (literal.empty()) {
        return std::nullopt;
    }

    std::array<std::uint16_t, 8> groups{};
    std::size_t offset = 0;
    std::size_t size = 0;
    auto compression = std::string_view::npos;
    if (literal.starts_with("::")) {
        compression = 0;
        offset = 2;
    }

    while (offset < literal.size()) {
        if (size == groups.size()) {
            return std::nullopt;
        }
        const auto group_begin = offset;
        // The first IPv4 octet also fits the hex scan. A dot at its
        // boundary selects the shared decimal parser for the entire tail.
        if (!parse_ipv6_hex_group(literal, offset, groups[size])) {
            return std::nullopt;
        }
        const bool at_end = offset == literal.size();
        if (!at_end && literal[offset] == '.') {
            if (size > groups.size() - 2) {
                return std::nullopt;
            }
            const auto tail = parse_ipv4_address(literal.substr(group_begin));
            if (!tail) {
                return std::nullopt;
            }
            groups[size++] = static_cast<std::uint16_t>((*tail)[0] << 8 | (*tail)[1]);
            groups[size++] = static_cast<std::uint16_t>((*tail)[2] << 8 | (*tail)[3]);
            break;
        }
        ++size;
        if (at_end) {
            break;
        }
        if (literal[offset] != ':') {
            return std::nullopt;
        }
        if (offset + 1 < literal.size() && literal[offset + 1] == ':') {
            if (compression != std::string_view::npos) {
                return std::nullopt;
            }
            compression = size;
            offset += 2;
        } else {
            ++offset;
            if (offset == literal.size()) {
                return std::nullopt;
            }
        }
    }

    if (compression == std::string_view::npos) {
        return size == groups.size() ? std::optional(groups) : std::nullopt;
    }
    if (size >= groups.size() || compression > size) {
        return std::nullopt;
    }
    // Expand the omitted zero groups without changing the suffix's order.
    std::move_backward(groups.begin() + compression, groups.begin() + size, groups.end());
    std::fill_n(groups.begin() + compression, groups.size() - size, std::uint16_t{0});
    return groups;
}

[[nodiscard]] bool is_valid_ipv_future(std::string_view literal) noexcept {
    if (literal.size() < 4 || (literal.front() != 'v' && literal.front() != 'V')) {
        return false;
    }

    std::size_t cursor_value = 1;
    const auto version_begin = cursor_value;
    while (cursor_value < literal.size() && decode_hex_nibble(literal[cursor_value]) >= 0) {
        ++cursor_value;
    }
    if (cursor_value == version_begin || cursor_value >= literal.size() || literal[cursor_value] != '.') {
        return false;
    }
    ++cursor_value;
    if (cursor_value == literal.size()) {
        return false;
    }

    literal.remove_prefix(cursor_value);
    for (const unsigned char byte : literal) {
        if (!is_uri_userinfo_literal(byte)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_valid_reg_name(std::string_view value) noexcept {
    return !value.empty() && is_valid_percent_encoded(value, [](unsigned char byte) noexcept {
        return reg_name_char_table[byte];
    });
}

}  // namespace ruvia::detail

namespace ruvia {

[[nodiscard]] bool is_valid_dns_domain_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 253) {
        return false;
    }
    std::size_t label_length = 0;
    bool label_ends_with_alnum = false;
    for (const char c : name) {
        const auto byte = static_cast<unsigned char>(c);
        const bool alnum = detail::is_uri_alpha(byte) || detail::is_decimal_digit(c);
        if (c == '.') {
            if (label_length == 0 || !label_ends_with_alnum) {
                return false;
            }
            label_length = 0;
            label_ends_with_alnum = false;
            continue;
        }
        if ((!alnum && c != '-') || label_length == 63 || (label_length == 0 && !alnum)) {
            return false;
        }
        ++label_length;
        label_ends_with_alnum = alnum;
    }
    return label_length != 0 && label_ends_with_alnum;
}

}  // namespace ruvia

namespace ruvia::detail {

bool is_valid_uri_authority(std::string_view value) noexcept {
    auto host_and_port = value;
    if (const auto delimiter = value.find('@'); delimiter != std::string_view::npos) {
        if (!is_valid_uri_userinfo(value.substr(0, delimiter)) || value.find('@', delimiter + 1) != std::string_view::npos) {
            return false;
        }
        host_and_port = value.substr(delimiter + 1);
    }

    std::string_view host;
    std::string_view port;
    bool has_port = false;
    if (!split_uri_host_port(host_and_port, host, port, has_port)) {
        return false;
    }

    return (host.empty() || is_valid_http_host(host)) && (!has_port || is_valid_uri_port(port));
}

bool is_valid_http_host(std::string_view value) noexcept {
    if (value.empty()) {
        return false;
    }
    if (value.front() == '[') {
        if (value.size() < 3 || value.back() != ']') {
            return false;
        }
        const auto literal = value.substr(1, value.size() - 2);
        return parse_ipv6_address(literal).has_value() || is_valid_ipv_future(literal);
    }
    return !(value.find(':') != std::string_view::npos) && is_valid_reg_name(value);
}

bool is_valid_uri_scheme(std::string_view value) noexcept {
    if (value.empty() || !is_uri_alpha(static_cast<unsigned char>(value.front()))) {
        return false;
    }
    for (const auto c : value.substr(1)) {
        const auto byte = static_cast<unsigned char>(c);
        if (!is_uri_alpha(byte) && !is_decimal_digit(c) && byte != '+' && byte != '-' && byte != '.') {
            return false;
        }
    }
    return true;
}

std::uint16_t http_uri_scheme_default_port(std::string_view scheme) noexcept {
    if (http_ascii_equals_ignore_case(scheme, "https")) {
        return http_scheme_default_port(http_scheme::https);
    }
    return http_ascii_equals_ignore_case(scheme, "http") ? http_scheme_default_port(http_scheme::http) : 0;
}

}  // namespace ruvia::detail

namespace ruvia {

std::optional<http_url_view> parse_http_url(borrowed_text input, http_url_parse_options options) noexcept {
    if (!detail::is_valid_http_request_target_policy(options.request_target_policy_)) {
        return std::nullopt;
    }
    const auto value = input.view();
    const auto scheme_end = value.find(':');
    if (scheme_end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto scheme = value.substr(0, scheme_end);
    if (!http_ascii_equals_ignore_case(scheme, "http") && !http_ascii_equals_ignore_case(scheme, "https") && !http_ascii_equals_ignore_case(scheme, "ws") && !http_ascii_equals_ignore_case(scheme, "wss")) {
        return std::nullopt;
    }
    const auto rest = value.substr(scheme_end + 1);
    if (!rest.starts_with("//")) {
        return std::nullopt;
    }
    const auto authority_end = rest.find_first_of("/?#", 2);
    const auto authority_text = rest.substr(2, authority_end == std::string_view::npos ? std::string_view::npos : authority_end - 2);
    const auto authority = parse_http_authority(authority_text, options.authority_policy_);
    if (!authority) {
        return std::nullopt;
    }
    auto target = authority_end == std::string_view::npos ? rest.substr(rest.size()) : rest.substr(authority_end);
    std::optional<std::string_view> fragment;
    if (const auto hash = target.find('#'); hash != std::string_view::npos) {
        fragment = target.substr(hash + 1);
        target = target.substr(0, hash);
        if (!detail::is_valid_uri_component(*fragment, true, true, false, options.request_target_policy_)) {
            return std::nullopt;
        }
    }
    const auto question = target.find('?');
    const auto path = target.substr(0, question);
    const auto query = question == std::string_view::npos ? std::nullopt : std::optional(target.substr(question + 1));
    if (!detail::is_valid_uri_component(path, true, false, true, options.request_target_policy_) || (query && !detail::is_valid_uri_component(*query, true, true, false, options.request_target_policy_))) {
        return std::nullopt;
    }
    return http_url_view(scheme, authority_text, *authority, path, query, fragment, target);
}

std::optional<http_url_view> parse_http_url(borrowed_text input, http_authority_policy policy) noexcept {
    return parse_http_url(input, http_url_parse_options{.authority_policy_ = policy});
}

}  // namespace ruvia
