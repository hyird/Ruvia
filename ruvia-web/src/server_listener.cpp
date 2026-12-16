#include "server_listener.h"

#include <algorithm>
#include <array>
#include <cerrno>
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
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>

#include "app_state.h"
#include "ruvia/app.h"
#include "ruvia/crypto.h"
#include "ruvia/http_server.h"
#include "ruvia/tls_config.h"
#include "server_options.h"
#include "tls.h"
#include "tls_server.h"

namespace ruvia::detail {

namespace {

// The identity set is immutable and shared, not copied.
http_server_listener_definition::tls clone_tls(const http_server_listener_definition::tls& source_value) {
    http_server_listener_definition::tls result_value(source_value.identities_);
    if (const auto& policy = source_value.client_certificates_; policy.has_value()) {
        result_value.client_certificates_.emplace(http_server_listener_definition::tls_client_certificate_policy{
            .requirement_ = policy->requirement_,
            .client_ca_ = policy->client_ca_,
            .ca_file_ = tls_file_name(policy->ca_file_),
        });
    }
    result_value.max_outgoing_records_ = source_value.max_outgoing_records_;
    result_value.session_ticket_keys_ = source_value.session_ticket_keys_;
    result_value.tcp_mode_ = source_value.tcp_mode_;
    result_value.plaintext_redirect_ = source_value.plaintext_redirect_;
    return result_value;
}

http_server_listener_definition::transport_type clone_transport(const http_server_listener_definition::transport_type& source_value) {
    return std::visit([]<typename transport_type>(const transport_type& transport) -> http_server_listener_definition::transport_type {
        if constexpr (std::is_same_v<transport_type, http_server_listener_definition::tls>) {
            return clone_tls(transport);
        } else {
            return transport;
        }
    }, source_value);
}

std::optional<http_server_listener_definition::connection_dispatch> clone_connection_dispatch(const std::optional<http_server_listener_definition::connection_dispatch>& source_value) {
    std::optional<http_server_listener_definition::connection_dispatch> result_value;
    if (source_value.has_value()) {
        result_value.emplace(source_value->alpn_);
    }
    return result_value;
}

}  // namespace

http_server_listener_definition http_server_listener_definition::clone() const {
    http_server_listener_definition result_value(endpoint_, clone_transport(transport_), http3_);
    result_value.connection_ = clone_connection_dispatch(connection_);
    result_value.inherited_sockets_ = inherited_sockets_;
    result_value.ipv6_only_ = ipv6_only_;
    result_value.proxy_protocol_ = proxy_protocol_;
    result_value.request_stream_ = request_stream_;
    return result_value;
}

http_server_session_config::http_server_session_config(const http_server_listener_definition& definition) :
    transport_(clone_transport(definition.transport_)),
    ipv6_only_(definition.ipv6_only_),
    proxy_protocol_(definition.proxy_protocol_),
    http3_(definition.http3_),
    connection_(clone_connection_dispatch(definition.connection_)),
    request_stream_(definition.request_stream_) {
    if (http3_.has_value()) {
        // RFC 7838 §3: alt-authority with an empty host names this origin's
        // host on the UDP port; "ma" bounds how long clients cache it.
        alternative_service_.append("h3=\":");
        alternative_service_.append(std::to_string(http3_->port_));
        alternative_service_.append("\"; ma=");
        alternative_service_.append(std::to_string(http3_->alt_svc_max_age_.count()));
    }
}

void http_server_session_config::adopt_tls_identities(std::shared_ptr<const http_server_tls_identities> identities) noexcept {
    if (auto* tls = std::get_if<http_server_listener_definition::tls>(&transport_)) {
        tls->identities_.swap(identities);
    }
}

namespace {

#if defined(_WIN32)
using socket_length = int;

[[nodiscard]] SOCKET os_socket(native_socket socket) noexcept {
    return static_cast<SOCKET>(socket);
}
#else
using socket_length = socklen_t;

[[nodiscard]] int os_socket(native_socket socket) noexcept {
    return socket;
}
#endif

// The integer SOL_SOCKET option `name`; nullopt when `socket` is no socket.
[[nodiscard]] std::optional<int> socket_option(native_socket socket, int name) noexcept {
    int value = 0;
    auto length = static_cast<socket_length>(sizeof(value));
    if (::getsockopt(os_socket(socket), SOL_SOCKET, name, reinterpret_cast<char*>(&value), &length) != 0) {
        return std::nullopt;
    }
    return value;
}

// Whether `socket` is bound to exactly `endpoint`, in its address family.
template <typename endpoint_type>
[[nodiscard]] bool bound_to(native_socket socket, const endpoint_type& endpoint) {
    endpoint_type local;
    auto length = static_cast<socket_length>(local.capacity());
    if (::getsockname(os_socket(socket), local.data(), &length) != 0 || length <= 0 || static_cast<std::size_t>(length) > local.capacity() || local.data()->sa_family != endpoint.data()->sa_family) {
        return false;
    }
    local.resize(static_cast<std::size_t>(length));
    return local == endpoint;
}

// Inherited handles leave with an exec (or a Windows child process) only when
// the application hands them out again.
void mark_close_on_exec(native_socket socket) {
#if defined(_WIN32)
    if (::SetHandleInformation(reinterpret_cast<HANDLE>(os_socket(socket)), HANDLE_FLAG_INHERIT, 0) == 0) {
        throw std::system_error(static_cast<int>(::GetLastError()), asio::system_category(), "failed to make an inherited listener socket non-inheritable");
    }
#else
    const int flags = ::fcntl(socket, F_GETFD);
    if (flags == -1 || ::fcntl(socket, F_SETFD, flags | FD_CLOEXEC) == -1) {
        throw std::system_error(errno, asio::system_category(), "failed to mark an inherited listener socket close-on-exec");
    }
#endif
}

void ensure_socket_kind(native_socket socket, int type, [[maybe_unused]] int protocol, const char* message) {
    if (socket_option(socket, SO_TYPE) != type) {
        throw std::invalid_argument(message);
    }
#if defined(SO_PROTOCOL)
    if (socket_option(socket, SO_PROTOCOL) != protocol) {
        throw std::invalid_argument(message);
    }
#endif
}

void ensure_ipv6_only(native_socket socket, bool ipv6, std::optional<bool> expected) {
    if (!expected) {
        return;
    }
    int value = 0;
    auto length = static_cast<socket_length>(sizeof(value));
    if (!ipv6 || ::getsockopt(os_socket(socket), IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char*>(&value), &length) != 0 || (value != 0) != *expected) {
        throw std::invalid_argument("inherited listener IPV6_V6ONLY does not match its configuration");
    }
}

}  // namespace

void close_native_socket(native_socket socket) noexcept {
#if defined(_WIN32)
    if (socket != invalid_native_socket) {
        (void)::closesocket(os_socket(socket));
    }
#else
    if (socket >= 0) {
        (void)::close(socket);
    }
#endif
}

void adopt_inherited_tcp_socket(native_socket socket, const asio::ip::tcp::endpoint& endpoint, const char* message, std::optional<bool> ipv6_only) {
    ensure_socket_kind(socket, SOCK_STREAM, IPPROTO_TCP, message);
    if (socket_option(socket, SO_ACCEPTCONN).value_or(0) == 0 || !bound_to(socket, endpoint)) {
        throw std::invalid_argument(message);
    }
    ensure_ipv6_only(socket, endpoint.address().is_v6(), ipv6_only);
    mark_close_on_exec(socket);
}

void adopt_inherited_udp_socket(native_socket socket, const asio::ip::udp::endpoint& endpoint, const char* message, std::optional<bool> ipv6_only) {
    ensure_socket_kind(socket, SOCK_DGRAM, IPPROTO_UDP, message);
    if (!bound_to(socket, endpoint)) {
        throw std::invalid_argument(message);
    }
    ensure_ipv6_only(socket, endpoint.address().is_v6(), ipv6_only);
    mark_close_on_exec(socket);
}

#if !defined(_WIN32)
native_socket duplicate_native_socket(native_socket socket) {
    const int duplicate = ::dup(socket);
    if (duplicate < 0) {
        throw std::system_error(errno, asio::system_category(), "failed to duplicate a listener socket");
    }
    return duplicate;
}
#endif

inherited_listener_sockets::~inherited_listener_sockets() {
    for (const auto socket : tcp_) {
        close_native_socket(socket);
    }
    for (const auto socket : udp_) {
        close_native_socket(socket);
    }
}

http_server_listener_definition validate_run_listener(const http_server_listener_definition& listener, listener_validation_options options, std::chrono::steady_clock::time_point key_origin) {
    const auto worker_count = options.worker_count_;
    if (const auto* redirect = std::get_if<http_server_listener_definition::redirect_http_to_https>(&listener.transport_)) {
        detail::ensure_non_zero_port(redirect->https_port_, "HTTP-to-HTTPS redirect requires a fixed HTTPS listen port");
    }
    if (const auto* tls = std::get_if<http_server_listener_definition::tls>(&listener.transport_)) {
        switch (tls->tcp_mode_) {
            case http_server_listener_definition::tls_tcp_mode::tls_only:
                if (tls->plaintext_redirect_) {
                    throw std::invalid_argument("a plaintext redirect requires a mixed HTTP/HTTPS listener");
                }
                break;
            case http_server_listener_definition::tls_tcp_mode::detect_plain_or_tls:
                if (tls->plaintext_redirect_) {
                    detail::ensure_non_zero_port(tls->plaintext_redirect_->https_port_, "HTTP-to-HTTPS redirect requires a fixed HTTPS listen port");
                }
                break;
            default:
                throw std::invalid_argument("invalid TLS TCP transport mode");
        }
    }
    if (listener.connection_.has_value() && !options.connection_) {
        throw std::invalid_argument("listener_dispatch::connection requires http_server_callbacks::connection_");
    }
    if (listener.request_stream_ && !options.request_stream_) {
        throw std::invalid_argument("listener_dispatch::request_stream requires http_server_callbacks::request_stream_");
    }
    // A QUIC connection ID names its owning worker in 16 bits.
    if (listener.http3_.has_value() && worker_count > http3_max_worker_count) {
        throw std::invalid_argument("HTTP/3 supports at most 65536 workers");
    }
#if !defined(_WIN32)
    // Worker i serves inherited socket i; listen() admitted one per service on Windows.
    if (const auto& inherited = listener.inherited_sockets_; inherited != nullptr && ((!inherited->tcp().empty() && inherited->tcp().size() != worker_count) || (!inherited->udp().empty() && inherited->udp().size() != worker_count))) {
        throw std::invalid_argument("inherited listener sockets must number one per worker");
    }
#endif
    auto validated = listener.clone();
    // One ticket key ring per TLS listener for this run, so TLS resumption
    // does not depend on which worker accepts the connection. Credentials
    // were loaded once by listen(); every worker installs them.
    if (auto* tls = std::get_if<http_server_listener_definition::tls>(&validated.transport_)) {
        tls->session_ticket_keys_ = std::make_shared<tls_session_ticket_key_ring>(key_origin);
    }
    // One QUIC secret per HTTP/3 service, shared by every worker so any
    // worker can tell which one owns a connection ID.
    if (validated.http3_.has_value()) {
        auto secret = std::make_shared<std::array<std::byte, 32>>();
        if (!fill_random_bytes(*secret)) {
            throw std::runtime_error("failed to generate the HTTP/3 connection ID secret");
        }
        validated.http3_->secret_ = std::move(secret);
    }
    return validated;
}

validated_http_server_configuration::validated_http_server_configuration(std::span<const http_server_listener_definition> listeners, http_server_options&& options) :
    listeners_(),
    options_(std::move(options)),
    // Every listener's key epochs start together, so all workers rotate them
    // at the same instants.
    tls_key_origin_(std::chrono::steady_clock::now()) {
    listeners_.reserve(listeners.size());
    for (const auto& listener : listeners) {
        listeners_.push_back(validate_run_listener(listener, {.worker_count_ = options_.worker_count_, .connection_ = static_cast<bool>(options_.connection_), .request_stream_ = static_cast<bool>(options_.request_stream_)}, tls_key_origin_));
    }
}

[[nodiscard]] validated_http_server_configuration validate_http_server_configuration(std::span<const http_server_listener_definition> listeners, http_server_options&& options) {
    return validated_http_server_configuration(listeners, std::move(options));
}

}  // namespace ruvia::detail

