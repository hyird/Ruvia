#include <optional>
#include <string_view>

#include "ruvia/http_authority.h"
#include "ruvia/http_request.h"
#include "uri/http_uri_syntax.h"

namespace ruvia::detail {

bool is_valid_origin_or_asterisk_form_target(http_known_method method, std::string_view target, http_request_target_policy policy) noexcept {
    return target == "*" ? method == http_known_method::options && is_valid_http_request_target_policy(policy) : is_valid_http_origin_form_target(target, policy);
}

bool is_valid_binary_request_path_components(std::string_view target, http_request_target_policy policy) noexcept {
    return !target.empty() && parse_uri_path_query(target, uri_path_kind::component, policy).has_value();
}

namespace {

[[nodiscard]] bool parse_absolute_target(http_known_method method, std::string_view target, http_request_target_view& output, http_request_target_policy policy) noexcept {
    const auto url = parse_http_url(target, http_url_parse_options{.request_target_policy_ = policy});
    if (!url || url->fragment() || (!http_ascii_equals_ignore_case(url->scheme(), "http") && !http_ascii_equals_ignore_case(url->scheme(), "https"))) {
        return false;
    }
    // RFC 9112 section 3.2.4 preserves server-wide OPTIONS semantics only
    // when both the path and query are absent.
    output.path_ = !url->has_path() && method == http_known_method::options && !url->query() ? std::string_view("*") : url->path();
    output.scheme_ = url->scheme();
    output.query_ = url->query().value_or(std::string_view{});
    output.authority_ = url->authority_text();
    output.form_ = http_request_target_form::absolute;
    return true;
}

}  // namespace

bool parse_request_target(http_known_method method, borrowed_text target_text, http_request_target_view& output, http_request_target_policy policy) noexcept {
    const auto target = target_text.view();
    if (target == "*") {
        if (method != http_known_method::options || !is_valid_http_request_target_policy(policy)) {
            return false;
        }
        output.path_ = "*";
        output.scheme_ = {};
        output.query_ = {};
        output.authority_ = {};
        output.form_ = http_request_target_form::asterisk;
        return true;
    }
    if (method == http_known_method::connect) {
        if (!is_valid_http_request_target_policy(policy) || !is_valid_http_connect_authority(target)) {
            return false;
        }
        output.path_ = target;
        output.scheme_ = {};
        output.query_ = {};
        output.authority_ = target;
        output.form_ = http_request_target_form::authority;
        return true;
    }
    if (target.starts_with('/')) {
        const auto parts = parse_uri_path_query(target, uri_path_kind::component, policy);
        if (!parts) {
            return false;
        }
        output.scheme_ = {};
        output.path_ = parts->path_;
        output.query_ = parts->query().value_or(std::string_view{});
        output.authority_ = {};
        output.form_ = http_request_target_form::origin;
        return true;
    }
    return !target.empty() && parse_absolute_target(method, target, output, policy);
}

}  // namespace ruvia::detail

namespace ruvia {

std::optional<http_request_target_view> parse_http_request_target(http_known_method method, borrowed_text target, http_request_target_policy policy) noexcept {
    http_request_target_view parsed;
    if (!detail::parse_request_target(method, target, parsed, policy)) {
        return std::nullopt;
    }
    return parsed;
}

bool is_valid_http_connect_authority(std::string_view authority) noexcept {
    const auto parsed = parse_http_authority(authority);
    // RFC 9110 section 9.3.6: a tunnel needs an explicit, nonzero port.
    return parsed && parsed->port_kind() == http_authority_port_kind::value && *parsed->port() != 0;
}

bool is_valid_http_origin_form_target(std::string_view target, http_request_target_policy policy) noexcept {
    return detail::parse_uri_path_query(target, detail::uri_path_kind::origin_form, policy).has_value();
}

}  // namespace ruvia
