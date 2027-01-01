#include "ruvia/http_cors.h"

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "message/http_message_access.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/detail/response_header_batch.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {
namespace {

[[nodiscard]] bool is_valid_cors_origin_value(std::string_view origin) noexcept {
    return origin == "null" || is_valid_http_serialized_origin(origin);
}

constexpr std::string_view list_separator = ", ";

[[nodiscard]] std::string join_tokens(std::span<const std::string> items) {
    std::string output;
    std::size_t total = 0;
    for (const auto& item : items) {
        const auto separator = total == 0 ? 0U : list_separator.size();
        if (separator > output.max_size() - total || item.size() > output.max_size() - total - separator) {
            throw std::length_error("CORS list exceeds string capacity");
        }
        total += separator + item.size();
    }
    output.reserve(total);
    for (const auto& item : items) {
        if (!output.empty()) {
            output.append(list_separator);
        }
        output.append(item);
    }
    return output;
}

template <std::size_t name_length, std::size_t value_length>
consteval auto make_cors_header_bytes(const char (&name)[name_length], const char (&value)[value_length]) noexcept {
    std::array<char, (name_length - 1U) + (value_length - 1U) + 1U> bytes{};
    for (std::size_t index = 0; index < name_length - 1U; ++index) {
        bytes[index] = name[index];
    }
    for (std::size_t index = 0; index < value_length - 1U; ++index) {
        bytes[(name_length - 1U) + index] = value[index];
    }
    return bytes;
}

constexpr auto& preflight_vary_bytes = detail::http_response_header_access::preflight_vary_bytes;
constexpr auto preflight_vary = std::string_view(preflight_vary_bytes).substr(std::string_view("Vary").size());

}  // namespace

bool is_http_cors_controlled_response_header(std::string_view name) noexcept {
    switch (name.size()) {
        case 22U:
            return http_ascii_equals_ignore_case(name, "Access-Control-Max-Age");
        case 27U:
            return http_ascii_equals_ignore_case(name, "Access-Control-Allow-Origin");
        case 28U:
            return http_ascii_equals_ignore_case(name, "Access-Control-Allow-Methods") || http_ascii_equals_ignore_case(name, "Access-Control-Allow-Headers");
        case 29U:
            return http_ascii_equals_ignore_case(name, "Access-Control-Expose-Headers");
        case 32U:
            return http_ascii_equals_ignore_case(name, "Access-Control-Allow-Credentials");
        default:
            return false;
    }
}

template <http_cors_policy::token_kind kind>
http_cors_policy::allow_list<kind>::allow_list(std::span<const std::string> tokens) :
    text_(join_tokens(tokens)) {
    if (tokens.size() < 2) {
        return;
    }
    index_.reserve(tokens.size());
    std::size_t offset = 0;
    for (const auto& token : tokens) {
        if (offset != 0) {
            offset += list_separator.size();
        }
        index_.push_back({token_hash(token), offset, token.size()});
        offset += token.size();
    }
    std::ranges::sort(index_, {}, &slice::hash_);
}

template <http_cors_policy::token_kind kind>
std::uint64_t http_cors_policy::allow_list<kind>::token_hash(std::string_view token) noexcept {
    if constexpr (kind == token_kind::method) {
        return detail::fnv1a_accumulate(detail::fnv1a_offset_basis, token);
    } else {
        return detail::http_ascii_case_insensitive_hash(token);
    }
}

template <http_cors_policy::token_kind kind>
bool http_cors_policy::allow_list<kind>::contains(std::string_view token) const noexcept {
    const auto matches = [token](std::string_view candidate) noexcept {
        if constexpr (kind == token_kind::method) {
            return candidate == token;
        } else {
            return http_ascii_equals_ignore_case(candidate, token);
        }
    };
    if (index_.empty()) {
        return !text_.empty() && matches(text_);
    }
    // Hash once even for long common prefixes. A hash hit never authorizes a token.
    const auto hash = token_hash(token);
    auto it = std::ranges::lower_bound(index_, hash, {}, &slice::hash_);
    for (; it != index_.end() && it->hash_ == hash; ++it) {
        if (matches({text_.data() + it->offset_, it->size_})) {
            return true;
        }
    }
    return false;
}

