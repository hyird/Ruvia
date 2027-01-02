#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_uri.h"
#include "ruvia/ip_address.h"

namespace ruvia {
class http_authority_view;
class http_quoted_string_cursor;
}  // namespace ruvia

// RFC 3986 syntax and the HTTP rules built directly on it: URI components,
// IPv4 / IPv6 / IPvFuture literals, reg-names, schemes, authorities, the four
// request-target forms, Host field syntax and authority/Host agreement.
namespace ruvia::detail {

[[nodiscard]] inline bool is_decimal_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] inline constexpr bool is_uri_lower_alpha(unsigned char byte) noexcept {
    return byte >= 'a' && byte <= 'z';
}

[[nodiscard]] inline constexpr bool is_uri_alpha(unsigned char byte) noexcept {
    return is_uri_lower_alpha(byte) || (byte >= 'A' && byte <= 'Z');
}

// RFC 3986 literal bytes shared by validation and percent encoding.
// Percent triplets and position-dependent delimiters are handled separately.
inline constexpr std::uint8_t uri_mask_unreserved = 1U << 0;
inline constexpr std::uint8_t uri_mask_reg_name = 1U << 1;
extern const std::array<std::uint8_t, 256> uri_component_mask_table;

[[nodiscard]] constexpr bool is_valid_http_request_target_policy(http_request_target_policy policy) noexcept {
    switch (policy) {
        case http_request_target_policy::strict_rfc3986:
        case http_request_target_policy::proxy_preserve_utf8:
            return true;
    }
    return false;
}

enum class uri_path_kind : std::uint8_t { origin_form,
    component,
    redirect };

// Both slices borrow the original target. Keep '?' to distinguish an empty
// query from an absent one when merging a URI-reference (RFC 3986 §5.2).
struct uri_path_query final {
    std::string_view path_;
    std::string_view query_suffix_{};

    [[nodiscard]] std::optional<std::string_view> query() const noexcept {
        return query_suffix_.empty() ? std::nullopt : std::optional(query_suffix_.substr(1));
    }
};

// Only origin-form requires '/'. A URI-reference can contain %00 before
// resolution; a client validates the resulting origin-form path afterwards.
[[nodiscard]] std::optional<uri_path_query> parse_uri_path_query(borrowed_text target, uri_path_kind kind, http_request_target_policy policy) noexcept;
// Append '/' and remove dot segments from the merged path. Both inputs
// exclude the initial slash; a nonempty base directory ends in '/'.
void append_normalized_uri_path(std::string& output, std::string_view directory, std::string_view path, std::size_t suffix_size);
// The enclosing target has already established a valid policy.
[[nodiscard]] bool is_valid_uri_query_or_fragment(std::string_view value, http_request_target_policy policy) noexcept;

// Address octets/groups in wire order; no allocation or platform IP parser.
// IPv6 and IPvFuture literals are supplied without surrounding brackets.
[[nodiscard]] std::optional<std::array<std::uint8_t, 4>> parse_ipv4_address(std::string_view value) noexcept;
// RFC 3986 §3.2.2: an IPv4 spelling takes precedence over reg-name.
// The caller has removed any candidate DNS root dot.
[[nodiscard]] inline bool is_dns_host_name(std::string_view name) noexcept {
    return is_valid_dns_domain_name(name) && !parse_ipv4_address(name);
}
[[nodiscard]] std::optional<std::array<std::uint16_t, 8>> parse_ipv6_address(std::string_view literal) noexcept;
inline constexpr std::size_t ipv6_hex_capacity = 8 * 4 + 7;
[[nodiscard]] std::size_t format_ipv6_hex(const std::array<std::uint16_t, 8>& groups, std::span<char, ipv6_hex_capacity> output) noexcept;
[[nodiscard]] bool is_valid_ipv_future(std::string_view literal) noexcept;
// After the opening '[', consume a quoted IP-literal through its closing ']'.
[[nodiscard]] bool consume_quoted_ip_literal(http_quoted_string_cursor& cursor) noexcept;
[[nodiscard]] bool is_valid_reg_name(std::string_view value) noexcept;

// RFC 3986 scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ).
[[nodiscard]] inline bool is_uri_scheme_tail(char c) noexcept {
    return is_uri_alpha(static_cast<unsigned char>(c)) || is_decimal_digit(c) || c == '+' || c == '-' || c == '.';
}

[[nodiscard]] bool is_valid_uri_scheme(std::string_view value) noexcept;

[[nodiscard]] constexpr bool is_http_request_scheme(std::string_view scheme) noexcept {
    return http_ascii_equals_ignore_case(scheme, "http") || http_ascii_equals_ignore_case(scheme, "https");
}

[[nodiscard]] constexpr bool is_websocket_uri_scheme(std::string_view scheme) noexcept {
    return http_ascii_equals_ignore_case(scheme, "ws") || http_ascii_equals_ignore_case(scheme, "wss");
}

// RFC 9110 §4.2 and RFC 6455 §3: a nonempty host, with no userinfo.
[[nodiscard]] constexpr bool requires_http_authority(std::string_view scheme) noexcept {
    return is_http_request_scheme(scheme) || is_websocket_uri_scheme(scheme);
}

