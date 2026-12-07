#include "ruvia/http_proxy_forwarding.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "http_field_text.h"
#include "http_uri_syntax.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"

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

}  // namespace

std::string_view normalize_http_proxy_request_target(http_known_method method, borrowed_text target_text, std::string& storage) {
    const auto target = target_text.view();
    if (target.empty() || target.front() == '/' || target == "*" || method == http_known_method::connect) {
        return target;
    }
    const auto scheme_sep = target.find("://");
    if (scheme_sep == std::string_view::npos || !detail::is_valid_uri_scheme(target.substr(0, scheme_sep))) {
        return target;
    }
    const auto remainder = target.substr(scheme_sep + 3U);
    const auto path_or_query = remainder.find_first_of("/?");
    if (remainder.empty() || path_or_query == 0) {
        return target;
    }
    if (path_or_query == std::string_view::npos) {
        return method == http_known_method::options ? std::string_view("*") : std::string_view("/");
    }
    if (remainder[path_or_query] == '/') {
        return remainder.substr(path_or_query);
    }
    return compose_proxy_target_with_query("/", remainder.substr(path_or_query + 1), storage);
}

std::string_view normalize_http_proxy_request_target(const http_request& request, std::string& storage) {
    if (request.target_form() == http_request_target_form::authority) {
        return request.authority();
    }
    const auto path = request.path();
    const auto query = request.query_string();
    const auto target = request.target();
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
    std::string storage;
    const auto view = normalize_http_proxy_request_target(method, target, storage);
    if (!storage.empty() && view.data() == storage.data() && view.size() == storage.size()) {
        return storage;
    }
    return std::string(view);
}

std::string normalize_http_proxy_request_target(std::string_view method, std::string_view target) {
    return normalize_http_proxy_request_target(classify_http_method(method), target);
}

std::string normalize_http_proxy_request_target(const http_request& request) {
    std::string storage;
    const auto view = normalize_http_proxy_request_target(request, storage);
    if (!storage.empty() && view.data() == storage.data() && view.size() == storage.size()) {
        return storage;
    }
    return std::string(view);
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
    const auto digits = http_trim_ows(field_value);
    if (digits.empty()) {
        return http_max_forwards_result::invalid();
    }
    std::uint64_t received = 0;
    const auto* end = digits.data() + digits.size();
    const auto [ptr, error] = std::from_chars(digits.data(), end, received);
    if (ptr != end || (error != std::errc{} && error != std::errc::result_out_of_range)) {
        return http_max_forwards_result::invalid();
    }
    // RFC 9110 §7.6.2 caps the forwarded count after decrementing the received count.
    if (error == std::errc::result_out_of_range || received > max_saturation) {
        return http_max_forwards_result(http_max_forwards_status::valid, max_saturation, true);
    }
    return http_max_forwards_result::valid(received);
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
        const auto comma = remaining.find(',');
        const auto token = http_trim_ows(remaining.substr(0, comma));
        if (token.empty()) {
            if (++empty_members > 32) {
                status_ = http_connection_fields_status::budget_exceeded;
                return;
            }
        } else {
            if (!is_valid_http_header_name(token)) {
                status_ = http_connection_fields_status::invalid;
                return;
            }
            if (!contains(token)) {
                if (count_ == capacity) {
                    status_ = http_connection_fields_status::budget_exceeded;
                    return;
                }
                tokens_[count_++] = token;
            }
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
        if (comma == std::string_view::npos) {
            return;
        }
        remaining.remove_prefix(comma + 1);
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
    for (const auto token : tokens()) {
        if (!is_http_standard_connection_option(token)) {
            result.emplace_back(http_ascii_lowercase(token));
        }
    }
    return result;
}

std::string http_connection_nominated_fields::rebuild_connection_field(bool retain_upgrade, bool include_non_standard) const {
    std::string output;
    if (retain_upgrade && has_upgrade_) {
        output.append("Upgrade");
    }
    if (include_non_standard) {
        for (const auto token : tokens()) {
            if (is_http_standard_connection_option(token)) {
                continue;
            }
            if (!output.empty()) {
                output.append(", ");
            }
            for (const auto ch : token) {
                output.push_back(static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(ch))));
            }
        }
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

bool is_http_hop_by_hop_or_nominated_field(std::string_view field_name, const http_connection_nominated_fields& nominated, bool retain_upgrade) noexcept {
    if (retain_upgrade && nominated.has_upgrade() && http_ascii_equals_ignore_case(field_name, "Upgrade")) {
        return false;
    }
    return is_http_hop_by_hop_field_name(field_name) || nominated.contains(field_name);
}

bool is_http_hop_by_hop_trailer_field(std::string_view field_name, const http_connection_nominated_fields& nominated) noexcept {
    return is_http_hop_by_hop_field_name(field_name) || nominated.contains(field_name);
}
}  // namespace ruvia
