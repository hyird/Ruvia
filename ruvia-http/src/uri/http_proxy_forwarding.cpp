#include "ruvia/http_proxy_forwarding.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fields/http_field_text.h"
#include "message/http_connection_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {
namespace {

[[nodiscard]] std::string_view compose_proxy_target_with_query(std::string_view path, std::string_view query, std::string& storage) {
    const auto compose = [path, query](std::string& output) {
        output.clear();
        output.reserve(path.size() + 1U + query.size());
        output.append(path);
        output.push_back('?');
        if (!query.empty()) {
            output.append(query);
        }
    };
    if (detail::http_text_aliases_string(path, storage) || detail::http_text_aliases_string(query, storage)) {
        std::string result;
        compose(result);
        storage = std::move(result);
    } else {
        compose(storage);
    }
    return storage;
}

// RFC 9110 §7.7, RFC 9112 §§3.2.1 and 3.2.4: project an empty path
// onto an HTTP/1.1 request target, preserving even a bare '?'.
[[nodiscard]] std::string_view project_empty_proxy_path(http_known_method method, std::string_view query_suffix, std::string& storage) {
    if (!query_suffix.empty()) {
        return compose_proxy_target_with_query("/", query_suffix.substr(1), storage);
    }
    return method == http_known_method::options ? std::string_view("*") : std::string_view("/");
}

template <typename normalize_type>
[[nodiscard]] std::string normalize_owned_proxy_target(normalize_type normalize) {
    std::string storage;
    const auto view = normalize(storage);
    if (view.data() != storage.data() || view.size() != storage.size()) {
        storage.assign(view);
    }
    return storage;
}

template <typename next_output_type>
void write_non_standard_connection_options(std::span<const std::string_view> tokens, http_field_list_role role, next_output_type next_output) {
    for (const auto token : tokens) {
        // Keep every received nomination for stripping, but never generate
        // an option that the sender would reject (RFC 9110 §7.6.1).
        if (is_http_standard_connection_option(token) || (role == http_field_list_role::sender && detail::http_connection_option_conflicts_with_managed_field(token))) {
            continue;
        }
        auto& output = next_output(token.size());
        for (const auto ch : token) {
            output.push_back(static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(ch))));
        }
    }
}

}  // namespace

std::string_view normalize_http_proxy_request_target(http_known_method method, borrowed_text target_text, std::string& storage) {
    const auto target = target_text.view();
    if (target.empty() || target.front() == '/' || target == "*" || method == http_known_method::connect) {
        return target;
    }
    const auto scheme_sep = target.find("://");
    const auto scheme = target.substr(0, scheme_sep);
    if (scheme_sep == std::string_view::npos || !detail::is_valid_uri_scheme(scheme)) {
        return target;
    }
    // Do not turn a malformed absolute-form into a usable path or "*"
    // by discarding an invalid authority (RFC 9112 §3.2, RFC 9110 §4.2).
    const auto remainder = target.substr(scheme_sep + 3U);
    const auto authority = remainder.substr(0, remainder.find_first_of("/?"));
    // WebSocket URIs likewise use host [ ":" port ], not the generic
    // authority production with optional userinfo (RFC 6455 §3).
    const bool host_port = detail::requires_host_authority(scheme);
    if (authority.empty() || !(host_port ? detail::is_valid_host_header(authority) : detail::is_valid_uri_authority(authority))) {
        return target;
    }
    const auto suffix = remainder.substr(authority.size());
    if (!suffix.empty() && !detail::parse_uri_path_query(suffix, detail::uri_path_kind::component, http_request_target_policy::proxy_preserve_utf8)) {
        return target;
    }
    return suffix.starts_with('/') ? suffix : project_empty_proxy_path(method, suffix, storage);
}

