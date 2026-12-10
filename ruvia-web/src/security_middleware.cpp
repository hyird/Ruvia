#include "ruvia/security_middleware.h"

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "context_access.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_status.h"
#include "ruvia/middleware.h"
#include "ruvia/task.h"

namespace ruvia {
namespace {

inline constexpr std::size_t csrf_min_secret_size = 32;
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

[[nodiscard]] std::string to_ascii_lowercase(std::string_view value) {
    std::string out(value);
    for (char& ch : out) {
        ch = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(ch)));
    }
    return out;
}

[[nodiscard]] std::optional<std::uint16_t> parse_port_decimal(std::string_view text) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    const auto* const end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, value, 10);
    if (ec != std::errc{} || ptr != end || value == 0 || value > 65535) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(value);
}

[[nodiscard]] bool parse_host_and_port(std::string_view authority, std::uint16_t default_port, std::string& host_out, std::uint16_t& port_out) {
    if (authority.empty() || authority.find('@') != std::string_view::npos || authority.find('/') != std::string_view::npos || authority.find('?') != std::string_view::npos || authority.find('#') != std::string_view::npos) {
        return false;
    }
    std::string_view host_part = authority;
    std::uint16_t port = default_port;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos || close == 1) {
            return false;
        }
        host_part = authority.substr(0, close + 1);
        const auto rest = authority.substr(close + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') {
                return false;
            }
            const auto parsed_port = parse_port_decimal(rest.substr(1));
            if (!parsed_port) {
                return false;
            }
            port = *parsed_port;
        }
    } else {
        const auto colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            if (authority.find(':') != colon) {
                return false;
            }
            host_part = authority.substr(0, colon);
            const auto parsed_port = parse_port_decimal(authority.substr(colon + 1));
            if (!parsed_port) {
                return false;
            }
            port = *parsed_port;
        }
    }
    if (host_part.empty()) {
        return false;
    }
    for (const char ch : host_part) {
        const unsigned char uch = static_cast<unsigned char>(ch);
        if (uch <= 0x20 || uch == 0x7F) {
            return false;
        }
    }
    host_out = to_ascii_lowercase(host_part);
    port_out = port;
    return true;
}

[[nodiscard]] bool parse_serialized_origin(std::string_view origin, std::string& scheme_out, std::string& host_out, std::uint16_t& port_out) {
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
    return parse_host_and_port(origin.substr(sep + 3), default_port, host_out, port_out);
}

[[nodiscard]] std::string compute_csrf_mac_b64url(byte_view key, std::string_view timestamp_text, std::string_view nonce_hex) {
    // Domain-separated message binds the token version, issue timestamp, and nonce.
    std::string message;
    message.reserve(32 + timestamp_text.size() + nonce_hex.size());
    message.append("ruvia-csrf-v1|a|");
    message.append(timestamp_text);
    message.push_back('|');
    message.append(nonce_hex);

    std::array<std::byte, hmac_digest_size(hmac_digest::sha256)> mac{};
    if (!compute_hmac(hmac_digest::sha256, key, as_bytes(message), mac)) {
        throw std::runtime_error("CSRF HMAC computation failed");
    }
    std::array<char, csrf_mac_b64url_size> encoded{};
    const auto view = base64_encode(encoded, mac, base64_charset::url_safe, base64_padding::forbidden);
    return std::string(view);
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
    const auto mac = compute_csrf_mac_b64url(key, ts_text, nonce_hex);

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

[[nodiscard]] bool verify_csrf_token_hmac(byte_view primary_key, byte_view previous_key, std::string_view token, std::chrono::seconds ttl, std::chrono::seconds max_clock_skew) {
    if (token.size() < 3 + 1 + 1 + csrf_nonce_hex_size + 1 + csrf_mac_b64url_size || !token.starts_with("1a.")) {
        return false;
    }
    const auto dot2 = token.find('.', 3);
    if (dot2 == std::string_view::npos) {
        return false;
    }
    const auto ts_text = token.substr(3, dot2 - 3);
    if (ts_text.empty() || ts_text.size() > max_decimal_size) {
        return false;
    }
    std::int64_t issued_seconds = 0;
    const auto [ts_ptr, ts_ec] = std::from_chars(ts_text.data(), ts_text.data() + ts_text.size(), issued_seconds, 10);
    if (ts_ec != std::errc{} || ts_ptr != ts_text.data() + ts_text.size() || issued_seconds < 0) {
        return false;
    }
    const auto dot3 = token.find('.', dot2 + 1);
    if (dot3 == std::string_view::npos) {
        return false;
    }
    const auto nonce_hex = token.substr(dot2 + 1, dot3 - dot2 - 1);
    if (nonce_hex.size() != csrf_nonce_hex_size) {
        return false;
    }
    for (const char ch : nonce_hex) {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
            return false;
        }
    }
    const auto provided_mac = token.substr(dot3 + 1);
    if (provided_mac.size() != csrf_mac_b64url_size) {
        return false;
    }

    const auto raw_now_seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto now_seconds = raw_now_seconds < 0 ? std::int64_t{0} : raw_now_seconds;
    if (issued_seconds > now_seconds) {
        if (issued_seconds - now_seconds > max_clock_skew.count()) {
            return false;
        }
    } else if (now_seconds - issued_seconds > ttl.count()) {
        return false;
    }

    const auto expected_primary = compute_csrf_mac_b64url(primary_key, ts_text, nonce_hex);
    if (constant_time_bytes_equal(provided_mac, expected_primary)) {
        return true;
    }
    if (!previous_key.empty()) {
        const auto expected_prev = compute_csrf_mac_b64url(previous_key, ts_text, nonce_hex);
        return constant_time_bytes_equal(provided_mac, expected_prev);
    }
    return false;
}

