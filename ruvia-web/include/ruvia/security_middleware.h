#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/http_cookie.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_header.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/middleware.h"
#include "ruvia/task.h"

namespace ruvia {

class context;
class http_response;
class upgraded_context;

// Installs a request-local decision before dispatch. The response tail applies
// it after route selection and response overrides, including automatic OPTIONS.
class cors_middleware final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    explicit cors_middleware(const http_cors_policy_options& config);
    cors_middleware(const http_cors_policy_options& config, std::function<bool(std::string_view)> allow_origin);
    cors_middleware(const cors_middleware& other);
    cors_middleware& operator=(const cors_middleware&) = delete;
    cors_middleware& operator=(cors_middleware&&) = delete;

    [[nodiscard]] task<void> invoke(context& c, next& next) const;

private:
    const std::shared_ptr<const http_cors_policy> policy_;
};

inline constexpr std::size_t min_csrf_secret_bytes = 32;

struct csrf_config final {
    std::string cookie_name_{"XSRF-TOKEN"};
    // Must be a script-supplied custom request header field; construction rejects
    // CORS-safelisted, forbidden browser, and ambient/proxy-injected names
    // (case-insensitively).
    std::string header_name_{"X-XSRF-TOKEN"};
    // Required HMAC-SHA256 signing key (>= min_csrf_secret_bytes) shared across
    // all workers and routes serving the same CSRF boundary. Use
    // csrf_config::generate_secret() once at startup for an ephemeral secret.
    std::string secret_{};
    // Optional previous HMAC-SHA256 key accepted during secret rotation.
    std::string previous_secret_{};
    // Validity window of issued timestamped HMAC CSRF tokens.
    std::chrono::seconds ttl_{std::chrono::hours(12)};
    // Maximum allowed positive clock skew for token timestamps.
    std::chrono::seconds max_clock_skew_{std::chrono::minutes(5)};
    // Cookie SameSite attribute (Strict or Lax; None is rejected).
    cookie_same_site same_site_{cookie_same_site::lax};
    // Enables "__Host-" cookie prefix (with Secure, Path=/, no Domain) on HTTPS.
    bool host_prefix_on_https_{true};
    // Emits HttpOnly on the CSRF cookie. Defaults to false for JavaScript
    // double-submit cookies; set true when server endpoints / templates supply
    // the active token via try_csrf_token(c).
    bool http_only_{false};
    // Enforces Origin and Sec-Fetch-Site same-origin validation on unsafe methods.
    bool verify_origin_{true};
    // When true, unsafe requests carrying neither Origin nor Sec-Fetch-Site
    // are rejected instead of falling back to token-only verification.
    bool require_origin_or_fetch_site_{false};
    // Explicit additional trusted origins ("https://app.example.com") allowed
    // alongside exact same-origin requests.
    std::vector<std::string> trusted_origins_{};

    // Generates a 32-byte CSPRNG HMAC key suitable for `secret_`.
    [[nodiscard]] static std::string generate_secret();
};

// Stateless CSRF protection combining:
//  - HMAC-SHA256 signed timestamped tokens (stateless across session creation
//    and rotation);
//  - Origin and Sec-Fetch-Site same-origin validation on unsafe methods;
//  - Double-submit verification in constant time;
//  - "__Host-" prefixed cookie with Secure, SameSite, and optional HttpOnly
//    over HTTPS.
// Rejection responds via c.respond_error(http_error_view{...}) with 403 and
// short-circuits without throwing.
// Copy-constructible with immutable configuration so value registration across
// multiple workers shares one consistent key without ever leaving a moved-from
// Fail-Open shell.
class csrf_middleware final {
public:
    explicit csrf_middleware(const csrf_config& config);

    csrf_middleware(const csrf_middleware&) = default;
    csrf_middleware(csrf_middleware&&) noexcept = default;
    csrf_middleware& operator=(const csrf_middleware&) = delete;
    csrf_middleware& operator=(csrf_middleware&&) = delete;

