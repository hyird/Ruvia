#include "server/listener/server_listener.h"

#include <algorithm>
#include <array>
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
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/bind_executor.hpp>
#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <openssl/crypto.h>

#include "host/app_state.h"
#include "host/config_validation.h"
#include "host/locked_vector_ops.h"
#include "host/runtime_control.h"
#include "routing/route_table.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/async_semaphore.h"
#include "ruvia/crypto.h"
#include "ruvia/http_server.h"
#include "ruvia/tls_config.h"
#include "server/listener/server_listener_backend.h"
#include "server/server_options.h"
#include "transport/tls/tls.h"
#include "transport/tls/tls_server.h"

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
    result_value.ktls_ = source_value.ktls_;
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

}  // namespace

http_server_listener_definition http_server_listener_definition::clone() const {
    http_server_listener_definition result_value(endpoint_, clone_transport(transport_), http3_);
    result_value.connection_ = connection_;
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
    connection_(definition.connection_),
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

task<async_semaphore::permit> listener_control::acquire(worker_ref caller) const& {
    auto permit = co_await gate_.acquire(caller, {.stop_token_ = stopping_.token()});
    if (!permit.has_value() || !caller.accepting() || stopping_.stop_requested()) {
        throw std::logic_error("listener control is stopping");
    }
    co_return std::move(permit).take_value();
}

class prepared_listener_state final {
public:
    worker_shutdown_registration shutdown_registration_;

    void worker_stopping() noexcept {
        decide(false);
    }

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
        if (!caller_.accepting() || stopping.stop_requested()) {
            throw std::logic_error("listener preparation is stopping");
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
    if (!state->caller_.is_current() || !state->caller_.register_shutdown(state, &prepared_listener_state::shutdown_registration_)) {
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

void validate_run_listener(http_server_listener_definition& listener, listener_validation_options options, std::chrono::steady_clock::time_point key_origin) {
    const auto worker_count = options.worker_count_;
    if (listener.connection_ && !options.connection_) {
        throw std::invalid_argument("connection_service requires http_server_callbacks::connection_");
    }
    if (listener.request_stream_ && !options.request_stream_) {
        throw std::invalid_argument("http_dispatch::request_stream requires http_server_callbacks::request_stream_");
    }
    // A QUIC connection ID names its owning worker in 16 bits.
    if (listener.http3_.has_value() && worker_count > http3_max_worker_count) {
        throw std::invalid_argument("HTTP/3 supports at most 65536 workers");
    }
#if !defined(_WIN32)
    // Worker i serves inherited socket i; staging admitted one per service on Windows.
    if (const auto& inherited = listener.inherited_sockets_; inherited != nullptr && ((!inherited->tcp().empty() && inherited->tcp().size() != worker_count) || (!inherited->udp().empty() && inherited->udp().size() != worker_count))) {
        throw std::invalid_argument("inherited listener sockets must number one per worker");
    }
#endif
#if defined(__APPLE__)
    // Darwin's SO_REUSEPORT directs all TCP connections to the last binder.
    // Each worker claims a descriptor for the same accept queue instead.
    if (worker_count > 1 && !listener.inherited_sockets_) {
        listener.inherited_sockets_ = std::make_shared<inherited_listener_sockets>(std::vector<native_socket>{}, std::vector<native_socket>{});
    }
#endif
    // One ticket key ring per TLS listener for this run, so TLS resumption
    // does not depend on which worker accepts the connection. Credentials
    // were loaded once at binding; every worker installs them.
    if (auto* tls = std::get_if<http_server_listener_definition::tls>(&listener.transport_)) {
        tls->session_ticket_keys_ = std::make_shared<tls_session_ticket_key_ring>(key_origin);
    }
    // One QUIC secret per HTTP/3 service, shared by every worker so any
    // worker can tell which one owns a connection ID.
    if (listener.http3_.has_value()) {
        auto secret = std::make_shared<std::array<std::byte, 32>>();
        if (!fill_random_bytes(*secret)) {
            throw std::runtime_error("failed to generate the HTTP/3 connection ID secret");
        }
        listener.http3_->secret_ = std::move(secret);
    }
}

void listener_entry::reuse_sockets_from(const listener_entry& previous) noexcept {
    const auto& old = previous.definition_;
    if (previous.external_ || old.endpoint_.address() != definition_.endpoint_.address() || old.ipv6_only_ != definition_.ipv6_only_) {
        return;
    }
    // Darwin also allocates this container for an as-yet unbound shared queue.
    const auto& inherited = definition_.inherited_sockets_;
    if (old.endpoint_.port() == definition_.endpoint_.port() && (!inherited || inherited->tcp().empty())) {
        sources_.tcp_ = previous.slot_;
    }
    if (old.http3_ && definition_.http3_ && old.http3_->port_ == definition_.http3_->port_ && (!inherited || inherited->udp().empty())) {
        sources_.udp_ = previous.slot_;
    }
}

void listener_entry::release_run_resources() noexcept {
    sources_ = {};
    definition_.inherited_sockets_.reset();
    if (auto* tls = std::get_if<http_server_listener_definition::tls>(&definition_.transport_)) {
        tls->session_ticket_keys_.reset();
    }
    if (definition_.http3_) {
        definition_.http3_->secret_.reset();
    }
}

std::vector<http_server_listener_sessions> prepare_listener_sessions(std::span<const listener_entry> entries, std::size_t worker_count, bool observe_client_hello) {
    std::vector<http_server_listener_sessions> sessions;
    for (std::size_t index = 0; index != entries.size(); ++index) {
        const auto& definition = entries[index].definition_;
        if (!std::holds_alternative<http_server_listener_definition::tls>(definition.transport_)) {
            continue;
        }
        if (sessions.empty()) {
            sessions.resize(worker_count);
            for (auto& worker : sessions) {
                worker.resize(entries.size());
            }
        }
        for (auto& worker : sessions) {
            worker[index] = prepare_http_server_session_config(definition, observe_client_hello);
        }
    }
    return sessions;
}

listener_resources prepare_listener_resources(std::span<listener_entry> entries, const listener_run& run) {
    for (auto& entry : entries) {
        validate_run_listener(entry.definition_, run.validation_, run.key_origin_);
    }
    listener_resources resources;
    const auto count = run.validation_.worker_count_;
    if (!run.active_plan_ && std::ranges::any_of(entries, listener_uses_routes, &listener_entry::definition_)) {
        resources.plan_ = compile_route_plan(*run.routes_, run.configuration_, run.static_root_, count > 1);
    }
    resources.sessions_ = prepare_listener_sessions(entries, count, run.observe_client_hello_);
    return resources;
}

task<listener_candidate> prepare_listener_addition(worker_ref caller, stop_token stopping, owned_listen_configs input, listener_run run) {
    const bool routed = run.routes_ != nullptr;
    const bool blocking = input.needs_tls_preparation() || (routed && !run.active_plan_ && input.uses_routes());
    auto prepare = [input = std::move(input), run]() mutable {
        listener_candidate candidate;
        candidate.entries_ = input.load(run.routes_ != nullptr);
        candidate.resources_ = prepare_listener_resources(candidate.entries_, run);
        return candidate;
    };
    if (blocking) {
        co_return co_await run_listener_control_blocking(std::move(caller), std::move(stopping), std::move(prepare));
    }
    co_return prepare();
}

validated_http_server_configuration::validated_http_server_configuration(const listener_catalog& listeners, http_server_options&& options) :
    listeners_(),
    options_(std::move(options)),
    // Every listener's key epochs start together, so all workers rotate them
    // at the same instants.
    tls_key_origin_(std::chrono::steady_clock::now()) {
    listeners_.reserve(listeners.entries().size());
    const listener_validation_options validation{.worker_count_ = options_.worker_count_, .connection_ = static_cast<bool>(options_.connection_), .request_stream_ = static_cast<bool>(options_.request_stream_)};
    for (const auto& entry : listeners.entries()) {
        auto& listener = listeners_.emplace_back(entry.definition_.clone());
        validate_run_listener(listener, validation, tls_key_origin_);
    }
}

[[nodiscard]] validated_http_server_configuration validate_http_server_configuration(const listener_catalog& listeners, http_server_options&& options) {
    return validated_http_server_configuration(listeners, std::move(options));
}

}  // namespace ruvia::detail

namespace ruvia {
namespace {

using definition_type = detail::http_server_listener_definition;

// RFC 7301 §3.1 ProtocolNameList without its length prefix.
[[nodiscard]] std::string encode_connection_alpn(std::span<const std::string> protocols) {
    if (protocols.empty()) {
        return "\x02h2\x08http/1.1";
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

[[nodiscard]] detail::listener_plan compile_listener(const listen_config& config) {
    detail::listener_plan plan;
    auto& endpoints = plan.endpoints_;
    endpoints.address_ = detail::normalize_listen_address(config.address_.view());
    if (config.ipv6_only_ && !endpoints.address_.is_v6()) {
        throw std::invalid_argument("IPV6_V6ONLY requires an IPv6 listen address");
    }
    plan.ipv6_only_ = config.ipv6_only_;
    const auto http = [&](std::optional<http_dispatch> dispatch) {
        if (dispatch && *dispatch != http_dispatch::routes && *dispatch != http_dispatch::request_stream) {
            throw std::invalid_argument("invalid HTTP dispatch");
        }
        plan.dispatch_ = dispatch;
    };
    const auto plaintext = [&](port_number port) {
        detail::ensure_non_zero_port(port.value(), "plaintext listen port must not be zero");
        endpoints.tcp_[0] = port.value();
    };
    const auto secure = [&](port_number port, const tls_config& tls) {
        detail::ensure_non_zero_port(port.value(), "TLS listen port must not be zero");
        endpoints.tcp_[1] = port.value();
        if (endpoints.tcp_[0] == port.value()) {
            endpoints.tcp_[0] = 0;
            plan.tcp_mode_ = definition_type::tls_tcp_mode::detect_plain_or_tls;
        }
        plan.tls_.emplace(tls);
    };
    const auto https = [&](const https_service& service) {
        http(service.dispatch_);
        secure(service.port_, service.tls_);
        plan.proxy_protocol_ = std::holds_alternative<proxy_protocol>(service.transport_);
#if defined(RUVIA_ENABLE_HTTP3)
        if (const auto* h3 = std::get_if<http3_service>(&service.transport_)) {
            detail::ensure_non_zero_port(h3->port_.value(), "HTTP/3 listen port must not be zero");
            if (h3->alt_svc_max_age_.count() <= 0) {
                throw std::invalid_argument("HTTP/3 Alt-Svc max age must be greater than zero");
            }
            endpoints.udp_ = h3->port_.value();
            plan.http3_.emplace(definition_type::http3_service{.port_ = endpoints.udp_, .alt_svc_max_age_ = h3->alt_svc_max_age_, .early_data_ = h3->early_data_, .retry_ = h3->retry_, .secret_ = {}});
        }
#endif
    };
    std::visit([&]<typename service_type>(const service_type& service) {
        if constexpr (std::is_same_v<service_type, http_service>) {
            http(service.dispatch_);
            plaintext(service.port_);
            plan.proxy_protocol_ = service.proxy_protocol_;
        } else if constexpr (std::is_same_v<service_type, https_service>) {
            https(service);
        } else if constexpr (std::is_same_v<service_type, mixed_http_service>) {
            plaintext(service.http_port_);
            https(service.https_);
            if (service.auto_https_redirect_) {
                plan.redirect_.emplace(definition_type::redirect_http_to_https{endpoints.tcp_[1]});
            }
        } else {
            auto& connection = plan.dispatch_.emplace<definition_type::connection_dispatch>();
            plan.proxy_protocol_ = service.proxy_protocol_;
            if (const auto& tls = service.tls_) {
                if (tls->plaintext_port_) {
                    plaintext(*tls->plaintext_port_);
                }
                secure(service.port_, tls->config_);
                connection.alpn_ = encode_connection_alpn(tls->alpn_);
            } else {
                plaintext(service.port_);
            }
        }
    }, config.service_);
    return plan;
}

[[nodiscard]] bool requests_routes(const detail::listener_plan& plan, bool routes_available) noexcept {
    const auto* http = std::get_if<std::optional<http_dispatch>>(&plan.dispatch_);
    return http && http->value_or(routes_available ? http_dispatch::routes : http_dispatch::request_stream) == http_dispatch::routes;
}

void bind_listener(std::vector<detail::listener_entry>& listeners, detail::listener_plan&& plan, std::optional<listener_sockets>& inherited, bool routes_available, bool external) {
    const bool routed = requests_routes(plan, routes_available);
    if (routed && !routes_available) {
        throw std::invalid_argument("http_dispatch::routes requires routes() on a standalone host");
    }
    const auto& endpoints = plan.endpoints_;
    const auto append = [&](std::uint16_t port, definition_type::transport_type transport, bool secure) {
        auto& entry = listeners.emplace_back(definition_type({endpoints.address_, port}, std::move(transport)));
        entry.external_ = external;
        auto& definition = entry.definition_;
        definition.ipv6_only_ = plan.ipv6_only_;
        definition.proxy_protocol_ = plan.proxy_protocol_;
        if (secure) {
            definition.http3_ = std::move(plan.http3_);
        }
        if (auto* raw = std::get_if<definition_type::connection_dispatch>(&plan.dispatch_)) {
            definition.connection_.emplace();
            if (secure) {
                definition.connection_->alpn_ = std::move(raw->alpn_);
            }
        } else if (secure || !plan.redirect_) {
            definition.request_stream_ = !routed;
        }
        if (inherited) {
            auto& tcp = secure ? inherited->https_ : inherited->http_;
            std::vector<native_socket> empty;
            auto& udp = secure ? inherited->http3_ : empty;
            if (!tcp.empty() || !udp.empty()) {
                definition.inherited_sockets_ = std::make_shared<detail::inherited_listener_sockets>(std::move(tcp), std::move(udp));
            }
        }
    };
    if (endpoints.tcp_[0]) {
        if (plan.redirect_) {
            append(endpoints.tcp_[0], *plan.redirect_, false);
        } else {
            append(endpoints.tcp_[0], definition_type::plain_http{}, false);
        }
    }
    if (plan.tls_) {
        auto tls = detail::load_http_server_tls(std::move(*plan.tls_));
        tls.tcp_mode_ = plan.tcp_mode_;
        if (tls.tcp_mode_ == definition_type::tls_tcp_mode::detect_plain_or_tls) {
            tls.plaintext_redirect_ = plan.redirect_;
        }
        append(endpoints.tcp_[1], std::move(tls), true);
    }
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
        detail::cleanse_tls_identity(fixed->primary_);
        for (auto& sni : fixed->sni_) {
            detail::cleanse_tls_identity(sni.identity_);
        }
        for (auto& local : fixed->local_addresses_) {
            detail::cleanse_tls_identity(local.identity_);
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
            if (auto* https = std::get_if<https_service>(&config.service_)) {
                const tls_secret_cleanser cleanser(https->tls_);
            } else if (auto* mixed = std::get_if<mixed_http_service>(&config.service_)) {
                const tls_secret_cleanser cleanser(mixed->https_.tls_);
            } else if (auto* raw = std::get_if<connection_service>(&config.service_); raw && raw->tls_) {
                const tls_secret_cleanser cleanser(raw->tls_->config_);
            }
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

void validate_owned_inherited_sockets(std::span<const listen_config> configs, std::span<const detail::listener_plan> plans) {
    ensure_distinct_inherited_sockets(configs);
    for (std::size_t i = 0; i < configs.size(); ++i) {
        const auto& config = configs[i];
        if (!config.inherited_sockets_) {
            continue;
        }
        const auto& endpoints = plans[i].endpoints_;
        const auto& sockets = *config.inherited_sockets_;
#if defined(_WIN32)
        if (sockets.http_.size() > 1 || sockets.https_.size() > 1 || sockets.http3_.size() > 1) {
            throw std::invalid_argument("Windows adopts one listener socket per service");
        }
#endif
        const auto tcp = [&](const auto& handles, std::uint16_t port) {
            if (!handles.empty() && !port) {
                throw std::invalid_argument("inherited TCP sockets require their own service; a shared port uses https_ only");
            }
            for (const auto socket : handles) {
                detail::adopt_inherited_tcp_socket(socket, {endpoints.address_, port}, "inherited TCP socket does not serve its endpoint", plans[i].ipv6_only_);
            }
        };
        tcp(sockets.http_, endpoints.tcp_[0]);
        tcp(sockets.https_, endpoints.tcp_[1]);
        if (!sockets.http3_.empty() && !endpoints.udp_) {
            throw std::invalid_argument("inherited UDP sockets require HTTP/3");
        }
        for (const auto socket : sockets.http3_) {
            detail::adopt_inherited_udp_socket(socket, {endpoints.address_, endpoints.udp_}, "inherited UDP socket does not serve its endpoint", plans[i].ipv6_only_);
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

// Close each newly handed-over handle once.
void close_unowned_inherited_sockets(std::span<const listen_config> configs) noexcept {
    std::size_t position = 0;
    visit_inherited_sockets(configs, [&](native_socket socket) {
        const auto current = position++;
        std::size_t earlier = 0;
        bool repeated = false;
        visit_inherited_sockets(configs, [&](native_socket other) {
            repeated = repeated || (earlier++ < current && other == socket);
        });
        if (!repeated) {
            detail::close_native_socket(socket);
        }
    });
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

bool detail::listener_catalog::uses_routes() const noexcept {
    return std::ranges::any_of(entries_, [](const auto& entry) {
        return listener_uses_routes(entry.definition_);
    });
}

void detail::listener_catalog::check_conflict(const owned_listen_configs& input, const listener_entry* replacing) const {
    for (const auto& entry : entries_) {
        if (&entry == replacing) {
            continue;
        }
        const auto current = endpoints_of(entry.definition_);
        for (const auto& candidate : input.plans()) {
            check_listener_endpoint_conflict(current, candidate.endpoints_);
        }
    }
}

std::span<detail::listener_entry> detail::listener_catalog::load_staged(std::vector<std::unique_ptr<owned_listen_configs>> inputs, bool routes_available) {
    // stage_listeners checked the whole endpoint set. Never touch a committed
    // definition before all inputs have loaded and the last allocation succeeded.
    std::vector<listener_entry> batch;
    for (const auto& input : inputs) {
        auto loaded = input->load(routes_available);
        if (batch.empty()) {
            batch.swap(loaded);
        } else {
            for (auto& entry : loaded) {
                batch.push_back(std::move(entry));
            }
        }
    }
    if (!batch.empty()) {
        if (!entries_.empty()) {
            entries_.reserve(entries_.size() + batch.size());
        }
        commit(batch);
    }
    next_slot_ = 0;
    next_http3_ = 0;
    assign_slots(entries_);
    return entries_;
}

void detail::listener_catalog::release_inherited_sockets() noexcept {
    for (auto& entry : entries_) {
        entry.definition_.inherited_sockets_.reset();
    }
}

void detail::listener_catalog::swap(listener_catalog& other) noexcept {
    entries_.swap(other.entries_);
    std::swap(next_slot_, other.next_slot_);
    std::swap(next_http3_, other.next_http3_);
}

void detail::listener_catalog::assign_slots(std::span<listener_entry> batch) noexcept {
    for (auto& entry : batch) {
        entry.slot_ = next_slot_++;
        if (entry.definition_.http3_) {
            entry.http3_slot_ = next_http3_++;
        }
    }
}

void detail::listener_catalog::allocate(std::span<listener_entry> batch, const listener_entry* replacing) {
    if (replacing) {
        for (auto& entry : batch) {
            entry.reuse_sockets_from(*replacing);
        }
    }
    // With no survivors commit() can take the candidate's storage directly.
    const auto kept = entries_.size() - (replacing ? 1U : 0U);
    const auto needed = kept + batch.size();
    if (kept != 0 && needed > entries_.capacity()) {
        entries_.reserve(locked_vector_growth_capacity(entries_.capacity(), needed));
    }
    assign_slots(batch);
}

void detail::listener_catalog::commit(std::vector<listener_entry>& batch, std::optional<std::size_t> retired_slot) noexcept {
    static_assert(std::is_nothrow_move_constructible_v<listener_entry>);
    if (retired_slot) {
        remove(std::ranges::find(entries_, *retired_slot, &listener_entry::slot_));
    }
    if (entries_.empty()) {
        entries_.swap(batch);
        return;
    }
    for (auto& entry : batch) {
        entries_.push_back(std::move(entry));
    }
}

detail::listener_catalog::position detail::listener_catalog::find(const asio::ip::tcp::endpoint& target) const& {
    const auto result = std::ranges::find_if(entries_, [&target](const auto& entry) {
        return entry.definition_.endpoint_ == target;
    });
    if (result == entries_.end()) {
        throw std::invalid_argument("no listener serves this endpoint");
    }
    return result;
}

detail::listener_catalog::position detail::listener_catalog::validate_replace_tls(const asio::ip::tcp::endpoint& target, const tls_config& config) const& {
    const auto entry = find(target);
    const auto* tls = std::get_if<http_server_listener_definition::tls>(&entry->definition_.transport_);
    if (tls == nullptr) {
        throw std::invalid_argument("the listener on this endpoint does not serve HTTPS");
    }
    ensure_same_http_server_tls_policy(*tls, config);
    return entry;
}

void detail::listener_catalog::replace_tls(position entry, std::shared_ptr<const http_server_tls_identities> identities) noexcept {
    auto& definition = entries_[static_cast<std::size_t>(entry - entries_.cbegin())].definition_;
    std::get<http_server_listener_definition::tls>(definition.transport_).identities_ = std::move(identities);
}

void detail::listener_catalog::remove(position entry) noexcept {
    static_assert(std::is_nothrow_move_assignable_v<listener_entry>);
    entries_.erase(entry);
}

void detail::check_listener_endpoint_conflict(std::span<const std::unique_ptr<owned_listen_configs>> existing, const owned_listen_configs& added) {
    for (const auto& entry : existing) {
        for (const auto& current : entry->plans()) {
            for (const auto& candidate : added.plans()) {
                check_listener_endpoint_conflict(current.endpoints_, candidate.endpoints_);
            }
        }
    }
}

void detail::owned_listen_configs::mark_external() {
    for (std::size_t i = 0; i != plans_.size(); ++i) {
        if (plans_[i].http3_ || plans_[i].redirect_ || configs_[i].inherited_sockets_) {
            throw std::invalid_argument("an externally accepted service cannot serve HTTP/3, redirect or inherit listening sockets");
        }
    }
    external_ = true;
}

std::vector<detail::listener_entry> detail::owned_listen_configs::load(bool routes_available) {
    const tls_secret_span_cleanser secret_cleanser(configs_);
    std::vector<listener_entry> listeners;
    std::size_t count = 0;
    for (const auto& plan : plans_) {
        const auto& tcp = plan.endpoints_.tcp_;
        count += tcp[0] && tcp[1] ? 2U : 1U;
    }
    listeners.reserve(count);
    for (std::size_t i = 0; i < plans_.size(); ++i) {
        // 每次成功移交即移空对应向量。失败时已建条目与本 owner 各自
        // 只关闭仍归自己持有的句柄，无须按裸描述符反查归属。
        bind_listener(listeners, std::move(plans_[i]), configs_[i].inherited_sockets_, routes_available, external_);
    }
    inherited_owned_ = false;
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
    if (configs_.empty()) {
        throw std::invalid_argument("listen config list must not be empty");
    }
    plans_.reserve(configs_.size());
    for (auto& config : configs_) {
        auto plan = compile_listener(config);
        config.address_ = borrowed_text{};
        for (const auto& existing : plans_) {
            check_listener_endpoint_conflict(existing.endpoints_, plan.endpoints_);
        }
        plans_.push_back(std::move(plan));
    }
    validate_owned_inherited_sockets(configs_, plans_);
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
    return std::ranges::any_of(state.config_.staged_listeners_, [socket](const auto& input) {
        return input->owns_socket(socket);
    }) ||
        std::ranges::any_of(state.config_.listeners_.entries(), [socket](const auto& entry) {
        return holds_inherited_socket(entry.definition_, socket);
    });
}

detail::owned_listen_configs::~owned_listen_configs() {
    const tls_secret_span_cleanser secrets(configs_);
    if (inherited_owned_) {
        close_unowned_inherited_sockets(configs_);
    }
}

bool detail::owned_listen_configs::needs_tls_preparation() const noexcept {
    return std::ranges::any_of(plans_, [](const auto& plan) {
        return plan.tls_.has_value();
    });
}

bool detail::owned_listen_configs::uses_routes() const noexcept {
    return std::ranges::any_of(plans_, [](const auto& plan) {
        return requests_routes(plan, /*routes_available=*/true);
    });
}

detail::owned_listen_configs detail::own_listener_configs(std::mutex& mutex, listen_config_source source, listener_socket_lookup owns_socket) {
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

    std::vector<std::unique_ptr<owned_listen_configs>> retired_staged;
    listener_catalog retired_loaded;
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
        if (target.reserved_) {
            check_listener_endpoint_conflict(*target.reserved_, *prepared);
        }
        if (operation == listener_stage::append) {
            if (target.loaded_ != nullptr) {
                target.loaded_->check_conflict(*prepared);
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
            .staged_ = state.config_.staged_listeners_,
            .loaded_ = &state.config_.listeners_,
            .owns_socket_ = owns_socket,
            .check_stageable_ = check_stageable,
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
    detail::listener_catalog retired_loaded;
    return detail::mutate_stopped_app(*this, *state_, "cannot change listeners while app is running", [&](detail::application_config& configuration) {
        retired_staged.swap(configuration.staged_listeners_);
        retired_loaded.swap(configuration.listeners_);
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
