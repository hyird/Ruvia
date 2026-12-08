#include "ruvia/http_client_redirect.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "http_uri_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_header.h"

namespace ruvia {
namespace {

// Compact the merged absolute path in place. Empty segments are significant:
// RFC 3986 section 5.2.4 turns "/a//." into "/a//", not "/a/".
void normalize_http_client_absolute_path(std::string& path) {
    if (path.find("/.") == std::string::npos) {
        return;
    }
    const std::string_view input = path;
    std::size_t written = 0;
    for (std::size_t start = 0; start < input.size();) {
        const auto slash = input.find('/', start + 1);
        const auto end = slash == std::string_view::npos ? input.size() : slash;
        const auto segment = input.substr(start, end - start);
        if (segment == "/." || segment == "/..") {
            if (segment == "/..") {
                const auto previous = input.substr(0, written).rfind('/');
                written = previous == std::string_view::npos ? 0 : previous;
            }
            if (end == input.size()) {
                path[written++] = '/';
            }
        } else {
            if (written != start) {
                std::memmove(path.data() + written, segment.data(), segment.size());
            }
            written += segment.size();
        }
        start = end;
    }
    path.resize(written);
}

// RFC 3986 §5.2: merge the reference with the validated base path and query.
// `reference` has already had its scheme, authority and fragment removed.
[[nodiscard]] std::optional<std::string> resolve_http_client_redirect_path_and_query(bool has_authority, std::string_view reference, std::string_view base_path, std::optional<std::string_view> base_query, http_request_target_policy target_policy) {
    const auto query_at = reference.find('?');
    const bool has_reference_query = query_at != std::string_view::npos;
    const auto reference_path = has_reference_query ? reference.substr(0, query_at) : reference;
    const auto reference_query = has_reference_query ? reference.substr(query_at + 1) : std::string_view{};
    // Dot-segment removal must not hide malformed bytes in discarded segments.
    if (!detail::is_valid_uri_component(reference_path, detail::uri_component_kind::path, detail::uri_encoded_nul::allow, target_policy) ||
        !detail::is_valid_uri_component(reference_query, detail::uri_component_kind::query_or_fragment, detail::uri_encoded_nul::allow, target_policy)) {
        return std::nullopt;
    }

    std::string_view directory;
    auto path = reference_path;
    auto selected_query = has_reference_query ? std::optional(reference_query) : std::nullopt;
    const bool preserve_base_path = !has_authority && reference_path.empty();
    if (has_authority) {
        if (path.empty()) {
            path = "/";
        } else if (path.front() != '/') {
            return std::nullopt;
        }
    } else if (preserve_base_path || path.front() != '/') {
        if (preserve_base_path) {
            // RFC 3986 section 5.2.2 copies the base path verbatim.
            path = base_path;
            if (!selected_query) {
                selected_query = base_query;
            }
        } else {
            directory = base_path.substr(0, base_path.rfind('/') + 1);
        }
    }

    const std::size_t query_extra = selected_query ? 1U + selected_query->size() : 0U;
    std::string resolved;
    resolved.reserve(directory.size() + path.size() + query_extra);
    if (!directory.empty()) {
        resolved.append(directory);
    }
    resolved.append(path);
    if (!preserve_base_path) {
        normalize_http_client_absolute_path(resolved);
        // Merging and removing whole path segments preserves validated bytes.
        // Only an encoded NUL that survives in the path is disallowed here.
        if (reference_path.find("%00") != std::string_view::npos && resolved.find("%00") != std::string::npos) {
            return std::nullopt;
        }
    }
    if (selected_query) {
        resolved.push_back('?');
        resolved.append(*selected_query);
    }
    return resolved;
}

// The one redirect authority rule: no userinfo, a valid authority, and the
// origin comparison by effective port of the target scheme and URI host
// equivalence.
struct http_client_redirect_authority final {
    std::string_view host_;
    port_number port_;
    bool same_origin_;
};

[[nodiscard]] std::optional<http_client_redirect_authority> parse_http_client_redirect_authority(const http_origin_view& origin, http_scheme target_scheme, std::string_view authority) noexcept {
    if (authority.find('@') != std::string_view::npos) {
        return std::nullopt;
    }
    const auto parsed_value = parse_http_authority(authority);
    if (!parsed_value) {
        return std::nullopt;
    }
    const auto port = parsed_value->effective_port(detail::http_scheme_default_port(target_scheme));
    return http_client_redirect_authority{
        .host_ = parsed_value->host(),
        .port_ = port,
        .same_origin_ = target_scheme == origin.scheme() && port == origin.port() && detail::http_uri_host_equals(parsed_value->host(), origin.host()),
    };
}

}  // namespace

http_client_redirect_request_action plan_http_client_redirect_request(std::string_view method, http_status_code status) noexcept {
    if (status == http_status::see_other) {
        return method == "HEAD" ? http_client_redirect_request_action::drop_content : http_client_redirect_request_action::get_without_content;
    }
    if ((status == http_status::moved_permanently || status == http_status::found) && method == "POST") {
        return http_client_redirect_request_action::get_without_content;
    }
    return http_client_redirect_request_action::preserve;
}

http_client_origin_authority_status classify_http_client_origin_authority(const http_origin_view& origin, std::string_view authority) noexcept {
    const auto parsed_value = parse_http_client_redirect_authority(origin, origin.scheme(), authority);
    if (!parsed_value) {
        return http_client_origin_authority_status::invalid_authority;
    }
    return parsed_value->same_origin_ ? http_client_origin_authority_status::same_origin : http_client_origin_authority_status::different_origin;
}

http_origin_view http_client_resolved_redirect::origin() const& {
    return http_origin_view(scheme_, {.host_ = host(), .port_ = port_});
}

tl::expected<http_client_resolved_redirect, http_client_redirect_resolution_error> resolve_http_client_redirect_target(const http_origin_view& origin, http_client_redirect_target_options options) {
    const auto target_policy = options.request_target_policy_;
    const auto current_target = options.current_target_.view();
    auto location = options.location_.view();
    std::string_view base_path;
    std::string_view base_query;
    if (!detail::split_origin_form_target(current_target, base_path, base_query, target_policy)) {
        return tl::unexpected(http_client_redirect_resolution_error::invalid_current_target);
    }

    location = http_trim_ows(location);
    if (const auto hash = location.find('#'); hash != std::string_view::npos) {
        if (!detail::is_valid_uri_component(location.substr(hash + 1), detail::uri_component_kind::query_or_fragment, detail::uri_encoded_nul::allow, target_policy)) {
            return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
        }
        location = location.substr(0, hash);
    }

    bool has_authority = false;
    auto target_scheme = origin.scheme();
    std::string_view reference = location;
    const auto colon = reference.find(':');
    const auto first_path_or_query = reference.find_first_of("/?");
    if (colon != std::string_view::npos && (first_path_or_query == std::string_view::npos || colon < first_path_or_query)) {
        const auto scheme = reference.substr(0, colon);
        if (!detail::is_valid_uri_scheme(scheme)) {
            return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
        }
        const bool is_https = http_ascii_equals_ignore_case(scheme, "https");
        if (!is_https && !http_ascii_equals_ignore_case(scheme, "http")) {
            return tl::unexpected(http_client_redirect_resolution_error::unsupported_scheme);
        }
        target_scheme = is_https ? http_scheme::https : http_scheme::http;
        reference.remove_prefix(colon + 1);
        if (!reference.starts_with("//")) {
            return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
        }
        reference.remove_prefix(2);
        has_authority = true;
    } else if (reference.starts_with("//")) {
        reference.remove_prefix(2);
        has_authority = true;
    }

    std::string_view resolved_host = origin.host();
    auto port = origin.port();
    bool cross_origin = target_scheme != origin.scheme();
    if (has_authority) {
        const auto authority_end = reference.find_first_of("/?");
        const auto authority = authority_end == std::string_view::npos ? reference : reference.substr(0, authority_end);
        const auto parsed_value = parse_http_client_redirect_authority(origin, target_scheme, authority);
        if (!parsed_value) {
            return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
        }
        resolved_host = parsed_value->host_;
        port = parsed_value->port_;
        cross_origin = !parsed_value->same_origin_;
        reference = authority_end == std::string_view::npos ? std::string_view{} : reference.substr(authority_end);
    }

    const auto inherited_query = base_path.size() == current_target.size() ? std::nullopt : std::optional(base_query);
    auto resolved = resolve_http_client_redirect_path_and_query(has_authority, reference, base_path, inherited_query, target_policy);
    if (!resolved) {
        return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
    }

    std::string host(resolved_host.data(), resolved_host.size());
    return http_client_resolved_redirect(target_scheme, std::move(host), port, std::move(*resolved), cross_origin);
}

}  // namespace ruvia
