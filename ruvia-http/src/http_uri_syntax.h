#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_uri.h"
#include "ruvia/ip_address.h"

namespace ruvia {
class http_authority_view;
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

// Literal pchar bytes. The caller validates percent-encoded triplets separately.
[[nodiscard]] bool is_valid_uri_userinfo(std::string_view value) noexcept;
[[nodiscard]] bool is_valid_uri_port(std::string_view value) noexcept;
[[nodiscard]] bool is_uri_pchar(unsigned char byte) noexcept;

[[nodiscard]] constexpr bool is_valid_http_request_target_policy(http_request_target_policy policy) noexcept {
    switch (policy) {
        case http_request_target_policy::strict_rfc3986:
        case http_request_target_policy::proxy_preserve_utf8:
            return true;
    }
    return false;
}

enum class uri_component_kind : std::uint8_t { path,
    query_or_fragment };
enum class uri_encoded_nul : std::uint8_t { allow,
    reject };

// Validate a percent-encoded component: unreserved / sub-delims / pct-encoded,
// plus ':' and '@', with '/' and '?' admitted only where the component allows them.
// Under proxy_preserve_utf8, visible ASCII (excluding '#', '\\', disallowed
// delimiters) and well-formed UTF-8 sequences are also admitted.
[[nodiscard]] bool is_valid_uri_component(std::string_view value, uri_component_kind kind, uri_encoded_nul encoded_nul, http_request_target_policy target_policy) noexcept;

// Address octets/groups in wire order; no allocation or platform IP parser.
// IPv6 and IPvFuture literals are supplied without surrounding brackets.
[[nodiscard]] std::optional<std::array<std::uint8_t, 4>> parse_ipv4_address(std::string_view value) noexcept;
[[nodiscard]] std::optional<std::array<std::uint16_t, 8>> parse_ipv6_address(std::string_view literal) noexcept;
[[nodiscard]] bool is_valid_ipv_future(std::string_view literal) noexcept;
[[nodiscard]] bool is_valid_reg_name(std::string_view value) noexcept;

// Validates the byte repertoire shared by the four HTTP request-target forms.
// Component-specific rules (for example, '[' and ']' being legal only in an
// IP-literal authority) are applied by parse_request_target /
// is_valid_http_origin_form_target.
[[nodiscard]] bool is_valid_request_target_bytes(std::string_view target) noexcept;

// RFC 3986 scheme = ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ).
[[nodiscard]] bool is_valid_uri_scheme(std::string_view value) noexcept;

[[nodiscard]] constexpr std::uint16_t http_scheme_default_port(http_scheme scheme) noexcept {
    return scheme == http_scheme::https ? std::uint16_t{443} : std::uint16_t{80};
}

[[nodiscard]] std::uint16_t http_uri_scheme_default_port(std::string_view scheme) noexcept;
[[nodiscard]] bool is_valid_uri_authority(std::string_view value) noexcept;

struct http_serialized_origin final {
    std::string_view scheme_;
    // Empty for IP literals. Suffix matching is only defined for domains.
    std::string_view domain_;
    std::optional<std::uint16_t> port_;
};

// The component views borrow the original serialized origin.
[[nodiscard]] std::optional<http_serialized_origin> parse_http_serialized_origin(std::string_view value) noexcept;

// Strict origin-form starts with '/'. Asterisk-form is a separate target form
// and is exposed explicitly so callers cannot lose its OPTIONS-only contract.
[[nodiscard]] bool split_origin_form_target(borrowed_text target, std::string_view& path, std::string_view& query, http_request_target_policy policy) noexcept;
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
[[nodiscard]] bool http_uri_host_equals(std::string_view left, std::string_view right) noexcept;
[[nodiscard]] bool parse_request_target(http_known_method method, borrowed_text target, http_request_target_view& output, http_request_target_policy policy = http_request_target_policy::strict_rfc3986) noexcept;
[[nodiscard]] bool parsed_http_authorities_equal(const http_authority_view& left, const http_authority_view& right, std::optional<port_number> default_port) noexcept;
[[nodiscard]] bool authority_matches_host(std::string_view authority, std::string_view host, std::uint16_t default_port) noexcept;

}  // namespace ruvia::detail
