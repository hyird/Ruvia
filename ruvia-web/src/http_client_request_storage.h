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

#include "inline_storage.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_cookie_jar.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/stop_token.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_connection.h"

namespace ruvia::detail {

class http_client_pool;
class http_client_upload_state;
struct http_client_config_storage;

// A builder either owns the entire batch in input order or keeps its old fields.
void append_request_headers(std::vector<http_header>& headers, std::span<const http_header_view> fields);

// Parsed authority component offsets relative to owned override text so moving
// the text never invalidates the parsed slices or triggers reparsing.
struct parsed_client_route_authority final {
    std::size_t uri_host_offset_{0};
    std::size_t uri_host_size_{0};
    std::size_t transport_host_offset_{0};
    std::size_t transport_host_size_{0};
    std::optional<port_number> explicit_port_{};
    bool canonical_port_text_{true};
};

[[nodiscard]] parsed_client_route_authority parse_client_route_authority(std::string_view authority);

class http_client_authority_override final {
public:
    explicit http_client_authority_override(std::string text);

    [[nodiscard]] static http_client_authority_override from_origin(const http_origin_view& origin);

    [[nodiscard]] std::string_view raw_text() const& noexcept RUVIA_LIFETIMEBOUND {
        return text_;
    }
    std::string_view raw_text() const&& = delete;

    [[nodiscard]] std::string_view uri_host() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::string_view(text_).substr(parts_.uri_host_offset_, parts_.uri_host_size_);
    }
    std::string_view uri_host() const&& = delete;

    [[nodiscard]] std::string_view transport_host() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::string_view(text_).substr(parts_.transport_host_offset_, parts_.transport_host_size_);
    }
    std::string_view transport_host() const&& = delete;

    [[nodiscard]] std::optional<port_number> explicit_port() const noexcept {
        return parts_.explicit_port_;
    }
    [[nodiscard]] port_number effective_port(port_number default_port) const noexcept {
        return parts_.explicit_port_.value_or(default_port);
    }
    [[nodiscard]] bool canonical_port_text() const noexcept {
        return parts_.canonical_port_text_;
    }
    [[nodiscard]] http_origin_view origin(http_scheme scheme) const& RUVIA_LIFETIMEBOUND {
        return http_origin_view(scheme, http_origin_options{.host_ = uri_host(), .port_ = parts_.explicit_port_});
    }
    http_origin_view origin(http_scheme) const&& = delete;

private:
    http_client_authority_override(std::string text, parsed_client_route_authority parts) noexcept :
        text_(std::move(text)),
        parts_(parts) {}

    std::string text_;
    parsed_client_route_authority parts_;
};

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

// Copyable per-request settings with pre-parsed authority override offsets.
// The informational callback is shared separately on http_client_request_storage.
struct http_client_stored_request_options final {
    http_client_stored_request_options() = default;
    explicit http_client_stored_request_options(const http_client_request_options& options);
    explicit http_client_stored_request_options(http_client_request_options&& options);

    void clear_route_overrides() noexcept {
        authority_.reset();
        dial_host_.reset();
        dial_port_.reset();
        server_name_.reset();
        versions_.reset();
    }

    void set_origin_authority(const http_origin_view& origin) {
        authority_.emplace(http_client_authority_override::from_origin(origin));
    }

    std::optional<bool> decode_content_{};
    http_request_field_source field_source_{http_request_field_source::generated};
    bool fresh_connection_{false};
    http_client_phase_timeouts timeouts_{};
    std::optional<http_client_authority_override> authority_{};
    std::optional<std::string> dial_host_{};
    std::optional<port_number> dial_port_{};
    std::optional<std::string> server_name_{};
    std::optional<http_client_versions> versions_{};
};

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

class http_client_request_storage final {
public:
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
    [[nodiscard]] bool is_tunnel() const noexcept {
        return mode_ != request_mode::regular;
    }
    [[nodiscard]] bool is_connect() const noexcept {
        return mode_ == request_mode::connect;
    }
    void set_upgrade() noexcept {
        mode_ = request_mode::upgrade;
    }
    [[nodiscard]] bool is_upgrade() const noexcept {
        return mode_ == request_mode::upgrade;
    }
    [[nodiscard]] std::string_view tunnel_authority() const& noexcept {
        return tunnel_authority_;
    }
    std::string_view tunnel_authority() const&& = delete;
    [[nodiscard]] std::string_view tunnel_protocol() const& noexcept {
        return tunnel_protocol_;
    }
    std::string_view tunnel_protocol() const&& = delete;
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
    [[nodiscard]] const std::vector<http_header>& headers() const noexcept {
        return headers_;
    }
    [[nodiscard]] bool udp_tunnel() const noexcept {
        return tunnel_protocol_ == "connect-udp";
    }
    // Validates alias-dependent route constraints against `config` and fixes
    // route() directly from stored authority offsets without reparsing syntax.
    // Only once the storage reached the address it keeps while its request runs:
    // a move drops the resolved views.
    void resolve_route(const http_client_config_storage& config);
    [[nodiscard]] const http_client_route& route() const& noexcept {
        return *route_;
    }
    const http_client_route& route() const&& = delete;

    http_client_stored_request_options options_;
    std::shared_ptr<http_client_informational_callback> informational_;
    std::shared_ptr<http_client_pool> pool_owner_;

private:
    std::string method_;
    std::string target_;
    std::vector<http_header> headers_;
    std::variant<std::monostate, std::string, std::shared_ptr<const std::string>> body_;
    std::string tunnel_authority_;
    std::string tunnel_protocol_;
    std::shared_ptr<http_client_websocket_handshake> websocket_;
    stop_token host_stop_;
    enum class request_mode {
        regular,
        connect,
        upgrade,
    };
    request_mode mode_{request_mode::regular};
    // Populated only when a non-default explicit port had leading zeros.
    std::string route_authority_;
    std::optional<http_client_route> route_;
};

struct client_prepared_request_scratch final {
    static constexpr std::size_t inline_cookie_capacity = 256;

    client_prepared_request_scratch() = default;

    inline_http_header_views<16> headers_;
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
    [[nodiscard]] http_request_head_view prepare_request(const http_client_request_storage& request, const http_client_upload_state* upload, client_prepared_request_scratch& scratch, std::string_view alt_used = {});
    // Stored and configured cookies belong to the fixed origin: false for a
    // request whose authority override or tunnel authority names another
    // host or port. Requires a resolved request route.
    [[nodiscard]] bool addresses_origin(const http_client_request_storage& request) const noexcept;
    // Retains the Set-Cookie fields of a final head received for an origin
    // request with `request_target`.
    void retain_response_cookies(std::string_view request_target, const http_header_range_view& headers);

private:
    const http_client_config_storage& config_;
    std::optional<http_cookie_jar> jar_;
};

}  // namespace ruvia::detail
