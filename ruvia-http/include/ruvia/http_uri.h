#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_authority.h"

namespace ruvia {

// Policy for validating path, query and fragment components of HTTP request
// targets, URLs and redirect locations. Authority, scheme and CONNECT targets
// always follow strict RFC 3986 / RFC 9110 syntax.
enum class http_request_target_policy : std::uint8_t {
    strict_rfc3986,
    // Reverse-proxy compatibility: preserves visible ASCII and well-formed
    // UTF-8 sequences while still rejecting control bytes, whitespace, '#',
    // '\\', invalid percent-escapes and encoded NUL in paths.
    proxy_preserve_utf8,
};

struct http_url_parse_options final {
    http_authority_policy authority_policy_{http_authority_policy::rfc};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
};

// ASCII LDH labels, 1..63 bytes each, total at most 253 bytes. No trailing
// root dot, empty label, Unicode, percent escapes or leading/trailing hyphen.
// IDNA conversion and public-suffix policy belong to the caller.
[[nodiscard]] bool is_valid_dns_domain_name(std::string_view name) noexcept;

// Proper subdomain at a label boundary, ASCII case-insensitive. Inputs are
// already validated DNS names; equality is not a proper subdomain.
[[nodiscard]] constexpr bool is_dns_subdomain_of(std::string_view host, std::string_view domain) noexcept {
    if (host.size() <= domain.size()) {
        return false;
    }
    const auto suffix_offset = host.size() - domain.size();
    return host[suffix_offset - 1] == '.' && http_ascii_equals_ignore_case(host.substr(suffix_offset), domain);
}

// Split RFC 3986 host [ ":" port ], preserving IP-literal brackets. This only
// checks delimiters, not host/port syntax. Rejects unbalanced brackets, bytes
// after ']' other than ':', and colons in port. Outputs are unspecified on
// failure and otherwise borrow value; an empty host/port is representable.
[[nodiscard]] bool split_uri_host_port(borrowed_text value, std::string_view& host, std::string_view& port, bool& has_port) noexcept;

// A complete HTTP(S)/WS(S) URL, without userinfo or IPv6 zones. All non-default
// text borrows the input without decoding or normalization. Scheme case and
// authority spelling (including port digits) are retained. HTTP(S) fragments
// are validated and exposed, but never included in the origin-form target.
// WS(S) forbids even an empty fragment (RFC 6455 section 3).
class http_url_view final {
public:
    [[nodiscard]] constexpr std::string_view scheme() const noexcept {
        return scheme_;
    }
    [[nodiscard]] constexpr std::string_view authority_text() const noexcept {
        return authority_text_;
    }
    [[nodiscard]] constexpr const http_authority_view& authority() const& noexcept RUVIA_LIFETIMEBOUND {
        return authority_;
    }
    const http_authority_view& authority() const&& = delete;
    [[nodiscard]] constexpr std::string_view path() const noexcept {
        return path_.empty() ? std::string_view("/") : path_;
    }
    [[nodiscard]] constexpr bool has_path() const noexcept {
        return !path_.empty();
    }
    // nullopt is absent; an engaged empty view represents a trailing '?'/'#'.
    [[nodiscard]] constexpr std::optional<std::string_view> query() const noexcept {
        return query_;
    }
    [[nodiscard]] constexpr std::optional<std::string_view> fragment() const noexcept {
        return fragment_;
    }

    // Concatenating these two slices gives the origin-form target. A missing
    // path uses static "/"; only a query-only URL needs the second slice.
    // This avoids allocating "/?query" when no such contiguous input exists.
    [[nodiscard]] constexpr std::array<std::string_view, 2> target() const noexcept {
        return path_.empty() ? std::array<std::string_view, 2>{"/", raw_target_} : std::array<std::string_view, 2>{raw_target_, {}};
    }

    friend constexpr bool operator==(const http_url_view&, const http_url_view&) noexcept = default;

private:
    friend std::optional<http_url_view> parse_http_url(borrowed_text value RUVIA_LIFETIMEBOUND, http_url_parse_options) noexcept;
    friend std::optional<http_url_view> parse_http_url(borrowed_text value RUVIA_LIFETIMEBOUND, http_authority_policy) noexcept;
    constexpr http_url_view(std::string_view scheme, std::string_view authority_text, http_authority_view authority, std::string_view path, std::optional<std::string_view> query, std::optional<std::string_view> fragment, std::string_view raw_target) noexcept :
        scheme_(scheme),
        authority_text_(authority_text),
        authority_(authority),
        path_(path),
        query_(query),
        fragment_(fragment),
        raw_target_(raw_target) {}

    std::string_view scheme_;
    std::string_view authority_text_;
    http_authority_view authority_;
    std::string_view path_;
    std::optional<std::string_view> query_;
    std::optional<std::string_view> fragment_;
    std::string_view raw_target_;
};

// Parses an HTTP(S)/WS(S) URL. strict_rfc3986 admits ASCII RFC 3986
// components; proxy_preserve_utf8 additionally preserves visible ASCII and
// well-formed UTF-8 in path, query and HTTP(S) fragment. Rejects malformed escapes,
// control bytes, whitespace, backslashes and encoded NUL in the path. No
// dot-segment normalization. RFC-valid receiver authority spellings remain
// accepted by default; select endpoint explicitly for endpoint configuration,
// not generic HTTP reception.
[[nodiscard]] std::optional<http_url_view> parse_http_url(borrowed_text value RUVIA_LIFETIMEBOUND, http_url_parse_options options) noexcept;
[[nodiscard]] std::optional<http_url_view> parse_http_url(borrowed_text value RUVIA_LIFETIMEBOUND, http_authority_policy policy = http_authority_policy::rfc) noexcept;

struct http_url_normalize_options final {
    bool strip_default_port_{true};
    bool strip_trailing_host_dot_{true};
    bool preserve_fragment_{true};
};

// Parses and normalizes an HTTP(S)/WS(S) URL: lowercases scheme and ASCII host,
// optionally removes a trailing root dot and default port (80/443), supplies
// "/" for an empty path and removes literal "." and ".." path segments (RFC
// 3986 §6.2.2.3). Preserves path escapes, query and optional HTTP(S) fragment.
// WS(S) fragments are invalid even when preserve_fragment_ is false.
[[nodiscard]] std::optional<std::string> normalize_http_url(std::string_view value, http_url_normalize_options options = {}, http_url_parse_options parse_options = {});

}  // namespace ruvia