[[nodiscard]] task<void> reject_csrf(context& c, std::string_view code, std::string_view message) {
    co_await c.respond_error(http_error_view{.status_ = http_status::forbidden, .code_ = code, .message_ = message});
}

}  // namespace

const csrf_config& csrf_middleware::validate(const csrf_config& source_value) {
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
    if (!source_value.secret_.empty()) {
        if (source_value.secret_.size() < csrf_min_secret_size || source_value.secret_.size() > hmac_max_input_size) {
            throw std::invalid_argument("CSRF HMAC secret must be between 32 bytes and hmac_max_input_size");
        }
    } else if (!source_value.previous_secret_.empty()) {
        throw std::invalid_argument("CSRF previous_secret_ requires a primary secret_");
    }
    if (!source_value.previous_secret_.empty() && (source_value.previous_secret_.size() < csrf_min_secret_size || source_value.previous_secret_.size() > hmac_max_input_size)) {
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
        std::string host;
        std::uint16_t port = 0;
        if (!parse_serialized_origin(origin, scheme, host, port)) {
            throw std::invalid_argument("CSRF trusted origin is invalid");
        }
    }
    return source_value;
}

std::string csrf_middleware::resolve_primary_secret(const csrf_config& source_value) {
    if (!source_value.secret_.empty()) {
        return source_value.secret_;
    }
    std::string generated(csrf_min_secret_size, '\0');
    if (!fill_random_bytes(std::as_writable_bytes(std::span(generated.data(), generated.size())))) {
        throw std::runtime_error("failed to initialize CSRF HMAC key");
    }
    return generated;
}

std::vector<csrf_middleware::parsed_origin> csrf_middleware::parse_trusted_origins(const csrf_config& source_value) {
    std::vector<parsed_origin> origins;
    origins.reserve(source_value.trusted_origins_.size());
    for (const auto& origin : source_value.trusted_origins_) {
        parsed_origin parsed;
        (void)parse_serialized_origin(origin, parsed.scheme_, parsed.host_, parsed.port_);
        origins.push_back(std::move(parsed));
    }
    return origins;
}

csrf_middleware::csrf_middleware() :
    csrf_middleware(csrf_config{}) {}