namespace ruvia {
namespace {

[[nodiscard]] bool has_tls_configuration(const tls_config& config) noexcept {
    const auto* fixed = std::get_if<tls_fixed_identities>(&config.identities_);
    const bool has_identities = fixed == nullptr || !fixed->primary_.empty() || !fixed->sni_.empty() || !fixed->local_addresses_.empty();
    return has_identities || config.client_certificates_.ca_file_.has_value() || config.client_certificates_.requirement_ != tls_client_certificate_requirement::optional;
}

// Validates listen_config::dispatch_ and tls_.alpn_. For a connection-dispatch
// listener, returns the ALPN offer its HTTPS service makes, in preference
// order, as an RFC 7301 §3.1 ProtocolNameList without its length prefix.
[[nodiscard]] std::optional<std::string> connection_dispatch_alpn(const listen_config& config) {
    const auto& protocols = config.tls_.alpn_;
    switch (config.dispatch_.value_or(listener_dispatch::routes)) {
        case listener_dispatch::routes:
        case listener_dispatch::request_stream:
            if (!protocols.empty()) {
                throw std::invalid_argument("tls_config::alpn_ requires listener_dispatch::connection");
            }
            return std::nullopt;
        case listener_dispatch::connection:
            break;
        default:
            throw std::invalid_argument("listener dispatch is invalid");
    }
    if (config.http3_.has_value()) {
        throw std::invalid_argument("listener_dispatch::connection serves no HTTP/3 port");
    }
    if (config.auto_https_redirect_) {
        throw std::invalid_argument("listener_dispatch::connection cannot redirect HTTP to HTTPS");
    }
    if (!config.https_.has_value() && !protocols.empty()) {
        throw std::invalid_argument("TLS config requires an HTTPS listen port");
    }
    if (protocols.empty()) {
        return std::string("\x02h2\x08http/1.1", 12);
    }
    std::string encoded;
    for (const auto& protocol : protocols) {
        if (protocol.empty() || protocol.size() > 255) {
            throw std::invalid_argument("ALPN protocol names must be 1 to 255 bytes");
        }
        encoded.push_back(static_cast<char>(protocol.size()));
        encoded.append(protocol);
    }
    return encoded;
}

[[nodiscard]] asio::ip::address validate_listen_config(const listen_config& config) {
    const auto address = detail::normalize_listen_address(config.address_.view());
    if (config.ipv6_only_ && !address.is_v6()) {
        throw std::invalid_argument("IPV6_V6ONLY requires an IPv6 listen address");
    }
    if (!config.http_.has_value() && !config.https_.has_value()) {
        throw std::invalid_argument("listen config must enable HTTP, HTTPS, or both");
    }
    detail::ensure_non_zero_optional_port(config.http_, "HTTP listen port must not be zero");
    detail::ensure_non_zero_optional_port(config.https_, "HTTPS listen port must not be zero");
    if (config.auto_https_redirect_ && (!config.http_.has_value() || !config.https_.has_value())) {
        throw std::invalid_argument("automatic HTTPS redirect requires both HTTP and HTTPS ports");
    }

    if (!config.https_.has_value() && has_tls_configuration(config.tls_)) {
        throw std::invalid_argument("TLS config requires an HTTPS listen port");
    }
    if (config.proxy_protocol_ && config.http3_) {
        throw std::invalid_argument("PROXY protocol is not supported on HTTP/3 listeners");
    }
    if (config.dispatch_ || config.tls_.alpn_.empty()) {
        (void)connection_dispatch_alpn(config);
    }
    if (config.https_) {
        detail::validate_http_server_tls(config.tls_);
    }
    if (config.http3_.has_value()) {
#if defined(RUVIA_ENABLE_HTTP3)
        detail::ensure_non_zero_optional_port(config.http3_, "HTTP/3 listen port must not be zero");
        if (!config.https_.has_value()) {
            throw std::invalid_argument("HTTP/3 requires an HTTPS listen port and its TLS config");
        }
        if (config.http3_alt_svc_max_age_.count() <= 0) {
            throw std::invalid_argument("HTTP/3 Alt-Svc max age must be greater than zero");
        }
#else
        throw std::invalid_argument("HTTP/3 listen port requires a build with RUVIA_ENABLE_HTTP3");
#endif
    }
    return address;
}

void append_listen_config(std::vector<detail::http_server_listener_definition>& replacement, const listen_config& config) {
    const auto address = validate_listen_config(config);
    const bool mixed = config.http_.has_value() && config.http_ == config.https_;
    const auto connection_alpn = connection_dispatch_alpn(config);
    std::optional<detail::http_server_listener_definition::http3_service> http3;
    if (config.http3_) {
        http3.emplace(detail::http_server_listener_definition::http3_service{.port_ = config.http3_->value(), .alt_svc_max_age_ = config.http3_alt_svc_max_age_, .early_data_ = config.http3_early_data_, .retry_ = config.http3_retry_, .secret_ = {}});
    }

    const auto ensure_unique_endpoint = [&](const asio::ip::tcp::endpoint& endpoint) {
        for (const auto& existing : replacement) {
            if (existing.endpoint_ == endpoint) {
                throw std::invalid_argument("duplicate listen endpoint");
            }
        }
    };
    // UDP endpoints are a separate namespace from the TCP ones above.
    const auto ensure_unique_http3_endpoint = [&](std::uint16_t port) {
        for (const auto& existing : replacement) {
            if (existing.http3_.has_value() && existing.http3_->port_ == port && existing.endpoint_.address() == address) {
                throw std::invalid_argument("duplicate HTTP/3 listen endpoint");
            }
        }
    };

    if (config.http_.has_value() && !mixed) {
        const auto endpoint = asio::ip::tcp::endpoint(address, config.http_->value());
        ensure_unique_endpoint(endpoint);
        if (config.auto_https_redirect_) {
            replacement.emplace_back(endpoint, detail::http_server_listener_definition::redirect_http_to_https{config.https_->value()});
        } else {
            replacement.emplace_back(endpoint);
            replacement.back().request_stream_ = config.dispatch_ == listener_dispatch::request_stream;
        }
        if (connection_alpn.has_value()) {
            replacement.back().connection_.emplace(std::string_view{});
        }
        replacement.back().ipv6_only_ = config.ipv6_only_;
        replacement.back().proxy_protocol_ = config.proxy_protocol_;
    }
    if (config.https_.has_value()) {
        const auto endpoint = asio::ip::tcp::endpoint(address, config.https_->value());
        ensure_unique_endpoint(endpoint);
        if (http3.has_value()) {
            ensure_unique_http3_endpoint(http3->port_);
        }
        // Credentials load once, here; the definition keeps no identity file
        // name, in-memory PEM or password.
        auto tls = detail::load_http_server_tls(config.tls_);
        if (mixed) {
            tls.tcp_mode_ = detail::http_server_listener_definition::tls_tcp_mode::detect_plain_or_tls;
            if (config.auto_https_redirect_) {
                tls.plaintext_redirect_.emplace(detail::http_server_listener_definition::redirect_http_to_https{config.https_->value()});
            }
        }
        replacement.emplace_back(endpoint, std::move(tls), std::move(http3));
        replacement.back().ipv6_only_ = config.ipv6_only_;
        replacement.back().proxy_protocol_ = config.proxy_protocol_;
        replacement.back().request_stream_ = config.dispatch_ == listener_dispatch::request_stream;
        if (connection_alpn.has_value()) {
            replacement.back().connection_.emplace(*connection_alpn);
        }
    }
}

class tls_secret_span_cleanser final {
public:
    explicit tls_secret_span_cleanser(std::span<listen_config> configs) noexcept :
        configs_(configs) {}