    [[nodiscard]] task<void> invoke(context& c, next& next) const;

private:
    struct parsed_origin final {
        std::string scheme_;
        std::string host_;
        std::uint16_t port_{0};
    };

    [[nodiscard]] static const csrf_config& validate(const csrf_config& source);
    [[nodiscard]] static std::vector<parsed_origin> parse_trusted_origins(const csrf_config& source);

    const std::string cookie_name_;
    const std::string https_wire_cookie_name_;
    const std::string header_name_;
    const std::string secret_;
    const std::string previous_secret_;
    const std::chrono::seconds ttl_;
    const std::chrono::seconds max_clock_skew_;
    const cookie_same_site same_site_;
    const bool host_prefix_on_https_;
    const bool http_only_;
    const bool verify_origin_;
    const bool require_origin_or_fetch_site_;
    const std::vector<parsed_origin> trusted_origins_;
};

// Returns the active CSRF token minted or verified for `c`, if csrf_middleware
// ran on the request.
[[nodiscard]] std::optional<std::string_view> try_csrf_token(const context& c RUVIA_LIFETIMEBOUND) noexcept;
[[nodiscard]] std::optional<std::string_view> try_csrf_token(const upgraded_context& c RUVIA_LIFETIMEBOUND) noexcept;
std::optional<std::string_view> try_csrf_token(const context&&) = delete;
std::optional<std::string_view> try_csrf_token(const upgraded_context&&) = delete;

// Legacy browser XSS filters can introduce vulnerabilities in otherwise safe
// pages. Modern policy either emits X-XSS-Protection: 0 to disable the obsolete
// auditor, or omits the obsolete header entirely for clients that ignore it.
enum class xss_protection_header_policy : std::uint8_t {
    emit_disabled,
    omit,
};

enum class default_security_header_policy : std::uint8_t {
    omit,
    emit_default,
};

enum class security_header_conflict_policy : std::uint8_t {
    preserve_existing,
    replace_existing,
};

struct security_headers_config final {
    default_security_header_policy content_type_options_header_ = default_security_header_policy::emit_default;
    default_security_header_policy frame_options_header_ = default_security_header_policy::emit_default;
    // Emitted only for requests received over TLS. Plain HTTP responses must
    // never carry Strict-Transport-Security.
    default_security_header_policy strict_transport_security_header_ = default_security_header_policy::emit_default;
    xss_protection_header_policy xss_protection_header_ = xss_protection_header_policy::emit_disabled;

    std::string content_security_policy_{"default-src 'self'"};
    std::string referrer_policy_{"strict-origin-when-cross-origin"};
    std::string permissions_policy_{"geolocation=(), microphone=(), camera=()"};

    std::vector<http_header> custom_headers_{};
    security_header_conflict_policy existing_headers_ = security_header_conflict_policy::preserve_existing;
};

// Registered app-wide with the defaults as `app().use<security_headers_middleware>()`,
// with arguments as `app().use<security_headers_middleware>(config)`, or by value.
// Copy-constructible with immutable members so moving/copying never empties CSP
// or custom header strings into a silent Fail-Open state.
class security_headers_middleware final {
public:
    // A 404 is a response to an attacker-reachable URL like any other, so it
    // needs the same CSP, frame and referrer policy a matched route gets. CORS
    // follows the same response-layer rule for unmatched requests.
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    security_headers_middleware();
    explicit security_headers_middleware(const security_headers_config& config);

    security_headers_middleware(const security_headers_middleware&) = default;
    security_headers_middleware& operator=(const security_headers_middleware&) = delete;
    security_headers_middleware& operator=(security_headers_middleware&&) = delete;

    [[nodiscard]] task<void> invoke(context& context, next& next) const;

private:
    const bool replace_existing_;
    const std::shared_ptr<const http_response> secure_;
    const std::shared_ptr<const http_response> plain_;
};

}  // namespace ruvia