cors_origins& cors_origins::add(kind type, std::string&& value) {
    if (!rules_) {
        throw std::invalid_argument("CORS any() excludes specific origins");
    }
    rules_->push_back({type, std::move(value)});
    return *this;
}

cors_origins& cors_origins::exact(std::string origin) & {
    return add(kind::exact, std::move(origin));
}

cors_origins cors_origins::exact(std::string origin) && {
    exact(std::move(origin));
    return std::move(*this);
}

cors_origins& cors_origins::suffix(std::string pattern) & {
    return add(kind::suffix, std::move(pattern));
}

cors_origins cors_origins::suffix(std::string pattern) && {
    suffix(std::move(pattern));
    return std::move(*this);
}

cors_origins& cors_origins::any() & {
    if (rules_ && !rules_->empty()) {
        throw std::invalid_argument("CORS any() excludes specific origins");
    }
    rules_.reset();
    return *this;
}

cors_origins cors_origins::any() && {
    any();
    return std::move(*this);
}

cors_request_headers cors_request_headers::named(std::vector<std::string> names) {
    cors_request_headers result;
    result.names_ = std::move(names);
    return result;
}

cors_request_headers cors_request_headers::reflect() {
    cors_request_headers result;
    result.names_.reset();
    return result;
}

http_cors_policy::http_cors_policy(const http_cors_policy_options& config) {
    initialize(config);
}

http_cors_policy::http_cors_policy(http_cors_policy_options&& config) {
    initialize(std::move(config));
}

http_cors_policy::http_cors_policy(const http_cors_policy_options& config, std::function<bool(std::string_view)> allow_origin) :
    allow_origin_(std::move(allow_origin)) {
    if (!allow_origin_) {
        throw std::invalid_argument("CORS origin filter must not be empty");
    }
    initialize(config);
}

http_cors_policy& http_cors_policy::operator=(const http_cors_policy& other) {
    // A failed copy must not pair one policy's grants with another's index.
    if (this != &other) {
        *this = http_cors_policy(other);
    }
    return *this;
}

