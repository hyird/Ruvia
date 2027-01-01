#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_response.h"
#include "ruvia/ip_address.h"

namespace ruvia {

class http_request;
class http_cors_response_plan;

class cors_origins final {
public:
    // A serialized origin or "null". Never interpreted as a suffix pattern.
    cors_origins& exact(std::string origin) &;
    cors_origins exact(std::string origin) &&;
    // Optional http(s) scheme and port; a leading "." or "*." excludes
    // the domain itself. Subdomains always match on a label boundary.
    cors_origins& suffix(std::string pattern) &;
    cors_origins suffix(std::string pattern) &&;
    // Exclusive of exact/suffix rules, credentials and dynamic filters.
    cors_origins& any() &;
    cors_origins any() &&;

private:
    friend class http_cors_policy;
    enum class kind : std::uint8_t { exact,
        suffix };
    struct rule final {
        kind kind_;
        std::string value_;
    };
    cors_origins& add(kind type, std::string&& value);
    std::optional<std::vector<rule>> rules_{std::in_place};  // Disengaged for any().
};

class cors_request_headers final {
public:
    cors_request_headers() = default;
    [[nodiscard]] static cors_request_headers named(std::vector<std::string> names);
    [[nodiscard]] static cors_request_headers reflect();

private:
    friend class http_cors_policy;
    std::optional<std::vector<std::string>> names_{std::in_place};
};

struct http_cors_policy_options final {
    // Required unless a dynamic filter supplies the whole origin rule.
    cors_origins allowed_origins_{};
    // Allowed preflight methods (e.g. "GET", "POST", "OPTIONS"). A "*" entry
    // or empty list allows any concrete method, never a requested literal "*".
    std::vector<std::string> allowed_methods_{};
    // By default no extra preflight headers are permitted.
    cors_request_headers allowed_headers_{};
    std::vector<std::string> expose_headers_{};
    // Credentials require explicit origins, suffixes or a filter. An unrestricted
    // origin rule is rejected at policy construction.
    bool allow_credentials_{false};
    std::optional<std::chrono::seconds> max_age_{};
};

struct http_cors_preflight_input final {
    borrowed_text method_{"OPTIONS"};
    borrowed_text origin_{};
    borrowed_text access_control_request_method_{};
    borrowed_text access_control_request_headers_{};
};

class http_cors_preflight_result final {
public:
    http_cors_preflight_result() noexcept = default;
    http_cors_preflight_result(const http_cors_preflight_result&) = default;
    http_cors_preflight_result& operator=(const http_cors_preflight_result&) = delete;
    http_cors_preflight_result(http_cors_preflight_result&&) noexcept = default;
    http_cors_preflight_result& operator=(http_cors_preflight_result&&) = delete;

    http_cors_preflight_result(bool accepted, http_header_block headers) noexcept :
        headers_(std::move(headers)),
        accepted_(accepted) {}

    [[nodiscard]] constexpr bool accepted() const noexcept {
        return accepted_;
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return accepted_;
    }

    [[nodiscard]] const http_header_block& headers() const& noexcept RUVIA_LIFETIMEBOUND {
        return headers_;
    }
    const http_header_block& headers() const&& = delete;

    [[nodiscard]] http_header_block take_headers() && noexcept {
        accepted_ = false;
        return std::move(headers_);
    }

private:
    http_header_block headers_;
    bool accepted_{false};
};

// Pre-validated CORS policy primitive for per-request preflight
// evaluation and actual response header rewriting.
class http_cors_policy final {
public:
    explicit http_cors_policy(const http_cors_policy_options& config);
    explicit http_cors_policy(http_cors_policy_options&& config);
    // A nonempty filter can supply the whole origin rule or further restrict
    // exact/suffix entries. Never combine a filter with a wildcard origin.
    http_cors_policy(const http_cors_policy_options& config, std::function<bool(std::string_view)> allow_origin);
    http_cors_policy(const http_cors_policy&) = default;
    http_cors_policy(http_cors_policy&&) noexcept = default;
    http_cors_policy& operator=(const http_cors_policy& other);
    http_cors_policy& operator=(http_cors_policy&&) noexcept = default;

    [[nodiscard]] bool allow_any_origin() const noexcept {
        return allow_any_origin_;
    }
    [[nodiscard]] bool allow_credentials() const noexcept {
        return allow_credentials_;
    }
    [[nodiscard]] bool reflect_request_headers() const noexcept {
        return reflect_request_headers_;
    }
    [[nodiscard]] bool allows_origin(std::string_view origin) const;
    [[nodiscard]] bool allows_method(std::string_view method) const noexcept;
    [[nodiscard]] bool allows_request_header(std::string_view name) const noexcept;

