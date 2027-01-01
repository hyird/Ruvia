#include "ruvia/http_authority.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/ip_address.h"
#include "ruvia/url_encoding.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {
namespace {

using detail::is_decimal_digit;
using detail::is_uri_lower_alpha;
using detail::parse_ipv4_address;

// RFC 5952 §§4-6 apply to IPv6 literals in generated URIs, not IPvFuture.
[[nodiscard]] bool append_ipv6_uri_host(std::string_view host, std::string& output) {
    if (!host.starts_with('[') || host[1] == 'v' || host[1] == 'V') {
        return false;
    }
    const ip_address address(host.substr(1, host.size() - 2));
    std::array<char, ip_address::max_text_size> text;
    output.push_back('[');
    output.append(address.format_to(text));
    output.push_back(']');
    return true;
}

[[nodiscard]] bool is_lower_alpha_numeric(char value) noexcept {
    return is_uri_lower_alpha(static_cast<unsigned char>(value)) || is_decimal_digit(value);
}

[[nodiscard]] bool is_valid_serialized_origin_scheme(std::string_view scheme) noexcept {
    if (scheme.empty() || !is_uri_lower_alpha(static_cast<unsigned char>(scheme.front()))) {
        return false;
    }
    for (const auto value : scheme.substr(1)) {
        if (!is_lower_alpha_numeric(value) && value != '+' && value != '-' && value != '.') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_serialized_origin_ipv4_number(std::string_view value) noexcept {
    if (value.empty()) {
        return false;
    }
    if (std::ranges::all_of(value, is_decimal_digit)) {
        return true;
    }
    if (value.size() >= 2 && value.front() == '0' && (value[1] == 'x' || value[1] == 'X')) {
        return std::ranges::all_of(value.substr(2), [](char digit) noexcept {
            return decode_hex_nibble(digit) >= 0;
        });
    }
    if (value.size() >= 2 && value.front() == '0') {
        return std::ranges::all_of(value.substr(1), [](char digit) noexcept {
            return digit >= '0' && digit <= '7';
        });
    }
    return false;
}

[[nodiscard]] bool serialized_origin_domain_ends_in_number(std::string_view domain) noexcept {
    if (!domain.empty() && domain.back() == '.') {
        domain.remove_suffix(1);
    }
    const auto separator = domain.rfind('.');
    const auto last_label = separator == std::string_view::npos ? domain : domain.substr(separator + 1);
    return is_serialized_origin_ipv4_number(last_label);
}

[[nodiscard]] bool is_serialized_origin_domain_byte(unsigned char byte) noexcept {
    if (byte >= 0x80 || byte <= 0x20 || byte == 0x7f || (byte >= 'A' && byte <= 'Z')) {
        return false;
    }
    switch (byte) {
        case '#':
        case '%':
        case '/':
        case ':':
        case '<':
        case '>':
        case '?':
        case '@':
        case '[':
        case '\\':
        case ']':
        case '^':
        case '|':
            return false;
        default:
            return true;
    }
}

[[nodiscard]] bool is_valid_serialized_origin_domain(std::string_view domain) noexcept {
    if (domain.empty()) {
        return false;
    }
    if (serialized_origin_domain_ends_in_number(domain)) {
        return false;
    }
    return std::ranges::all_of(domain, [](char byte) noexcept {
        return is_serialized_origin_domain_byte(static_cast<unsigned char>(byte));
    });
}

[[nodiscard]] std::size_t find_serialized_origin_ipv6_compression_index(const std::array<std::uint16_t, 8>& pieces) noexcept {
    constexpr std::size_t no_compression = 8;
    std::size_t longest_index = no_compression;
    std::size_t longest_size = 1;
    std::size_t found_index = no_compression;
    std::size_t found_size = 0;

    for (std::size_t piece_index = 0; piece_index < pieces.size(); ++piece_index) {
        if (pieces[piece_index] != 0) {
            if (found_size > longest_size) {
                longest_index = found_index;
                longest_size = found_size;
            }
            found_index = no_compression;
            found_size = 0;
            continue;
        }
        if (found_index == no_compression) {
            found_index = piece_index;
        }
        ++found_size;
    }
    if (found_size > longest_size) {
        return found_index;
    }
    return longest_index;
}

[[nodiscard]] bool append_serialized_origin_ipv6_hex(std::array<char, 39>& output, std::size_t& size, std::uint16_t value) noexcept {
    bool emitted = false;
    for (int shift = 12; shift >= 0; shift -= 4) {
        const auto nibble = static_cast<unsigned>((value >> shift) & 0xFU);
        if (nibble == 0 && !emitted && shift != 0) {
            continue;
        }
        if (size == output.size()) {
            return false;
        }
        output[size++] = lower_hex_digit(static_cast<int>(nibble));
        emitted = true;
    }
    return true;
}

[[nodiscard]] bool append_serialized_origin_ipv6_byte(std::array<char, 39>& output, std::size_t& size, char byte) noexcept {
    if (size == output.size()) {
        return false;
    }
    output[size++] = byte;
    return true;
}

[[nodiscard]] bool is_canonical_serialized_origin_ipv6(std::string_view literal, const std::array<std::uint16_t, 8>& pieces) noexcept {
    std::array<char, 39> serialized{};
    std::size_t size = 0;
    const auto compression_index = find_serialized_origin_ipv6_compression_index(pieces);
    bool ignore_zero = false;

    for (std::size_t piece_index = 0; piece_index < pieces.size(); ++piece_index) {
        if (ignore_zero && pieces[piece_index] == 0) {
            continue;
        }
        if (ignore_zero) {
            ignore_zero = false;
        }
        if (compression_index == piece_index) {
            if (piece_index == 0) {
                if (!append_serialized_origin_ipv6_byte(serialized, size, ':')) {
                    return false;
                }
            }
            if (!append_serialized_origin_ipv6_byte(serialized, size, ':')) {
                return false;
            }
            ignore_zero = true;
            continue;
        }
        if (!append_serialized_origin_ipv6_hex(serialized, size, pieces[piece_index])) {
            return false;
        }
        if (piece_index != pieces.size() - 1 && !append_serialized_origin_ipv6_byte(serialized, size, ':')) {
            return false;
        }
    }

    return literal.size() == size && std::equal(serialized.begin(), serialized.begin() + static_cast<std::ptrdiff_t>(size), literal.begin());
}

// The canonical re-serialization (lowercase, no leading zeros, longest-run
// "::", no dotted IPv4) is the gate; the RFC 3986 parser only supplies pieces.
[[nodiscard]] bool is_valid_serialized_origin_ipv6(std::string_view literal) noexcept {
    const auto pieces = detail::parse_ipv6_address(literal);
    return pieces.has_value() && is_canonical_serialized_origin_ipv6(literal, *pieces);
}

[[nodiscard]] std::optional<std::uint16_t> parse_serialized_origin_port(std::string_view value) noexcept {
    // A serialized URL port is the shortest decimal form of the URL record's
    // 16-bit port. Merely accepting five digits admits values such as 99999,
    // while accepting leading zeroes admits spellings no serializer can emit.
    if (value.size() > 1 && value.front() == '0') {
        return std::nullopt;
    }
    return parse_integer<std::uint16_t>(value);
}

// Unlike serialized origins, request schemes can have mixed case (RFC 3986 §3.1).
[[nodiscard]] std::optional<std::uint16_t> known_scheme_default_port(std::string_view scheme) noexcept {
    if (http_ascii_equals_ignore_case(scheme, "http") || http_ascii_equals_ignore_case(scheme, "ws")) {
        return 80;
    }
    if (http_ascii_equals_ignore_case(scheme, "https") || http_ascii_equals_ignore_case(scheme, "wss")) {
        return 443;
    }
    if (http_ascii_equals_ignore_case(scheme, "ftp")) {
        return 21;
    }
    return std::nullopt;
}

}  // namespace

std::optional<std::uint16_t> detail::http_serialized_origin_default_port(std::string_view scheme) noexcept {
    return known_scheme_default_port(scheme);
}

std::optional<detail::http_serialized_origin> detail::parse_http_serialized_origin(std::string_view value) noexcept {
    const auto scheme_end = value.find("://");
    const auto scheme = value.substr(0, scheme_end);
    if (scheme_end == std::string_view::npos || !is_valid_serialized_origin_scheme(scheme)) {
        return std::nullopt;
    }

    const auto authority = value.substr(scheme_end + 3);
    if (authority.empty()) {
        return std::nullopt;
    }

    std::string_view domain;
    std::string_view port;
    bool has_port = false;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos || close == 1 || !is_valid_serialized_origin_ipv6(authority.substr(1, close - 1))) {
            return std::nullopt;
        }
        const auto remainder = authority.substr(close + 1);
        if (!remainder.empty()) {
            if (remainder.front() != ':') {
                return std::nullopt;
            }
            has_port = true;
            port = remainder.substr(1);
        }
    } else {
        const auto port_separator = authority.find(':');
        const auto host = authority.substr(0, port_separator);
        if (!parse_ipv4_address(host)) {
            if (!is_valid_serialized_origin_domain(host)) {
                return std::nullopt;
            }
            domain = host;
        }
        if (port_separator != std::string_view::npos) {
            has_port = true;
            port = authority.substr(port_separator + 1);
        }
    }
    std::optional<std::uint16_t> port_value;
    if (has_port) {
        port_value = parse_serialized_origin_port(port);
        if (!port_value || port_value == known_scheme_default_port(scheme)) {
            return std::nullopt;
        }
    }
    return detail::http_serialized_origin{scheme, domain, port_value};
}

