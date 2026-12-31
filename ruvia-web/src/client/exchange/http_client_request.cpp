#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/error.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <tl/expected.hpp>

#include "client/exchange/http_client_request_storage.h"
#include "client/pool/http_client_config_storage.h"
#include "client/pool/http_client_pool.h"
#include "client/pool/http_client_registry.h"
#include "client/response/http_client_response_state.h"
#include "context/inline_storage.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/detail/http_uri_host.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_redirect.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_cookie_jar.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/url_encoding.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {
namespace detail {

void set_client_request_header(std::vector<http_header>& headers, std::string_view name, std::string_view value) {
    editable_http_headers(headers).set(name, value);
}

void set_client_basic_auth_header(std::vector<http_header>& headers, std::string_view username, std::string_view password) {
    // RFC 7617 §2: only the first colon separates the two components.
    const auto control = [](unsigned char byte) noexcept {
        return byte < 0x20 || byte == 0x7f;
    };
    if (username.find(':') != std::string_view::npos || std::ranges::any_of(username, control) || std::ranges::any_of(password, control)) {
        throw std::invalid_argument("HTTP Basic credentials must not contain control characters or ':' in the username");
    }
    std::string raw;
    raw.reserve(username.size() + 1U + password.size());
    raw.append(username);
    raw.push_back(':');
    raw.append(password);
    std::string header_value("Basic ");
    header_value.append(base64_encode(raw));
    set_client_request_header(headers, "Authorization", header_value);
}

void set_client_bearer_auth_header(std::vector<http_header>& headers, std::string_view token) {
    if (!is_valid_http_token68(token)) {
        throw std::invalid_argument("HTTP Bearer token must match the RFC 6750 b64token syntax");
    }
    std::string header_value("Bearer ");
    header_value.append(token);
    set_client_request_header(headers, "Authorization", header_value);
}

void append_client_request_cookie(std::vector<http_header>& headers, std::string_view name, std::string_view value) {
    if (!is_valid_http_header_name(name) || !is_valid_cookie_value(value)) {
        throw std::invalid_argument("HTTP client cookie name or value is invalid");
    }
    std::string pair;
    pair.reserve(name.size() + 1U + value.size());
    pair.append(name);
    pair.push_back('=');
    pair.append(value);
    headers.emplace_back("Cookie", std::move(pair));
}

void append_client_request_headers(std::vector<http_header>& headers, std::span<const http_header_view> fields) {
    const auto old_size = headers.size();
    const auto available = headers.max_size() - old_size;
    if (fields.size() > available) {
        throw std::length_error("HTTP request header table is too large");
    }
    if (fields.size() > headers.capacity() - old_size) {
        const auto growth = (std::min)(available, (std::max)(old_size, fields.size()));
        headers.reserve(old_size + growth);
    }
    try {
        for (const auto& field : fields) {
            headers.emplace_back(field.name(), field.value());
        }
    } catch (...) {
        while (headers.size() > old_size) {
            headers.pop_back();
        }
        throw;
    }
}

void configure_client_request_options(http_client_request_options& target, std::shared_ptr<http_client_informational_callback>* informational_callback, http_client_request_options&& options) {
    validate_http_client_request_options(options);
    if (informational_callback != nullptr) {
        *informational_callback = share_http_client_informational(std::move(options.informational_));
    }
    target = std::move(options);
}

http_client_request_storage::http_client_request_storage(std::string method, std::string target) noexcept :
    method_(std::move(method)),
    target_(std::move(target)) {}

http_client_request_storage::http_client_request_storage(http_client_request_storage&& other) noexcept :
    options_(std::move(other.options_)),
    informational_(std::move(other.informational_)),
    pool_owner_(std::move(other.pool_owner_)),
    method_(std::move(other.method_)),
    target_(std::move(other.target_)),
    headers_(std::move(other.headers_)),
    body_(std::exchange(other.body_, {})),
    tunnel_authority_(std::move(other.tunnel_authority_)),
    tunnel_protocol_(std::move(other.tunnel_protocol_)),
    websocket_(std::move(other.websocket_)),
    host_stop_(std::move(other.host_stop_)),
    mode_(other.mode_),
    route_authority_(std::move(other.route_authority_)) {
    static_assert(std::is_nothrow_move_constructible_v<decltype(method_)>);
    static_assert(std::is_nothrow_move_constructible_v<decltype(target_)>);
    static_assert(std::is_nothrow_move_constructible_v<decltype(body_)>);
}

void http_client_request_storage::set_tunnel(std::string authority, std::string protocol) noexcept {
    tunnel_authority_ = std::move(authority);
    tunnel_protocol_ = std::move(protocol);
    mode_ = request_mode::connect;
}

parsed_client_route_authority parse_client_route_authority(std::string_view authority) {
    const auto parsed = parse_http_authority(borrowed_text(authority));
    if (!parsed || authority.find_first_of("@/?#") != std::string_view::npos || parsed->host().empty() || parsed->port_kind() == http_authority_port_kind::empty || parsed->port() == 0) {
        throw std::invalid_argument("HTTP request authority must be host[:port]");
    }
    const auto uri_host = parsed->host();
    const auto uri_host_offset = static_cast<std::size_t>(uri_host.data() - authority.data());
    const bool bracketed = uri_host.starts_with('[');
    const std::size_t transport_offset = bracketed ? uri_host_offset + 1 : uri_host_offset;
    const std::size_t transport_size = bracketed ? uri_host.size() - 2 : uri_host.size();
    validate_client_origin_host(authority.substr(transport_offset, transport_size), "HTTP request authority host must not be empty", "HTTP request authority host is invalid");
    const auto port_text = parsed->port_text();
    const bool canonical_port = parsed->port_kind() != http_authority_port_kind::value || port_text.size() <= 1 || port_text.front() != '0';
    return parsed_client_route_authority{
        .uri_host_offset_ = uri_host_offset,
        .uri_host_size_ = uri_host.size(),
        .transport_host_offset_ = transport_offset,
        .transport_host_size_ = transport_size,
        .explicit_port_ = parsed->port(),
        .canonical_port_text_ = canonical_port,
    };
}

http_client_authority_override::http_client_authority_override(std::string text) :
    text_(std::move(text)),
    parts_(parse_client_route_authority(text_)) {}

http_client_authority_override http_client_authority_override::from_origin(const http_origin_view& origin) {
    std::string formatted = format_http_origin_authority(origin);
    const auto host = origin.host();
    const bool bracketed = host.starts_with('[');
    const port_number default_port(origin.scheme() == http_scheme::https ? std::uint16_t{443} : std::uint16_t{80});
    const std::optional<port_number> explicit_port = origin.port() == default_port ? std::nullopt : std::optional<port_number>(origin.port());
    return http_client_authority_override(
        std::move(formatted),
        parsed_client_route_authority{
            .uri_host_offset_ = 0,
            .uri_host_size_ = host.size(),
            .transport_host_offset_ = bracketed ? std::size_t{1} : std::size_t{0},
            .transport_host_size_ = bracketed ? host.size() - 2 : host.size(),
            .explicit_port_ = explicit_port,
            .canonical_port_text_ = true,
        });
}

namespace {

void validate_non_authority_route_overrides(const std::optional<std::string>& dial_host, const std::optional<port_number>& dial_port, const std::optional<std::string>& server_name, const std::optional<http_client_versions>& versions) {
    if (dial_host) {
        validate_client_origin_host(*dial_host, "HTTP request dial host must not be empty", "HTTP request dial host is invalid");
    }
    if (dial_port && dial_port->value() == 0) {
        throw std::invalid_argument("HTTP request dial port must be positive");
    }
    if (server_name) {
        validate_client_origin_host(*server_name, "HTTP request TLS server name must not be empty", "HTTP request TLS server name is invalid");
    }
    if (versions) {
        // The alias scheme is checked with the route.
        validate_http_client_versions(*versions, http_scheme::https);
    }
}

template <typename options_type>
void assign_stored_request_options(http_client_stored_request_options& target, options_type&& options) {
    // Binding every member keeps this conversion exhaustive: a new option fails to compile here.
    auto&& [decode_content, field_source, fresh_connection, allow_replay, timeouts, informational, authority, dial_host, dial_port, server_name, versions] = options;
    (void)informational;
    validate_non_authority_route_overrides(dial_host, dial_port, server_name, versions);
    target.decode_content_ = decode_content;
    target.field_source_ = field_source;
    target.fresh_connection_ = fresh_connection;
    target.allow_replay_ = allow_replay;
    target.timeouts_ = timeouts;
    if constexpr (!std::is_lvalue_reference_v<options_type>) {
        if (authority) {
            target.authority_.emplace(std::move(*authority));
        }
        target.dial_host_ = std::move(dial_host);
        target.server_name_ = std::move(server_name);
    } else {
        if (authority) {
            target.authority_.emplace(*authority);
        }
        target.dial_host_ = dial_host;
        target.server_name_ = server_name;
    }
    target.dial_port_ = dial_port;
    target.versions_ = versions;
}

}  // namespace

void validate_http_client_request_options(const http_client_request_options& options) {
    if (options.field_source_ != http_request_field_source::generated && options.field_source_ != http_request_field_source::forwarded) {
        throw std::invalid_argument("invalid HTTP request field source");
    }
    for (const auto& limit : {options.timeouts_.connect_, options.timeouts_.read_, options.timeouts_.write_, options.timeouts_.acquire_}) {
        if (limit && limit->value().count() <= 0) {
            throw std::invalid_argument("HTTP phase timeout must be positive");
        }
    }
    validate_http_client_route_options(options);
}

std::shared_ptr<http_client_informational_callback> share_http_client_informational(http_client_informational_callback&& callback) {
    if (!callback) {
        return nullptr;
    }
    return std::make_shared<http_client_informational_callback>(std::move(callback));
}

void validate_http_client_route_options(const http_client_request_options& options) {
    if (options.authority_) {
        (void)parse_client_route_authority(*options.authority_);
    }
    validate_non_authority_route_overrides(options.dial_host_, options.dial_port_, options.server_name_, options.versions_);
}

http_client_stored_request_options::http_client_stored_request_options(const http_client_request_options& options) {
    assign_stored_request_options(*this, options);
}

http_client_stored_request_options::http_client_stored_request_options(http_client_request_options&& options) {
    assign_stored_request_options(*this, std::move(options));
}

void http_client_request_storage::resolve_route(const http_client_config_storage& config) {
    const bool https = config.scheme_ == http_scheme::https;
    if (options_.server_name_ && !https) {
        throw std::invalid_argument("HTTP request TLS server name requires an https origin");
    }
    if (!config.fixed_origin_ && !options_.authority_) {
        throw std::invalid_argument("HTTP client alias without a fixed origin requires authority_ on each request");
    }
    if (options_.versions_) {
        validate_http_client_versions(*options_.versions_, config.scheme_);
    }
    const port_number default_port = https ? 443 : 80;
    std::optional<http_origin_view> authority_origin;
    std::string_view authority_text;
    std::string_view authority_host;
    bool alias_origin = true;
    if (options_.authority_) {
        const auto& override_value = *options_.authority_;
        const auto uri_host = override_value.uri_host();
        const auto effective_port = override_value.effective_port(default_port);
        authority_origin.emplace(config.scheme_, http_origin_options{.host_ = uri_host, .port_ = effective_port});
        authority_host = override_value.transport_host();
        if (effective_port == default_port) {
            authority_text = uri_host;
        } else if (override_value.canonical_port_text()) {
            authority_text = override_value.raw_text();
        } else {
            route_authority_ = format_http_origin_authority(*authority_origin);
            authority_text = route_authority_;
        }
        alias_origin = config.fixed_origin_ && effective_port.value() == config.port_ && http_uri_host_equals(uri_host, config.uri_host_);
    }
    const auto origin_value = authority_origin ? *authority_origin : config.origin();
    http_client_route route{
        .origin_ = origin_value,
        .authority_ = authority_origin ? authority_text : std::string_view(config.authority_),
        // An alias without a fixed origin (or dial target) dials the authority.
        .dial_host_ = config.dial_host_.empty() ? authority_host : std::string_view(config.dial_host_),
        .dial_port_ = config.dial_port_ != 0 ? config.dial_port_ : origin_value.port().value(),
        .server_name_ = {},
        .alias_origin_ = alias_origin,
        .alias_transport_ = true,
        .versions_ = options_.versions_.value_or(config.versions_),
    };
    if (is_connect() && options_.authority_) {
        if (websocket_ != nullptr) {
            // The alias authority named by the WebSocket handshake follows the override.
            tunnel_authority_.assign(route.authority_);
        } else if (tunnel_protocol_.empty() || (tunnel_authority_ != options_.authority_->raw_text() && tunnel_authority_ != route.authority_ && !http_authorities_equal(borrowed_text(std::string_view(tunnel_authority_)), borrowed_text(route.authority_), default_port))) {
            throw std::invalid_argument("a CONNECT request names its own authority");
        }
    }
    if (options_.dial_host_) {
        route.dial_host_ = *options_.dial_host_;
    }
    if (options_.dial_port_) {
        route.dial_port_ = options_.dial_port_->value();
    }
    const auto alias_server_name = https ? config.tls_.tls_host(config.host_) : std::string_view{};
    route.server_name_ = options_.server_name_ ? std::string_view(*options_.server_name_) : (!route.alias_origin_ && https ? authority_host : alias_server_name);
    route.alias_transport_ = config.fixed_origin_ && http_ascii_equals_ignore_case(route.dial_host_, config.dial_host_) && route.dial_port_ == config.dial_port_ && http_ascii_equals_ignore_case(route.server_name_, alias_server_name);
    route_.emplace(route);
}

client_request_policy::client_request_policy(const http_client_config& config, const http_client_origin_spec& spec) :
    user_agent_(config.user_agent_.view()) {
    const bool retain = config.received_cookies_ == http_client_received_cookie_policy::retain_and_send;
    if (!retain && config.cookies_.empty()) {
        return;
    }
    // Charge only the final values, in first occurrence order. The jar
    // validates each surviving pair, so check only displaced values here.
    std::vector<http_header_view> distinct;
    distinct.reserve((std::min)(config.cookies_.size(), config.max_cookies_));
    for (const auto& cookie : config.cookies_) {
        const auto previous = std::ranges::find(distinct, cookie.name(), &http_header_view::name);
        if (previous == distinct.end()) {
            if (distinct.size() == config.max_cookies_) {
                throw std::invalid_argument("configured HTTP client cookies exceed the client cookie limit");
            }
            distinct.emplace_back(cookie.name(), cookie.value());
        } else {
            if (!is_valid_cookie_value(previous->value())) {
                throw std::invalid_argument("configured HTTP client cookie is invalid");
            }
            *previous = http_header_view{cookie.name(), cookie.value()};
        }
    }
    auto& jar = cookies_.emplace<http_cookie_jar>(*spec.origin_, http_cookie_jar_options{.max_cookies_ = config.max_cookies_, .max_cookie_bytes_ = config.max_cookie_bytes_});
    for (const auto& cookie : distinct) {
        jar.set_cookie(cookie.name(), cookie.value());
    }
    if (!retain) {
        cookies_.emplace<std::string>(jar.format_cookie_header("/", false, {}));
    }
}

bool client_request_policy::addresses_origin(const http_client_request_storage& request) const noexcept {
    return !request.is_connect() && request.route().alias_origin_;
}

http_request_head_view client_request_policy::prepare_request(const http_client_request_storage& request, const http_client_upload_config* upload, client_prepared_request_scratch& scratch, std::string_view alt_used) {
    auto& prepared = scratch.headers_;
    const bool plaintext_user_agent = request.route().origin_.scheme() == http_scheme::http && request.options_.field_source_ == http_request_field_source::generated;
    bool add_user_agent = !user_agent_.empty();
    // A single caller field or preformatted policy field can be borrowed.
    // Materialize only when another field or a live jar entry needs joining.
    std::string_view first_cookie;
    auto& cookies = scratch.cookies_;
    const auto begin_cookie = [&] {
        if (!first_cookie.empty()) {
            cookies.append(first_cookie);
            first_cookie = {};
        }
        if (cookies.size() != 0) {
            cookies.append("; ");
        }
    };
    const auto append_cookie_field = [&](std::string_view field) {
        if (field.empty()) {
            return;
        }
        if (first_cookie.empty() && cookies.size() == 0) {
            first_cookie = field;
        } else {
            begin_cookie();
            cookies.append(field);
        }
    };
    for (const auto& field : request.headers()) {
        const auto name = field.name();
        // RFC 9110 §10.1.3: the route, not the field grammar, tells us
        // whether this user agent would send a secure source in cleartext.
        if (plaintext_user_agent && http_ascii_equals_ignore_case(name, "referer") &&
            (http_ascii_equals_ignore_case(field.value().substr(0, 6), "https:") || http_ascii_equals_ignore_case(field.value().substr(0, 4), "wss:"))) {
            throw http_client_error(make_error_code(http_client_errc::invalid_request), "a secure Referer cannot be sent over plaintext HTTP");
        }
        if (add_user_agent && name.size() == 10U && http_ascii_equals_ignore_case(name, "user-agent")) {
            add_user_agent = false;
        }
        if (name.size() == 6U && http_ascii_equals_ignore_case(name, "cookie")) {
            append_cookie_field(field.value());
            continue;
        }
        prepared.push_back(http_header_view{name, field.value()});
    }

    // RFC 9110 §9.3.8: never add stored credentials to TRACE. The protocol
    // writer also rejects explicit credentials in newly generated requests.
    // Stored cookies belong to the fixed origin (RFC 6265 §5.4): a tunnel to
    // another authority carries none.
    const auto* fixed = std::get_if<std::string>(&cookies_);
    if ((!fixed || !fixed->empty()) && request.method() != "TRACE" && addresses_origin(request)) {
        if (fixed) {
            // All configured paths are "/"; OPTIONS * has no matching path.
            const auto target = request.target();
            if (target.starts_with('/') || http_cookie_jar::request_path_only(target).starts_with('/')) {
                append_cookie_field(*fixed);
            }
        } else if (auto& jar = std::get<http_cookie_jar>(cookies_); !jar.empty()) {
            jar.visit_matching_cookies(request.target(), true, std::chrono::system_clock::now(), [&](std::string_view name, std::string_view value) {
                begin_cookie();
                cookies.append(name);
                cookies.push_back('=');
                cookies.append(value);
            });
        }
    }
    const auto cookie_header_view = first_cookie.empty() ? cookies.view() : first_cookie;
    if (add_user_agent) {
        prepared.push_back(http_header_view{"user-agent", user_agent_});
    }
    if (!cookie_header_view.empty()) {
        prepared.push_back(http_header_view{"cookie", cookie_header_view});
    }
    if (!alt_used.empty()) {
        prepared.push_back(http_header_view{"alt-used", alt_used});
    }
    http_request_head_view head{
        .method_ = request.method(),
        .scheme_ = request.route().origin_.scheme() == http_scheme::https ? "https" : "http",
        .target_ = request.target(),
        .headers_ = prepared.view(),
        .field_source_ = request.options_.field_source_,
    };
    if (request.is_connect()) {
        head.method_ = "CONNECT";
        head.authority_.emplace(request.tunnel_authority());
        if (!request.tunnel_protocol().empty()) {
            head.protocol_.emplace(request.tunnel_protocol());
        }
    } else {
        head.authority_.emplace(request.route().authority_);
        if (upload != nullptr) {
            head.content_ = http_request_content_plan::streaming(upload->content_length_);
            head.expectation_ = upload->expectation_;
        } else if (request.has_body()) {
            head.content_ = http_request_content_plan::bytes(request.body());
        }
    }
    return head;
}

void client_request_policy::retain_response_cookies(std::string_view request_target, const http_header_range_view& headers) {
    if (auto* jar = std::get_if<http_cookie_jar>(&cookies_)) {
        jar->apply_response_cookies(request_target, headers, std::chrono::system_clock::now());
    }
}

}  // namespace detail

