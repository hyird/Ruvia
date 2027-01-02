#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "ruvia/url_encoding.h"

namespace ruvia::detail {

enum class route_segment_kind : std::uint8_t { literal,
    param,
    wildcard };

[[nodiscard]] constexpr route_segment_kind classify_route_segment(std::string_view segment) noexcept {
    if (segment == "*") {
        return route_segment_kind::wildcard;
    }
    return !segment.empty() && segment.front() == ':' ? route_segment_kind::param : route_segment_kind::literal;
}

// Only a final wildcard captures a path. A named parameter such as ":*"
// still captures a single segment, regardless of its lookup name.
[[nodiscard]] constexpr url_decode_mode route_capture_mode(std::string_view pattern, std::size_t index, std::size_t count) noexcept {
    return index + 1 == count && pattern.ends_with("/*") ? url_decode_mode::path : url_decode_mode::percent;
}

[[nodiscard]] inline bool is_dot_segment(std::string_view segment) noexcept {
    // The longest spelling is "%2E%2E"; the size check keeps ordinary segments cheap.
    return !segment.empty() && segment.size() <= 6 && (uri_paths_equivalent(segment, ".") || uri_paths_equivalent(segment, ".."));
}

// Build, reverse routing and request matching share the same segments.
// Each remainder retains its leading slash, preserving empty segments without
// allowing them to match a parameter. A final slash yields a trailing empty
// segment, so "/a/" and "/a" are distinct paths (RFC 3986) for dynamic routes
// exactly as they are for byte-exact static routes.
[[nodiscard]] bool split_path_segment(std::string_view path, std::string_view& segment, std::string_view& rest) noexcept;

// Whether any segment of `path` is "." or "..", in any percent-encoded
// spelling (RFC 3986 6.2.2.2). Requests carrying one are rejected before
// routing, so a route pattern containing one could never be matched.
[[nodiscard]] bool has_dot_segment(std::string_view path) noexcept;

// The one prefix-scoping rule, shared by fallback handler selection and by
// path-scoped middleware. `prefix` is normalized (see normalize_fallback_prefix)
// or empty for an unscoped registration, which scopes everything.
// A prefix matches on whole path segments only, so "/api" scopes "/api" and
// "/api/x" but never "/apix". Segments compare in the
// canonical form route matching and route parameters use (uri_paths_equivalent):
// split on raw '/' and percent-decoded, so "/%61pi/x" is under "/api" exactly
// when it routes like "/api/x", while an encoded "%2F" never acts as a segment
// boundary.
[[nodiscard]] bool path_is_under_prefix(std::string_view path, std::string_view prefix) noexcept;

}  // namespace ruvia::detail
