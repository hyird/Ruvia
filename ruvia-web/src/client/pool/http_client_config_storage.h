#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "ruvia/client_tls.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_cookie_jar.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_capability.h"

namespace ruvia::detail {

// The configured User-Agent (RFC 9110 section 10.1.5) of the HTTP client and
// both WebSocket client protocols: sent when a request or handshake carries no
// User-Agent field of its own; empty sends none.
void validate_client_user_agent(std::string_view user_agent);

// The scheme of an alias and its fixed origin, absent for a scheme-only
// base_url_ whose requests each name their authority.
struct http_client_origin_spec final {
    http_scheme scheme_;
    std::optional<http_origin_view> origin_;
};

// A nonempty set of compiled-in versions; HTTP/3 only over https.
void validate_http_client_versions(const http_client_versions& versions, http_scheme scheme);

[[nodiscard]] constexpr bool authenticated_https(http_scheme scheme, http_client_tls_mode mode) noexcept {
    return scheme == http_scheme::https && mode == http_client_tls_mode::verify_identity;
}
[[nodiscard]] constexpr bool authenticated_https(http_scheme scheme, const client_tls_config_storage& tls) noexcept {
    return scheme == http_scheme::https && tls.mode_ == client_tls_mode::verify_identity && !tls.insecure_skip_verify_;
}

[[nodiscard]] http_client_origin_spec validate_http_client_config(const http_client_config& config);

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
    explicit http_client_config_storage(const http_client_config& source_value);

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
    http_client_config_storage(const http_client_config& source_value, http_client_origin_spec spec);
};

using http_client_definition_type = named_capability_definition<http_client_config_storage>;

}  // namespace ruvia::detail