    ~tls_secret_span_cleanser() {
        for (auto& config : configs_) {
            detail::tls_secret_cleanser cleanser(config.tls_);
        }
    }

    tls_secret_span_cleanser(const tls_secret_span_cleanser&) = delete;
    tls_secret_span_cleanser& operator=(const tls_secret_span_cleanser&) = delete;

private:
    std::span<listen_config> configs_;
};

// Every listen_config::inherited_sockets_ handle of `configs`, in order.
template <typename visitor_type>
void visit_inherited_sockets(std::span<const listen_config> configs, const visitor_type& visit) {
    for (const auto& config : configs) {
        if (!config.inherited_sockets_.has_value()) {
            continue;
        }
        const auto& sockets = *config.inherited_sockets_;
        for (const auto* service : {&sockets.http_, &sockets.https_, &sockets.http3_}) {
            for (const auto socket : *service) {
                visit(socket);
            }
        }
    }
}

// A handle given twice would be served, and closed, twice.
void ensure_distinct_inherited_sockets(std::span<const listen_config> configs) {
    visit_inherited_sockets(configs, [configs](native_socket socket) {
        std::size_t occurrences = 0;
        visit_inherited_sockets(configs, [socket, &occurrences](native_socket other) {
            occurrences += other == socket ? 1 : 0;
        });
        if (occurrences != 1) {
            throw std::invalid_argument("a listener socket was handed over twice");
        }
    });
}

void validate_owned_inherited_sockets(std::span<const listen_config> configs) {
    ensure_distinct_inherited_sockets(configs);
    for (const auto& config : configs) {
        if (!config.inherited_sockets_) {
            continue;
        }
        const auto address = detail::normalize_listen_address(config.address_.view());
        const auto& sockets = *config.inherited_sockets_;
        if (config.http_ && config.http_ == config.https_ && !sockets.http_.empty()) {
            throw std::invalid_argument("a mixed HTTP/HTTPS listener inherits its single TCP socket group in https_, not http_");
        }
        const auto tcp = [&](const auto& handles, const auto& port) {
            if (!handles.empty() && !port) {
                throw std::invalid_argument("inherited TCP sockets require their service");
            }
            for (const auto socket : handles) {
                detail::adopt_inherited_tcp_socket(socket, {address, port->value()}, "inherited TCP socket does not serve its endpoint", config.ipv6_only_);
            }
        };
        tcp(sockets.http_, config.http_);
        tcp(sockets.https_, config.https_);
        if (!sockets.http3_.empty() && !config.http3_) {
            throw std::invalid_argument("inherited UDP sockets require HTTP/3");
        }
        for (const auto socket : sockets.http3_) {
            detail::adopt_inherited_udp_socket(socket, {address, config.http3_->value()}, "inherited UDP socket does not serve its endpoint", config.ipv6_only_);
        }
    }
}

[[nodiscard]] bool holds_socket(std::span<const native_socket> sockets, native_socket socket) noexcept {
    return std::ranges::find(sockets, socket) != sockets.end();
}

[[nodiscard]] bool holds_inherited_socket(const detail::http_server_listener_definition& definition, native_socket socket) noexcept {
    const auto& inherited = definition.inherited_sockets_;
    return inherited != nullptr && (holds_socket(inherited->tcp(), socket) || holds_socket(inherited->udp(), socket));
}

// Close each newly handed-over handle once, excluding any current owner.
void close_unowned_inherited_sockets(std::span<const listen_config> configs, detail::listener_socket_lookup owns_socket = {}) noexcept {
    std::size_t position = 0;
    visit_inherited_sockets(configs, [&](native_socket socket) {
        const auto current = position++;
        std::size_t earlier = 0;
        bool repeated = false;
        visit_inherited_sockets(configs, [&](native_socket other) {
            repeated = repeated || (earlier++ < current && other == socket);
        });
        if (!repeated && (!owns_socket || !owns_socket(socket))) {
            detail::close_native_socket(socket);
        }
    });
}

// Hands config.inherited_sockets_ to the definitions append_listen_config()
// built from it, once each socket proved to serve its service.
void adopt_inherited_sockets(std::span<detail::http_server_listener_definition> built, const listen_config& config) {
    if (!config.inherited_sockets_.has_value()) {
        return;
    }
    const auto& sockets = *config.inherited_sockets_;
    if (config.http_.has_value() && config.http_ == config.https_ && !sockets.http_.empty()) {
        throw std::invalid_argument("a mixed HTTP/HTTPS listener inherits its single TCP socket group in https_, not http_");
    }
    if ((!sockets.http_.empty() && !config.http_.has_value()) || (!sockets.https_.empty() && !config.https_.has_value()) || (!sockets.http3_.empty() && !config.http3_.has_value())) {
        throw std::invalid_argument("inherited listener sockets require their service's listen port");
    }
#if defined(_WIN32)
    // The acceptor thread owns one socket per service.
    for (const auto* service : {&sockets.http_, &sockets.https_, &sockets.http3_}) {
        if (service->size() > 1) {
            throw std::invalid_argument("Windows adopts one listener socket per service");
        }
    }
#endif
    for (auto& definition : built) {
        const bool https = std::holds_alternative<detail::http_server_listener_definition::tls>(definition.transport_);
        const std::span<const native_socket> tcp = https ? sockets.https_ : sockets.http_;
        const auto udp = definition.http3_.has_value() ? std::span<const native_socket>(sockets.http3_) : std::span<const native_socket>();
        if (tcp.empty() && udp.empty()) {
            continue;
        }
        for (const auto socket : tcp) {
            detail::adopt_inherited_tcp_socket(socket, definition.endpoint_, https ? "inherited HTTPS sockets must listen on the configured address and port" : "inherited HTTP sockets must listen on the configured address and port", config.ipv6_only_);
        }
        if (!udp.empty()) {
            const asio::ip::udp::endpoint endpoint(definition.endpoint_.address(), definition.http3_->port_);
            for (const auto socket : udp) {
                detail::adopt_inherited_udp_socket(socket, endpoint, "inherited HTTP/3 sockets must be UDP sockets bound to the configured address and port", config.ipv6_only_);
            }
        }
        definition.inherited_sockets_ = std::make_shared<detail::inherited_listener_sockets>(std::vector<native_socket>(tcp.begin(), tcp.end()), std::vector<native_socket>(udp.begin(), udp.end()));
    }
}

// The listener definitions `configs` describe, with their inherited sockets.
void append_listen_configs(std::vector<detail::http_server_listener_definition>& replacement, std::span<const listen_config> configs) {
    ensure_distinct_inherited_sockets(configs);
    std::size_t endpoint_count = 0;
    for (const auto& config : configs) {
        endpoint_count += config.http_.has_value() && config.http_ == config.https_ ? 1 : static_cast<std::size_t>(config.http_.has_value()) + static_cast<std::size_t>(config.https_.has_value());
    }
    replacement.reserve(replacement.size() + endpoint_count);
    for (const auto& config : configs) {
        const auto first = replacement.size();
        append_listen_config(replacement, config);
        adopt_inherited_sockets(std::span(replacement).subspan(first), config);
    }
}

}  // namespace

// add_listener() rejects an endpoint a running listener serves, as listen()
// rejects one its call names twice.
void detail::ensure_new_listener_endpoints(std::span<const http_server_listener_definition> existing, std::span<const http_server_listener_definition> added) {
    for (const auto& candidate : added) {
        for (const auto& listener : existing) {
            if (listener.endpoint_ == candidate.endpoint_) {
                throw std::invalid_argument("duplicate listen endpoint");
            }
            if (candidate.http3_.has_value() && listener.http3_.has_value() && listener.http3_->port_ == candidate.http3_->port_ && listener.endpoint_.address() == candidate.endpoint_.address()) {
                throw std::invalid_argument("duplicate HTTP/3 listen endpoint");
            }
        }
    }
}

void detail::ensure_distinct_listen_endpoints(const owned_listen_configs& existing, const owned_listen_configs& added) {
    for (const auto& candidate : added.configs_) {
        const auto candidate_addr = detail::normalize_listen_address(candidate.address_.view());
        for (const auto& current : existing.configs_) {
            const auto current_addr = detail::normalize_listen_address(current.address_.view());
            if (candidate_addr != current_addr) {
                continue;
            }
            const std::array candidate_ports{candidate.http_, candidate.https_};
            const std::array current_ports{current.http_, current.https_};
            for (std::size_t ci = 0; ci != candidate_ports.size(); ++ci) {
                if (!candidate_ports[ci] || (ci == 1 && candidate_ports[ci] == candidate.http_)) {
                    continue;
                }
                for (std::size_t ei = 0; ei != current_ports.size(); ++ei) {
                    if (!current_ports[ei] || (ei == 1 && current_ports[ei] == current.http_)) {
                        continue;
                    }
                    if (*candidate_ports[ci] == *current_ports[ei]) {
                        throw std::invalid_argument("duplicate listen endpoint");
                    }
                }
            }
            if (candidate.http3_ && current.http3_ && *candidate.http3_ == *current.http3_) {
                throw std::invalid_argument("duplicate HTTP/3 listen endpoint");
            }
        }
    }
}

void detail::ensure_distinct_listen_endpoints(const http_server_listener_definition& existing, const owned_listen_configs& added) {
    for (const auto& candidate : added.configs_) {
        const auto candidate_addr = detail::normalize_listen_address(candidate.address_.view());
        if (candidate_addr != existing.endpoint_.address()) {
            continue;
        }
        const std::array candidate_ports{candidate.http_, candidate.https_};
        for (std::size_t ci = 0; ci != candidate_ports.size(); ++ci) {
            if (!candidate_ports[ci] || (ci == 1 && candidate_ports[ci] == candidate.http_)) {
                continue;
            }
            if (candidate_ports[ci]->value() == existing.endpoint_.port()) {
                throw std::invalid_argument("duplicate listen endpoint");
            }
        }
        if (candidate.http3_ && existing.http3_ && candidate.http3_->value() == existing.http3_->port_) {
            throw std::invalid_argument("duplicate HTTP/3 listen endpoint");
        }
    }
}

std::vector<detail::http_server_listener_definition> detail::load_server_listeners(std::span<listen_config> configs) {
    const tls_secret_span_cleanser secret_cleanser(configs);
    std::vector<http_server_listener_definition> listeners;
    try {
        if (configs.empty()) {
            throw std::invalid_argument("listen config list must not be empty");
        }
        append_listen_configs(listeners, configs);
    } catch (...) {
        const auto owns_socket = [&listeners](native_socket socket) noexcept {
            return std::ranges::any_of(listeners, [socket](const auto& definition) {
                return holds_inherited_socket(definition, socket);
            });
        };
        close_unowned_inherited_sockets(configs, owns_socket);
        throw;
    }
    return listeners;
}

std::size_t detail::owned_listen_configs::count_inherited_sockets(listen_config_source source) noexcept {
    const auto* const movable = std::get_if<std::reference_wrapper<listen_config>>(&source);
    const auto configs = movable != nullptr ? std::span<const listen_config>(&movable->get(), 1) : std::get<std::span<const listen_config>>(source);
    std::size_t count = 0;
    visit_inherited_sockets(configs, [&count](native_socket) noexcept {
        ++count;
    });
    return count;
}

bool detail::owned_listen_configs::scan_inherited_sockets(listen_config_source source, listener_socket_lookup owns_socket, std::vector<native_socket>& unowned) noexcept {
    const auto* const movable = std::get_if<std::reference_wrapper<listen_config>>(&source);
    const auto configs = movable != nullptr ? std::span<const listen_config>(&movable->get(), 1) : std::get<std::span<const listen_config>>(source);
    bool repeated = false;
    visit_inherited_sockets(configs, [&](native_socket socket) noexcept {
        if (owns_socket && owns_socket(socket)) {
            repeated = true;
        } else {
            unowned.push_back(socket);
        }
    });
    return repeated;
}

void detail::owned_listen_configs::discard_rejected_source(listen_config_source source, std::span<const native_socket> unowned) noexcept {
    const auto* const movable = std::get_if<std::reference_wrapper<listen_config>>(&source);
    const tls_secret_span_cleanser input_secrets(movable != nullptr ? std::span<listen_config>(&movable->get(), 1) : std::span<listen_config>{});
    for (std::size_t index = 0; index < unowned.size(); ++index) {
        const auto socket = unowned[index];
        bool duplicate = false;
        for (std::size_t earlier = 0; earlier < index; ++earlier) {
            if (unowned[earlier] == socket) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            detail::close_native_socket(socket);
        }
    }
}

void detail::owned_listen_configs::acquire_unowned(listen_config_source source) {
    const auto* const movable = std::get_if<std::reference_wrapper<listen_config>>(&source);
    const auto configs = movable != nullptr ? std::span<const listen_config>(&movable->get(), 1) : std::get<std::span<const listen_config>>(source);
    const tls_secret_span_cleanser input_secrets(movable != nullptr ? std::span<listen_config>(&movable->get(), 1) : std::span<listen_config>{});
    try {
        configs_.reserve(configs.size());
        if (movable != nullptr) {
            configs_.push_back(std::move(movable->get()));
        } else {
            for (const auto& config : configs) {
                configs_.push_back(config);
            }
        }
    } catch (...) {
        close_unowned_inherited_sockets(configs);
        throw;
    }
    inherited_owned_ = true;
    own_addresses();
    validate_owned_inherited_sockets(configs_);
}

bool detail::owned_listen_configs::has_matching_socket(listener_socket_lookup owns_socket) const noexcept {
    if (!inherited_owned_ || !owns_socket) {
        return false;
    }
    bool repeated = false;
    visit_inherited_sockets(configs_, [&](native_socket socket) noexcept {
        repeated = repeated || owns_socket(socket);
    });
    return repeated;
}

void detail::owned_listen_configs::disown_matching_sockets(listener_socket_lookup owns_socket) noexcept {
    if (!inherited_owned_ || !owns_socket) {
        return;
    }
    for (auto& config : configs_) {
        if (!config.inherited_sockets_.has_value()) {
            continue;
        }
        auto& sockets = *config.inherited_sockets_;
        for (auto* service : {&sockets.http_, &sockets.https_, &sockets.http3_}) {
            for (auto& socket : *service) {
                if (owns_socket(socket)) {
                    socket = invalid_native_socket;
                }
            }
        }
    }
}

bool detail::owned_listen_configs::owns_socket(native_socket socket) const noexcept {
    return inherited_owned_ && std::ranges::any_of(configs_, [socket](const auto& config) {
        if (!config.inherited_sockets_) {
            return false;
        }
        const auto& sockets = *config.inherited_sockets_;
        return holds_socket(sockets.http_, socket) || holds_socket(sockets.https_, socket) || holds_socket(sockets.http3_, socket);
    });
}

bool detail::owns_stopped_app_listener_socket(const app_state& state, native_socket socket) noexcept {
    if (state.lifecycle_.active()) {
        return false;
    }
    return std::ranges::any_of(state.staged_listeners_, [socket](const auto& input) {
        return input->owns_socket(socket);
    }) ||
        std::ranges::any_of(state.listeners_, [socket](const auto& definition) {
        return holds_inherited_socket(*definition, socket);
    });
}

void detail::owned_listen_configs::own_addresses() {
    addresses_.reserve(configs_.size());
    for (auto& config : configs_) {
        addresses_.emplace_back(config.address_.view());
        config.address_ = addresses_.back();
    }
    std::vector<asio::ip::tcp::endpoint> tcp;
    std::vector<asio::ip::udp::endpoint> udp;
    tcp.reserve(configs_.size() * 2);
    udp.reserve(configs_.size());
    for (const auto& config : configs_) {
        const auto address = validate_listen_config(config);
        const std::array ports{config.http_, config.https_};
        for (std::size_t index = 0; index != ports.size(); ++index) {
            const auto port = ports[index];
            if (!port || (index == 1 && port == config.http_)) {
                continue;
            }
            const asio::ip::tcp::endpoint endpoint(address, port->value());
            if (std::ranges::find(tcp, endpoint) != tcp.end()) {
                throw std::invalid_argument("duplicate listen endpoint");
            }
            tcp.push_back(endpoint);
        }
        if (config.http3_) {
            const asio::ip::udp::endpoint endpoint(address, config.http3_->value());
            if (std::ranges::find(udp, endpoint) != udp.end()) {
                throw std::invalid_argument("duplicate HTTP/3 listen endpoint");
            }
            udp.push_back(endpoint);
        }
    }
}

detail::owned_listen_configs::~owned_listen_configs() {
    const tls_secret_span_cleanser secrets(configs_);
    if (inherited_owned_) {
        close_unowned_inherited_sockets(configs_);
    }
}

std::vector<detail::http_server_listener_definition> detail::owned_listen_configs::load() {
    inherited_owned_ = false;
    return load_server_listeners(configs_);
}

bool detail::owned_listen_configs::needs_tls_preparation() const noexcept {
    return std::ranges::any_of(configs_, [](const auto& config) {
        return config.https_.has_value();
    });
}

namespace {

void normalize_application_listen_configs(detail::owned_listen_configs& owned) {
    for (auto& config : owned.configs_) {
        if (!config.dispatch_) {
            config.dispatch_ = listener_dispatch::routes;
            (void)connection_dispatch_alpn(config);
        }
    }
    if (owned.configs_.empty()) {
        throw std::invalid_argument("listen config list must not be empty");
    }
}

application& stage_application_listeners(application& app_value, detail::app_state& state, detail::listen_config_source source, detail::listener_stage operation) {
    std::vector<native_socket> unowned_sockets;
    unowned_sockets.reserve(detail::owned_listen_configs::count_inherited_sockets(source));
    bool running = false;
    bool repeated = false;
    {
        std::lock_guard lock(state.mutex_);
        const auto owns_socket = [&state](native_socket socket) noexcept {
            return detail::owns_stopped_app_listener_socket(state, socket);
        };
        running = state.lifecycle_.active();
        repeated = detail::owned_listen_configs::scan_inherited_sockets(source, owns_socket, unowned_sockets);
    }
    if (running) {
        detail::owned_listen_configs::discard_rejected_source(source, unowned_sockets);
        throw std::logic_error("cannot change listeners while app is running");
    }
    if (repeated) {
        detail::owned_listen_configs::discard_rejected_source(source, unowned_sockets);
        throw std::invalid_argument("a listener socket was handed over twice");
    }

    auto prepared = std::make_unique<detail::owned_listen_configs>();
    prepared->acquire_unowned(source);
    normalize_application_listen_configs(*prepared);

    std::vector<std::unique_ptr<detail::owned_listen_configs>> retired_staged;
    std::vector<std::unique_ptr<detail::http_server_listener_definition>> retired_loaded;
    if (operation == detail::listener_stage::replace) {
        retired_staged.reserve(1U);
    }
    for (;;) {
        std::size_t needed_staged = 0;
        bool committed = false;
        {
            std::lock_guard lock(state.mutex_);
            const auto owns_socket = [&state](native_socket socket) noexcept {
                return detail::owns_stopped_app_listener_socket(state, socket);
            };
            if (state.lifecycle_.active()) {
                prepared->disown_matching_sockets(owns_socket);
                throw std::logic_error("cannot change listeners while app is running");
            }
            if (prepared->has_matching_socket(owns_socket)) {
                prepared->disown_matching_sockets(owns_socket);
                throw std::invalid_argument("a listener socket was handed over twice");
            }
            if (operation == detail::listener_stage::append) {
                for (const auto& loaded : state.listeners_) {
                    detail::ensure_distinct_listen_endpoints(*loaded, *prepared);
                }
                for (const auto& staged : state.staged_listeners_) {
                    detail::ensure_distinct_listen_endpoints(*staged, *prepared);
                }
                if (state.staged_listeners_.size() == state.staged_listeners_.capacity()) {
                    needed_staged = (std::max)(state.staged_listeners_.capacity() * 2U, std::size_t{4});
                } else {
                    state.staged_listeners_.push_back(std::move(prepared));
                    committed = true;
                }
            } else {
                retired_staged.push_back(std::move(prepared));
                retired_staged.swap(state.staged_listeners_);
                retired_loaded.swap(state.listeners_);
                committed = true;
            }
        }
        if (committed) {
            return app_value;
        }
        std::vector<std::unique_ptr<detail::owned_listen_configs>> grown_staged;
        grown_staged.reserve(needed_staged);
        std::vector<std::unique_ptr<detail::owned_listen_configs>> retired_growth;
        {
            std::lock_guard lock(state.mutex_);
            detail::ensure_app_not_running(state.lifecycle_.active(), "cannot change listeners while app is running");
            if (state.staged_listeners_.capacity() < grown_staged.capacity()) {
                for (auto& existing : state.staged_listeners_) {
                    grown_staged.push_back(std::move(existing));
                }
                retired_growth.swap(state.staged_listeners_);
                state.staged_listeners_.swap(grown_staged);
            }
        }
    }
}

}  // namespace

application& application::append_listener(listen_config config) & {
    return stage_application_listeners(*this, *state_, std::ref(config), detail::listener_stage::append);
}

application& application::set_listeners(argument_list<listen_config> configs) & {
    return stage_application_listeners(*this, *state_, configs.span(), detail::listener_stage::replace);
}

application& application::clear_listeners() & {
    std::vector<std::unique_ptr<detail::owned_listen_configs>> retired_staged;
    std::vector<std::unique_ptr<detail::http_server_listener_definition>> retired_loaded;
    return detail::mutate_stopped_app(*this, *state_, "cannot change listeners while app is running", [&](detail::app_state& state_value) {
        retired_staged.swap(state_value.staged_listeners_);
        retired_loaded.swap(state_value.listeners_);
    });
}

prepared_listener::prepared_listener(std::shared_ptr<detail::prepared_listener_state> state) noexcept :
    state_(std::move(state)) {}
prepared_listener::prepared_listener(prepared_listener&&) noexcept = default;
prepared_listener& prepared_listener::operator=(prepared_listener&& other) noexcept {
    if (this != &other) {
        auto retired = std::exchange(state_, std::move(other.state_));
        if (retired) {
            retired->decide(false);
        }
    }
    return *this;
}
prepared_listener::~prepared_listener() {
    if (auto retired = std::exchange(state_, {})) {
        retired->decide(false);
    }
}
task<void> prepared_listener::activate() && {
    return detail::prepared_listener_access::finish(std::move(*this), true);
}
task<void> prepared_listener::cancel() && {
    return detail::prepared_listener_access::finish(std::move(*this), false);
}
bool prepared_listener::valid() const noexcept {
    return state_ != nullptr;
}

}  // namespace ruvia