csrf_middleware::csrf_middleware(const csrf_config& config) :
    cookie_name_(validate(config).cookie_name_),
    https_wire_cookie_name_("__Host-" + cookie_name_),
    header_name_(config.header_name_),
    secret_(resolve_primary_secret(config)),
    previous_secret_(config.previous_secret_),
    ttl_(config.ttl_),
    max_clock_skew_(config.max_clock_skew_),
    same_site_(config.same_site_),
    host_prefix_on_https_(config.host_prefix_on_https_),
    http_only_(config.http_only_),
    verify_origin_(config.verify_origin_),
    require_origin_or_fetch_site_(config.require_origin_or_fetch_site_),
    trusted_origins_(parse_trusted_origins(config)) {}

task<void> csrf_middleware::invoke(context& c, next& next_value) const {
    const auto method = c.request().known_method();
    const bool safe = method == http_known_method::get || method == http_known_method::head || method == http_known_method::options;
    const auto connection = c.connection();
    const bool secure_transport = connection.scheme() == http_scheme::https;
    const bool use_host_prefix = secure_transport && host_prefix_on_https_;
    const std::string_view wire_cookie_name = use_host_prefix ? std::string_view(https_wire_cookie_name_) : std::string_view(cookie_name_);

    const byte_view primary_key = as_bytes(secret_);
    const byte_view previous_key = previous_secret_.empty() ? byte_view{} : as_bytes(previous_secret_);

    // Repeated CSRF cookies never resolve unambiguously.
    const auto cookie = c.request().unique_cookie(wire_cookie_name);
    if (cookie.status_ == unique_lookup_status::repeated) {
        co_await reject_csrf(c, "csrf_token_mismatch", "CSRF cookie must not be repeated");
        co_return;
    }

    if (!safe) {
        if (verify_origin_) {
            const auto origin_hdr = c.request().unique_header("Origin");
            const auto fetch_site = c.request().unique_header("Sec-Fetch-Site");
            if (origin_hdr.status_ == unique_lookup_status::repeated || fetch_site.status_ == unique_lookup_status::repeated) {
                co_await reject_csrf(c, "csrf_origin_mismatch", "CSRF origin metadata headers must not be repeated");
                co_return;
            }
            const bool has_origin = origin_hdr.status_ == unique_lookup_status::found;
            const bool has_fetch_site = fetch_site.status_ == unique_lookup_status::found;
            if (!has_origin && !has_fetch_site) {
                if (require_origin_or_fetch_site_) {
                    co_await reject_csrf(c, "csrf_origin_missing", "Origin or Sec-Fetch-Site header is required");
                    co_return;
                }
            } else {
                const auto is_trusted_origin = [&](std::string_view scheme, std::string_view host, std::uint16_t port) noexcept {
                    for (const auto& trusted : trusted_origins_) {
                        if (trusted.scheme_ == scheme && trusted.host_ == host && trusted.port_ == port) {
                            return true;
                        }
                    }
                    return false;
                };

                bool origin_trusted = false;
                if (has_origin) {
                    std::string origin_scheme;
                    std::string origin_host;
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
                        const std::string_view authority = host_hdr.status_ == unique_lookup_status::found ? host_hdr.value_ : c.request().authority();
                        if (host_hdr.status_ == unique_lookup_status::repeated || authority.empty()) {
                            co_await reject_csrf(c, "csrf_origin_mismatch", "cannot verify Origin against ambiguous request authority");
                            co_return;
                        }
                        std::string expected_host;
                        std::uint16_t expected_port = 0;
                        const std::uint16_t default_port = secure_transport ? 443 : 80;
                        if (!parse_host_and_port(authority, default_port, expected_host, expected_port)) {
                            co_await reject_csrf(c, "csrf_origin_mismatch", "request Host header is invalid");
                            co_return;
                        }
                        if (origin_scheme != expected_scheme || origin_host != expected_host || origin_port != expected_port) {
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

        const auto header_value = c.request().unique_header(header_name_);
        const bool cookie_valid = cookie.status_ == unique_lookup_status::found &&
            verify_csrf_token_hmac(primary_key, previous_key, cookie.value_, ttl_, max_clock_skew_);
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
    if (cookie.status_ == unique_lookup_status::found &&
        verify_csrf_token_hmac(primary_key, previous_key, cookie.value_, ttl_, max_clock_skew_)) {
        active_token = cookie.value_;
    } else {
        minted_token = mint_csrf_token(primary_key);
        active_token = minted_token;
        const cookie_options options{
            .path_ = "/",
            .same_site_ = same_site_,
            .prefix_ = use_host_prefix ? std::optional<cookie_prefix>(cookie_prefix::host) : std::nullopt,
            .http_only_ = http_only_ ? cookie_attribute_policy::emit : cookie_attribute_policy::omit,
            .secure_ = secure_transport ? cookie_attribute_policy::emit : cookie_attribute_policy::omit,
        };
        c.response_policy().set_cookie({.name_ = cookie_name_, .value_ = active_token, .attributes_ = options});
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

}  // namespace

const security_headers_config& security_headers_middleware::validate(const security_headers_config& source_value) {
    (void)emits_default_security_header(source_value.content_type_options_header_);
    (void)emits_default_security_header(source_value.frame_options_header_);
    (void)emits_default_security_header(source_value.strict_transport_security_header_);
    switch (source_value.xss_protection_header_) {
        case xss_protection_header_policy::emit_disabled:
        case xss_protection_header_policy::omit:
            break;
        default:
            throw std::invalid_argument("X-XSS-Protection header policy is invalid");
    }
    (void)replaces_existing_security_header(source_value.existing_headers_);
    const auto validate_value = [](std::string_view value) {
        if (!value.empty() && !is_valid_http_header_value(value)) {
            throw std::invalid_argument("security header value is invalid");
        }
    };
    validate_value(source_value.content_security_policy_);
    validate_value(source_value.referrer_policy_);
    validate_value(source_value.permissions_policy_);
    for (const auto& header : source_value.custom_headers_) {
        if (!is_valid_http_header_name(header.name())) {
            throw std::invalid_argument("custom security header name is invalid");
        }
        if (!is_valid_http_header_value(header.value())) {
            throw std::invalid_argument("custom security header value is invalid");
        }
    }
    return source_value;
}

security_headers_middleware::security_headers_middleware() :
    security_headers_middleware(security_headers_config{}) {}

security_headers_middleware::security_headers_middleware(const security_headers_config& source_value) :
    emit_content_type_options_(emits_default_security_header(validate(source_value).content_type_options_header_)),
    emit_frame_options_(emits_default_security_header(source_value.frame_options_header_)),
    emit_strict_transport_security_(emits_default_security_header(source_value.strict_transport_security_header_)),
    emit_disabled_xss_protection_(source_value.xss_protection_header_ == xss_protection_header_policy::emit_disabled),
    replace_existing_(replaces_existing_security_header(source_value.existing_headers_)),
    content_security_policy_(source_value.content_security_policy_),
    referrer_policy_(source_value.referrer_policy_),
    permissions_policy_(source_value.permissions_policy_),
    custom_headers_(source_value.custom_headers_) {}

task<void> security_headers_middleware::invoke(context& context_value, next& next_value) const {
    const bool secure_transport = context_value.connection().scheme() == http_scheme::https;
    const auto set_header = [&context_value, replace_existing = replace_existing_](std::string_view name, std::string_view value, bool skip_empty) {
        if (skip_empty && value.empty()) {
            return;
        }
        detail::context_access::security_header(context_value, name, value, replace_existing);
    };

    if (emit_content_type_options_) {
        set_header("X-Content-Type-Options", "nosniff", true);
    }
    if (emit_frame_options_) {
        set_header("X-Frame-Options", "DENY", true);
    }
    if (!secure_transport) {
        detail::context_access::omit_strict_transport_security(context_value);
    } else if (emit_strict_transport_security_) {
        set_header(strict_transport_security_name, "max-age=31536000; includeSubDomains", true);
    }
    if (emit_disabled_xss_protection_) {
        set_header("X-XSS-Protection", "0", true);
    }

    set_header(content_security_policy_name, content_security_policy_, true);
    set_header(referrer_policy_name, referrer_policy_, true);
    set_header(permissions_policy_name, permissions_policy_, true);

    for (const auto& header : custom_headers_) {
        if (!secure_transport && http_ascii_equals_ignore_case(header.name(), strict_transport_security_name)) {
            continue;
        }
        set_header(header.name(), header.value(), false);
    }
    co_await next_value();
}

}  // namespace ruvia