namespace {
void append_query_component(std::string& output, std::string_view value) {
    for (const unsigned char byte : value) {
        if (is_uri_unreserved_byte(byte)) {
            output.push_back(static_cast<char>(byte));
        } else {
            append_percent_byte(output, byte);
        }
    }
}

void validate_tunnel_policy(const http_client_tunnel_config& config, const char* message) {
    if (config.max_chunk_bytes_ == 0 || config.max_chunk_bytes_ > default_max_buffered_body_bytes || (config.idle_timeout_ && config.idle_timeout_->value().count() <= 0)) {
        throw std::invalid_argument(message);
    }
}

// The origin a request addresses: its authority override, else the alias.
// Redirect targets resolve against it without reparsing stored overrides.
[[nodiscard]] http_origin_view request_origin(const http_executor& client, const detail::http_client_stored_request_options& options) {
    if (!options.authority_) {
        return client.origin();
    }
    return options.authority_->origin(client.scheme());
}

}  // namespace

http_client_request::http_client_request(const http_executor& client, std::string_view method, std::string_view path) :
    http_client_request_builder(client),
    method_(method),
    target_(path),
    body_() {
    client_.registration_.require_active();
    const auto target_policy = client_.pool_->config().request_target_policy_;
    if (!is_valid_http_method_token(method) || (!is_valid_http_origin_form_target(path, target_policy) && !(method == "OPTIONS" && path == "*"))) {
        throw std::invalid_argument("HTTP request requires a valid method and relative origin-form target");
    }
}

