#include "ruvia/http_client_redirect.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/detail/http_uri_host.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_field_syntax.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {
namespace {

// RFC 3986 §5.2.4. Keep the last contiguous run borrowed until another
// survives. A chain of ".." can then drop a whole directory before we copy it.
// Runs exclude the initial '/' and end in '/', including empty segments.
[[nodiscard]] std::optional<std::string> resolve_redirect_target(const detail::uri_path_query& base, const detail::uri_path_query& reference) {
    auto path = reference.path_;
    auto query = reference.query_suffix_;
    if (path.empty()) {
        // An absent reference path inherits the base verbatim, even its dots.
        if (query.empty()) {
            query = base.query_suffix_;
        }
        std::string result;
        result.reserve(base.path_.size() + query.size());
        result.append(base.path_).append(query);
        return result;
    }

    std::string_view directory;
    if (path.starts_with('/')) {
        path.remove_prefix(1);
    } else {
        directory = base.path_.substr(1, base.path_.rfind('/'));
    }

    std::string result{"/"};
    std::string_view pending;
    const auto keep = [&](std::string_view run) {
        if (!run.empty()) {
            // Reserve the merge bound only if discontiguous runs already
            // require heap storage. Otherwise wait for the exact final size.
            if (pending.size() > result.capacity() - result.size()) {
                result.reserve(1 + directory.size() + path.size() + query.size());
            }
            result.append(pending);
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
                } else if (result.size() > 1) {
                    result.resize(result.rfind('/', result.size() - 2) + 1);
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
    result.reserve(result.size() + pending.size() + tail.size() + query.size());
    result.append(pending).append(tail);
    // Malformed escapes failed during parsing. Reject %00 only if it
    // survives dot-segment removal, and only in the path.
    if (reference.path_.find("%00") != std::string_view::npos && result.find("%00") != std::string::npos) {
        return std::nullopt;
    }
    result.append(query);
    return result;
}

// The one redirect authority rule: no userinfo, a valid authority, and the
// origin comparison by effective port of the target scheme and URI host
// equivalence.
struct http_client_redirect_authority final {
    std::string_view host_;
    port_number port_;
    bool same_origin_;
};

[[nodiscard]] std::optional<http_client_redirect_authority> parse_http_client_redirect_authority(const http_origin_view& origin, http_scheme target_scheme, std::string_view authority, bool require_connectable = false) noexcept {
    const auto parsed_value = parse_http_authority(authority);
    if (!parsed_value) {
        return std::nullopt;
    }
    const auto port = parsed_value->effective_port(detail::http_scheme_default_port(target_scheme));
    if (require_connectable && (port.value() == 0 || parsed_value->host_kind() == http_host_kind::ipv_future)) {
        return std::nullopt;
    }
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
    auto base = detail::parse_uri_path_query(current_target, detail::uri_path_kind::origin_form, target_policy);
    if (!base) {
        return tl::unexpected(http_client_redirect_resolution_error::invalid_current_target);
    }

    location = http_trim_ows(location);
    if (const auto hash = location.find('#'); hash != std::string_view::npos) {
        if (!detail::is_valid_uri_query_or_fragment(location.substr(hash + 1), target_policy)) {
            return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
        }
        location = location.substr(0, hash);
    }

    std::string_view scheme;
    const auto delimiter = location.find_first_of(":/?");
    if (delimiter != std::string_view::npos && location[delimiter] == ':') {
        scheme = location.substr(0, delimiter);
        if (!detail::is_valid_uri_scheme(scheme)) {
            return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
        }
        location.remove_prefix(delimiter + 1);
    }
    std::optional<std::string_view> authority;
    if (location.starts_with("//")) {
        location.remove_prefix(2);
        authority = location.substr(0, location.find_first_of("/?"));
        location.remove_prefix(authority->size());
    }
    const auto parts = detail::parse_uri_path_query(location, detail::uri_path_kind::redirect, target_policy);
    if (!parts) {
        return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
    }

    auto target_scheme = origin.scheme();
    if (!scheme.empty()) {
        const bool is_https = http_ascii_equals_ignore_case(scheme, "https");
        if (!is_https && !http_ascii_equals_ignore_case(scheme, "http")) {
            // An unsupported Location must still be a URI-reference (RFC 9110
            // §10.2.2). Only HTTP(S) requires a nonempty, connectable host.
            if (authority && !detail::is_valid_uri_authority(*authority)) {
                return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
            }
            return tl::unexpected(http_client_redirect_resolution_error::unsupported_scheme);
        }
        if (!authority) {
            return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
        }
        target_scheme = is_https ? http_scheme::https : http_scheme::http;
    }

    std::string_view resolved_host = origin.host();
    auto port = origin.port();
    bool cross_origin = false;
    if (authority) {
        const auto parsed_value = parse_http_client_redirect_authority(origin, target_scheme, *authority, true);
        if (!parsed_value) {
            return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
        }
        resolved_host = parsed_value->host_;
        port = parsed_value->port_;
        cross_origin = !parsed_value->same_origin_;
        // A new authority inherits neither the previous path nor its query.
        *base = {.path_ = "/"};
    }
    auto resolved = resolve_redirect_target(*base, *parts);
    if (!resolved) {
        return tl::unexpected(http_client_redirect_resolution_error::invalid_location);
    }
    return http_client_resolved_redirect(target_scheme, std::string(resolved_host), port, std::move(*resolved), cross_origin);
}

}  // namespace ruvia
