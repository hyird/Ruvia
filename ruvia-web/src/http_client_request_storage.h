#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/http_authority.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_cookie_jar.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/stop_token.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_connection.h"

namespace ruvia::detail {

class http_client_pool;
class http_client_tunnel_state;
class http_client_upload_state;
class http_client_output_queue;
struct http_client_config_storage;

// Syntax of http_client_request_options' route overrides, independently of
// any alias; throws std::invalid_argument.
void validate_http_client_route_options(const http_client_request_options& options);
// The checks of configure(): route overrides, field source and phase limits.
void validate_http_client_request_options(const http_client_request_options& options);

// Request phase limits and origin limits compose by intersection, never by
// replacement. Keep this same rule for exchanges and WebSocket handshakes.
[[nodiscard]] inline std::optional<timeout_duration> constrain_http_client_timeout(std::optional<timeout_duration> inherited, std::optional<timeout_duration> limit) noexcept {
    return limit && (!inherited || limit->value() < inherited->value()) ? limit : inherited;
}

// Shares a request's informational callback between its exchanges; null when empty.
[[nodiscard]] std::shared_ptr<http_client_informational_callback> share_http_client_informational(http_client_informational_callback&& callback);

// Every field of `options` except the informational callback, which the
// exchanges of a request (one per redirect hop) share through
// http_client_request_storage::informational_ instead.
[[nodiscard]] http_client_request_options copy_http_client_request_settings(const http_client_request_options& options);

// The effective origin and transport of one request: the alias defaults with
// the request's route overrides applied. Views borrow the alias configuration
// or the owning request storage.
struct http_client_route final {
    http_origin_view origin_;
    // RFC 3986 authority with the scheme's default port omitted.
    std::string_view authority_;
    std::string_view dial_host_;
    std::uint16_t dial_port_{};
    // TLS SNI and verified peer name; empty for http.
    std::string_view server_name_;
    // The authority is the alias authority: its cookie jar applies.
    bool alias_origin_{true};
    // Dial target and server name are the alias defaults: a connection of
    // this transport is authenticated for the alias origin (server push).
    bool alias_transport_{true};
    // The alias's versions, or the request's override.
    http_client_versions versions_{};
};

struct http_client_websocket_handshake final {
    http_client_websocket_handshake(websocket_client_negotiation_config_view config);
    websocket_client_negotiation negotiation_;
    std::array<char, 24> key_;
    std::string selected_subprotocol_;
    websocket_compression compression_{};
};

// A buffered request body as request content: borrowed bytes, or none.
[[nodiscard]] inline http_request_content_plan buffered_http_client_content(bool has_body, std::string_view body) noexcept {
    return has_body ? http_request_content_plan::bytes(body) : http_request_content_plan::none();
}

class http_client_request_storage final {
public:
    // Complete owning boundary: reserve field metadata once and normalize/copy
    // every field before asynchronous work can outlive caller storage.
    http_client_request_storage(std::string_view method, std::string_view target, std::span<const http_header_view> fields);
    http_client_request_storage(std::string method, std::string target, std::vector<http_header> headers) noexcept;

    http_client_request_storage(const http_client_request_storage&) = delete;
    http_client_request_storage& operator=(const http_client_request_storage&) = delete;
    http_client_request_storage(http_client_request_storage&& other) noexcept;
    http_client_request_storage& operator=(http_client_request_storage&&) noexcept = delete;

    void set_body(std::string body) noexcept {
        body_.emplace<std::string>(std::move(body));
    }
    void share_body(std::shared_ptr<const std::string> body) noexcept {
        body_.emplace<std::shared_ptr<const std::string>>(std::move(body));
    }

    void set_host_stop(stop_token token) noexcept {
        host_stop_ = std::move(token);
    }
    [[nodiscard]] const stop_token& host_stop() const noexcept {
        return host_stop_;
    }