http_client_request http_executor::request(std::string_view method, std::string_view path) const {
    registration_.require_active();
    return http_client_request(*this, method, path);
}
http_client_request http_executor::get(std::string_view path) const {
    return request("GET", path);
}
http_client_request http_executor::post(std::string_view path) const {
    return request("POST", path);
}
http_client_request http_executor::put(std::string_view path) const {
    return request("PUT", path);
}
http_client_request http_executor::patch(std::string_view path) const {
    return request("PATCH", path);
}
http_client_request http_executor::delete_(std::string_view path) const {
    return request("DELETE", path);
}
http_client_request http_executor::head(std::string_view path) const {
    return request("HEAD", path);
}
http_client_request http_executor::options(std::string_view path) const {
    return request("OPTIONS", path);
}

http_client_request& http_client_request::query(std::string_view name, std::string_view value) & {
    if (target_ == "*") {
        throw std::invalid_argument("asterisk target cannot contain query parameters");
    }
    const auto old_size = target_.size();
    const char separator = target_.find('?') == std::string_view::npos ? '?' : '&';
    try {
        target_.push_back(separator);
        append_query_component(target_, name);
        target_.push_back('=');
        append_query_component(target_, value);
    } catch (...) {
        target_.resize(old_size);
        throw;
    }
    return *this;
}
http_client_request& http_client_request::body(outbound_bytes value) & {
    body_ = std::move(value).take_text();
    has_body_ = true;
    return *this;
}
http_client_request& http_client_request::form(outbound_bytes url_encoded) & {
    std::string encoded = std::move(url_encoded).take_text();
    set_header("Content-Type", "application/x-www-form-urlencoded");
    body_.swap(encoded);
    has_body_ = true;
    return *this;
}
http_client_request& http_client_request::on_redirect(http_client_redirect_observer observer) & {
    redirect_observer_ = std::move(observer);
    return *this;
}
http_client_request& http_client_request::on_redirect(http_client_async_redirect_observer observer) & {
    async_redirect_observer_ = std::move(observer);
    return *this;
}
http_client_request& http_client_request::redirects(std::size_t maximum) & {
    max_redirects_ = maximum;
    return *this;
}

