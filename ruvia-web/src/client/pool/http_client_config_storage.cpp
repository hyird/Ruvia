#include "client/pool/http_client_config_storage.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "host/config_validation.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_request.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] std::string_view transport_host(const std::optional<http_origin_view>& origin) noexcept {
    if (!origin) {
        return {};
    }
    auto host = origin->host();
    return host.starts_with('[') ? host.substr(1, host.size() - 2) : host;
}

}  // namespace

void validate_client_user_agent(std::string_view user_agent) {
    if (!user_agent.empty() && !is_valid_http_request_application_field("User-Agent", user_agent)) {
        throw std::invalid_argument("client user agent is invalid");
    }
}

void validate_http_client_versions(const http_client_versions& versions, http_scheme scheme) {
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

http_client_origin_spec validate_http_client_config(const http_client_config& config) {
    auto url = config.base_url_.view();
    const bool tls = http_ascii_equals_ignore_case(url.substr(0, 8), "https://");
    if (!tls && !http_ascii_equals_ignore_case(url.substr(0, 7), "http://")) {
        throw std::invalid_argument("HTTP client base_url must be an http(s) origin");
    }
    url.remove_prefix(tls ? 8 : 7);
    http_client_origin_spec result{.scheme_ = tls ? http_scheme::https : http_scheme::http, .origin_ = std::nullopt};
    const auto scheme = result.scheme_;
    if (url.empty()) {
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
    validate_http_client_tls_config(config.tls_);
    if (scheme == http_scheme::https && config.tls_.mode_ == http_client_tls_mode::disabled) {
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

http_client_config_storage::http_client_config_storage(const http_client_config& source_value) :
    http_client_config_storage(source_value, validate_http_client_config(source_value)) {}

http_client_config_storage::http_client_config_storage(const http_client_config& source_value, http_client_origin_spec spec) :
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

}  // namespace ruvia::detail
