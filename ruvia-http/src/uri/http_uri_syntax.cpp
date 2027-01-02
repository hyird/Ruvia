#include "uri/http_uri_syntax.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/uri_syntax.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/url_encoding.h"
#include "ruvia/utf8.h"

namespace ruvia::detail {

namespace {

inline constexpr std::uint8_t uri_mask_strict_path = 1U << 2;
inline constexpr std::uint8_t uri_mask_strict_query_or_fragment = 1U << 3;
inline constexpr std::uint8_t uri_mask_proxy_path = 1U << 4;
inline constexpr std::uint8_t uri_mask_proxy_query_or_fragment = 1U << 5;
inline constexpr std::uint8_t uri_mask_userinfo = 1U << 6;

}  // namespace

constexpr std::array<std::uint8_t, 256> uri_component_mask_table = [] {
    constexpr std::string_view sub_delimiters = "!$&'()*+,;=";
    std::array<std::uint8_t, 256> table{};
    for (std::size_t value = 0; value < table.size(); ++value) {
        const auto byte = static_cast<unsigned char>(value);
        auto& bits = table[value];
        if (is_uri_unreserved_byte(byte)) {
            bits |= uri_mask_unreserved | uri_mask_reg_name;
        } else if (sub_delimiters.find(static_cast<char>(byte)) != std::string_view::npos) {
            bits |= uri_mask_reg_name;
        }
        if ((bits & uri_mask_reg_name) != 0 || byte == ':') {
            bits |= uri_mask_userinfo;
        }
        if ((bits & uri_mask_userinfo) != 0 || byte == '@' || byte == '/') {
            bits |= uri_mask_strict_path | uri_mask_strict_query_or_fragment;
        } else if (byte == '?') {
            bits |= uri_mask_strict_query_or_fragment;
        }
        if (byte > 0x20 && byte < 0x7f && byte != '%' && byte != '#' && byte != '\\') {
            bits |= uri_mask_proxy_query_or_fragment;
            if (byte != '?') {
                bits |= uri_mask_proxy_path;
            }
        }
    }
    return table;
}();

namespace {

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

enum class encoded_nul : std::uint8_t { allow,
    reject };

// Stop at the first byte outside the component grammar. The caller decides
// whether that byte is a delimiter; a bad escape stops at '%' itself.
[[nodiscard]] std::size_t scan_uri_component(std::string_view value, std::uint8_t mask, encoded_nul nul = encoded_nul::allow) noexcept {
    const auto bits = [value](std::size_t i) noexcept {
        return uri_component_mask_table[static_cast<unsigned char>(value[i])];
    };
    std::size_t i = 0;
    while (i < value.size()) {
        const auto byte = static_cast<unsigned char>(value[i]);
        if ((uri_component_mask_table[byte] & mask) != 0) {
            ++i;
            if (value.size() - i < 8 || (bits(i) & mask) == 0) {
                continue;
            }
            while (value.size() - i >= 8 && (bits(i) & bits(i + 1) & bits(i + 2) & bits(i + 3) & bits(i + 4) & bits(i + 5) & bits(i + 6) & bits(i + 7) & mask) != 0) {
                i += 8;
            }
            while (i < value.size() && (bits(i) & mask) != 0) {
                ++i;
            }
        } else if (byte == '%') {
            do {
                const auto decoded = decode_percent_byte(value, i);
                if (!decoded || (nul == encoded_nul::reject && *decoded == 0)) {
                    return i;
                }
                i += 3;
            } while (i < value.size() && value[i] == '%');
        } else if (byte >= 0x80 && (mask & (uri_mask_proxy_path | uri_mask_proxy_query_or_fragment)) != 0) {
            do {
                const auto sequence = scan_utf8_sequence(value, i);
                if (!sequence.well_formed_) {
                    return i;
                }
                i += sequence.length_;
            } while (i < value.size() && static_cast<unsigned char>(value[i]) >= 0x80);
        } else {
            break;
        }
    }
    return i;
}

}  // namespace

}  // namespace ruvia::detail

namespace ruvia {

bool split_uri_host_port(borrowed_text value_text, std::string_view& host, std::string_view& port, bool& has_port) noexcept {
    const auto value = value_text.view();
    std::size_t end = 0;
    if (value.starts_with('[')) {
        const auto close = value.find_first_of("[]", 1);
        if (close == std::string_view::npos || value[close] != ']') {
            return false;
        }
        end = close + 1;
    } else {
        end = value.find_first_of(":[]");
    }
    port = {};
    host = value.substr(0, end);
    has_port = host.size() != value.size();
    if (!has_port) {
        return true;
    }
    port = value.substr(end + 1);
    return value[end] == ':' && port.find_first_of(":[]") == std::string_view::npos;
}

}  // namespace ruvia