task<tl::expected<http_client_tunnel_result, http_client_failure>> http_client_request::upgrade(http_client_tunnel_config config) && {
    client_.registration_.require_active();
    validate_tunnel_policy(config, "invalid HTTP Upgrade tunnel policy");
    detail::http_client_request_storage request(std::move(method_), std::move(target_));
    request.options_ = detail::http_client_stored_request_options(std::move(request_options_));
    request.informational_ = std::move(informational_callback_);
    request.pool_owner_ = client_.pool_owner_;
    request.set_host_stop(client_.host_stop_token_);
    request.set_upgrade();
    if (has_body_) {
        request.set_body(std::move(body_));
    }
    request.set_headers(std::move(headers_));
    return client_.registration_.attach(client_.pool_->open_tunnel(std::move(request), config, client_.options_));
}

task<tl::expected<http_client_response, http_client_failure>> http_client_request::send() && {
    client_.registration_.require_active();
    if (max_redirects_ == 0) {
        detail::http_client_request_storage stored(std::move(method_), std::move(target_));
        stored.options_ = detail::http_client_stored_request_options(std::move(request_options_));
        stored.informational_ = std::move(informational_callback_);
        stored.pool_owner_ = client_.pool_owner_;
        stored.set_host_stop(client_.host_stop_token_);
        if (has_body_) {
            stored.set_body(std::move(body_));
        }
        stored.set_headers(std::move(headers_));
        return client_.registration_.attach(client_.pool_->execute(std::move(stored), client_.options_));
    }
    return client_.registration_.attach(follow_redirects(std::move(*this), std::nullopt, std::nullopt));
}

