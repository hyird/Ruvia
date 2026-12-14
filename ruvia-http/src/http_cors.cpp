#include "ruvia/http_cors.h"

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fnv1a.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_message_access.h"
#include "http_uri_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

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

constexpr char preflight_vary[] = "Origin, Access-Control-Request-Method, Access-Control-Request-Headers";
constexpr auto preflight_vary_bytes = make_cors_header_bytes("Vary", preflight_vary);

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

void merge_http_vary_tokens(editable_http_headers headers, argument_list<std::string_view> tokens) {
    detail::http_header_descriptor_storage<std::string_view, 8> requested;
    bool wildcard = false;
    for (const auto token : tokens) {
        const auto trimmed = http_trim_ows(token);
        if (trimmed.empty()) {
            continue;
        }
        if (!is_valid_http_header_name(trimmed)) {
            throw std::invalid_argument("Vary token must be a valid HTTP field name");
        }
        // A wildcard supersedes the other names, not their validation.
        if (trimmed == "*") {
            wildcard = true;
        } else if (!wildcard && std::ranges::none_of(requested.view(), [trimmed](std::string_view name) noexcept {
            return http_ascii_equals_ignore_case(name, trimmed);
        })) {
            requested.append(trimmed);
        }
    }
    const auto fields = headers.headers();
    if (wildcard) {
        const auto vary = find_unique_http_header(fields, "Vary");
        if (vary.status_ != unique_lookup_status::found || vary.value_ != "*") {
            headers.set("Vary", "*");
        }
        return;
    }
    auto missing = requested.mutable_view();
    if (missing.empty()) {
        return;
    }

    // Mark matches in place so missing names keep their first spelling and
    // order. A single unchanged line needs neither a copy nor a rewrite.
    std::size_t remaining = missing.size();
    std::optional<std::string_view> first;
    bool repeated = false;
    detail::http_field_list_text combined;
    for (const auto field : fields) {
        if (!http_ascii_equals_ignore_case(field.name(), "Vary")) {
            continue;
        }
        const auto listed = http_trim_ows(field.value());
        if (!wildcard) {
            detail::http_visit_comma_separated_tokens(listed, [&](std::string_view member) noexcept {
                if (member == "*") {
                    wildcard = true;
                    return false;
                }
                for (auto& name : missing) {
                    if (http_ascii_equals_ignore_case(name, member)) {
                        name = {};
                        --remaining;
                        break;
                    }
                }
                return true;
            });
        }
        if (!first) {
            first = listed;
            continue;
        }
        if (wildcard) {
            headers.set("Vary", "*");
            return;
        }
        if (!repeated && !first->empty()) {
            combined.append_member(*first);
        }
        repeated = true;
        if (!listed.empty()) {
            combined.append_member(listed);
        }
    }
    if (!repeated) {
        if (wildcard || remaining == 0) {
            return;
        }
        if (first && !first->empty()) {
            combined.append_member(*first);
        } else if (missing.size() == 1) {
            headers.set("Vary", missing.front());
            return;
        }
    }
    for (const auto name : missing) {
        if (!name.empty()) {
            combined.append_member(name);
        }
    }
    headers.set("Vary", combined.view());
}