template <typename config_type>
void http_cors_policy::initialize(config_type&& config) {
    auto& rules = config.allowed_origins_.rules_;
    allow_any_origin_ = !rules;
    allow_credentials_ = config.allow_credentials_;
    if (rules && rules->empty() && !allow_origin_) {
        throw std::invalid_argument("CORS policy requires explicit allowed origins or an origin filter");
    }
    if (allow_any_origin_ && (allow_credentials_ || allow_origin_)) {
        throw std::invalid_argument("CORS wildcard origins cannot be combined with credentials or an origin filter");
    }
    constexpr bool move_owned = std::is_rvalue_reference_v<config_type&&>;
    const auto add_suffix = [this](std::string_view pattern) {
        if (pattern.empty()) {
            throw std::invalid_argument("CORS origin suffix must not be empty");
        }
        suffix_rule rule;
        auto rest = pattern;
        if (const auto scheme_pos = rest.find("://"); scheme_pos != std::string_view::npos) {
            const auto scheme = rest.substr(0, scheme_pos);
            if (http_ascii_equals_ignore_case(scheme, "http")) {
                rule.scheme_ = http_scheme::http;
            } else if (http_ascii_equals_ignore_case(scheme, "https")) {
                rule.scheme_ = http_scheme::https;
            } else {
                throw std::invalid_argument("CORS origin suffix scheme must be http or https");
            }
            rest = rest.substr(scheme_pos + 3U);
        }
        if (rest.starts_with("*.")) {
            rule.subdomain_only_ = true;
            rest.remove_prefix(2U);
        } else if (rest.starts_with('.')) {
            rule.subdomain_only_ = true;
            rest.remove_prefix(1U);
        }
        const auto authority = parse_http_authority(rest, http_authority_policy::endpoint);
        if (!authority || authority->host().empty() || authority->host().starts_with('[') || is_valid_http_ipv4_literal(authority->host()) || authority->host().front() == '.' || authority->host().back() == '.') {
            throw std::invalid_argument("CORS origin suffix must name a valid domain");
        }
        rule.host_suffix_ = http_ascii_lowercase(authority->host());
        rule.port_ = authority->port();
        suffix_rules_.push_back(std::move(rule));
    };

    if (rules) {
        for (auto& rule : *rules) {
            if (rule.kind_ == cors_origins::kind::suffix) {
                add_suffix(rule.value_);
            } else {
                if (!is_valid_cors_origin_value(rule.value_)) {
                    throw std::invalid_argument("CORS allowed origin must be a WHATWG serialized origin or null");
                }
                if constexpr (move_owned) {
                    exact_origins_.push_back(std::move(rule.value_));
                } else {
                    exact_origins_.push_back(rule.value_);
                }
            }
        }
        std::ranges::sort(exact_origins_);
    }

    bool any_method = config.allowed_methods_.empty();
    for (const auto& method : config.allowed_methods_) {
        if (!is_valid_http_method_token(method)) {
            throw std::invalid_argument("CORS allowed method must be a valid HTTP method token");
        }
        any_method = any_method || method == "*";
    }
    if (!any_method) {
        allowed_methods_ = allow_list<token_kind::method>(config.allowed_methods_);
    }

    const auto& names = config.allowed_headers_.names_;
    reflect_request_headers_ = !names;
    if (names) {
        for (const auto& name : *names) {
            if (name == "*" || !is_valid_http_header_name(name)) {
                throw std::invalid_argument("CORS allowed header must be a concrete HTTP field name");
            }
        }
        allowed_headers_ = allow_list<token_kind::field_name>(*names);
    }
    for (const auto& expose_name : config.expose_headers_) {
        if (!is_valid_http_header_name(expose_name)) {
            throw std::invalid_argument("CORS exposed header must be a valid HTTP field name");
        }
    }
    joined_expose_headers_ = join_tokens(config.expose_headers_);

    if (config.max_age_.has_value()) {
        if (config.max_age_->count() < 0) {
            throw std::invalid_argument("CORS max age must not be negative");
        }
        std::array<char, max_decimal_size> buffer{};
        const auto formatted = format_decimal(buffer, static_cast<std::uint64_t>(config.max_age_->count()));
        max_age_.assign(formatted);
    }
}

bool http_cors_policy::allows_origin(std::string_view origin) const {
    return matches_origin(origin) && (!allow_origin_ || allow_origin_(origin));
}

bool http_cors_policy::matches_origin(std::string_view origin) const noexcept {
    if (allow_origin_ && exact_origins_.empty() && suffix_rules_.empty()) {
        return is_valid_cors_origin_value(origin);
    }
    // Exact entries were validated at construction and are already in
    // canonical serialized form, including the special "null" value.
    if (exact_origins_.size() == 1 ? exact_origins_.front() == origin : std::ranges::binary_search(exact_origins_, origin)) {
        return true;
    }
    if (origin == "null") {
        return allow_any_origin_;
    }
    if (!allow_any_origin_ && suffix_rules_.empty()) {
        return false;
    }
    const auto parsed = detail::parse_http_serialized_origin(origin);
    if (!parsed) {
        return false;
    }
    if (allow_any_origin_) {
        return true;
    }
    const auto host = parsed->domain_;
    // Suffix rules use URI reg-names, a narrower grammar than WHATWG domains.
    if (host.empty() || !parsed->has_uri_host()) {
        return false;
    }
    const auto scheme = parsed->scheme_;
    const auto port = parsed->effective_port();
    for (const auto& rule : suffix_rules_) {
        if (rule.scheme_ && scheme != (*rule.scheme_ == http_scheme::https ? "https" : "http")) {
            continue;
        }
        if (rule.port_ && port != rule.port_->value()) {
            continue;
        }
        const std::string_view suffix(rule.host_suffix_);
        if (!rule.subdomain_only_ && http_ascii_equals_ignore_case(host, suffix)) {
            return true;
        }
        if (is_dns_subdomain_of(host, suffix)) {
            return true;
        }
    }
    return false;
}

bool http_cors_policy::allows_method(std::string_view method) const noexcept {
    // Fixed lists contain only valid tokens. Methods are case-sensitive (RFC 9110 §9.1).
    return allowed_methods_.text().empty() ? method != "*" && is_valid_http_method_token(method) : allowed_methods_.contains(method);
}

