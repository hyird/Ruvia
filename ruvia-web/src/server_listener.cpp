#include "server_listener.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <memory>
#include <mutex>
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

#include <asio/bind_executor.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <openssl/crypto.h>

#include "app_state.h"
#include "locked_vector_ops.h"
#include "runtime_control.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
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

class prepared_listener_state final {
public:
    explicit prepared_listener_state(worker_ref caller) :
        caller_(std::move(caller)),
        ready_(caller_),
        finished_(caller_),
        ready_receipt_(ready_.make_receipt()),
        finished_receipt_(finished_.make_receipt()) {}
    ~prepared_listener_state() {
        if (decision_ == false) {
            (void)finished_.failure();
        }
    }

    void decide(bool activate) noexcept {
        std::coroutine_handle<> continuation;
        {
            std::lock_guard lock(mutex_);
            if (decision_) {
                return;
            }
            decision_ = activate;
            continuation = std::exchange(continuation_, {});
        }
        if (continuation) {
            caller_.defer_resume(continuation);
        }
    }
    struct decision_wait final {
        prepared_listener_state& state_;
        bool await_ready() const noexcept {
            return false;
        }
        bool await_suspend(std::coroutine_handle<> continuation) noexcept {
            std::lock_guard lock(state_.mutex_);
            if (state_.decision_) {
                return false;
            }
            state_.continuation_ = continuation;
            return true;
        }
        void await_resume() const noexcept {}
        void operator&() const = delete;
    };
    task<void> checkpoint(stop_token stopping) {
        auto registration = stopping.register_callback([this]() noexcept {
            decide(false);
        });
        if (stopping.stop_requested()) {
            throw std::logic_error("prepared listener host is stopping");
        }
        ready_receipt_->complete();
        ready_receipt_.reset();
        co_await decision_wait{*this};
        std::lock_guard lock(mutex_);
        if (!*decision_) {
            throw std::logic_error("prepared listener was cancelled or its host stopped");
        }
    }
    void complete(std::exception_ptr failure) noexcept {
        if (ready_receipt_) {
            ready_receipt_->complete(failure);
            ready_receipt_.reset();
        }
        finished_receipt_->complete(std::move(failure));
        finished_receipt_.reset();
    }
    worker_ref caller_;
    runtime_control_completion ready_;
    runtime_control_completion finished_;

private:
    std::optional<runtime_control_completion::receipt> ready_receipt_;
    std::optional<runtime_control_completion::receipt> finished_receipt_;
    std::mutex mutex_;
    std::optional<bool> decision_;
    std::coroutine_handle<> continuation_;
};

task<void> prepared_listener_access::add(task<prepared_listener> preparation) {
    auto prepared = co_await std::move(preparation);
    co_await std::move(prepared).activate();
}

std::shared_ptr<prepared_listener_state> prepared_listener_access::make(worker_ref caller) {
    return std::make_shared<prepared_listener_state>(std::move(caller));
}

task<prepared_listener> prepared_listener_access::launch(std::shared_ptr<prepared_listener_state> state, task<void> operation) {
    if (!state->caller_.is_current() || !state->caller_.accepting()) {
        throw std::logic_error("listener preparation must run on its live caller worker");
    }
    async_start(std::move(operation), asio::bind_executor(asio_executor(state->caller_), [state](std::exception_ptr failure) {
        state->complete(std::move(failure));
    }));
    co_await state->ready_.wait();
    if (auto failure = state->ready_.failure()) {
        co_await state->finished_.wait();
        (void)state->finished_.failure();
        std::rethrow_exception(failure);
    }
    co_return prepared_listener(std::move(state));
}

task<void> prepared_listener_access::checkpoint(prepared_listener_state& state, stop_token stopping) {
    return state.checkpoint(std::move(stopping));
}

task<void> prepared_listener_access::finish(prepared_listener owner, bool activate) {
    const auto state = owner.state_;
    if (!state || !state->caller_.is_current()) {
        throw std::logic_error("prepared listener control must run on its preparation worker");
    }
    state->decide(activate);
    co_await state->finished_.wait();
    const auto failure = state->finished_.failure();
    owner.state_.reset();
    if (activate && failure) {
        std::rethrow_exception(failure);
    }
}

asio::ip::address normalize_listen_address(std::string_view address) {
    if (address.empty()) {
        throw std::invalid_argument("listen address must not be empty");
    }
    const auto normalized = ruvia::try_parse_asio_ip_address(address);
    if (!normalized) {
        throw std::invalid_argument("listen address must be a numeric IP address");
    }
    return *normalized;
}