// FTP also requires a host, but permits userinfo (RFC 1738 §§3.2, 5).
[[nodiscard]] constexpr bool requires_host_authority(std::string_view scheme) noexcept {
    return requires_http_authority(scheme) || http_ascii_equals_ignore_case(scheme, "ftp");
}

// RFC 8441 §4 / RFC 9220 §3: WebSocket extended CONNECT uses the
// corresponding HTTP(S) scheme, not the ws(s) URI scheme.
[[nodiscard]] constexpr bool is_valid_extended_connect_scheme(std::string_view protocol, std::string_view scheme) noexcept {
    return http_canonical_extended_connect_protocol(protocol) != "websocket" || is_http_request_scheme(scheme);
}

[[nodiscard]] constexpr std::uint16_t http_scheme_default_port(http_scheme scheme) noexcept {
    return scheme == http_scheme::https ? std::uint16_t{443} : std::uint16_t{80};
}

// An unknown or absent scheme never makes an explicit port equivalent to omission.
[[nodiscard]] std::optional<std::uint16_t> known_scheme_default_port(std::string_view scheme) noexcept;
// RFC 3986 §3.2: host [ ":" port ] syntax, independent of a transport's
// numeric port range. The scheme determines whether a host is required.
[[nodiscard]] bool is_valid_uri_host_port(std::string_view value, bool require_host) noexcept;
// An omitted scheme inherits HTTP(S) for a network-path reference.
[[nodiscard]] bool is_valid_uri_authority_for_scheme(std::string_view scheme, std::string_view value) noexcept;

// RFC 3986 §4.1. The enclosing field decides whether a fragment is legal
// and validates authority with the explicit or inherited scheme's rules.
struct uri_reference final {
    std::string_view scheme_;
    std::optional<std::string_view> authority_;
    uri_path_query target_;
    bool has_fragment_;
};

[[nodiscard]] std::optional<uri_reference> parse_uri_reference(borrowed_text input, http_request_target_policy policy) noexcept;
// Network-path references inherit HTTP(S). Known schemes can further
// restrict the authority and fragment syntax (RFC 3986 §3.1).
[[nodiscard]] bool is_valid_uri_reference_for_scheme(const uri_reference& ref) noexcept;

// Decode only unreserved escapes, preserving case and all other bytes. The
// output may start at host.data(); nullopt means the buffer was too small.
[[nodiscard]] std::optional<std::size_t> decode_uri_host_unreserved(std::string_view host, std::span<char> output) noexcept;

// Fold case and unreserved escapes in a validated URI host (RFC 3986 §3.2.2).
void append_normalized_uri_host(std::string_view host, std::string& output);

struct http_serialized_origin final {
    std::string_view scheme_;
    // Empty for IP literals. Suffix matching is only defined for domains.
    std::string_view domain_;
    std::optional<std::uint16_t> port_;

    [[nodiscard]] std::optional<std::uint16_t> effective_port() const noexcept;

    [[nodiscard]] bool has_uri_host() const noexcept {
        return domain_.empty() || is_valid_reg_name(domain_);
    }
};

// The component views borrow the original serialized origin.
[[nodiscard]] std::optional<http_serialized_origin> parse_http_serialized_origin(std::string_view value) noexcept;
// RFC 6454 §§6.2, 7.1 also requires RFC 3986 host syntax.
[[nodiscard]] bool is_valid_ascii_origin(std::string_view value) noexcept;

// Asterisk-form is only valid for OPTIONS.
[[nodiscard]] bool is_valid_origin_or_asterisk_form_target(http_known_method method, std::string_view target, http_request_target_policy policy = http_request_target_policy::strict_rfc3986) noexcept;
// Validates non-empty path[?query] component bytes without requiring a leading
// '/' (used when decoding binary :path before :scheme is known).
[[nodiscard]] bool is_valid_binary_request_path_components(std::string_view target, http_request_target_policy policy = http_request_target_policy::strict_rfc3986) noexcept;

// Host field syntax. An empty field is valid when the target URI has no
// authority (RFC 9112 section 3.2); callers that require a usable HTTP origin
// must additionally require a non-empty value.
[[nodiscard]] bool is_valid_host_header(std::string_view value) noexcept;
// RFC 3986 `host` / HTTP `uri-host`, without a port. IP literals use their
// standard bracketed form; IPv6 zone identifiers are not URI syntax (RFC 9844
// reverted RFC 6874), while IPvFuture remains valid.
[[nodiscard]] bool is_valid_http_host(std::string_view value) noexcept;
[[nodiscard]] bool parse_request_target(http_known_method method, borrowed_text target, http_request_target_view& output, http_request_target_policy policy = http_request_target_policy::strict_rfc3986) noexcept;
[[nodiscard]] bool parsed_http_authorities_equal(const http_authority_view& left, const http_authority_view& right, std::optional<port_number> default_port) noexcept;
[[nodiscard]] bool valid_binary_host(http_protocol_version version, std::string_view scheme, std::optional<std::string_view> authority, std::string_view host) noexcept;

}  // namespace ruvia::detail
