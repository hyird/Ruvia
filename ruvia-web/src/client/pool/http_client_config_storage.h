#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

#include "config_validation.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/client_tls.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_cookie_jar.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_capability.h"

namespace ruvia::detail {

// The configured User-Agent (RFC 9110 section 10.1.5) of the HTTP client and
// both WebSocket client protocols: sent when a request or handshake carries no
// User-Agent field of its own; empty sends none.
inline void validate_client_user_agent(std::string_view user_agent) {
    if (!user_agent.empty() && !is_valid_http_header_value(user_agent)) {
        throw std::invalid_argument("client user agent is invalid");
    }
}

// The scheme of an alias and its fixed origin, absent for a scheme-only
// base_url_ whose requests each name their authority.
struct http_client_origin_spec final {
    http_scheme scheme_;
    std::optional<http_origin_view> origin_;
};

// A nonempty set of compiled-in versions; HTTP/3 only over https.
inline void validate_http_client_versions(const http_client_versions& versions, http_scheme scheme) {
    if (!versions.http1_ && !versions.http2_ && !versions.http3_) {
        throw std::invalid_argument("HTTP client versions must not be empty");
    }
#ifndef RUVIA_ENABLE_HTTP2
    if (versions.http2_) {
        throw std::invalid_argument("HTTP/2 support is disabled");
    }
#endif
#ifndef RUVIA_ENABLE_HTTP3
    if (versions.http3_) {
        throw std::invalid_argument("HTTP/3 support is disabled");
    }
#endif
    if (versions.http3_ && scheme != http_scheme::https) {
        throw std::invalid_argument("HTTP/3 requires HTTPS");
    }
}

[[nodiscard]] constexpr bool authenticated_https(http_scheme scheme, client_tls_mode mode) noexcept {
    return scheme == http_scheme::https && mode == client_tls_mode::verify_identity;
}

[[nodiscard]] inline http_client_origin_spec validate_http_client_config(const http_client_config& config) {
    auto url = config.base_url_.view();
    const bool tls = http_ascii_equals_ignore_case(url.substr(0, 8), "https://");
    if (!tls && !http_ascii_equals_ignore_case(url.substr(0, 7), "http://")) {
        throw std::invalid_argument("HTTP client base_url must be an http(s) origin");
    }
    url.remove_prefix(tls ? 8 : 7);
    http_client_origin_spec result{.scheme_ = tls ? http_scheme::https : http_scheme::http, .origin_ = std::nullopt};
    const auto scheme = result.scheme_;
    if (url.empty()) {
        // An egress alias without a fixed origin: every destination comes
        // from a request, so the dial addresses (Alt-Svc alternatives included)
        // must pass a validator, and no origin-scoped cookie jar exists.
        if (!config.address_validator_) {
            throw std::invalid_argument("HTTP client alias without a fixed origin requires an address_validator_");
        }
        if (!config.cookies_.empty() || config.received_cookies_ != http_client_received_cookie_policy::ignore) {
            throw std::invalid_argument("HTTP client alias without a fixed origin has no cookie jar");
        }
        if (config.tls_.server_name_) {
            throw std::invalid_argument("HTTP client alias without a fixed origin takes each TLS server name from its request");
        }
    } else {
        if (url.ends_with('/')) {
            url.remove_suffix(1);
        }
        const auto authority = parse_http_authority(url);
        if (!authority || authority->host().empty() || authority->port_kind() == http_authority_port_kind::empty || authority->port() == 0 || url.find_first_of("/?#") != std::string_view::npos) {
            throw std::invalid_argument("HTTP client base_url must contain only a fixed origin or a scheme");
        }
        result.origin_.emplace(scheme, http_origin_options{.host_ = authority->host(), .port_ = authority->port()});
    }
    auto host = result.origin_ ? result.origin_->host() : std::string_view{};
    if (host.starts_with('[')) {
        host = host.substr(1, host.size() - 2);
    }
    if (config.push_.max_queued_pushes_ == 0 || config.push_.max_concurrent_pushes_ == 0 || (config.push_.timeout_ && config.push_.timeout_->value().count() <= 0)) {
        throw std::invalid_argument("HTTP push bounds and configured timeout must be positive");
    }
    if (config.advertisements_.max_queued_advertisements_ == 0 || config.advertisements_.max_retained_bytes_ == 0) {
        throw std::invalid_argument("HTTP advertisement bounds must be positive");
    }
    if (config.advertisements_.receive_origins_ && !authenticated_https(scheme, config.tls_.mode_)) {
        throw std::invalid_argument("ORIGIN advertisements require authenticated HTTPS");
    }
    validate_http_client_versions(config.versions_, scheme);
    if (config.http3_.max_concurrent_streams_ == 0 || config.http3_.max_alt_svc_entries_ == 0 || config.http3_.max_datagram_bytes_ == 0 || config.http3_.max_stream_output_bytes_ == 0) {
        throw std::invalid_argument("HTTP/3 resource bounds must be positive");
    }
    if (config.http3_.max_datagram_bytes_ < 1200 || config.http3_.max_datagram_bytes_ > 65527 || config.http3_.max_concurrent_streams_ > (std::numeric_limits<std::uint32_t>::max)()) {
        throw std::invalid_argument("HTTP/3 transport limits exceed QUIC bounds");
    }
    validate_client_tls_config(config.tls_);
    if (scheme == http_scheme::https && config.tls_.mode_ == client_tls_mode::disabled) {
        throw std::invalid_argument("HTTPS client requires TLS; use the http scheme for plaintext");
    }
    if (config.received_cookies_ != http_client_received_cookie_policy::ignore && config.received_cookies_ != http_client_received_cookie_policy::retain_and_send) {
        throw std::invalid_argument("http client received cookie policy is invalid");
    }
    if (config.request_target_policy_ != http_request_target_policy::strict_rfc3986 && config.request_target_policy_ != http_request_target_policy::proxy_preserve_utf8) {
        throw std::invalid_argument("http client request target policy is invalid");
    }
    if (config.dial_host_) {
        validate_client_origin_host(config.dial_host_->view(), "HTTP client dial host must not be empty", "HTTP client dial host is invalid");
    }
    if (config.dial_port_ && config.dial_port_->value() == 0) {
        throw std::invalid_argument("HTTP client dial port must be positive");
    }
    detail::ensure_positive_optional_durations("HTTP DNS refresh interval must be positive", config.dns_refresh_interval_);
    if (result.origin_) {
        validate_client_origin_host(host, "http client host must not be empty", "http client host is invalid");
    }
    if (config.connection_limits_.max_open_ && *config.connection_limits_.max_open_ == 0) {
        throw std::invalid_argument("http client open connection limit must be greater than zero");
    }
    detail::ensure_positive_size(config.max_concurrent_http2_streams_per_connection_, "http client HTTP/2 stream limit per connection must be greater than zero");
    detail::ensure_positive_size(config.max_buffered_requests_, "http client buffered request limit must be greater than zero");
    detail::ensure_positive_size(config.max_cookies_, "http client cookie limit must be greater than zero");
    detail::ensure_positive_size(config.max_cookie_bytes_, "http client cookie byte limit must be greater than zero");
    detail::ensure_positive_size(config.max_response_bytes_, "http client response byte limit must be greater than zero");
    detail::ensure_positive_size(config.max_decompression_ratio_, "http client max decompression ratio must be greater than zero");
    detail::ensure_positive_size(config.max_decompressed_response_bytes_, "http client max decompressed response byte limit must be greater than zero");
    detail::ensure_positive_optional_durations("configured http client timeouts must be greater than zero", config.connect_timeout_, config.write_timeout_, config.read_timeout_, config.request_timeout_, config.acquire_timeout_, config.idle_timeout_, config.http2_ping_interval_);
    validate_client_user_agent(config.user_agent_.view());
    validate_client_tcp_config(config.tcp_);
    return result;
}

class http_client_request_storage;
struct client_prepared_request_scratch;

// Definitions own the initial policy. Each worker copies it before any
// response can mutate its jar; a configured-only field never changes.
class client_request_policy final {
public:
    client_request_policy(const http_client_config& config, const http_client_origin_spec& spec);
    // The head borrows the request, policy text, fresh scratch and any
    // automatic Alt-Used value through serialization.
    [[nodiscard]] http_request_head_view prepare_request(const http_client_request_storage& request, const http_client_upload_config* upload, client_prepared_request_scratch& scratch, std::string_view alt_used = {});
    // Stored cookies belong to the fixed origin. Requires a resolved route.
    [[nodiscard]] bool addresses_origin(const http_client_request_storage& request) const noexcept;
    void retain_response_cookies(std::string_view request_target, const http_header_range_view& headers);

private:
    std::string user_agent_;
    std::variant<std::string, http_cookie_jar> cookies_;
};

struct http_client_config_storage final {
    http_client_config_storage(const http_client_config& source_value) :
        http_client_config_storage(source_value, validate_http_client_config(source_value)) {}