    void set_tunnel(std::string authority, std::string protocol) noexcept;
    void set_websocket(std::shared_ptr<http_client_websocket_handshake> handshake) noexcept {
        websocket_ = std::move(handshake);
    }
    [[nodiscard]] http_client_websocket_handshake* websocket() const noexcept {
        return websocket_.get();
    }
    void bind_tunnel(http_client_tunnel_state& tunnel) noexcept {
        tunnel_ = &tunnel;
    }
    [[nodiscard]] http_client_tunnel_state* tunnel() const noexcept {
        return tunnel_;
    }
    [[nodiscard]] http_client_output_queue* output() const noexcept;
    [[nodiscard]] bool is_tunnel() const noexcept {
        return is_tunnel_;
    }
    void set_upgrade() noexcept {
        is_upgrade_ = true;
        is_tunnel_ = true;
    }
    [[nodiscard]] bool is_upgrade() const noexcept {
        return is_upgrade_;
    }
    [[nodiscard]] std::string_view tunnel_authority() const& noexcept {
        return tunnel_authority_;
    }
    std::string_view tunnel_authority() const&& = delete;
    [[nodiscard]] std::string_view tunnel_protocol() const& noexcept {
        return tunnel_protocol_;
    }
    std::string_view tunnel_protocol() const&& = delete;
    void bind_upload(http_client_upload_state& upload) noexcept {
        upload_ = &upload;
    }
    [[nodiscard]] http_client_upload_state* upload() const noexcept {
        return upload_;
    }
    [[nodiscard]] std::string_view method() const& noexcept {
        return method_;
    }
    [[nodiscard]] std::string_view method() const&& = delete;
    [[nodiscard]] std::string_view target() const& noexcept {
        return target_;
    }
    [[nodiscard]] std::string_view target() const&& = delete;

    [[nodiscard]] std::string_view body() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* owned = std::get_if<std::string>(&body_)) {
            return *owned;
        }
        if (const auto* shared = std::get_if<std::shared_ptr<const std::string>>(&body_)) {
            return **shared;
        }
        return {};
    }
    std::string_view body() const&& = delete;
    [[nodiscard]] bool has_body() const noexcept {
        return !std::holds_alternative<std::monostate>(body_);
    }
    // The one request content mapping every protocol consumes: an upload
    // streams, a buffered body is borrowed bytes, otherwise none.
    [[nodiscard]] http_request_content_plan content() const& noexcept;
    http_request_content_plan content() const&& = delete;
    [[nodiscard]] http_client_request_expectation expectation() const noexcept;
    [[nodiscard]] const std::vector<http_header>& headers() const noexcept {
        return headers_;
    }
    [[nodiscard]] bool udp_tunnel() const noexcept {
        return tunnel_protocol_ == "connect-udp";
    }
    // Validates the route overrides against `config` and fixes route(). Only
    // once the storage reached the address it keeps while its request runs:
    // a move drops the resolved views.
    void resolve_route(const http_client_config_storage& config);
    [[nodiscard]] const http_client_route& route() const& noexcept {
        return *route_;
    }
    const http_client_route& route() const&& = delete;
    // informational_ stays empty; the request's callback is informational_.
    http_client_request_options options_;
    std::shared_ptr<http_client_informational_callback> informational_;
    std::shared_ptr<http_client_pool> pool_owner_;

private:
    http_client_request_storage(std::string_view method, std::string_view target);

    std::string method_;
    std::string target_;
    std::vector<http_header> headers_;
    std::variant<std::monostate, std::string, std::shared_ptr<const std::string>> body_;
    std::string tunnel_authority_;
    std::string tunnel_protocol_;
    std::shared_ptr<http_client_websocket_handshake> websocket_;
    stop_token host_stop_;
    bool is_tunnel_{};
    bool is_upgrade_{false};
    http_client_tunnel_state* tunnel_{};
    http_client_upload_state* upload_{};
    // The normalized authority override that route() views.
    std::string route_authority_;
    std::optional<http_client_route> route_;
};

struct client_received_cookie;

struct client_prepared_request_scratch final {
    static constexpr std::size_t inline_header_capacity = 16;
    static constexpr std::size_t inline_cookie_capacity = 256;

    client_prepared_request_scratch() = default;

    std::array<http_header_view, inline_header_capacity> inline_headers_;
    std::vector<http_header_view> overflow_headers_;
    std::array<char, inline_cookie_capacity> inline_cookie_header_;
    std::string overflow_cookie_header_;
};

// Origin policy owns cookies and automatic headers independently of connection
// negotiation, cancellation, and transport retirement.
class client_request_policy final {
public:
    explicit client_request_policy(const http_client_config_storage& config);
    // The complete view borrows the request, policy text, scratch and any
    // automatic Alt-Used value; keep these alive through serialization.
    [[nodiscard]] http_request_head_view prepare_request(const http_client_request_storage& request, client_prepared_request_scratch& scratch, std::string_view alt_used = {});
    // Stored and configured cookies belong to the fixed origin: false for a
    // request whose authority override or tunnel authority names another
    // host or port. Requires a resolved request route.
    [[nodiscard]] bool addresses_origin(const http_client_request_storage& request) const noexcept;
    // Retains the Set-Cookie fields of a final head received for an origin
    // request with `request_target`.
    void retain_response_cookies(std::string_view request_target, std::span<const http_header> headers);

private:
    const http_client_config_storage& config_;
    http_cookie_jar jar_;
};

}  // namespace ruvia::detail