bool detail::is_valid_ascii_origin(std::string_view value) noexcept {
    const auto origin = parse_http_serialized_origin(value);
    return origin && (origin->domain_.empty() || is_valid_reg_name(origin->domain_));
}

bool is_valid_http_serialized_origin(std::string_view value) noexcept {
    return detail::parse_http_serialized_origin(value).has_value();
}

namespace detail {

struct http_authority_view_access final {
    [[nodiscard]] static constexpr http_authority_view make(std::string_view host, http_host_kind host_kind, std::string_view port_text, http_authority_port_kind port_kind, std::uint16_t port = 0) noexcept {
        return http_authority_view(host, host_kind, port_text, port_kind, port);
    }
};

namespace {

struct normalized_host_unit final {
    unsigned char byte_{0};
    bool encoded_reserved_{false};
};

[[nodiscard]] bool next_normalized_host_unit(std::string_view value, std::size_t& cursor_value, normalized_host_unit& output) noexcept {
    if (cursor_value == value.size()) {
        return false;
    }

    auto byte = static_cast<unsigned char>(value[cursor_value++]);
    bool encoded_reserved = false;
    if (byte == '%') {
        if (const auto decoded = decode_percent_byte(value, cursor_value - 1)) {
            byte = *decoded;
            cursor_value += 2;
            // RFC 3986 sections 2.2, 2.3, and 6.2.2.2: percent-encoded
            // unreserved octets are equivalent to their decoded spelling,
            // but an encoded reserved octet is not equivalent to the raw
            // reserved character. Preserve that distinction while still
            // normalizing the case of the hexadecimal spelling.
            encoded_reserved = !is_uri_unreserved_byte(byte);
        }
    }
    if (!encoded_reserved) {
        byte = http_ascii_to_lower(byte);
    }
    output = normalized_host_unit{.byte_ = byte, .encoded_reserved_ = encoded_reserved};
    return true;
}

}  // namespace

void append_normalized_uri_host(std::string_view host, std::string& output) {
    if (append_ipv6_uri_host(host, output)) {
        return;
    }
    std::size_t cursor = 0;
    normalized_host_unit unit;
    while (next_normalized_host_unit(host, cursor, unit)) {
        if (unit.encoded_reserved_) {
            append_percent_byte(output, unit.byte_);
        } else {
            output.push_back(static_cast<char>(unit.byte_));
        }
    }
}

std::uint64_t http_uri_host_hash_impl(std::string_view host) noexcept {
    auto hash = fnv1a_offset_basis;
    if (host.starts_with('[')) {
        if (const auto address = parse_ipv6_address(host.substr(1, host.size() - 2))) {
            for (const auto group : *address) {
                hash = fnv1a_accumulate_byte(hash, static_cast<unsigned char>(group >> 8));
                hash = fnv1a_accumulate_byte(hash, static_cast<unsigned char>(group));
            }
            return hash;
        }
    }
    std::size_t cursor = 0;
    normalized_host_unit unit;
    while (next_normalized_host_unit(host, cursor, unit)) {
        if (unit.encoded_reserved_) {
            hash = fnv1a_accumulate_byte(hash, '%');
        }
        hash = fnv1a_accumulate_byte(hash, unit.byte_);
    }
    return hash;
}

bool http_uri_host_equals_impl(std::string_view left, std::string_view right) noexcept {
    if (http_ascii_equals_ignore_case(left, right)) {
        return true;
    }
    if (left.size() > 2 && right.size() > 2 && left.front() == '[' && right.front() == '[') {
        const auto left_address = parse_ipv6_address(left.substr(1, left.size() - 2));
        const auto right_address = parse_ipv6_address(right.substr(1, right.size() - 2));
        if (left_address || right_address) {
            return left_address && right_address && *left_address == *right_address;
        }
    }
    std::size_t left_cursor = 0;
    std::size_t right_cursor = 0;
    for (;;) {
        normalized_host_unit left_unit;
        normalized_host_unit right_unit;
        const auto has_left = next_normalized_host_unit(left, left_cursor, left_unit);
        const auto has_right = next_normalized_host_unit(right, right_cursor, right_unit);
        if (!has_left || !has_right) {
            return has_left == has_right;
        }
        if (left_unit.byte_ != right_unit.byte_ || left_unit.encoded_reserved_ != right_unit.encoded_reserved_) {
            return false;
        }
    }
}

bool is_valid_host_header(std::string_view value) noexcept {
    // RFC 9112 section 3.2 requires an empty Host field when the target URI
    // has no authority component. Keep that wire-valid state distinct from a
    // usable network authority: parse_http_authority() intentionally continues
    // to require a host.
    return value.empty() || parse_http_authority(value).has_value();
}

// Without a scheme default an omitted/empty port has no numeric value: it
// equals only another omitted/empty port, never an explicit one.
bool parsed_http_authorities_equal(const http_authority_view& left, const http_authority_view& right, std::optional<port_number> default_port) noexcept {
    if (!http_uri_host_equals_impl(left.host(), right.host())) {
        return false;
    }
    if (!default_port) {
        return left.port() == right.port();
    }
    return left.effective_port(*default_port) == right.effective_port(*default_port);
}

// Host syntax has already been checked. RFC 9114 §4.3.1 requires the same
// value; only RFC 9113 §8.3.1 compares normalized authorities.
bool valid_binary_host(http_protocol_version version, std::string_view scheme, std::optional<std::string_view> authority, std::string_view host) noexcept {
    if (host.empty()) {
        return version == http_protocol_version::http2 && !authority;
    }
    if (!authority || *authority == host) {
        return true;
    }
    if (version == http_protocol_version::http3) {
        return false;
    }
    // HTTP/2 intermediaries also normalize the default port of non-HTTP
    // schemes they recognize (RFC 9113 §8.3.1, RFC 3986 §6.2.3).
    return http_authorities_equal(*authority, host, known_scheme_default_port(scheme));
}

}  // namespace detail