    std::string host_;
    std::string dial_host_;
    std::uint16_t dial_port_;
    std::shared_ptr<const http_client_address_validator> address_validator_;
    std::optional<timeout_duration> dns_refresh_interval_;
    bool decode_content_;
    // False for a scheme-only base_url_: host_, uri_host_ and authority_ stay
    // empty, each request names its authority, and dial_host_ / dial_port_
    // (empty / 0 unless configured) default to that authority.
    bool fixed_origin_;
    // RFC 3986 uri-host (IPv6 literals bracketed) and the default-port-omitted
    // authority of the fixed origin, computed once at startup.
    std::string uri_host_;
    http_scheme scheme_;
    std::uint16_t port_;
    std::string authority_;
    http_client_connection_limits connection_limits_;
    std::size_t max_concurrent_http2_streams_per_connection_;
    std::size_t max_buffered_requests_;
    std::optional<timeout_duration> connect_timeout_;
    std::optional<timeout_duration> write_timeout_;
    std::optional<timeout_duration> read_timeout_;
    std::optional<timeout_duration> request_timeout_;
    std::optional<timeout_duration> acquire_timeout_;
    std::optional<timeout_duration> idle_timeout_;
    std::optional<timeout_duration> http2_ping_interval_;
    std::size_t max_response_bytes_;
    std::size_t max_decompression_ratio_;
    std::size_t max_decompressed_response_bytes_;
    http_client_versions versions_;
    http_client_advertisement_config advertisements_;
    http_client_push_config push_;
    http_client_http3_config http3_;
    client_tls_config_storage tls_;
    client_tcp_config tcp_;
    http_request_target_policy request_target_policy_;
    client_request_policy policy_;