namespace {

[[nodiscard]] std::string format_origin_target_url(const http_origin_view& origin, std::string_view target, std::string_view fragment_suffix) {
    auto url = format_http_origin(origin);
    url.reserve(url.size() + target.size() + fragment_suffix.size());
    url.append(target);
    url.append(fragment_suffix);
    return url;
}

[[nodiscard]] detail::http_client_request_storage build_redirect_hop_storage(std::string& method, std::string& target, detail::http_client_stored_request_options& stored_options, std::shared_ptr<http_client_informational_callback>& informational_callback, bool has_body, std::string& body, std::shared_ptr<const std::string>& replay_body, const std::shared_ptr<detail::http_client_pool>& pool_owner, const stop_token& host_stop_token, bool last_hop) {
    auto stored = last_hop ? detail::http_client_request_storage(std::move(method), std::move(target)) : detail::http_client_request_storage(method, target);
    stored.options_ = last_hop ? std::move(stored_options) : stored_options;
    stored.informational_ = last_hop ? std::move(informational_callback) : informational_callback;
    stored.pool_owner_ = pool_owner;
    stored.set_host_stop(host_stop_token);
    if (has_body) {
        // A prior hop's driver may still have a pending write after
        // delivering its response head. Each driver keeps its own share.
        if (!last_hop && !replay_body && body.size() > std::string{}.capacity()) {
            replay_body = std::make_shared<const std::string>(std::move(body));
        }
        if (replay_body) {
            stored.share_body(last_hop ? std::move(replay_body) : replay_body);
        } else {
            stored.set_body(last_hop ? std::move(body) : body);
        }
    }
    return stored;
}

[[nodiscard]] task<bool> evaluate_async_redirect_policy(http_client_async_redirect_observer& observer, const http_client_redirect_hop& hop_event, const http_client_response& response, std::size_t redirects, const operation_deadline& total, const worker_ref& worker, stop_token request_stop, stop_token host_stop) {
    stop_source deadline_stop;
    stop_group cancellation{request_stop, host_stop, deadline_stop.token()};
    worker_timer_registration timer;
    if (const auto deadline_value = total.deadline()) {
        (void)timer.schedule(worker, *deadline_value, [&deadline_stop](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                deadline_stop.request_stop();
            }
        });
    }
    const auto require_live_observer = [&]() {
        if (total.expired()) {
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP redirect policy deadline expired", std::nullopt, &response.connection_info(), true, redirects);
        }
        if (cancellation.token().stop_requested()) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP redirect policy cancelled", std::nullopt, &response.connection_info(), true, redirects);
        }
    };
    require_live_observer();
    const auto accepted = co_await observer(hop_event, cancellation.token());
    require_live_observer();
    co_return accepted;
}

void strip_redirect_request_headers(std::vector<http_header>& headers, bool cross_origin, bool drop, http_request_field_source source) noexcept {
    std::erase_if(headers, [cross_origin, drop, source](const http_header& field) {
        const auto name = field.name();
        // A redirect does not authorize disclosing the original Referer to
        // a different origin, or rebasing a relative one there (§§10.1.3, 15.4).
        if (cross_origin && source == http_request_field_source::generated && http_ascii_equals_ignore_case(name, "referer")) {
            return true;
        }
        if (http_ascii_equals_ignore_case(name, "host") || (cross_origin && (http_ascii_equals_ignore_case(name, "authorization") || http_ascii_equals_ignore_case(name, "proxy-authorization") || http_ascii_equals_ignore_case(name, "cookie") || http_ascii_equals_ignore_case(name, "cookie2")))) {
            return true;
        }
        return drop && (http_ascii_equals_ignore_case(name.substr(0, 8), "content-") || http_ascii_equals_ignore_case(name, "digest") || http_ascii_equals_ignore_case(name, "repr-digest") || http_ascii_equals_ignore_case(name, "last-modified") || http_ascii_equals_ignore_case(name, "transfer-encoding") || http_ascii_equals_ignore_case(name, "trailer") || http_ascii_equals_ignore_case(name, "expect"));
    });
}

}  // namespace