bool http_cors_policy::allows_request_header(std::string_view name) const noexcept {
    return reflect_request_headers_ ? name != "*" && is_valid_http_header_name(name) : allowed_headers_.contains(name);
}

namespace {

template <typename source_type>
[[nodiscard]] bool collect_requested_headers(const http_cors_policy& policy, const source_type& fields, std::size_t maximum, detail::http_field_list_text* reflected) {
    const auto consume = [&](std::string_view remaining) {
        bool saw_name = false;
        for (;;) {
            // Charge empty members too, including the one after a trailing comma.
            if (maximum == 0) {
                return false;
            }
            --maximum;
            const auto member = detail::read_http_field_name_member(remaining);
            if (!member.name_) {
                return false;
            }
            const auto name = *member.name_;
            if (!name.empty()) {
                if (name == "*" || (!policy.reflect_request_headers() && !policy.allows_request_header(name))) {
                    return false;
                }
                saw_name = true;
                if (reflected != nullptr) {
                    reflected->append_member(name);
                }
            }
            if (!member.has_more_) {
                return saw_name;
            }
        }
    };
    if constexpr (std::same_as<source_type, http_request>) {
        return detail::http_request_access::visit_known_headers(fields, detail::http_field_kind::access_control_request_headers, consume);
    } else {
        for (const auto field : fields) {
            if (http_ascii_equals_ignore_case(field.name(), "Access-Control-Request-Headers") && !consume(field.value())) {
                return false;
            }
        }
        return true;
    }
}

}  // namespace

http_cors_preflight_result http_cors_policy::evaluate_preflight(http_cors_preflight_input input, std::size_t max_requested_headers) const {
    const std::array fields{
        http_header_view("Origin", input.origin_.view()),
        http_header_view("Access-Control-Request-Method", input.access_control_request_method_.view()),
        http_header_view("Access-Control-Request-Headers", input.access_control_request_headers_.view()),
    };
    const auto count = http_trim_ows(input.access_control_request_headers_.view()).empty() ? 2U : 3U;
    return evaluate_preflight(input.method_, std::span(fields).first(count), max_requested_headers);
}

http_cors_preflight_result http_cors_policy::evaluate_preflight(borrowed_text method, const http_header_range_view& fields, std::size_t max_requested_headers) const {
    if (method.view() != "OPTIONS") {
        return {};
    }
    preflight_fields preflight;
    for (const auto field : fields) {
        if (http_ascii_equals_ignore_case(field.name(), "Origin")) {
            preflight.origin_.add_occurrence(field.value());
        } else if (http_ascii_equals_ignore_case(field.name(), "Access-Control-Request-Method")) {
            preflight.requested_method_.add_occurrence(field.value());
        }
    }
    return evaluate_preflight_fields(preflight, fields, max_requested_headers);
}