namespace ruvia::detail {

bool is_valid_uri_query_or_fragment(std::string_view value, http_request_target_policy policy) noexcept {
    const auto mask = policy == http_request_target_policy::strict_rfc3986 ? uri_mask_strict_query_or_fragment : uri_mask_proxy_query_or_fragment;
    return scan_uri_component(value, mask) == value.size();
}

std::optional<uri_path_query> parse_uri_path_query(borrowed_text target, uri_path_kind kind, http_request_target_policy policy) noexcept {
    const auto value = target.view();
    if (!is_valid_http_request_target_policy(policy) || (kind == uri_path_kind::origin_form && !value.starts_with('/'))) {
        return std::nullopt;
    }
    const auto mask = policy == http_request_target_policy::strict_rfc3986 ? uri_mask_strict_path : uri_mask_proxy_path;
    const auto end = scan_uri_component(value, mask, kind == uri_path_kind::redirect ? encoded_nul::allow : encoded_nul::reject);
    const auto suffix = value.substr(end);
    if (!suffix.empty() && (suffix.front() != '?' || !is_valid_uri_query_or_fragment(suffix.substr(1), policy))) {
        return std::nullopt;
    }
    return uri_path_query{value.substr(0, end), suffix};
}

// RFC 3986 §5.2.4. Keep the last contiguous run borrowed until another
// survives. A chain of ".." can then drop a whole directory before we copy it.
// Runs exclude the initial '/' and end in '/', including empty segments.
void append_normalized_uri_path(std::string& output, std::string_view directory, std::string_view path, std::size_t suffix_size) {
    output.push_back('/');
    const auto root_size = output.size();
    std::string_view pending;
    const auto keep = [&](std::string_view run) {
        if (!run.empty()) {
            // Reserve the merge bound only if discontiguous runs already
            // require heap storage. Otherwise wait for the exact final size.
            if (pending.size() > output.capacity() - output.size()) {
                output.reserve(root_size + directory.size() + path.size() + suffix_size);
            }
            output.append(pending);
            pending = run;
        }
    };
    const auto consume = [&](std::string_view input) {
        std::size_t offset = 0;
        while (offset < input.size()) {
            const auto dot = input.find('.', offset);
            if (dot == std::string_view::npos) {
                break;
            }
            const bool parent = input.substr(dot).starts_with("..");
            const auto end = dot + (parent ? 2U : 1U);
            if ((dot != 0 && input[dot - 1] != '/') || (end != input.size() && input[end] != '/')) {
                offset = end;
                continue;
            }
            auto run = input.substr(0, dot);
            if (parent) {
                auto& last = run.empty() ? pending : run;
                if (!last.empty()) {
                    const auto slash = last.substr(0, last.size() - 1).rfind('/');
                    last = slash == std::string_view::npos ? std::string_view{} : last.substr(0, slash + 1);
                } else if (output.size() > root_size) {
                    output.resize(output.rfind('/', output.size() - 2) + 1);
                }
            }
            keep(run);
            input.remove_prefix(end == input.size() ? end : end + 1);
            offset = 0;
        }
        return input;
    };
    keep(consume(directory));
    const auto tail = consume(path);
    output.reserve(output.size() + pending.size() + tail.size() + suffix_size);
    output.append(pending).append(tail);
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

namespace {

// RFC 3986 §3.2.2: neither the version nor the address of an IPvFuture
// literal has a length bound. Consume decoded bytes without a scratch copy.
template <typename next_type>
[[nodiscard]] bool valid_ipv_future_suffix(next_type next) noexcept {
    unsigned char byte = 0;
    if (!next(byte) || decode_hex_nibble(static_cast<char>(byte)) < 0) {
        return false;
    }
    do {
        if (!next(byte)) {
            return false;
        }
    } while (decode_hex_nibble(static_cast<char>(byte)) >= 0);
    if (byte != '.' || !next(byte)) {
        return false;
    }
    do {
        if ((uri_component_mask_table[byte] & uri_mask_userinfo) == 0) {
            return false;
        }
    } while (next(byte));
    return true;
}

}  // namespace

bool is_valid_ipv_future(std::string_view literal) noexcept {
    if (!literal.starts_with('v') && !literal.starts_with('V')) {
        return false;
    }
    literal.remove_prefix(1);
    return valid_ipv_future_suffix([&literal](unsigned char& byte) noexcept {
        if (literal.empty()) {
            return false;
        }
        byte = static_cast<unsigned char>(literal.front());
        literal.remove_prefix(1);
        return true;
    });
}

bool consume_quoted_ip_literal(http_quoted_string_cursor& cursor) noexcept {
    unsigned char first = 0;
    if (!cursor.next(first)) {
        return false;
    }
    if (first == 'v' || first == 'V') {
        bool closed = false;
        return valid_ipv_future_suffix([&](unsigned char& byte) noexcept {
            if (!cursor.next(byte)) {
                return false;
            }
            closed = byte == ']';
            return !closed;
        }) &&
            closed;
    }
    // Six h16 groups with colons followed by a dotted IPv4 address.
    std::array<char, 6 * 5 + 15> literal;
    std::size_t size = 0;
    auto byte = first;
    while (byte != ']') {
        if (size == literal.size()) {
            return false;
        }
        literal[size++] = static_cast<char>(byte);
        if (!cursor.next(byte)) {
            return false;
        }
    }
    return parse_ipv6_address({literal.data(), size}).has_value();
}

[[nodiscard]] bool is_valid_reg_name(std::string_view value) noexcept {
    return !value.empty() && scan_uri_component(value, uri_mask_reg_name) == value.size();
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

std::optional<uri_reference> parse_uri_reference(borrowed_text input, http_request_target_policy policy) noexcept {
    auto value = input.view();
    const auto hash = value.find('#');
    if (hash != std::string_view::npos) {
        if (!is_valid_uri_query_or_fragment(value.substr(hash + 1), policy)) {
            return std::nullopt;
        }
        value = value.substr(0, hash);
    }
    std::string_view scheme;
    const auto delimiter = value.find_first_of(":/?");
    if (delimiter != std::string_view::npos && value[delimiter] == ':') {
        scheme = value.substr(0, delimiter);
        if (!is_valid_uri_scheme(scheme)) {
            return std::nullopt;
        }
        value.remove_prefix(delimiter + 1);
    }
    std::optional<std::string_view> authority;
    if (value.starts_with("//")) {
        value.remove_prefix(2);
        authority = value.substr(0, value.find_first_of("/?"));
        value.remove_prefix(authority->size());
    }
    const auto target = parse_uri_path_query(value, uri_path_kind::redirect, policy);
    if (!target) {
        return std::nullopt;
    }
    return uri_reference{scheme, authority, *target, hash != std::string_view::npos};
}

bool is_valid_uri_reference_for_scheme(const uri_reference& ref) noexcept {
    // RFC 6455 §3 forbids even an empty fragment on a WebSocket URI.
    if (ref.has_fragment_ && is_websocket_uri_scheme(ref.scheme_)) {
        return false;
    }
    if (http_ascii_equals_ignore_case(ref.scheme_, "file")) {
        // RFC 8089 §2: optional host only, path-absolute, no query.
        // A fragment belongs to the reference, not the file URI.
        const auto path = ref.target_.path_;
        return path.starts_with('/') && !path.starts_with("//") && ref.target_.query_suffix_.empty() &&
            (!ref.authority_ || ref.authority_->empty() || is_valid_http_host(*ref.authority_));
    }
    return ref.authority_ ? is_valid_uri_authority_for_scheme(ref.scheme_, *ref.authority_) : !requires_host_authority(ref.scheme_);
}

namespace {

[[nodiscard]] bool is_valid_generic_authority(std::string_view value, bool require_host) noexcept {
    auto host_and_port = value;
    if (const auto delimiter = value.find('@'); delimiter != std::string_view::npos) {
        if (scan_uri_component(value.substr(0, delimiter), uri_mask_userinfo) != delimiter) {
            return false;
        }
        host_and_port = value.substr(delimiter + 1);
    }
    return is_valid_uri_host_port(host_and_port, require_host);
}

}  // namespace

bool is_valid_uri(std::string_view value) noexcept {
    const auto ref = parse_uri_reference(value, http_request_target_policy::strict_rfc3986);
    return ref && !ref->scheme_.empty() && (!ref->authority_ || is_valid_generic_authority(*ref->authority_, false));
}

bool is_valid_uri_authority_for_scheme(std::string_view scheme, std::string_view value) noexcept {
    if (scheme.empty() || requires_http_authority(scheme)) {
        return parse_http_authority(value).has_value();
    }
    return is_valid_generic_authority(value, requires_host_authority(scheme));
}

bool is_valid_uri_host_port(std::string_view value, bool require_host) noexcept {
    std::string_view host;
    std::string_view port;
    bool has_port = false;
    if (!split_uri_host_port(value, host, port, has_port)) {
        return false;
    }
    return (host.empty() ? !require_host : is_valid_http_host(host)) && (!has_port || std::ranges::all_of(port, is_decimal_digit));
}

std::optional<std::size_t> decode_uri_host_unreserved(std::string_view host, std::span<char> output) noexcept {
    // RFC 3986 §§2.2–2.3: a reserved octet and its escape are distinct.
    std::size_t size = 0;
    for (std::size_t i = 0; i < host.size();) {
        if (size == output.size()) {
            return std::nullopt;
        }
        if (host[i] == '%') {
            if (const auto byte = decode_percent_byte(host, i); byte && is_uri_unreserved_byte(*byte)) {
                output[size++] = static_cast<char>(*byte);
                i += 3;
                continue;
            }
        }
        output[size++] = host[i++];
    }
    return size;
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
    return is_valid_reg_name(value);
}

bool is_valid_uri_scheme(std::string_view value) noexcept {
    if (value.empty() || !is_uri_alpha(static_cast<unsigned char>(value.front()))) {
        return false;
    }
    for (const auto c : value.substr(1)) {
        if (!is_uri_scheme_tail(c)) {
            return false;
        }
    }
    return true;
}

std::optional<std::uint16_t> known_scheme_default_port(std::string_view scheme) noexcept {
    if (http_ascii_equals_ignore_case(scheme, "http") || http_ascii_equals_ignore_case(scheme, "ws")) {
        return http_scheme_default_port(http_scheme::http);
    }
    if (http_ascii_equals_ignore_case(scheme, "https") || http_ascii_equals_ignore_case(scheme, "wss")) {
        return http_scheme_default_port(http_scheme::https);
    }
    if (http_ascii_equals_ignore_case(scheme, "ftp")) {
        return 21;
    }
    return std::nullopt;
}

}  // namespace ruvia::detail

namespace ruvia {

std::optional<http_url_view> parse_http_url(borrowed_text input, http_url_parse_options options) noexcept {
    const auto value = input.view();
    const auto scheme_end = value.find(':');
    if (scheme_end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto scheme = value.substr(0, scheme_end);
    const bool is_http_scheme = detail::is_http_request_scheme(scheme);
    if (!is_http_scheme && !detail::is_websocket_uri_scheme(scheme)) {
        return std::nullopt;
    }
    const auto rest = value.substr(scheme_end + 1);
    if (!rest.starts_with("//")) {
        return std::nullopt;
    }
    const auto address = rest.substr(2);
    const auto authority_text = address.substr(0, address.find_first_of("/?#"));
    const auto authority = parse_http_authority(authority_text, options.authority_policy_);
    if (!authority) {
        return std::nullopt;
    }
    const auto tail = address.substr(authority_text.size());
    const auto hash = tail.find('#');
    // RFC 6455 §3 forbids even an empty fragment in a WebSocket URI.
    if (!is_http_scheme && hash != std::string_view::npos) {
        return std::nullopt;
    }
    const auto target = tail.substr(0, hash);
    const auto parts = detail::parse_uri_path_query(target, detail::uri_path_kind::component, options.request_target_policy_);
    if (!parts) {
        return std::nullopt;
    }
    std::optional<std::string_view> fragment;
    if (hash != std::string_view::npos) {
        fragment = tail.substr(hash + 1);
        if (!detail::is_valid_uri_query_or_fragment(*fragment, options.request_target_policy_)) {
            return std::nullopt;
        }
    }
    return http_url_view(scheme, authority_text, *authority, parts->path_, parts->query(), fragment, target);
}

std::optional<http_url_view> parse_http_url(borrowed_text input, http_authority_policy policy) noexcept {
    return parse_http_url(input, http_url_parse_options{.authority_policy_ = policy});
}

std::optional<std::string> normalize_http_url(std::string_view value, http_url_normalize_options options, http_url_parse_options parse_options) {
    const auto parsed = parse_http_url(value, parse_options);
    if (!parsed) {
        return std::nullopt;
    }
    const auto scheme = http_ascii_lowercase(parsed->scheme());

    std::string result;
    result.reserve(value.size() + 2U);
    result.append(scheme);
    result.append("://");
    const auto host_begin = result.size();
    detail::append_normalized_uri_host(parsed->authority().host(), result);
    if (options.strip_trailing_host_dot_ && result.back() == '.') {
        const auto name = std::string_view(result).substr(host_begin, result.size() - host_begin - 1);
        if (name.empty()) {
            return std::nullopt;
        }
        // A dot in a non-DNS reg-name is data, not a root label.
        if (detail::is_dns_host_name(name)) {
            result.pop_back();
        }
    }
    if (const auto port = parsed->authority().port(); port && (!options.strip_default_port_ || port->value() != detail::known_scheme_default_port(scheme))) {
        result.push_back(':');
        append_decimal(result, port->value());
    }
    detail::append_normalized_uri_path(result, {}, parsed->path().substr(1), 0);
    if (const auto query = parsed->query()) {
        result.push_back('?');
        result.append(*query);
    }
    if (options.preserve_fragment_) {
        if (const auto fragment = parsed->fragment()) {
            result.push_back('#');
            result.append(*fragment);
        }
    }
    return result;
}

}  // namespace ruvia