std::string_view normalize_http_proxy_request_target(const http_request& request, std::string& storage) {
    if (request.target_form() == http_request_target_form::authority) {
        return request.authority();
    }
    const auto path = request.path();
    const auto target = request.target();
    // HTTP/2 and HTTP/3 can carry an empty path for a non-HTTP scheme.
    // Extended CONNECT has protocol-specific target semantics.
    if (path.empty() && request.known_method() != http_known_method::connect) {
        return project_empty_proxy_path(request.known_method(), target, storage);
    }
    const auto query = request.raw_query();
    // An empty query is distinct from an absent query (RFC 3986 §6.2.3).
    if (query.empty() && !target.ends_with('?')) {
        return path;
    }
    // Parsed targets normally store the path, '?' and query together. Check
    // view provenance without comparing all the bytes. A synthesized "/" for
    // an absolute target with no path is not part of that target's storage.
    if (query.size() < target.size() && path.size() < target.size() - query.size()) {
        const auto suffix = target.substr(target.size() - query.size() - path.size() - 1);
        if (suffix.data() == path.data() && suffix[path.size()] == '?' &&
            (query.empty() || query.data() == suffix.data() + path.size() + 1)) {
            return suffix;
        }
    }
    return compose_proxy_target_with_query(path, query, storage);
}

std::string_view normalize_http_proxy_request_target(std::string_view method, borrowed_text target, std::string& storage) {
    return normalize_http_proxy_request_target(classify_http_method(method), target, storage);
}

std::string normalize_http_proxy_request_target(http_known_method method, std::string_view target) {
    return normalize_owned_proxy_target([method, target](std::string& storage) {
        return normalize_http_proxy_request_target(method, target, storage);
    });
}

std::string normalize_http_proxy_request_target(std::string_view method, std::string_view target) {
    return normalize_http_proxy_request_target(classify_http_method(method), target);
}

std::string normalize_http_proxy_request_target(const http_request& request) {
    return normalize_owned_proxy_target([&request](std::string& storage) {
        return normalize_http_proxy_request_target(request, storage);
    });
}

std::string http_max_forwards_result::format_decremented() const {
    const auto next_val = decremented();
    if (!next_val.has_value()) {
        return {};
    }
    std::array<char, max_decimal_size> buffer{};
    return std::string(format_decimal(buffer, *next_val));
}

std::optional<std::uint64_t> parse_http_max_forwards_value(std::string_view field_value, std::uint64_t max_saturation) noexcept {
    return parse_http_max_forwards(field_value, max_saturation).current();
}

http_max_forwards_result parse_http_max_forwards(std::string_view field_value, std::uint64_t max_saturation) noexcept {
    const auto received = detail::parse_bounded_decimal(http_trim_ows(field_value), max_saturation);
    if (!received) {
        return http_max_forwards_result::invalid();
    }
    // RFC 9110 §7.6.2 decrements an exact count before applying the cap.
    return http_max_forwards_result(http_max_forwards_status::valid, received->value_, received->saturated_);
}

http_max_forwards_result parse_http_max_forwards(const http_header_range_view& headers, std::uint64_t max_saturation) noexcept {
    const auto field = find_unique_http_header(headers, "Max-Forwards");
    if (field.status_ == unique_lookup_status::absent) {
        return http_max_forwards_result::absent();
    }
    if (field.status_ == unique_lookup_status::repeated) {
        return http_max_forwards_result::invalid();
    }
    return parse_http_max_forwards(field.value_, max_saturation);
}

bool is_http_hop_by_hop_field_name(std::string_view field_name) noexcept {
    switch (field_name.size()) {
        case 2U:
            return http_ascii_equals_ignore_case(field_name, "TE");
        case 7U:
            return http_ascii_equals_ignore_case(field_name, "Trailer") || http_ascii_equals_ignore_case(field_name, "Upgrade");
        case 10U:
            return http_ascii_equals_ignore_case(field_name, "Connection") || http_ascii_equals_ignore_case(field_name, "Keep-Alive");
        case 16U:
            return http_ascii_equals_ignore_case(field_name, "Proxy-Connection");
        case 17U:
            return http_ascii_equals_ignore_case(field_name, "Transfer-Encoding");
        case 18U:
            return http_ascii_equals_ignore_case(field_name, "Proxy-Authenticate");
        case 19U:
            return http_ascii_equals_ignore_case(field_name, "Proxy-Authorization");
        case 25U:
            return http_ascii_equals_ignore_case(field_name, "Proxy-Authentication-Info");
        default:
            return false;
    }
}