template <typename source_type>
http_cors_preflight_result http_cors_policy::evaluate_preflight_fields(const preflight_fields& preflight, const source_type& fields, std::size_t max_requested_headers) const {
    if (preflight.origin_.status_ != unique_lookup_status::found || preflight.requested_method_.status_ != unique_lookup_status::found) {
        return {};
    }
    const auto origin = http_trim_ows(preflight.origin_.value_);
    const auto requested_method = http_trim_ows(preflight.requested_method_.value_);
    if (!allows_origin(origin) || !allows_method(requested_method)) {
        return {};
    }

    detail::http_field_list_text reflected_headers;
    if (!collect_requested_headers(*this, fields, max_requested_headers, reflect_request_headers_ ? &reflected_headers : nullptr)) {
        return {};
    }

    const auto allow_headers = reflect_request_headers_ ? reflected_headers.view() : allowed_headers_.text();
    const auto allow_origin_value = allow_any_origin_ ? std::string_view("*") : origin;
    const auto allow_methods_value = allowed_methods_.text().empty() ? requested_method : allowed_methods_.text();
    const std::size_t field_count = 3U + static_cast<std::size_t>(allow_credentials_) + static_cast<std::size_t>(!allow_headers.empty()) + static_cast<std::size_t>(!max_age_.empty());
    std::size_t storage_bytes = std::string_view("Access-Control-Allow-Origin").size() + allow_origin_value.size() +
        std::string_view("Access-Control-Allow-Methods").size() + allow_methods_value.size() +
        std::string_view("Vary").size() + preflight_vary.size();
    if (allow_credentials_) {
        storage_bytes += std::string_view("Access-Control-Allow-Credentials").size() + std::string_view("true").size();
    }
    if (!allow_headers.empty()) {
        storage_bytes += std::string_view("Access-Control-Allow-Headers").size() + allow_headers.size();
    }
    if (!max_age_.empty()) {
        storage_bytes += std::string_view("Access-Control-Max-Age").size() + max_age_.size();
    }
    http_header_block headers;
    headers.reserve(field_count, storage_bytes);
    headers.append("Access-Control-Allow-Origin", allow_origin_value);
    if (allow_credentials_) {
        headers.append("Access-Control-Allow-Credentials", "true");
    }
    headers.append("Access-Control-Allow-Methods", allow_methods_value);
    if (!allow_headers.empty()) {
        headers.append("Access-Control-Allow-Headers", allow_headers);
    }
    if (!max_age_.empty()) {
        headers.append("Access-Control-Max-Age", max_age_);
    }
    headers.append("Vary", preflight_vary);

    return http_cors_preflight_result(true, std::move(headers));
}

http_cors_preflight_result http_cors_policy::evaluate_preflight(const http_request& request, std::size_t max_requested_headers) const {
    if (request.known_method() != http_known_method::options || request.path() == "*") {
        return {};
    }
    const preflight_fields preflight{
        .origin_ = detail::http_request_access::unique_known_header(request, detail::http_field_kind::origin),
        .requested_method_ = detail::http_request_access::unique_known_header(request, detail::http_field_kind::access_control_request_method),
    };
    return evaluate_preflight_fields(preflight, request, max_requested_headers);
}

bool http_cors_policy::rewrite_response_headers(borrowed_text request_origin, editable_http_headers response_headers) const {
    const auto origin = http_trim_ows(request_origin.view());
    const bool granted = !origin.empty() && allows_origin(origin);
    // The original block backs a borrowed origin until the candidate commits.
    const auto grants = granted ? 1U + static_cast<unsigned>(allow_credentials_) + static_cast<unsigned>(!joined_expose_headers_.empty()) : 0U;
    response_headers.transact([this, origin, granted](editable_http_headers candidate) {
        candidate.remove_if(is_http_cors_controlled_response_header);
        // Even a wildcard grant depends on a valid Origin being present.
        merge_http_vary_token(candidate, "Origin");
        if (!granted) {
            return;
        }
        candidate.set("Access-Control-Allow-Origin", allow_any_origin_ ? std::string_view("*") : origin);
        if (allow_credentials_) {
            candidate.set("Access-Control-Allow-Credentials", "true");
        }
        if (!joined_expose_headers_.empty()) {
            candidate.set("Access-Control-Expose-Headers", joined_expose_headers_);
        }
    }, 1U + grants);
    return granted;
}

namespace {

void merge_cors_vary(const http_request& request, http_response& response) {
    const bool options = request.known_method() == http_known_method::options;
    // Even a wildcard policy withholds the grant for an invalid Origin.
    // The requested names affect acceptance even with a fixed allowlist.
    static constexpr std::array<std::string_view, 3> vary_tokens{
        "Origin",
        "Access-Control-Request-Method",
        "Access-Control-Request-Headers",
    };
    using batch = detail::http_response_header_batch_access;
    const auto existing = detail::response_known_header_bits(response);
    if ((existing & detail::response_header_vary) == 0) {
        const batch::known_field vary{{"Vary", options ? preflight_vary : vary_tokens.front()}, detail::response_header_vary};
        batch::set_known(response, {&vary, 1});
    } else {
        merge_http_vary_tokens(response, std::span(vary_tokens).first(options ? vary_tokens.size() : 1U));
    }
}

// An automatic OPTIONS response declares the resource's methods via Allow.
// Never turn a broader policy list into authorization for a different method.
[[nodiscard]] bool permits_preflight(const http_request& request, const http_response& response, std::string_view method) noexcept {
    if (!response.status().is_successful() || request.path() == "*") {
        return false;
    }
    if (!detail::response_has_known_header(response, detail::response_header_allow)) {
        return true;  // Explicit OPTIONS handler without a resource method list.
    }
    // Allow is one #method list (RFC 9110 §§5.2, 10.2.1). A match does
    // not excuse a malformed member in a later field line.
    bool found = false;
    for (const auto& header : response.headers()) {
        if (detail::http_response_header_access::known_bit(header) != detail::response_header_allow) {
            continue;
        }
        const auto role = detail::http_response_header_access::field_role(header);
        if (http_visit_token_list(header.value(), role, [&found, method](std::string_view member) noexcept {
            found = found || member == method;
            return true;
        }) != http_field_list_parse_status::ok) {
            return false;
        }
    }
    return found;
}

}  // namespace

