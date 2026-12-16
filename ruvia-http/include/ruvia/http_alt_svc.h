#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/http_header_views.h"
#include "ruvia/ip_address.h"

namespace ruvia {

// RFC 7838 section 3.1: default freshness lifetime for an Alt-Svc entry is
// 24 hours (86400 seconds) when no `ma` parameter is present.
inline constexpr std::uint64_t http_alt_svc_default_max_age = 86400;

// One parsed RFC 7838 section 3 alternative service entry.
// - `protocol_id_` is the wire ALPN protocol-id token (case-sensitive, e.g. "h3").
// - `host_` is the advertised RFC 3986 uri-host (retaining brackets for IPv6
//   literals, e.g. "[::1]"), or empty when the alternative uses the origin's host.
// - `port_` is the explicit non-zero port number (1..65535).
// - `max_age_` is the `ma` parameter in seconds (defaults to 86400; saturates on
//   overflow; may be 0 when explicitly advertised as `ma=0`).
// - `persist_` is true only when `persist=1` (token or quoted-string "1") appears.
struct http_alt_svc_entry final {
    std::string protocol_id_;
    std::string host_;
    port_number port_{};
    std::uint64_t max_age_{http_alt_svc_default_max_age};
    bool persist_{false};

    friend bool operator==(const http_alt_svc_entry&, const http_alt_svc_entry&) noexcept = default;
};

// Parsed result of one Alt-Svc field value or all Alt-Svc field lines in a
// header block (RFC 7838 section 3).
// - `present_` is true when at least one Alt-Svc field was observed.
// - `clear_` is true when the special case-sensitive value "clear" was seen,
//   which invalidates all alternatives (including others in the same response);
//   `entries_` is always empty when `clear_` is true.
// - `entries_` preserves wire preference order (first is most preferred).
//   Malformed individual list members or entries with invalid/duplicate `ma`
//   parameters are skipped without failing the remaining valid members.
struct http_alt_svc_list final {
    std::vector<http_alt_svc_entry> entries_;
    bool present_{false};
    bool clear_{false};

    friend bool operator==(const http_alt_svc_list&, const http_alt_svc_list&) noexcept = default;
};

// Parses a single RFC 7838 Alt-Svc field value. Sets `present_` to true.
[[nodiscard]] http_alt_svc_list parse_http_alt_svc(std::string_view field_value);

// Parses all Alt-Svc field lines in `headers` in wire order. When no Alt-Svc
// field is present, returns an empty list with `present_ == false`.
[[nodiscard]] http_alt_svc_list parse_http_alt_svc(const http_header_range_view& headers);

}  // namespace ruvia