bool is_http_standard_connection_option(std::string_view option) noexcept {
    return (option.size() == 5U && http_ascii_equals_ignore_case(option, "close")) || is_http_hop_by_hop_field_name(option);
}

void http_connection_nominated_fields::update(borrowed_text connection_field_value) noexcept {
    if (status_ != http_connection_fields_status::valid) {
        return;
    }
    auto remaining = connection_field_value.view();
    if (remaining.size() > max_input_bytes - input_bytes_) {
        status_ = http_connection_fields_status::budget_exceeded;
        return;
    }
    input_bytes_ += remaining.size();
    std::size_t empty_members = 0;
    while (true) {
        const auto member = detail::read_http_field_name_member(remaining);
        if (!member.name_) {
            status_ = http_connection_fields_status::invalid;
            return;
        }
        const auto token = *member.name_;
        if (token.empty()) {
            if (++empty_members > 32) {
                status_ = http_connection_fields_status::budget_exceeded;
                return;
            }
        } else if (!contains(token)) {
            if (count_ == capacity) {
                status_ = http_connection_fields_status::budget_exceeded;
                return;
            }
            tokens_[count_++] = token;
            if (http_ascii_equals_ignore_case(token, "close")) {
                has_close_ = true;
            } else if (http_ascii_equals_ignore_case(token, "keep-alive")) {
                has_keep_alive_ = true;
            } else if (http_ascii_equals_ignore_case(token, "Upgrade")) {
                has_upgrade_ = true;
            } else if (http_ascii_equals_ignore_case(token, "TE")) {
                has_te_ = true;
            }
        }
        if (!member.has_more_) {
            return;
        }
    }
}

void http_connection_nominated_fields::update_headers(const http_header_range_view& headers) noexcept {
    for (const auto field : headers) {
        if (http_ascii_equals_ignore_case(field.name(), "Connection")) {
            update(field.value());
        }
    }
}

bool http_connection_nominated_fields::contains(std::string_view field_name) const noexcept {
    return std::ranges::any_of(tokens(), [field_name](std::string_view token) noexcept {
        return http_ascii_equals_ignore_case(token, field_name);
    });
}

std::vector<std::string> http_connection_nominated_fields::non_standard_options() const {
    std::vector<std::string> result;
    write_non_standard_connection_options(tokens(), http_field_list_role::recipient, [&result](std::size_t size) -> std::string& {
        auto& option = result.emplace_back();
        option.reserve(size);
        return option;
    });
    return result;
}

std::string http_connection_nominated_fields::rebuild_connection_field(http_connection_rebuild_options options) const {
    std::string output;
    if (options.upgrade_ == http_upgrade_field_policy::retain && has_upgrade_) {
        output.append("Upgrade");
    }
    if (options.include_non_standard_) {
        write_non_standard_connection_options(tokens(), http_field_list_role::sender, [&output](std::size_t) -> std::string& {
            if (!output.empty()) {
                output.append(", ");
            }
            return output;
        });
    }
    return output;
}

http_connection_nominated_fields parse_http_connection_nominated_fields(borrowed_text connection_field_value) noexcept {
    http_connection_nominated_fields nominated;
    nominated.update(connection_field_value);
    return nominated;
}

http_connection_nominated_fields parse_http_connection_nominated_fields(const http_header_range_view& headers) noexcept {
    http_connection_nominated_fields nominated;
    nominated.update_headers(headers);
    return nominated;
}

bool is_http_hop_by_hop_or_nominated_field(std::string_view field_name, const http_connection_nominated_fields& nominated, http_upgrade_field_policy upgrade) noexcept {
    if (upgrade == http_upgrade_field_policy::retain && nominated.has_upgrade() && http_ascii_equals_ignore_case(field_name, "Upgrade")) {
        return false;
    }
    return is_http_hop_by_hop_field_name(field_name) || nominated.contains(field_name);
}

bool is_http_hop_by_hop_trailer_field(std::string_view field_name, const http_connection_nominated_fields& nominated) noexcept {
    return is_http_hop_by_hop_or_nominated_field(field_name, nominated, http_upgrade_field_policy::strip);
}
}  // namespace ruvia