bool is_valid_http_ipv4_literal(std::string_view value) noexcept {
    return detail::parse_ipv4_address(value).has_value();
}

bool is_valid_http_ipv6_literal(std::string_view value) noexcept {
    return detail::parse_ipv6_address(value).has_value();
}

std::optional<http_authority_view> parse_http_authority(borrowed_text text, http_authority_policy policy) noexcept {
    if (policy != http_authority_policy::rfc && policy != http_authority_policy::endpoint) {
        return std::nullopt;
    }
    const auto value = text.view();
    if (value.empty()) {
        return std::nullopt;
    }

    std::string_view host;
    std::string_view port_text;
    bool has_port_delimiter = false;
    if (!split_uri_host_port(value, host, port_text, has_port_delimiter) || host.empty()) {
        return std::nullopt;
    }

    http_host_kind host_kind = http_host_kind::reg_name;
    if (host.front() == '[') {
        const auto literal = host.substr(1, host.size() - 2);
        if (literal.starts_with('v') || literal.starts_with('V')) {
            if (policy == http_authority_policy::endpoint || !detail::is_valid_ipv_future(literal)) {
                return std::nullopt;
            }
            host_kind = http_host_kind::ipv_future;
        } else {
            if (!detail::parse_ipv6_address(literal)) {
                return std::nullopt;
            }
            host_kind = http_host_kind::ipv6;
        }
    } else if (detail::parse_ipv4_address(host)) {
        host_kind = http_host_kind::ipv4;
    } else if (!detail::is_valid_reg_name(host)) {
        return std::nullopt;
    }
    if (!has_port_delimiter) {
        return detail::http_authority_view_access::make(host, host_kind, port_text, http_authority_port_kind::absent);
    }
    if (port_text.empty()) {
        return policy == http_authority_policy::endpoint ? std::nullopt : std::optional(detail::http_authority_view_access::make(host, host_kind, port_text, http_authority_port_kind::empty));
    }
    const auto port = parse_integer<std::uint16_t>(port_text);
    if (!port || (policy == http_authority_policy::endpoint && (*port == 0 || (port_text.size() > 1 && port_text.front() == '0')))) {
        return std::nullopt;
    }
    return detail::http_authority_view_access::make(host, host_kind, port_text, http_authority_port_kind::value, *port);
}