asio::ip::tcp::endpoint listener_target(const listener_endpoint& endpoint) {
    const auto address = normalize_listen_address(endpoint.address_.view());
    if (endpoint.port_.value() == 0) {
        throw std::invalid_argument("listener endpoint requires a nonzero port");
    }
    return {address, endpoint.port_.value()};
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

void append_listen_config(std::vector<detail::http_server_listener_definition>& replacement, const listen_config& config, const detail::listener_endpoints& endpoints) {
    const auto& address = endpoints.address_;
    const bool mixed = config.http_.has_value() && endpoints.tcp_[0] == 0;
    const auto connection_alpn = connection_dispatch_alpn(config);
    std::optional<detail::http_server_listener_definition::http3_service> http3;
    if (config.http3_) {
        http3.emplace(detail::http_server_listener_definition::http3_service{.port_ = config.http3_->value(), .alt_svc_max_age_ = config.http3_alt_svc_max_age_, .early_data_ = config.http3_early_data_, .retry_ = config.http3_retry_, .secret_ = {}});
    }

    if (endpoints.tcp_[0] != 0) {
        const auto endpoint = asio::ip::tcp::endpoint(address, endpoints.tcp_[0]);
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
    if (endpoints.tcp_[1] != 0) {
        const auto endpoint = asio::ip::tcp::endpoint(address, endpoints.tcp_[1]);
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

void cleanse_secret(std::string& secret) noexcept {
    OPENSSL_cleanse(secret.data(), secret.size());
    secret.clear();
}

void cleanse_identity(tls_identity_config& identity) noexcept {
    cleanse_secret(identity.private_key_password_);
    cleanse_secret(identity.private_key_pem_);
    cleanse_secret(identity.certificate_chain_pem_);
}

// Owned TLS configuration retains passwords and PEM only until preparation
// completes, fails, or the staged configuration is replaced or destroyed.
class tls_secret_cleanser final {
public:
    explicit tls_secret_cleanser(tls_config& config) noexcept :
        config_(config) {}
    // Only fixed identities carry secrets; a library cleanses its own copies.
    ~tls_secret_cleanser() {
        auto* const fixed = std::get_if<tls_fixed_identities>(&config_.identities_);
        if (fixed == nullptr) {
            return;
        }
        cleanse_identity(fixed->primary_);
        for (auto& sni : fixed->sni_) {
            cleanse_identity(sni.identity_);
        }
        for (auto& local : fixed->local_addresses_) {
            cleanse_identity(local.identity_);
        }
    }

    tls_secret_cleanser(const tls_secret_cleanser&) = delete;
    tls_secret_cleanser& operator=(const tls_secret_cleanser&) = delete;
    tls_secret_cleanser(tls_secret_cleanser&&) = delete;
    tls_secret_cleanser& operator=(tls_secret_cleanser&&) = delete;

private:
    tls_config& config_;
};

class tls_secret_span_cleanser final {
public:
    explicit tls_secret_span_cleanser(std::span<listen_config> configs) noexcept :
        configs_(configs) {}

    ~tls_secret_span_cleanser() {
        for (auto& config : configs_) {
            const tls_secret_cleanser cleanser(config.tls_);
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

void validate_owned_inherited_sockets(std::span<const listen_config> configs, std::span<const detail::listener_endpoints> endpoints) {
    ensure_distinct_inherited_sockets(configs);
    for (std::size_t i = 0; i < configs.size(); ++i) {
        const auto& config = configs[i];
        if (!config.inherited_sockets_) {
            continue;
        }
        const auto& address = endpoints[i].address_;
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

detail::listener_endpoints endpoints_of(const detail::http_server_listener_definition& listener) {
    return {listener.endpoint_.address(), {listener.endpoint_.port(), 0}, listener.http3_ ? listener.http3_->port_ : std::uint16_t{0}};
}

}  // namespace

detail::owned_tls_config::~owned_tls_config() {
    const tls_secret_cleanser cleanser(config_);
}

void detail::check_listener_endpoint_conflict(const listener_endpoints& existing, const listener_endpoints& candidate) {
    if (existing.address_ != candidate.address_) {
        return;
    }
    for (const auto port : candidate.tcp_) {
        if (port != 0 && std::ranges::find(existing.tcp_, port) != existing.tcp_.end()) {
            throw std::invalid_argument("duplicate listen endpoint");
        }
    }
    if (candidate.udp_ != 0 && candidate.udp_ == existing.udp_) {
        throw std::invalid_argument("duplicate HTTP/3 listen endpoint");
    }
}

void detail::check_listener_endpoint_conflict(const http_server_listener_definition& existing, std::span<const http_server_listener_definition> added) {
    const auto current = endpoints_of(existing);
    for (const auto& candidate : added) {
        check_listener_endpoint_conflict(current, endpoints_of(candidate));
    }
}

void detail::check_listener_endpoint_conflict(std::span<const http_server_listener_definition> existing, const http_server_listener_definition& candidate) {
    const auto candidate_endpoints = endpoints_of(candidate);
    for (const auto& listener : existing) {
        check_listener_endpoint_conflict(endpoints_of(listener), candidate_endpoints);
    }
}

void detail::check_listener_endpoint_conflict(std::span<const http_server_listener_definition> existing, std::span<const http_server_listener_definition> added) {
    for (const auto& candidate : added) {
        check_listener_endpoint_conflict(existing, candidate);
    }
}

void detail::check_listener_endpoint_conflict(std::span<const std::unique_ptr<http_server_listener_definition>> existing, std::span<const http_server_listener_definition> added) {
    for (const auto& listener : existing) {
        check_listener_endpoint_conflict(*listener, added);
    }
}

void detail::check_listener_endpoint_conflict(std::span<const std::unique_ptr<http_server_listener_definition>> existing, const owned_listen_configs& added) {
    for (const auto& listener : existing) {
        const auto current = endpoints_of(*listener);
        for (const auto& candidate : added.endpoints()) {
            check_listener_endpoint_conflict(current, candidate);
        }
    }
}

void detail::check_listener_endpoint_conflict(std::span<const std::unique_ptr<owned_listen_configs>> existing, const owned_listen_configs& added) {
    for (const auto& entry : existing) {
        for (const auto& current : entry->endpoints()) {
            for (const auto& candidate : added.endpoints()) {
                check_listener_endpoint_conflict(current, candidate);
            }
        }
    }
}

std::vector<detail::http_server_listener_definition> detail::owned_listen_configs::load() {
    inherited_owned_ = false;
    const tls_secret_span_cleanser secret_cleanser(configs_);
    std::vector<http_server_listener_definition> listeners;
    try {
        if (configs_.empty()) {
            throw std::invalid_argument("listen config list must not be empty");
        }
        std::size_t count = 0;
        for (const auto& endpoints : endpoints_) {
            count += endpoints.tcp_[0] && endpoints.tcp_[1] ? 2U : 1U;
        }
        listeners.reserve(count);
        for (std::size_t i = 0; i < configs_.size(); ++i) {
            const auto first = listeners.size();
            append_listen_config(listeners, configs_[i], endpoints_[i]);
            adopt_inherited_sockets(std::span(listeners).subspan(first), configs_[i]);
        }
    } catch (...) {
        const auto owns_socket = [&listeners](native_socket socket) noexcept {
            return std::ranges::any_of(listeners, [socket](const auto& definition) {
                return holds_inherited_socket(definition, socket);
            });
        };
        close_unowned_inherited_sockets(configs_, owns_socket);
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
    endpoints_.reserve(configs_.size());
    const auto port = [](const std::optional<port_number>& value) {
        return value ? value->value() : std::uint16_t{0};
    };
    for (auto& config : configs_) {
        const listener_endpoints endpoints{
            validate_listen_config(config),
            {config.http_ == config.https_ ? std::uint16_t{0} : port(config.http_), port(config.https_)},
            port(config.http3_),
        };
        config.address_ = borrowed_text{};
        for (const auto& existing : endpoints_) {
            check_listener_endpoint_conflict(existing, endpoints);
        }
        endpoints_.push_back(endpoints);
    }
    validate_owned_inherited_sockets(configs_, endpoints_);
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

detail::owned_listen_configs::~owned_listen_configs() {
    const tls_secret_span_cleanser secrets(configs_);
    if (inherited_owned_) {
        close_unowned_inherited_sockets(configs_);
    }
}

bool detail::owned_listen_configs::needs_tls_preparation() const noexcept {
    return std::ranges::any_of(configs_, [](const auto& config) {
        return config.https_.has_value();
    });
}

void detail::owned_listen_configs::resolve_application_dispatch() {
    for (auto& config : configs_) {
        if (!config.dispatch_) {
            config.dispatch_ = listener_dispatch::routes;
            (void)connection_dispatch_alpn(config);
        }
    }
}

detail::owned_listen_configs detail::own_listener_configs(std::mutex& mutex, listen_config_source source, listener_socket_lookup owns_socket, bool resolve_application_dispatch) {
    std::vector<native_socket> unowned_sockets;
    unowned_sockets.reserve(owned_listen_configs::count_inherited_sockets(source));
    bool repeated = false;
    {
        std::lock_guard lock(mutex);
        repeated = owned_listen_configs::scan_inherited_sockets(source, owns_socket, unowned_sockets);
    }
    if (repeated) {
        owned_listen_configs::discard_rejected_source(source, unowned_sockets);
        throw std::invalid_argument("a listener socket was handed over twice");
    }
    owned_listen_configs input;
    input.acquire_unowned(source);
    if (resolve_application_dispatch) {
        input.resolve_application_dispatch();
    }
    return input;
}

void detail::stage_listeners(listener_staging_target target, listen_config_source source, listener_stage operation) {
    std::vector<native_socket> unowned_sockets;
    unowned_sockets.reserve(owned_listen_configs::count_inherited_sockets(source));
    const char* rejection = nullptr;
    bool repeated = false;
    {
        std::lock_guard lock(target.mutex_);
        rejection = target.check_stageable_();
        repeated = owned_listen_configs::scan_inherited_sockets(source, target.owns_socket_, unowned_sockets);
    }
    if (rejection != nullptr) {
        owned_listen_configs::discard_rejected_source(source, unowned_sockets);
        throw std::logic_error(rejection);
    }
    if (repeated) {
        owned_listen_configs::discard_rejected_source(source, unowned_sockets);
        throw std::invalid_argument("a listener socket was handed over twice");
    }

    auto prepared = std::make_unique<owned_listen_configs>();
    prepared->acquire_unowned(source);
    if (target.resolve_application_dispatch_) {
        prepared->resolve_application_dispatch();
    }
    if (prepared->configs_.empty()) {
        throw std::invalid_argument("listen config list must not be empty");
    }

    std::vector<std::unique_ptr<owned_listen_configs>> retired_staged;
    std::vector<std::unique_ptr<http_server_listener_definition>> retired_loaded;
    if (operation == listener_stage::replace) {
        retired_staged.reserve(1U);
    }
    with_locked_vector_capacity(
        target.mutex_, target.staged_,
        [&]() -> std::size_t {
        if (const char* commit_rejection = target.check_stageable_()) {
            prepared->disown_matching_sockets(target.owns_socket_);
            throw std::logic_error(commit_rejection);
        }
        if (prepared->has_matching_socket(target.owns_socket_)) {
            prepared->disown_matching_sockets(target.owns_socket_);
            throw std::invalid_argument("a listener socket was handed over twice");
        }
        if (operation == listener_stage::append) {
            if (target.loaded_ != nullptr) {
                check_listener_endpoint_conflict(*target.loaded_, *prepared);
            }
            check_listener_endpoint_conflict(target.staged_, *prepared);
            if (target.staged_.size() == target.staged_.capacity()) {
                return locked_vector_growth_capacity(target.staged_.capacity());
            }
            target.staged_.push_back(std::move(prepared));
            return 0;
        }
        retired_staged.push_back(std::move(prepared));
        retired_staged.swap(target.staged_);
        if (target.loaded_ != nullptr) {
            retired_loaded.swap(*target.loaded_);
        }
        return 0;
    },
        [&target]() noexcept {
        return target.check_stageable_() == nullptr;
    });
}

namespace {

application& stage_application_listeners(application& app_value, detail::app_state& state, detail::listen_config_source source, detail::listener_stage operation) {
    const auto owns_socket = [&state](native_socket socket) noexcept {
        return detail::owns_stopped_app_listener_socket(state, socket);
    };
    const auto check_stageable = [&state]() noexcept -> const char* {
        return state.lifecycle_.active() ? "cannot change listeners while app is running" : nullptr;
    };
    detail::stage_listeners(
        detail::listener_staging_target{
            .mutex_ = state.mutex_,
            .staged_ = state.staged_listeners_,
            .loaded_ = &state.listeners_,
            .owns_socket_ = owns_socket,
            .check_stageable_ = check_stageable,
            .resolve_application_dispatch_ = true,
        },
        source, operation);
    return app_value;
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
