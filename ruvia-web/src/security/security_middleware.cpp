#include "ruvia/security_middleware.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <openssl/crypto.h>

#include "context/context_access.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_error.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/middleware.h"
#include "ruvia/task.h"

namespace ruvia {

cors_middleware::cors_middleware(const http_cors_policy_options& config) :
    policy_(std::make_shared<const http_cors_policy>(config)) {}

cors_middleware::cors_middleware(const http_cors_policy_options& config, std::function<bool(std::string_view)> allow_origin) :
    policy_(std::make_shared<const http_cors_policy>(config, std::move(allow_origin))) {}

namespace {

[[nodiscard]] task<void> apply_cors(std::shared_ptr<const http_cors_policy> policy, context& c, next& next_value) {
    detail::context_access::services(c).cors().bind(policy);
    co_await next_value();
}

}  // namespace

task<void> cors_middleware::invoke(context& c, next& next_value) const {
    if (!policy_) {
        throw std::logic_error("moved-from cors_middleware cannot be invoked");
    }
    return detail::context_access::capability_scope(c).attach(apply_cors(policy_, c, next_value));
}

namespace {

inline constexpr std::size_t csrf_nonce_bytes = 16;
inline constexpr std::size_t csrf_nonce_hex_size = csrf_nonce_bytes * 2;
inline constexpr std::size_t csrf_mac_b64url_size = 43;

struct csrf_token_binding final {
    std::string_view token_{};
};

[[nodiscard]] bool is_csrf_token_header(std::string_view name) noexcept {
    for (const std::string_view prefix : {"sec-", "proxy-", "access-control-request-", "x-forwarded-"}) {
        if (name.size() >= prefix.size() && http_ascii_equals_ignore_case(name.substr(0, prefix.size()), prefix)) {
            return false;
        }
    }
    for (const std::string_view reserved : {"accept", "accept-language", "content-language", "content-type", "range", "accept-charset", "accept-encoding", "connection", "content-length", "cookie", "cookie2", "date", "dnt", "expect", "host", "keep-alive", "origin", "permissions-policy", "referer", "set-cookie", "te", "trailer", "transfer-encoding", "upgrade", "via", "user-agent", "priority", "save-data", "device-memory", "dpr", "width", "viewport-width", "downlink", "ect", "rtt", "forwarded", "x-real-ip", "x-requested-with"}) {
        if (http_ascii_equals_ignore_case(name, reserved)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool parse_serialized_origin(std::string_view origin, std::string& scheme_out, std::string_view& host_out, std::uint16_t& port_out) {
    if (origin == "null") {
        return false;
    }
    const auto sep = origin.find("://");
    if (sep == std::string_view::npos || sep == 0) {
        return false;
    }
    const auto raw_scheme = origin.substr(0, sep);
    std::uint16_t default_port = 0;
    if (http_ascii_equals_ignore_case(raw_scheme, "https")) {
        scheme_out = "https";
        default_port = 443;
    } else if (http_ascii_equals_ignore_case(raw_scheme, "http")) {
        scheme_out = "http";
        default_port = 80;
    } else {
        return false;
    }
    const auto authority = parse_http_authority(borrowed_text(origin.substr(sep + 3)), http_authority_policy::endpoint);
    if (!authority) {
        return false;
    }
    host_out = authority->host();
    port_out = authority->effective_port(port_number(default_port)).value();
    return true;
}

[[nodiscard]] std::string_view compute_csrf_mac_b64url(byte_view key, std::string_view timestamp_text, std::string_view nonce_hex, std::array<char, csrf_mac_b64url_size>& out) {
    // Domain-separated message binds the token version, issue timestamp, and nonce.
    constexpr std::string_view prefix = "ruvia-csrf-v1|a|";
    const std::size_t message_size = prefix.size() + timestamp_text.size() + 1U + nonce_hex.size();
    std::array<char, prefix.size() + max_decimal_size + 1 + csrf_nonce_hex_size> message;
    char* cursor = std::copy_n(prefix.data(), prefix.size(), message.data());
    cursor = std::copy_n(timestamp_text.data(), timestamp_text.size(), cursor);
    *cursor++ = '|';
    std::copy_n(nonce_hex.data(), nonce_hex.size(), cursor);

    std::array<std::byte, hmac_digest_size(hmac_digest::sha256)> mac{};
    if (!compute_hmac(hmac_digest::sha256, key, as_bytes(std::string_view(message.data(), message_size)), mac)) {
        throw std::runtime_error("CSRF HMAC computation failed");
    }
    return base64_encode(out, mac, base64_charset::url_safe, base64_padding::forbidden);
}

[[nodiscard]] std::string mint_csrf_token(byte_view key) {
    const auto now_seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::array<char, max_decimal_size> ts_buf{};
    const auto ts_text = format_decimal(ts_buf, static_cast<std::uint64_t>(now_seconds < 0 ? 0 : now_seconds));

    std::array<std::byte, csrf_nonce_bytes> nonce_raw{};
    if (!fill_random_bytes(nonce_raw)) {
        throw std::runtime_error("CSRF nonce generation failed");
    }
    std::array<char, csrf_nonce_hex_size> nonce_buf{};
    const auto nonce_hex = encode_lower_hex(nonce_buf, nonce_raw);
    std::array<char, csrf_mac_b64url_size> mac_buf{};
    const auto mac = compute_csrf_mac_b64url(key, ts_text, nonce_hex, mac_buf);

    std::string token;
    token.reserve(3 + ts_text.size() + 1 + nonce_hex.size() + 1 + mac.size());
    token.append("1a.");
    token.append(ts_text);
    token.push_back('.');
    token.append(nonce_hex);
    token.push_back('.');
    token.append(mac);
    return token;
}

enum class csrf_verification_result : std::uint8_t {
    invalid,
    valid_primary,
    valid_previous,
};

[[nodiscard]] csrf_verification_result verify_csrf_token_hmac(byte_view primary_key, byte_view previous_key, std::string_view token, std::chrono::seconds ttl, std::chrono::seconds max_clock_skew) {
    if (token.size() < 3 + 1 + 1 + csrf_nonce_hex_size + 1 + csrf_mac_b64url_size || !token.starts_with("1a.")) {
        return csrf_verification_result::invalid;
    }
    const auto dot2 = token.find('.', 3);
    if (dot2 == std::string_view::npos) {
        return csrf_verification_result::invalid;
    }
    const auto ts_text = token.substr(3, dot2 - 3);
    if (ts_text.empty() || ts_text.size() > max_decimal_size) {
        return csrf_verification_result::invalid;
    }
    std::int64_t issued_seconds = 0;
    const auto [ts_ptr, ts_ec] = std::from_chars(ts_text.data(), ts_text.data() + ts_text.size(), issued_seconds, 10);
    if (ts_ec != std::errc{} || ts_ptr != ts_text.data() + ts_text.size() || issued_seconds < 0) {
        return csrf_verification_result::invalid;
    }
    const auto dot3 = token.find('.', dot2 + 1);
    if (dot3 == std::string_view::npos) {
        return csrf_verification_result::invalid;
    }
    const auto nonce_hex = token.substr(dot2 + 1, dot3 - dot2 - 1);
    if (nonce_hex.size() != csrf_nonce_hex_size) {
        return csrf_verification_result::invalid;
    }
    for (const char ch : nonce_hex) {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
            return csrf_verification_result::invalid;
        }
    }
    const auto provided_mac = token.substr(dot3 + 1);
    if (provided_mac.size() != csrf_mac_b64url_size) {
        return csrf_verification_result::invalid;
    }

    const auto raw_now_seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto now_seconds = raw_now_seconds < 0 ? std::int64_t{0} : raw_now_seconds;
    if (issued_seconds > now_seconds) {
        if (issued_seconds - now_seconds > max_clock_skew.count()) {
            return csrf_verification_result::invalid;
        }
    } else if (now_seconds - issued_seconds > ttl.count()) {
        return csrf_verification_result::invalid;
    }

    std::array<char, csrf_mac_b64url_size> expected_buf{};
    const auto expected_primary = compute_csrf_mac_b64url(primary_key, ts_text, nonce_hex, expected_buf);
    if (constant_time_bytes_equal(provided_mac, expected_primary)) {
        return csrf_verification_result::valid_primary;
    }
    if (!previous_key.empty()) {
        const auto expected_prev = compute_csrf_mac_b64url(previous_key, ts_text, nonce_hex, expected_buf);
        if (constant_time_bytes_equal(provided_mac, expected_prev)) {
            return csrf_verification_result::valid_previous;
        }
    }
    return csrf_verification_result::invalid;
}

[[nodiscard]] task<void> reject_csrf(context& c, std::string_view code, std::string_view message) {
    return c.response().respond_error(http_error_view{.status_ = http_status::forbidden, .code_ = code, .message_ = message});
}

struct csrf_parsed_origin final {
    std::string scheme_;
    std::string host_;
    std::uint16_t port_{0};
};

[[nodiscard]] const csrf_config& validate_csrf_config(const csrf_config& source_value) {
    if (!is_valid_http_header_name(source_value.cookie_name_)) {
        throw std::invalid_argument("CSRF cookie name must be a valid HTTP token");
    }
    if (cookie_name_prefix(source_value.cookie_name_).has_value()) {
        throw std::invalid_argument("CSRF cookie_name_ must not specify a manual __Host- or __Secure- prefix; use host_prefix_on_https_");
    }
    if (!is_valid_http_header_name(source_value.header_name_)) {
        throw std::invalid_argument("CSRF header name must be a valid HTTP field name");
    }
    if (!is_csrf_token_header(source_value.header_name_)) {
        throw std::invalid_argument("CSRF token requires a script-supplied custom request field");
    }
    if (source_value.secret_.size() < min_hmac_sha256_secret_bytes || source_value.secret_.size() > hmac_max_input_size) {
        throw std::invalid_argument("CSRF HMAC secret must be between 32 bytes and hmac_max_input_size");
    }
    if (!source_value.previous_secret_.empty() && (source_value.previous_secret_.size() < min_hmac_sha256_secret_bytes || source_value.previous_secret_.size() > hmac_max_input_size)) {
        throw std::invalid_argument("CSRF previous_secret_ must be between 32 bytes and hmac_max_input_size");
    }
    if (source_value.ttl_.count() <= 0) {
        throw std::invalid_argument("CSRF token TTL must be positive");
    }
    if (source_value.max_clock_skew_.count() < 0) {
        throw std::invalid_argument("CSRF max clock skew must not be negative");
    }
    if (source_value.same_site_ != cookie_same_site::lax && source_value.same_site_ != cookie_same_site::strict) {
        throw std::invalid_argument("CSRF cookie SameSite must be Lax or Strict");
    }
    for (const auto& origin : source_value.trusted_origins_) {
        std::string scheme;
        std::string_view host;
        std::uint16_t port = 0;
        if (!parse_serialized_origin(origin, scheme, host, port)) {
            throw std::invalid_argument("CSRF trusted origin is invalid");
        }
    }
    return source_value;
}

[[nodiscard]] std::vector<csrf_parsed_origin> parse_csrf_trusted_origins(const csrf_config& source_value) {
    std::vector<csrf_parsed_origin> origins;
    origins.reserve(source_value.trusted_origins_.size());
    for (const auto& origin : source_value.trusted_origins_) {
        csrf_parsed_origin parsed;
        std::string_view host;
        (void)parse_serialized_origin(origin, parsed.scheme_, host, parsed.port_);
        parsed.host_.assign(host);
        origins.push_back(std::move(parsed));
    }
    return origins;
}

}  // namespace

std::string csrf_config::generate_secret() {
    return generate_secret_bytes(min_hmac_sha256_secret_bytes);
}

struct csrf_middleware::state final {
    explicit state(const csrf_config& config) :
        cookie_name_(validate_csrf_config(config).cookie_name_),
        https_wire_cookie_name_("__Host-" + cookie_name_),
        header_name_(config.header_name_),
        secret_(config.secret_),
        previous_secret_(config.previous_secret_),
        ttl_(config.ttl_),
        max_clock_skew_(config.max_clock_skew_),
        same_site_(config.same_site_),
        host_prefix_on_https_(config.host_prefix_on_https_),
        http_only_(config.http_only_),
        verify_origin_(config.verify_origin_),
        require_origin_or_fetch_site_(config.require_origin_or_fetch_site_),
        trusted_origins_(parse_csrf_trusted_origins(config)) {}

    ~state() {
        if (!secret_.empty()) {
            OPENSSL_cleanse(secret_.data(), secret_.size());
        }
        if (!previous_secret_.empty()) {
            OPENSSL_cleanse(previous_secret_.data(), previous_secret_.size());
        }
    }

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    [[nodiscard]] static task<void> apply(std::shared_ptr<const state> state_ref, context& c, next& next_value);

    std::string cookie_name_;
    std::string https_wire_cookie_name_;
    std::string header_name_;
    std::string secret_;
    std::string previous_secret_;
    std::chrono::seconds ttl_;
    std::chrono::seconds max_clock_skew_;
    cookie_same_site same_site_;
    bool host_prefix_on_https_;
    bool http_only_;
    bool verify_origin_;
    bool require_origin_or_fetch_site_;
    std::vector<csrf_parsed_origin> trusted_origins_;
};

csrf_middleware::csrf_middleware(const csrf_config& config) :
    state_(std::make_shared<const state>(config)) {}

task<void> csrf_middleware::invoke(context& c, next& next_value) const {
    if (!state_) {
        throw std::logic_error("moved-from csrf_middleware cannot be invoked");
    }
    return detail::context_access::capability_scope(c).attach(state::apply(state_, c, next_value));
}

task<void> csrf_middleware::state::apply(std::shared_ptr<const state> state_ref, context& c, next& next_value) {
    const auto method = c.request().known_method();
    const bool safe = method == http_known_method::get || method == http_known_method::head || method == http_known_method::options;
    const auto connection = c.transport().connection();
    const bool secure_transport = connection.scheme() == http_scheme::https;
    const bool use_host_prefix = secure_transport && state_ref->host_prefix_on_https_;
    const std::string_view wire_cookie_name = use_host_prefix ? std::string_view(state_ref->https_wire_cookie_name_) : std::string_view(state_ref->cookie_name_);

    const byte_view primary_key = as_bytes(state_ref->secret_);
    const byte_view previous_key = state_ref->previous_secret_.empty() ? byte_view{} : as_bytes(state_ref->previous_secret_);

    // Repeated CSRF cookies never resolve unambiguously.
    const auto cookie = c.request().unique_cookie(wire_cookie_name);
    if (cookie.status_ == unique_lookup_status::repeated) {
        co_await reject_csrf(c, "csrf_token_mismatch", "CSRF cookie must not be repeated");
        co_return;
    }

    if (!safe) {
        if (state_ref->verify_origin_) {
            const auto origin_hdr = c.request().unique_header("Origin");
            const auto fetch_site = c.request().unique_header("Sec-Fetch-Site");
            if (origin_hdr.status_ == unique_lookup_status::repeated || fetch_site.status_ == unique_lookup_status::repeated) {
                co_await reject_csrf(c, "csrf_origin_mismatch", "CSRF origin metadata headers must not be repeated");
                co_return;
            }
            const bool has_origin = origin_hdr.status_ == unique_lookup_status::found;
            const bool has_fetch_site = fetch_site.status_ == unique_lookup_status::found;
            if (!has_origin && !has_fetch_site) {
                if (state_ref->require_origin_or_fetch_site_) {
                    co_await reject_csrf(c, "csrf_origin_missing", "Origin or Sec-Fetch-Site header is required");
                    co_return;
                }
            } else {
                const auto is_trusted_origin = [&](std::string_view scheme, std::string_view host, std::uint16_t port) noexcept {
                    for (const auto& trusted : state_ref->trusted_origins_) {
                        if (trusted.scheme_ == scheme && trusted.port_ == port && http_authorities_equal(borrowed_text(trusted.host_), borrowed_text(host), std::nullopt)) {
                            return true;
                        }
                    }
                    return false;
                };

                bool origin_trusted = false;
                if (has_origin) {
                    std::string origin_scheme;
                    std::string_view origin_host;
                    std::uint16_t origin_port = 0;
                    if (!parse_serialized_origin(origin_hdr.value_, origin_scheme, origin_host, origin_port)) {
                        co_await reject_csrf(c, "csrf_origin_mismatch", "request Origin header is invalid or opaque");
                        co_return;
                    }
                    if (is_trusted_origin(origin_scheme, origin_host, origin_port)) {
                        origin_trusted = true;
                    } else {
                        const auto expected_scheme = secure_transport ? std::string_view("https") : std::string_view("http");
                        const auto host_hdr = c.request().unique_header("Host");
                        const std::string_view req_authority = c.request().authority();
                        const std::string_view authority = !req_authority.empty() ? req_authority : (host_hdr.status_ == unique_lookup_status::found ? host_hdr.value_ : std::string_view{});
                        if (host_hdr.status_ == unique_lookup_status::repeated || authority.empty()) {
                            co_await reject_csrf(c, "csrf_origin_mismatch", "cannot verify Origin against ambiguous request authority");
                            co_return;
                        }
                        const std::uint16_t default_port = secure_transport ? 443 : 80;
                        const auto expected_authority = parse_http_authority(borrowed_text(authority), http_authority_policy::rfc);
                        if (!expected_authority || expected_authority->effective_port(port_number(default_port)).value() == 0) {
                            co_await reject_csrf(c, "csrf_origin_mismatch", "request Host header is invalid");
                            co_return;
                        }
                        if (origin_scheme != expected_scheme ||
                            origin_port != expected_authority->effective_port(port_number(default_port)).value() ||
                            !http_authorities_equal(borrowed_text(origin_host), borrowed_text(expected_authority->host()), std::nullopt)) {
                            co_await reject_csrf(c, "csrf_origin_mismatch", "request Origin does not match target origin");
                            co_return;
                        }
                    }
                }

                if (has_fetch_site && !http_ascii_equals_ignore_case(fetch_site.value_, "same-origin") && !origin_trusted) {
                    co_await reject_csrf(c, "csrf_origin_mismatch", "Sec-Fetch-Site rejected cross-origin or same-site state change");
                    co_return;
                }
            }
        }

        const auto header_value = c.request().unique_header(state_ref->header_name_);
        const bool cookie_valid = cookie.status_ == unique_lookup_status::found &&
            verify_csrf_token_hmac(primary_key, previous_key, cookie.value_, state_ref->ttl_, state_ref->max_clock_skew_) != csrf_verification_result::invalid;
        if (!cookie_valid || header_value.status_ != unique_lookup_status::found || header_value.value_.empty() || !constant_time_bytes_equal(cookie.value_, header_value.value_)) {
            co_await reject_csrf(c, "csrf_token_mismatch", "CSRF token missing, expired, or invalid");
            co_return;
        }

        const csrf_token_binding binding{cookie.value_};
        const auto state_guard = c.state().bind(binding);
        co_await next_value();
        co_return;
    }

    std::string minted_token;
    std::string_view active_token;
    // Rotate tokens signed with previous_secret_ onto primary_key on safe
    // requests so clients seamlessly migrate before previous_secret_ is retired.
    if (cookie.status_ == unique_lookup_status::found &&
        verify_csrf_token_hmac(primary_key, previous_key, cookie.value_, state_ref->ttl_, state_ref->max_clock_skew_) == csrf_verification_result::valid_primary) {
        active_token = cookie.value_;
    } else {
        minted_token = mint_csrf_token(primary_key);
        active_token = minted_token;
        const cookie_options options{
            .path_ = "/",
            .same_site_ = state_ref->same_site_,
            .prefix_ = use_host_prefix ? std::optional<cookie_prefix>(cookie_prefix::host) : std::nullopt,
            .http_only_ = state_ref->http_only_ ? cookie_attribute_policy::emit : cookie_attribute_policy::omit,
            .secure_ = secure_transport ? cookie_attribute_policy::emit : cookie_attribute_policy::omit,
        };
        c.response().overrides().set_cookie({.name_ = state_ref->cookie_name_, .value_ = active_token, .attributes_ = options});
    }

    const csrf_token_binding binding{active_token};
    const auto state_guard = c.state().bind(binding);
    co_await next_value();
}

std::optional<std::string_view> try_csrf_token(const context& c) noexcept {
    if (const auto* binding = c.state().try_get<csrf_token_binding>()) {
        return binding->token_;
    }
    return std::nullopt;
}

std::optional<std::string_view> try_csrf_token(const buffered_context& c) noexcept {
    if (const auto* binding = c.state().try_get<csrf_token_binding>()) {
        return binding->token_;
    }
    return std::nullopt;
}

std::optional<std::string_view> try_csrf_token(const stream_context& c) noexcept {
    if (const auto* binding = c.state().try_get<csrf_token_binding>()) {
        return binding->token_;
    }
    return std::nullopt;
}

std::optional<std::string_view> try_csrf_token(const upgraded_context& c) noexcept {
    if (const auto* binding = c.state().try_get<csrf_token_binding>()) {
        return binding->token_;
    }
    return std::nullopt;
}

namespace {

constexpr std::string_view content_security_policy_name = "Content-Security-Policy";
constexpr std::string_view referrer_policy_name = "Referrer-Policy";
constexpr std::string_view permissions_policy_name = "Permissions-Policy";
constexpr std::string_view strict_transport_security_name = "Strict-Transport-Security";

[[nodiscard]] bool emits_default_security_header(default_security_header_policy policy) {
    switch (policy) {
        case default_security_header_policy::emit_default:
            return true;
        case default_security_header_policy::omit:
            return false;
        default:
            throw std::invalid_argument("default security header policy is invalid");
    }
}

[[nodiscard]] bool replaces_existing_security_header(security_header_conflict_policy policy) {
    switch (policy) {
        case security_header_conflict_policy::preserve_existing:
            return false;
        case security_header_conflict_policy::replace_existing:
            return true;
        default:
            throw std::invalid_argument("security header conflict policy is invalid");
    }
}

[[nodiscard]] std::shared_ptr<const http_response> make_security_headers(const security_headers_config& config) {
    auto response = std::make_shared<http_response>();
    if (emits_default_security_header(config.content_type_options_header_)) {
        response->header("X-Content-Type-Options", "nosniff");
    }
    if (emits_default_security_header(config.frame_options_header_)) {
        response->header("X-Frame-Options", "DENY");
    }
    if (emits_default_security_header(config.strict_transport_security_header_)) {
        response->header(strict_transport_security_name, "max-age=31536000; includeSubDomains");
    }
    switch (config.xss_protection_header_) {
        case xss_protection_header_policy::emit_disabled:
            response->header("X-XSS-Protection", "0");
            break;
        case xss_protection_header_policy::omit:
            break;
        default:
            throw std::invalid_argument("X-XSS-Protection header policy is invalid");
    }
    if (!config.content_security_policy_.empty()) {
        response->header(content_security_policy_name, config.content_security_policy_);
    }
    if (!config.referrer_policy_.empty()) {
        response->header(referrer_policy_name, config.referrer_policy_);
    }
    if (!config.permissions_policy_.empty()) {
        response->header(permissions_policy_name, config.permissions_policy_);
    }
    for (const auto& field : config.custom_headers_) {
        response->header(field.name(), field.value());
    }
    return response;
}

[[nodiscard]] std::shared_ptr<const http_response> plain_security_headers(std::shared_ptr<const http_response> secure) {
    if (!secure->header(strict_transport_security_name)) {
        return secure;
    }
    auto plain = std::make_shared<http_response>();
    plain->commit_headers(secure->headers().clone());
    plain->remove_header(strict_transport_security_name);
    return plain;
}

}  // namespace

struct security_headers_middleware::state final {
    explicit state(const security_headers_config& config) :
        replace_existing_(replaces_existing_security_header(config.existing_headers_)),
        secure_(make_security_headers(config)),
        plain_(plain_security_headers(secure_)) {}

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    [[nodiscard]] static task<void> apply(std::shared_ptr<const state> state_ref, context& context_value, next& next_value);

    bool replace_existing_;
    std::shared_ptr<const http_response> secure_;
    std::shared_ptr<const http_response> plain_;
};

security_headers_middleware::security_headers_middleware() :
    security_headers_middleware(security_headers_config{}) {}

security_headers_middleware::security_headers_middleware(const security_headers_config& config) :
    state_(std::make_shared<const state>(config)) {}

task<void> security_headers_middleware::invoke(context& context_value, next& next_value) const {
    if (!state_) {
        throw std::logic_error("moved-from security_headers_middleware cannot be invoked");
    }
    return detail::context_access::capability_scope(context_value).attach(state::apply(state_, context_value, next_value));
}

task<void> security_headers_middleware::state::apply(std::shared_ptr<const state> state_ref, context& context_value, next& next_value) {
    auto& response = detail::context_access::response_state(context_value);
    const bool secure = context_value.transport().connection().scheme() == http_scheme::https;
    if (!secure) {
        // The selected response or a later middleware may supply STS too.
        response.omit_strict_transport_security();
    }
    auto& layer = state_ref->replace_existing_ ? response.policy() : response.defaults();
    layer.overlay(secure ? state_ref->secure_ : state_ref->plain_);
    co_await next_value();
}

}  // namespace ruvia