http_cors_response_plan::http_cors_response_plan(const http_request& request) noexcept :
    request_(&request) {}

http_cors_response_plan::http_cors_response_plan(const http_request& request, const http_cors_policy& policy) :
    request_(&request) {
    const auto field = detail::http_request_access::unique_known_header(request, detail::http_field_kind::origin);
    if (field.status_ == unique_lookup_status::found) {
        origin_ = http_trim_ows(field.value_);
        if (policy.allows_origin(origin_)) {
            policy_ = &policy;
        }
    }
}

bool http_cors_response_plan::apply(http_response& response) const {
    constexpr auto controlled = detail::response_header_access_control_allow_origin | detail::response_header_access_control_allow_credentials |
        detail::response_header_access_control_allow_methods | detail::response_header_access_control_allow_headers |
        detail::response_header_access_control_expose_headers | detail::response_header_access_control_max_age;
    if ((detail::response_known_header_bits(response) & controlled) != 0) {
        editable_http_headers(response).remove_if(is_http_cors_controlled_response_header);
    }
    merge_cors_vary(*request_, response);
    if (!policy_) {
        return false;
    }

    const bool options = request_->known_method() == http_known_method::options;
    const auto method_field = options ? detail::http_request_access::unique_known_header(*request_, detail::http_field_kind::access_control_request_method) : http_unique_field_lookup{};
    if (method_field.status_ == unique_lookup_status::repeated) {
        return false;
    }
    const bool preflight = method_field.status_ == unique_lookup_status::found;
    const auto requested_method = preflight ? http_trim_ows(method_field.value_) : std::string_view{};
    if (preflight && (!policy_->allows_method(requested_method) || !permits_preflight(*request_, response, requested_method))) {
        return false;
    }
    detail::http_field_list_text reflected_headers;
    if (options && !collect_requested_headers(*policy_, *request_, max_http_header_fields, preflight && policy_->reflect_request_headers_ ? &reflected_headers : nullptr)) {
        return false;
    }

    using batch = detail::http_response_header_batch_access;
    std::array<batch::known_field, 5> additions;
    std::size_t count = 0;
    const auto add = [&](std::uint32_t bit, std::string_view name, std::string_view value) noexcept {
        if (!value.empty()) {
            additions[count++] = {{name, value}, bit};
        }
    };
    add(detail::response_header_access_control_allow_origin, "Access-Control-Allow-Origin", policy_->allow_any_origin_ ? std::string_view("*") : origin_);
    if (policy_->allow_credentials_) {
        add(detail::response_header_access_control_allow_credentials, "Access-Control-Allow-Credentials", "true");
    }
    if (preflight) {
        add(detail::response_header_access_control_allow_methods, "Access-Control-Allow-Methods", requested_method);
        add(detail::response_header_access_control_allow_headers, "Access-Control-Allow-Headers", policy_->reflect_request_headers_ ? reflected_headers.view() : policy_->allowed_headers_.text());
        add(detail::response_header_access_control_max_age, "Access-Control-Max-Age", policy_->max_age_);
    } else {
        add(detail::response_header_access_control_expose_headers, "Access-Control-Expose-Headers", policy_->joined_expose_headers_);
    }
    batch::set_known(response, std::span(additions).first(count));
    return true;
}

}  // namespace ruvia