void merge_http_vary_token(editable_http_headers headers, std::string_view token) {
    merge_http_vary_tokens(headers, std::span<const std::string_view>(&token, 1));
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
    auto hash = detail::fnv1a_offset_basis;
    if constexpr (kind == token_kind::method) {
        return detail::fnv1a_accumulate(hash, token);
    } else {
        for (const char byte : token) {
            hash = detail::fnv1a_accumulate_byte(hash, http_ascii_to_lower(static_cast<unsigned char>(byte)));
        }
        return hash;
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

http_cors_policy::http_cors_policy(const http_cors_policy_options& config) {
    initialize(config);
}

http_cors_policy::http_cors_policy(http_cors_policy_options&& config) {
    initialize(std::move(config));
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
    allow_any_origin_ = config.allow_any_origin_;
    reflect_request_headers_ = config.reflect_request_headers_;
    allow_credentials_ = config.allow_credentials_;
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
        const auto authority = parse_http_authority(rest);
        if (!authority || authority->host().empty() || authority->port_kind() == http_authority_port_kind::empty || authority->host().starts_with('[') || is_valid_http_ipv4_literal(authority->host()) || authority->host().front() == '.' || authority->host().back() == '.') {
            throw std::invalid_argument("CORS origin suffix must name a valid domain");
        }
        rule.host_suffix_ = http_ascii_lowercase(authority->host());
        rule.port_ = authority->port();
        suffix_rules_.push_back(std::move(rule));
    };

    for (auto& origin_entry : config.allowed_origins_) {
        const std::string_view view(origin_entry);
        if (view == "*") {
            allow_any_origin_ = true;
            continue;
        }
        if (view.starts_with("*.") || view.starts_with('.') || view.find("://*.") != std::string_view::npos || view.find("://.") != std::string_view::npos) {
            add_suffix(view);
            continue;
        }
        if (!is_valid_cors_origin_value(view)) {
            throw std::invalid_argument("CORS allowed origin must be a WHATWG serialized origin");
        }
        if constexpr (move_owned) {
            exact_origins_.push_back(std::move(origin_entry));
        } else {
            exact_origins_.emplace_back(view);
        }
    }

    for (const auto& suffix_entry : config.allowed_origin_suffixes_) {
        add_suffix(suffix_entry);
    }
    if (!allow_any_origin_ && exact_origins_.empty() && suffix_rules_.empty()) {
        throw std::invalid_argument("CORS policy requires explicit allowed origins or allow_any_origin_");
    }
    // Fail closed: reflecting every Origin with credentials would let any site
    // read credentialed responses (Fetch forbids "*" with credentials).
    if (allow_any_origin_ && allow_credentials_) {
        throw std::invalid_argument("CORS credentials require an explicit allowed origin list");
    }
    // Preserve multiplicity: the no-Origin fallback requires exactly one entry.
    std::ranges::sort(exact_origins_);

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

    for (const auto& name : config.allowed_headers_) {
        if (!is_valid_http_header_name(name)) {
            throw std::invalid_argument("CORS allowed header must be a valid HTTP field name");
        }
        reflect_request_headers_ = reflect_request_headers_ || name == "*";
    }
    if (!reflect_request_headers_) {
        allowed_headers_ = allow_list<token_kind::field_name>(config.allowed_headers_);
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

bool http_cors_policy::allows_origin(std::string_view origin) const noexcept {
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
    if (host.empty() || !detail::is_valid_reg_name(host)) {
        return false;
    }
    const auto scheme = parsed->scheme_;
    const auto effective_port = parsed->port_.value_or(detail::http_uri_scheme_default_port(scheme));

    for (const auto& rule : suffix_rules_) {
        if (rule.scheme_ && scheme != (*rule.scheme_ == http_scheme::https ? "https" : "http")) {
            continue;
        }
        if (rule.port_.has_value() && effective_port != rule.port_->value()) {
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
    return allowed_methods_.text().empty() ? is_valid_http_method_token(method) : allowed_methods_.contains(method);
}

bool http_cors_policy::allows_request_header(std::string_view name) const noexcept {
    return reflect_request_headers_ ? is_valid_http_header_name(name) : allowed_headers_.contains(name);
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

    static constexpr auto allow_origin_any_bytes = make_cors_header_bytes("Access-Control-Allow-Origin", "*");
    static constexpr auto allow_credentials_true_bytes = make_cors_header_bytes("Access-Control-Allow-Credentials", "true");

    const auto allow_headers = reflect_request_headers_ ? reflected_headers.view() : allowed_headers_.text();
    std::vector<http_header> headers;
    headers.reserve(3U + static_cast<unsigned>(allow_credentials_) + static_cast<unsigned>(!allow_headers.empty()) + static_cast<unsigned>(!max_age_.empty()));
    if (allow_any_origin_) {
        headers.push_back(http_header(allow_origin_any_bytes.data(), 27U, 1U));
    } else {
        headers.emplace_back("Access-Control-Allow-Origin", origin);
    }
    if (allow_credentials_) {
        headers.push_back(http_header(allow_credentials_true_bytes.data(), 32U, 4U));
    }
    headers.emplace_back("Access-Control-Allow-Methods", allowed_methods_.text().empty() ? requested_method : allowed_methods_.text());
    if (!allow_headers.empty()) {
        headers.emplace_back("Access-Control-Allow-Headers", allow_headers);
    }
    if (!max_age_.empty()) {
        headers.emplace_back("Access-Control-Max-Age", max_age_);
    }
    headers.push_back(http_header(preflight_vary_bytes.data(), 4U, sizeof(preflight_vary) - 1));

    return http_cors_preflight_result(true, std::move(headers));
}

http_cors_preflight_result http_cors_policy::evaluate_preflight(const http_request& request, std::size_t max_requested_headers) const {
    if (request.known_method() != http_known_method::options) {
        return {};
    }
    const preflight_fields preflight{
        .origin_ = request.unique_header("Origin"),
        .requested_method_ = request.unique_header("Access-Control-Request-Method"),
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

bool http_cors_policy::apply_response_headers(const http_request& request, http_response& response) const {
    const bool options = request.known_method() == http_known_method::options;
    // Even a wildcard policy withholds the grant for an invalid Origin.
    // The requested names affect acceptance even with a fixed allowlist.
    static constexpr std::array<std::string_view, 3> vary_tokens{
        "Origin",
        "Access-Control-Request-Method",
        "Access-Control-Request-Headers",
    };
    const auto existing = detail::response_known_header_bits(response);
    if ((existing & detail::response_header_vary) == 0) {
        response.header("Vary", options ? std::string_view(preflight_vary) : vary_tokens.front());
    } else {
        merge_http_vary_tokens(response, std::span(vary_tokens).first(options ? vary_tokens.size() : 1U));
    }

    const auto origin_field = request.unique_header("Origin");
    if (origin_field.status_ == unique_lookup_status::repeated) {
        return false;
    }
    const auto origin = origin_field.status_ == unique_lookup_status::found ? std::optional(http_trim_ows(origin_field.value_)) : std::nullopt;
    if (origin.has_value() && !allows_origin(*origin)) {
        return false;
    }
    const auto method_field = options ? request.unique_header("Access-Control-Request-Method") : http_unique_field_lookup{};
    if (method_field.status_ == unique_lookup_status::repeated) {
        return false;
    }
    const auto requested_method = method_field.status_ == unique_lookup_status::found ? std::optional(http_trim_ows(method_field.value_)) : std::nullopt;
    if (requested_method.has_value() && !allows_method(*requested_method)) {
        return false;
    }
    const bool preflight = options && origin.has_value() && requested_method.has_value();
    const bool add_allow_headers = preflight && (existing & detail::response_header_access_control_allow_headers) == 0;
    detail::http_field_list_text reflected_headers;
    if (options && !collect_requested_headers(*this, request, max_http_header_fields, add_allow_headers && reflect_request_headers_ ? &reflected_headers : nullptr)) {
        return false;
    }

    std::array<http_header_view, 5> additions;
    std::size_t count = 0;
    const auto add = [&additions, &count](std::string_view name, std::string_view value) noexcept {
        additions[count++] = http_header_view(name, value);
    };
    bool has_allow_origin = (existing & detail::response_header_access_control_allow_origin) != 0;
    if (!has_allow_origin) {
        if (allow_any_origin_) {
            add("Access-Control-Allow-Origin", "*");
            has_allow_origin = true;
        } else if (origin.has_value()) {
            add("Access-Control-Allow-Origin", *origin);
            has_allow_origin = true;
        } else if (exact_origins_.size() == 1 && suffix_rules_.empty()) {
            add("Access-Control-Allow-Origin", exact_origins_.front());
            has_allow_origin = true;
        }
    }
    if (has_allow_origin && allow_credentials_ && (existing & detail::response_header_access_control_allow_credentials) == 0) {
        add("Access-Control-Allow-Credentials", "true");
    }

    if (preflight) {
        if ((existing & detail::response_header_access_control_allow_methods) == 0) {
            if (!allowed_methods_.text().empty()) {
                add("Access-Control-Allow-Methods", allowed_methods_.text());
            } else if (const auto allow = detail::http_response_header_state_access::known_header_value(response.headers(), detail::response_header_allow); !allow.empty()) {
                add("Access-Control-Allow-Methods", allow);
            } else {
                add("Access-Control-Allow-Methods", *requested_method);
            }
        }
        if (add_allow_headers) {
            const auto allowed = reflect_request_headers_ ? reflected_headers.view() : allowed_headers_.text();
            if (!allowed.empty()) {
                add("Access-Control-Allow-Headers", allowed);
            }
        }
        if (!max_age_.empty() && (existing & detail::response_header_access_control_max_age) == 0) {
            add("Access-Control-Max-Age", max_age_);
        }
    } else if (has_allow_origin && !joined_expose_headers_.empty() && (existing & detail::response_header_access_control_expose_headers) == 0) {
        add("Access-Control-Expose-Headers", joined_expose_headers_);
    }

    if (count == 1) {
        response.header(additions[0].name(), additions[0].value());
    } else if (count > 1) {
        // Allow may borrow the original block, which stays alive until commit.
        editable_http_headers(response).transact([fields = std::span(additions).first(count)](editable_http_headers candidate) {
            for (const auto field : fields) {
                candidate.set(field.name(), field.value());
            }
        }, count);
    }
    return true;
}

}  // namespace ruvia