std::optional<std::string_view> parse_http_authority_host(borrowed_text value) noexcept {
    if (value.empty()) {
        return value.view();
    }
    const auto authority = parse_http_authority(value);
    if (!authority) {
        return std::nullopt;
    }
    return authority->host();
}

bool http_authorities_equal(borrowed_text left, borrowed_text right, std::optional<port_number> default_port) noexcept {
    const auto left_parts = parse_http_authority(left);
    const auto right_parts = parse_http_authority(right);
    return left_parts && right_parts && detail::parsed_http_authorities_equal(*left_parts, *right_parts, default_port);
}

http_origin_view::http_origin_view(http_scheme scheme, http_origin_options options) :
    host_(options.host_.view()),
    scheme_(scheme) {
    if (scheme != http_scheme::http && scheme != http_scheme::https) {
        throw std::invalid_argument("invalid HTTP origin scheme");
    }
    if (host_.empty()) {
        throw std::invalid_argument("HTTP origin host must not be empty");
    }
    if (!detail::is_valid_http_host(host_)) {
        throw std::invalid_argument("HTTP origin host is invalid");
    }
    port_ = options.port_.has_value() ? *options.port_ : port_number(detail::http_scheme_default_port(scheme));
}

std::optional<http_origin_view> http_origin_view::try_parse(borrowed_text text) noexcept {
    const auto value = text.view();
    const auto scheme_end = value.find("://");
    if (scheme_end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto scheme_text = value.substr(0, scheme_end);
    http_scheme scheme = http_scheme::http;
    if (http_ascii_equals_ignore_case(scheme_text, "http")) {
        scheme = http_scheme::http;
    } else if (http_ascii_equals_ignore_case(scheme_text, "https")) {
        scheme = http_scheme::https;
    } else {
        return std::nullopt;
    }
    const auto authority_text = value.substr(scheme_end + 3);
    const auto authority = parse_http_authority(authority_text);
    if (!authority.has_value()) {
        return std::nullopt;
    }
    const auto resolved_port = authority->effective_port(port_number(detail::http_scheme_default_port(scheme)));
    return http_origin_view(scheme, authority->host(), resolved_port);
}

http_origin_view::http_origin_view(borrowed_text value) {
    const auto parsed = try_parse(value);
    if (!parsed.has_value()) {
        throw std::invalid_argument("invalid HTTP origin");
    }
    *this = *parsed;
}

bool operator==(const http_origin_view& left, const http_origin_view& right) noexcept {
    return left.scheme_ == right.scheme_ && left.port_ == right.port_ && http_uri_host_equals(left.host_, right.host_);
}

bool http_uri_host_equals(std::string_view left, std::string_view right) noexcept {
    return detail::http_uri_host_equals_impl(left, right);
}

std::uint64_t http_uri_host_hash(std::string_view host) noexcept {
    return detail::http_uri_host_hash_impl(host);
}

std::string format_http_origin_authority(const http_origin_view& origin) {
    const auto host = origin.host();
    const auto port = origin.port().value();
    if (port == detail::http_scheme_default_port(origin.scheme())) {
        return std::string(host);
    }

    std::array<char, max_decimal_size> port_buffer;
    const auto digits = format_decimal(port_buffer, port);
    std::string authority;
    authority.reserve(host.size() + 1 + digits.size());
    authority.append(host);
    authority.push_back(':');
    authority.append(digits);
    return authority;
}

std::string format_http_origin(const http_origin_view& origin) {
    const std::string_view prefix = origin.scheme() == http_scheme::https ? "https://" : "http://";
    const auto port = origin.port().value();
    const bool include_port = port != detail::http_scheme_default_port(origin.scheme());
    std::string result;
    result.reserve(prefix.size() + origin.host().size() + (include_port ? 1 + decimal_size(port) : 0));
    result.append(prefix);
    detail::append_normalized_uri_host(origin.host(), result);
    if (include_port) {
        result.push_back(':');
        append_decimal(result, port);
    }
    return result;
}

}  // namespace ruvia