task<tl::expected<http_client_response, http_client_failure>> http_client_request::follow_redirects(http_client_request request, std::optional<http_client_response> initial_response, std::optional<operation_deadline> initial_deadline) {
    // Start one deadline with the cold operation, or retain the upload handoff's
    // existing bound. The same frame owns the request throughout every hop.
    const auto total = initial_deadline.has_value() ? *initial_deadline : operation_deadline(request.client_.options_.timeout_).constrained_by(request.client_.pool_->config().request_timeout_);
    const bool upload_initial_hop = initial_response.has_value();
    std::shared_ptr<const std::string> replay_body;
    std::string fragment_suffix;
    bool source_empty_path = request.target_ == "*";
    try {
        detail::http_client_stored_request_options stored_options(std::move(request.request_options_));
        for (std::size_t redirects = 0;; ++redirects) {
            std::optional<http_client_response> hop_response;
            if (redirects == 0 && initial_response.has_value()) {
                hop_response.emplace(std::move(*initial_response));
                initial_response.reset();
            } else {
                request.client_.registration_.require_active();
                if (total.expired()) {
                    throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP redirect deadline expired", std::nullopt, nullptr, redirects != 0, redirects);
                }
                request.client_.options_.timeout_ = total.timeout();
                const bool last_hop = redirects == request.max_redirects_;
                auto stored = build_redirect_hop_storage(request.method_, request.target_, stored_options, request.informational_callback_, request.has_body_, request.body_, replay_body, request.client_.pool_owner_, request.client_.host_stop_token_, last_hop);
                if (last_hop) {
                    stored.set_headers(std::move(request.headers_));
                } else {
                    stored.borrow_redirect_headers(request.headers_);
                }
                auto task_value = request.client_.pool_->execute(std::move(stored), request.client_.options_);
                auto hop_result = (redirects != 0 || upload_initial_hop)
                    ? co_await request.client_.registration_.attach(std::move(task_value))
                    : co_await std::move(task_value);
                if (!hop_result) {
                    const auto& failure = hop_result.error();
                    if (redirects != 0 && failure.redirect_hops() == 0) {
                        co_return tl::unexpected(http_client_failure(failure.code(), failure.message(), failure.status(), failure.connection_info(), failure.request_written(), redirects, failure.issues()));
                    }
                    co_return tl::unexpected(std::move(hop_result.error()));
                }
                hop_response.emplace(std::move(*hop_result));
            }

            auto response = std::move(*hop_response);
            if (redirects == request.max_redirects_) {
                co_return response;
            }
            const auto status = response.status();
            if (!is_http_redirect_status(status)) {
                co_return response;
            }
            const auto action = plan_http_client_redirect_request(request.method_, status);
            const bool drop = action != http_client_redirect_request_action::preserve;
            if (upload_initial_hop && redirects == 0 && !drop) {
                co_return response;
            }

            const auto location_lookup = response.unique_header("location");
            if (location_lookup.status_ == unique_lookup_status::repeated) {
                throw http_client_error(make_error_code(http_client_errc::protocol_error), "repeated redirect Location", std::nullopt, &response.connection_info(), true, redirects);
            }
            if (location_lookup.status_ == unique_lookup_status::absent) {
                co_return response;
            }
            const std::string_view location = location_lookup.value_;
            const auto current_origin = request_origin(request.client_, stored_options);
            const std::string_view source_target = request.target_;
            const bool source_asterisk = source_target == "*";
            // RFC 9112 §§3.2.1, 3.3: OPTIONS * has an empty URI path, which
            // projects to "/" when resolving a resource's origin-form target.
            auto resolved = resolve_http_client_redirect_target(current_origin, {.current_target_ = source_asterisk ? std::string_view("/") : source_target, .location_ = location, .request_target_policy_ = request.client_.pool_->config().request_target_policy_});
            if (!resolved) {
                co_return response;
            }
            auto* next = &*resolved;
            const bool has_custom_policy = static_cast<bool>(request.redirect_observer_) || static_cast<bool>(request.async_redirect_observer_);
            const auto reference = source_empty_path || has_custom_policy ? http_trim_ows(location) : std::string_view{};
            // RFC 9110 §4.2.3: OPTIONS distinguishes an omitted path from "/".
            // Query-only references inherit the path, but still need origin-form.
            const bool inherits_path = reference.empty() || reference.front() == '#' || reference.front() == '?';
            const bool target_empty_path = !drop && request.method_ == "OPTIONS" && (!next->has_path() || (source_empty_path && inherits_path));
            const bool server_wide = target_empty_path && next->target() == "/";

            const bool cross_origin = next->cross_origin();
            std::string_view location_fragment_suffix;
            if (has_custom_policy) {
                if (const auto hash = reference.find('#'); hash != std::string_view::npos) {
                    location_fragment_suffix = reference.substr(hash);
                }
                const auto target = server_wide ? std::string_view("*") : next->target();
                const auto source_url = format_origin_target_url(current_origin, source_empty_path ? source_target.substr(1) : source_target, fragment_suffix);
                const auto target_path_and_query = target_empty_path ? next->target().substr(1) : next->target();
                const auto target_origin = next->origin();
                const auto target_url = format_origin_target_url(target_origin, target_path_and_query, location_fragment_suffix.empty() ? std::string_view(fragment_suffix) : location_fragment_suffix);
                const http_client_redirect_hop hop_event(redirects, current_origin, source_target, source_url, response.connection_info(), status, location, target_origin, target, target_url, cross_origin);
                if (request.redirect_observer_) {
                    if (!request.redirect_observer_(hop_event)) {
                        co_return response;
                    }
                    request.client_.registration_.require_active();
                }
                if (request.async_redirect_observer_) {
                    if (!co_await evaluate_async_redirect_policy(request.async_redirect_observer_, hop_event, response, redirects, total, request.client_.pool_->worker(), request.client_.options_.stop_token_, request.client_.host_stop_token_)) {
                        co_return response;
                    }
                    request.client_.registration_.require_active();
                }
            }

            std::shared_ptr<detail::http_client_pool> next_pool;
            if (cross_origin) {
                if (!has_custom_policy && request.client_.scheme() == http_scheme::https && next->scheme() != http_scheme::https) {
                    co_return response;
                }
                stored_options.clear_route_overrides();
                if (!request.client_.pool_->config().fixed_origin_ && has_custom_policy && next->scheme() == request.client_.scheme()) {
                    stored_options.set_origin_authority(next->origin());
                } else {
                    if (request.client_.registry_ == nullptr) {
                        co_return response;
                    }
                    next_pool = request.client_.registry_->find_origin(*next, request.client_.pool_->config().tls_profile_id());
                    if (next_pool == nullptr) {
                        co_return response;
                    }
                }
            }

            if (upload_initial_hop && redirects == 0) {
                auto& upload = *response.state_->upload();
                upload.abandoned_ = true;
                upload.output_.stop();
            }
            if (action == http_client_redirect_request_action::get_without_content) {
                request.method_ = "GET";
            }
            source_empty_path = target_empty_path;
            if (server_wide) {
                request.target_ = "*";
            } else {
                request.target_ = std::move(*next).take_target();
            }
            if (!location_fragment_suffix.empty()) {
                fragment_suffix.assign(location_fragment_suffix);
            }
            strip_redirect_request_headers(request.headers_, cross_origin, drop, stored_options.field_source_);
            if (drop) {
                request.has_body_ = false;
                replay_body.reset();
                std::string(request.body_.get_allocator()).swap(request.body_);
            }
            if (next_pool) {
                request.client_.pool_owner_ = std::move(next_pool);
                request.client_.pool_ = request.client_.pool_owner_.get();
            }
        }
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}

void http_client_request::require_upload(const http_client_upload_config& config) const {
    if (has_body_) {
        throw std::invalid_argument("streamed upload cannot also have a buffered body");
    }
    client_.registration_.require_active();
    if (config.max_chunk_bytes_ == 0 || config.continue_timeout_.value() <= std::chrono::milliseconds::zero() || (config.expectation_ != http_client_request_expectation::none && config.expectation_ != http_client_request_expectation::continue_)) {
        throw std::invalid_argument("streaming upload requires a bodyless head and valid upload policy");
    }
}

task<tl::expected<http_client_exchange, http_client_failure>> http_client_request::upload(http_client_upload_config config) && {
    require_upload(config);
    return client_.registration_.attach(upload_owned(std::move(*this), config));
}

task<tl::expected<http_client_exchange, http_client_failure>> http_client_request::upload_owned(http_client_request request, http_client_upload_config config) {
    try {
        const bool replay = request.max_redirects_ != 0;
        auto storage = replay
            ? detail::http_client_request_storage(request.method_, request.target_)
            : detail::http_client_request_storage(std::move(request.method_), std::move(request.target_));
        storage.options_ = replay
            ? detail::http_client_stored_request_options(request.request_options_)
            : detail::http_client_stored_request_options(std::move(request.request_options_));
        storage.informational_ = replay ? request.informational_callback_ : std::move(request.informational_callback_);
        storage.pool_owner_ = request.client_.pool_owner_;
        storage.set_host_stop(request.client_.host_stop_token_);
        auto& pool = *request.client_.pool_;
        auto options = request.client_.options_;
        auto redirect = replay ? std::make_unique<http_client_request>(std::move(request)) : nullptr;
        if (redirect) {
            storage.borrow_redirect_headers(redirect->headers_);
        } else {
            storage.set_headers(std::move(request.headers_));
        }
        co_return pool.open_request(std::move(storage), config, std::move(options), std::move(redirect));
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}

http_client_tunnel_request::http_client_tunnel_request(const http_executor& client, std::string_view authority, std::string_view target, bool udp) :
    http_client_request_builder(client),
    authority_(authority),
    protocol_(),
    target_(target),
    udp_(udp) {}
http_client_tunnel_request http_executor::connect(std::string_view authority) const {
    registration_.require_active();
    return http_client_tunnel_request(*this, authority, {}, false);
}
http_client_tunnel_request http_executor::connect_udp(std::string_view path) const {
    registration_.require_active();
    return http_client_tunnel_request(*this, pool_->config().authority_, path, true);
}
http_client_tunnel_request& http_client_tunnel_request::protocol(std::string_view value) & {
    if (udp_) {
        throw std::logic_error("CONNECT protocol cannot be changed");
    }
    protocol_.assign(value);
    return *this;
}
http_client_tunnel_request& http_client_tunnel_request::target(std::string_view value) & {
    target_.assign(value);
    return *this;
}
task<tl::expected<http_client_tunnel_result, http_client_failure>> http_client_tunnel_request::open(http_client_tunnel_config config) && {
    client_.registration_.require_active();
    {
        const auto target_policy = client_.pool_->config().request_target_policy_;
        validate_tunnel_policy(config, udp_ ? "invalid CONNECT-UDP request or tunnel policy" : "invalid CONNECT request or tunnel policy");
        if (udp_ && !is_valid_http_origin_form_target(target_, target_policy)) {
            throw std::invalid_argument("invalid CONNECT-UDP request or tunnel policy");
        }
        detail::inline_http_header_views<16> fields(headers_.size() + (udp_ ? 1U : 0U));
        for (const auto& field : headers_) {
            if (udp_ && http_ascii_equals_ignore_case(field.name(), "capsule-protocol")) {
                throw std::invalid_argument("CONNECT-UDP Capsule-Protocol is driver-owned");
            }
            fields.push_back(http_header_view{field.name(), field.value()});
        }
        if (udp_) {
            fields.push_back(http_header_view{"Capsule-Protocol", "?1"});
        }
        const std::string_view protocol = udp_ ? std::string_view("connect-udp") : std::string_view(protocol_);
        const std::string_view authority = udp_ && request_options_.authority_ ? std::string_view(*request_options_.authority_) : std::string_view(authority_);
        const http_request_head_view head{.method_ = "CONNECT", .protocol_ = protocol.empty() ? std::optional<borrowed_text>() : std::optional<borrowed_text>(protocol), .authority_ = authority, .target_ = target_, .headers_ = fields.view()};
        if (head.kind() != (protocol.empty() ? http_request_head_kind::connect : http_request_head_kind::extended_connect) || (protocol.empty() ? (!is_valid_http_connect_authority(authority) || !head.target_.empty()) : (!is_valid_http_method_token(protocol) || !is_valid_http_origin_form_target(head.target_, target_policy) || !parse_http_authority(authority)))) {
            throw std::invalid_argument("invalid CONNECT request or tunnel policy");
        }
        if (protocol == "connect-udp" && !validate_http_connect_udp_request_to_send(http_protocol_version::http2, {.method_ = "CONNECT", .protocol_ = "connect-udp", .scheme_ = client_.scheme() == http_scheme::https ? "https" : "http", .authority_ = authority, .target_ = target_, .headers_ = fields.view()}, target_policy).has_value()) {
            throw std::invalid_argument("invalid CONNECT-UDP request head");
        }
    }
    std::string authority = udp_ && request_options_.authority_ ? *request_options_.authority_ : std::move(authority_);
    std::string protocol = udp_ ? std::string("connect-udp") : std::move(protocol_);
    if (udp_) {
        headers_.emplace_back("Capsule-Protocol", "?1");
    }
    detail::http_client_request_storage request(std::string("CONNECT"), std::move(target_));
    request.options_ = detail::http_client_stored_request_options(std::move(request_options_));
    request.informational_ = std::move(informational_callback_);
    request.pool_owner_ = client_.pool_owner_;
    request.set_tunnel(std::move(authority), std::move(protocol));
    request.set_host_stop(client_.host_stop_token_);
    request.set_headers(std::move(headers_));
    return client_.registration_.attach(client_.pool_->open_tunnel(std::move(request), config, client_.options_));
}

#ifdef RUVIA_ENABLE_HTTP3
task<tl::expected<void, http_client_failure>> http_executor::migrate(ip_address local_address, std::optional<port_number> port) const {
    registration_.require_active();
    if (!pool_->worker().is_current()) {
        throw std::logic_error("HTTP/3 migration requires its owner worker");
    }
    return registration_.attach(detail::http_client_pool::migrate_http3(pool_owner_, local_address, port ? port->value() : static_cast<std::uint16_t>(0), options_, host_stop_token_));
}
#else
namespace {
[[nodiscard]] task<tl::expected<void, http_client_failure>> make_http3_disabled_migration_result() {
    co_return tl::unexpected(http_client_failure(make_error_code(http_client_errc::protocol_unavailable), "HTTP/3 support is disabled", std::nullopt, nullptr, false));
}
}  // namespace

task<tl::expected<void, http_client_failure>> http_executor::migrate(ip_address, std::optional<port_number>) const {
    registration_.require_active();
    if (!pool_->worker().is_current()) {
        throw std::logic_error("HTTP/3 migration requires its owner worker");
    }
    return registration_.attach(make_http3_disabled_migration_result());
}
#endif

namespace {

[[nodiscard]] task<tl::expected<std::vector<ip_address>, http_client_failure>> resolve_dns_owned(worker_ref worker, std::string host, operation_options options, std::shared_ptr<detail::http_client_pool> pool = nullptr, stop_token call_stop = {}, stop_token host_stop = {}) {
    if (!worker.is_current()) {
        throw std::logic_error("DNS resolution must run on its bound worker");
    }
    try {
        const linked_operation_options linked(options, std::move(call_stop), std::move(host_stop));
        const auto& stop = linked.options().stop_token_;
        const operation_deadline timeout(options.timeout_);
        if (stop.stop_requested()) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP DNS resolution cancelled", std::nullopt, nullptr, false);
        }
        if (timeout.expired()) {
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP DNS resolution timed out", std::nullopt, nullptr, false);
        }
        dns_resolver resolver(worker);
        const auto validator = pool ? pool->config().address_validator_ : nullptr;
        const std::uint16_t raw_port = pool
            ? (pool->config().dial_port_ != 0 ? pool->config().dial_port_ : (pool->config().scheme_ == http_scheme::https ? std::uint16_t{443} : std::uint16_t{80}))
            : std::uint16_t{80};
        const port_number validator_port(raw_port);
        auto pending = resolver.resolve(std::move(host), validator_port, timeout, stop);
        dns_resolve_result result;
        if (auto* immediate = std::get_if<dns_resolve_result>(&pending)) {
            result = std::move(*immediate);
        } else {
            result = co_await std::move(std::get<task<dns_resolve_result>>(pending));
        }
        if (stop.stop_requested() || result.error_ == asio::error::operation_aborted) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP DNS resolution cancelled", std::nullopt, nullptr, false);
        }
        if (timeout.expired() || result.error_ == asio::error::timed_out) {
            throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP DNS resolution timed out", std::nullopt, nullptr, false);
        }
        if (result.error_ == asio::error::no_buffer_space) {
            throw http_client_error(make_error_code(http_client_errc::queue_full), "HTTP DNS resolution blocking pool queue full", std::nullopt, nullptr, false);
        }
        if (result.error_ || (!result.literal_ && result.addresses_.empty())) {
            throw http_client_error(make_error_code(http_client_errc::resolve_failed), "HTTP DNS resolution failed", std::nullopt, nullptr, false);
        }
        std::vector<ip_address> addresses;
        const auto append_endpoint = [&](const asio::ip::tcp::endpoint& endpoint) {
            const auto resolved_ip = to_ip_address(endpoint.address()).normalized_ipv4();
            if (validator && !(*validator)(resolved_ip, port_number(endpoint.port()))) {
                throw http_client_error(make_error_code(http_client_errc::resolve_failed), "HTTP dial address rejected", std::nullopt, nullptr, false);
            }
            addresses.push_back(resolved_ip);
        };
        if (result.literal_) {
            append_endpoint(*result.literal_);
        } else {
            addresses.reserve(result.addresses_.size());
            for (const auto& entry : result.addresses_) {
                append_endpoint(entry.endpoint());
            }
        }
        std::ranges::sort(addresses);
        const auto unique_range = std::ranges::unique(addresses);
        addresses.erase(unique_range.begin(), unique_range.end());
        co_return addresses;
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}
}  // namespace

http_executor::http_executor(detail::http_client_pool& pool, ::ruvia::capability_scope& scope) noexcept :
    pool_(&pool),
    registration_(scope, *this) {}

http_executor::http_executor(detail::http_client_pool& pool, ::ruvia::capability_scope& scope, operation_options options) noexcept :
    pool_(&pool),
    options_(std::move(options)),
    registration_(scope, *this) {}

http_executor::http_executor(const http_executor& other) noexcept :
    pool_(other.pool_),
    pool_owner_(other.pool_owner_),
    options_(other.options_),
    host_stop_token_(other.host_stop_token_),
    registration_(other.registration_, *this),
    registry_(other.registry_) {}

void http_executor::expire_capability() noexcept {
    pool_ = nullptr;
    pool_owner_.reset();
}

http_executor http_executor::with_options(operation_options options) const {
    registration_.require_active();
    http_executor copy(*this);
    copy.options_ = override_operation_options(options_, std::move(options));
    return copy;
}

http_executor http_executor::bind_caller_scope(::ruvia::capability_scope& scope, const stop_token& host_stop) && noexcept {
    http_executor bound(*pool_, scope, std::move(options_));
    bound.pool_owner_ = std::move(pool_owner_);
    bound.registry_ = registry_;
    bound.host_stop_token_ = host_stop;
    return bound;
}

http_client_stats http_executor::stats() const {
    registration_.require_active();
    return pool_->stats();
}

std::vector<http_client_endpoint_address> http_executor::dns_snapshot() const {
    registration_.require_active();
    return pool_->dns_snapshot();
}
void http_executor::update_dns(argument_list<http_client_endpoint_address> addresses) const {
    registration_.require_active();
    pool_->update_dns(addresses.span());
}
task<tl::expected<void, http_client_failure>> http_executor::refresh_dns() const {
    registration_.require_active();
    if (!pool_->worker().is_current()) {
        throw std::logic_error("HTTP DNS refresh requires its owner worker");
    }
    if (pool_->config().dial_host_.empty()) {
        throw std::logic_error("HTTP client alias without a fixed origin or dial host has no DNS snapshot");
    }
    return registration_.attach(detail::http_client_pool::refresh_dns(pool_owner_, options_, host_stop_token_));
}
task<tl::expected<std::vector<ip_address>, http_client_failure>> http_executor::resolve_dns(operation_options options) const {
    registration_.require_active();
    if (pool_->config().dial_host_.empty()) {
        throw std::logic_error("HTTP client alias without a fixed origin or dial host has no default DNS target");
    }
    return resolve_dns(pool_->config().dial_host_, std::move(options));
}

task<tl::expected<std::vector<ip_address>, http_client_failure>> http_executor::resolve_dns(std::string_view host, operation_options options) const {
    registration_.require_active();
    require_client_host_lookup(host, pool_->worker());
    auto merged = override_operation_options(options_, {.timeout_ = options.timeout_});
    if (!merged.timeout_ && pool_->config().connect_timeout_) {
        merged.timeout_ = operation_timeout(*pool_->config().connect_timeout_);
    }
    return registration_.attach(resolve_dns_owned(pool_->worker(), std::string(host), std::move(merged), pool_owner_, std::move(options.stop_token_), host_stop_token_));
}
bool http_executor::close_connection(std::uint64_t id) const {
    registration_.require_active();
    return pool_->close_connection(id);
}
#ifdef RUVIA_ENABLE_HTTP2
std::optional<http_client_push> http_executor::next_push() const {
    registration_.require_active();
    return pool_->next_push();
}
#endif

std::optional<http_client_advertisement> http_executor::next_advertisement() const {
    registration_.require_active();
    return pool_->next_advertisement();
}

std::string_view http_executor::host() const& {
    registration_.require_active();
    return pool_->host();
}

port_number http_executor::port() const {
    registration_.require_active();
    return port_number(pool_->port());
}

http_scheme http_executor::scheme() const {
    registration_.require_active();
    return pool_->scheme();
}

http_origin_view http_executor::origin() const& {
    registration_.require_active();
    return pool_->origin();
}

task<tl::expected<std::vector<ip_address>, http_client_failure>> resolve_dns(const worker_ref& worker, std::string_view host, operation_options options) {
    if (!worker.valid()) {
        throw std::invalid_argument("DNS resolution requires a valid worker handle");
    }
    require_client_host_lookup(host, worker);
    return resolve_dns_owned(worker, std::string(host), std::move(options));
}

task<tl::expected<std::vector<ip_address>, http_client_failure>> resolve_dns(event_loop_ref loop, std::string_view host, operation_options options) {
    return resolve_dns(loop.worker(), host, std::move(options));
}
}  // namespace ruvia