    [[nodiscard]] std::uint64_t tls_profile_id() const noexcept {
        return scheme_ == http_scheme::https ? tls_.tls_profile_id() : 0;
    }

    // Validating factory for the fixed origin. Owners that are never moved
    // cache the returned view, which borrows uri_host_. Requires fixed_origin_.
    [[nodiscard]] http_origin_view origin() const {
        const http_origin_options options{.host_ = uri_host_, .port_ = port_};
        return http_origin_view(scheme_, options);
    }

private:
    [[nodiscard]] static std::string_view transport_host(const std::optional<http_origin_view>& origin) noexcept {
        if (!origin) {
            return {};
        }
        auto host = origin->host();
        return host.starts_with('[') ? host.substr(1, host.size() - 2) : host;
    }

    http_client_config_storage(const http_client_config& source_value, http_client_origin_spec spec) :
        host_(transport_host(spec.origin_)),
        dial_host_(source_value.dial_host_ ? source_value.dial_host_->view() : std::string_view(host_)),
        dial_port_(source_value.dial_port_ ? source_value.dial_port_->value() : (spec.origin_ ? spec.origin_->port().value() : std::uint16_t{0})),
        address_validator_(source_value.address_validator_),
        dns_refresh_interval_(source_value.dns_refresh_interval_),
        decode_content_(source_value.decode_content_),
        fixed_origin_(spec.origin_.has_value()),
        uri_host_(spec.origin_ ? spec.origin_->host() : std::string_view{}),
        scheme_(spec.scheme_),
        port_(spec.origin_ ? spec.origin_->port().value() : (spec.scheme_ == http_scheme::https ? std::uint16_t{443} : std::uint16_t{80})),
        authority_(spec.origin_ ? format_http_origin_authority(origin()) : std::string{}),
        connection_limits_(source_value.connection_limits_),
        max_concurrent_http2_streams_per_connection_(source_value.max_concurrent_http2_streams_per_connection_),
        max_buffered_requests_(source_value.max_buffered_requests_),
        connect_timeout_(source_value.connect_timeout_),
        write_timeout_(source_value.write_timeout_),
        read_timeout_(source_value.read_timeout_),
        request_timeout_(source_value.request_timeout_),
        acquire_timeout_(source_value.acquire_timeout_),
        idle_timeout_(source_value.idle_timeout_),
        http2_ping_interval_(source_value.http2_ping_interval_),
        max_response_bytes_(source_value.max_response_bytes_),
        max_decompression_ratio_(source_value.max_decompression_ratio_),
        max_decompressed_response_bytes_(source_value.max_decompressed_response_bytes_),
        versions_(source_value.versions_),
        advertisements_(source_value.advertisements_),
        push_(source_value.push_),
        http3_(source_value.http3_),
        tls_(source_value.tls_),
        tcp_(source_value.tcp_),
        request_target_policy_(source_value.request_target_policy_),
        policy_(source_value, spec) {}
};

using http_client_definition_type = named_capability_definition<http_client_config_storage>;

}  // namespace ruvia::detail