    // Counts every comma-separated list element across all
    // Access-Control-Request-Headers field lines, including repeats and empty
    // list elements. A wildcard request name is rejected, never reflected.
    [[nodiscard]] http_cors_preflight_result evaluate_preflight(http_cors_preflight_input input, std::size_t max_requested_headers = max_http_header_fields) const;
    [[nodiscard]] http_cors_preflight_result evaluate_preflight(borrowed_text method, const http_header_range_view& headers, std::size_t max_requested_headers = max_http_header_fields) const;
    [[nodiscard]] http_cors_preflight_result evaluate_preflight(const http_request& request, std::size_t max_requested_headers = max_http_header_fields) const;

    // Removes controlled Access-Control-* headers from the existing response,
    // writes computed CORS headers when the origin is permitted, and merges
    // Vary tokens (such as Origin) without duplicates.
    [[nodiscard]] bool rewrite_response_headers(borrowed_text request_origin, editable_http_headers response_headers) const;

private:
    friend class http_cors_response_plan;
    template <typename config_type>
    void initialize(config_type&& config);
    [[nodiscard]] bool matches_origin(std::string_view origin) const noexcept;

    struct preflight_fields final {
        http_unique_field_lookup origin_;
        http_unique_field_lookup requested_method_;
    };
    template <typename source_type>
    [[nodiscard]] http_cors_preflight_result evaluate_preflight_fields(const preflight_fields& preflight, const source_type& fields, std::size_t max_requested_headers) const;

    struct suffix_rule final {
        std::string host_suffix_;
        std::optional<port_number> port_{};
        std::optional<http_scheme> scheme_{};
        bool subdomain_only_{false};
    };

    enum class token_kind : std::uint8_t { method,
        field_name };

    // The wire value owns the only copy of each token. The index uses offsets
    // so copies and moves of inline strings cannot invalidate it.
    template <token_kind kind>
    class allow_list final {
    public:
        allow_list() = default;
        explicit allow_list(std::span<const std::string> tokens);

        [[nodiscard]] bool contains(std::string_view token) const noexcept;
        [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND {
            return text_;
        }
        std::string_view text() const&& = delete;

    private:
        struct slice final {
            std::uint64_t hash_;
            std::size_t offset_;
            std::size_t size_;
        };
        [[nodiscard]] static std::uint64_t token_hash(std::string_view token) noexcept;

        std::string text_;
        std::vector<slice> index_;
    };

    std::vector<std::string> exact_origins_;
    std::vector<suffix_rule> suffix_rules_;
    allow_list<token_kind::method> allowed_methods_;
    allow_list<token_kind::field_name> allowed_headers_;
    std::string joined_expose_headers_;
    std::string max_age_;
    std::function<bool(std::string_view)> allow_origin_;
    bool allow_any_origin_{false};
    bool reflect_request_headers_{false};
    bool allow_credentials_{false};
};

// Authorize once before dispatch, then enforce the decision on the final
// response, including replacements. Both inputs must remain alive and unchanged.
// Without a policy this is a denial, not an unrestricted grant.
class http_cors_response_plan final {
public:
    explicit http_cors_response_plan(const http_request& request RUVIA_LIFETIMEBOUND) noexcept;
    http_cors_response_plan(const http_request& request RUVIA_LIFETIMEBOUND, const http_cors_policy& policy RUVIA_LIFETIMEBOUND);
    http_cors_response_plan(const http_request&&) = delete;
    http_cors_response_plan(const http_request&&, const http_cors_policy&) = delete;
    http_cors_response_plan(const http_request&, const http_cors_policy&&) = delete;

    // Replace controlled fields and merge Vary even on denial. Preflight
    // grants only the requested method on a successful resource response,
    // subject to its Allow field when present.
    [[nodiscard]] bool apply(http_response& response) const;

private:
    const http_request* request_;
    const http_cors_policy* policy_{};
    std::string_view origin_{};
};

[[nodiscard]] bool is_http_cors_controlled_response_header(std::string_view name) noexcept;

// Adds the Vary tokens the block does not list yet, leaving one combined Vary
// line; "*" replaces every Vary line.
void merge_http_vary_tokens(editable_http_headers headers, argument_list<std::string_view> tokens);
void merge_http_vary_token(editable_http_headers headers, std::string_view token);
}  // namespace ruvia
