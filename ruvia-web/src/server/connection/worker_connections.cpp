#include "server/connection/worker_connections.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/bind_allocator.hpp>
#include <asio/bind_executor.hpp>
#include <asio/buffer.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/socket_base.hpp>
#include <asio/ssl.hpp>
#include <openssl/ssl.h>

#include "capability/worker_capabilities.h"
#include "context/context_access.h"
#include "host/runtime_control.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/operation_abort.h"
#include "ruvia/proxy_protocol.h"
#include "ruvia/server_connection.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/connection_scanner.h"
#include "server/http1/http1_session_state.h"
#include "server/listener/server_listener.h"
#include "server/server_options.h"
#include "transport/inbound_buffer.h"
#include "transport/tcp/client_tcp_transport.h"
#include "transport/tcp/server_socket_stream.h"
#include "transport/tcp/transport_stream_end.h"
#include "transport/tls/tls.h"
#include "transport/tls/tls_server.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "server/http3/http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "server/listener/windows_acceptor.h"
#endif

namespace ruvia::detail {
namespace {

void configure_accepted_socket(asio::ip::tcp::socket& socket) {
    // Accepted sockets disable Nagle and keep the system keep-alive default.
    constexpr client_tcp_config policies{.keep_alive_ = tcp_keep_alive_policy::system_default};
    if (const auto error = apply_tcp_socket_policies(socket, policies)) {
        throw std::system_error(error, "failed to configure accepted TCP socket");
    }
}

// The scanner also collects the worker's thread heap after an idle interval.
[[nodiscard]] connection_scanner_options make_connection_scanner_options(const http_server_options& options) noexcept {
    const auto& server = options.server_;
    connection_scanner_options scanner{.scan_interval_ = server.connection_scan_interval_, .idle_timeout_ = server.idle_timeout_, .initial_read_timeout_ = server.request_header_timeout_, .payload_read_timeout_ = server.request_body_timeout_, .write_timeout_ = server.write_timeout_, .initial_read_completion_timeout_ = server.header_completion_timeout_, .payload_read_completion_timeout_ = server.body_completion_timeout_, .write_completion_timeout_ = server.write_completion_timeout_};
    return scanner;
}

// Names the peer for the session's services and its failure report. Both stay
// empty when the socket no longer knew its peer.
void name_remote_endpoint(const std::optional<asio::ip::tcp::endpoint>& remote, std::string& address, std::uint16_t& port) {
    if (remote.has_value()) {
        assign_peer_address(address, remote->address());
        port = remote->port();
    }
}

}  // namespace

#if defined(__APPLE__)
void inherited_listener_sockets::try_accept(asio::ip::tcp::acceptor& listener, asio::ip::tcp::socket& socket, std::error_code& error) {
    // Two concurrent accepts can both pass Darwin's nonblocking readiness
    // check, leaving one worker asleep in the kernel after the queue empties.
    std::unique_lock lock(accept_mutex_, std::try_to_lock);
    if (lock) {
        listener.accept(socket, error);
    } else {
        error = asio::error::would_block;
    }
}

void inherited_listener_sockets::prepare_shared_tcp(const asio::ip::tcp::endpoint& endpoint, std::optional<bool> ipv6_only, std::size_t workers) {
    std::call_once(tcp_ready_, [this, &endpoint, ipv6_only, workers] {
        if (!tcp_.empty()) {
            return;
        }
        inherited_listener_sockets pending({}, {});
        pending.tcp_.reserve(workers);
        pending.tcp_.push_back(bind_tcp_listener(endpoint, ipv6_only).release());
        for (std::size_t i = 1; i < workers; ++i) {
            pending.tcp_.push_back(duplicate_native_socket(pending.tcp_.front(), socket_duplication::internal).release());
        }
        tcp_.swap(pending.tcp_);
    });
}
#endif

worker_connections::worker_connections(asio::io_context& io, const worker_ref& worker_value, route_table& routes_value, worker_capabilities& capabilities, http_server_options& options, const stop_token& stop_token_value, http_server_worker_state& state_value, task_group& tasks, std::span<const http_server_listener_definition> listeners, worker_failure_sink failure, std::size_t worker_index
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    http3_worker_placement http3_placement
#endif
    ) :
    io_(io),
    worker_(worker_value),
    routes_(routes_value),
    capabilities_(capabilities),
    options_(options),
    stop_token_(stop_token_value),
    state_(state_value),
    tasks_(tasks),
    failure_(failure),
    worker_index_(worker_index),
    scanner_(worker_value, make_connection_scanner_options(options))
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    http3_services_{.io_ = io, .worker_ = worker_value, .routes_ = routes_value, .capabilities_ = capabilities, .options_ = options, .scanner_ = scanner_, .connection_count_ = connection_count_, .pending_preparations_ = pending_preparations_, .connection_ids_ = connection_ids_, .registry_ = registry_, .stop_token_ = stop_token_value, .state_ = state_value, .refused_ = refused_, .placement_ = http3_placement}
#endif
{
    listeners_.reserve(listeners.size());
#if defined(RUVIA_ENABLE_HTTP3)
    // Workers and the Windows acceptor number only the HTTP/3 listeners.
    std::size_t next_http3_index = 0;
#endif
    for (const auto& configured : listeners) {
        const auto index = listeners_.size();
        listeners_.push_back(std::make_unique<listener>(io, worker_value, configured));
        prepare_listener_gauge(index, configured.endpoint_);
#if defined(RUVIA_ENABLE_HTTP3)
        if (configured.http3_) {
            add_http3_endpoint(index, next_http3_index++);
        }
#endif
    }
    options_.connection_failure_.counter_ = &failures_;
}
#if defined(RUVIA_ENABLE_HTTP3)
void worker_connections::add_http3_endpoint(std::size_t listener_index, std::size_t http3_index) {
    auto& configured = *listeners_[listener_index];
    configured.http3_ = std::make_unique<http3_endpoint>(http3_services_, configured.session_, asio::ip::udp::endpoint(configured.endpoint_.address(), configured.session_.http3_->port_), http3_index, configured.tasks_, gauges_[listener_index]->count_);
}
#endif
#if defined(_WIN32)
windows_acceptor::business_worker worker_connections::acceptor_target() noexcept {
    return {
        .worker_ = worker_,
        .load_ = &connection_count_,
        .target_ = this,
        .adopt_ = [](void* target, std::size_t listener_index, socket_owner accepted) {
        static_cast<worker_connections*>(target)->adopt_socket(listener_index, std::move(accepted));
    },
    };
}

void worker_connections::adopt_socket(std::size_t listener_index, socket_owner accepted) {
    assert(worker_.is_current());
    // A listener removed since the acceptor took the socket admits nothing:
    // the socket closes with `accepted`.
    if (listener_index >= listeners_.size() || listeners_[listener_index] == nullptr || !listeners_[listener_index]->admitting_) {
        return;
    }
    tcp_socket_type socket(io_);
    std::error_code error;
    socket.assign(listeners_[listener_index]->endpoint_.protocol(), accepted.get(), error);
    if (error) {
        // The acceptor's socket closes with `accepted`.
        report_recoverable_accept_error(accept_failures_, error, "failed to bind an accepted TCP socket to its worker");
        return;
    }
    // The socket now owns the handle.
    (void)accepted.release();
    accept_socket(listener_index, std::move(socket));
}
#endif
void worker_connections::prepare(const compiled_route_plan* plan) {
    if (plan) {
        route_table candidate(*plan);
        // A controller or middleware constructor can stop its own host.
        if (!http_server_worker_running(state_)) {
            throw std::logic_error("the worker is stopping");
        }
        routes_.swap(candidate);
    }
    try {
        for (std::size_t index = 0; index < listeners_.size(); ++index) {
            prepare_listener_resources(index);
        }
        scanner_.start();
    } catch (...) {
        // The listeners already prepared retire with the failed worker's stop.
        for (auto& configured : listeners_) {
            close_listener_sockets(*configured);
        }
        scanner_.stop();
        retire_tls();
        throw;
    }
}
void worker_connections::prepare_listener_resources(std::size_t index, [[maybe_unused]] listener_socket_sources sources) {
    auto& configured = *listeners_[index];
    if (configured.session_.tls() && !configured.session_.tls_context_) {
        configure_http_server_tls_contexts(configured.session_, static_cast<bool>(options_.tls_client_hello_));
    }
#if !defined(_WIN32)
    if (!configured.externally_accepted_) {
        socket_owner socket;
        if (sources.tcp_) {
            // Keep the live accept queue untouched until every owner is ready.
            auto& previous = *listeners_[*sources.tcp_];
            socket = duplicate_native_socket(previous.socket_.native_handle(), socket_duplication::internal);
        } else {
#if defined(__APPLE__)
            if (configured.inherited_ && options_.worker_count_ > 1) {
                configured.inherited_->prepare_shared_tcp(configured.endpoint_, configured.session_.ipv6_only_, options_.worker_count_);
            }
#endif
            const auto inherited = configured.inherited_ ? configured.inherited_->claim_tcp(worker_index_) : invalid_native_socket;
            socket = inherited == invalid_native_socket ? bind_tcp_listener(configured.endpoint_, configured.session_.ipv6_only_) : socket_owner(inherited);
        }
        std::move(socket).assign_to(configured.socket_, configured.endpoint_.protocol(), "failed to adopt a TCP listener socket");
    }
#endif
    tasks_.spawn(retire_listener(index));
    configured.prepared_ = true;
#if defined(RUVIA_ENABLE_HTTP3)
    // After configure_http_server_tls_contexts built the QUIC context.
    if (configured.http3_) {
#if defined(_WIN32)
        configured.http3_->open(nullptr);
#else
        configured.http3_->open(configured.inherited_.get(), sources.udp_ ? listeners_[*sources.udp_]->http3_.get() : nullptr);
#endif
    }
#endif
#if defined(__APPLE__)
    if (sources.tcp_) {
        // Overlapping generations must also share Darwin's accept mutex.
        configured.inherited_ = listeners_[*sources.tcp_]->inherited_;
    }
    if (configured.socket_.is_open()) {
        configured.socket_.non_blocking(true);
        configured.socket_.set_option(asio::socket_base::enable_connection_aborted(true));
    }
#elif !defined(_WIN32)
    // What this worker did not claim belongs to the other workers and closes
    // with the last of them.
    configured.inherited_.reset();
#endif
    if (configured.session_.ticket_keys_.has_value() && !rotating_ticket_keys_) {
        tasks_.spawn(rotate_tls_ticket_keys());
    }
#if !defined(_WIN32)
    if (!configured.externally_accepted_) {
        configured.tasks_.spawn(run_accept_loop(index));
    }
#endif
}
void worker_connections::open_admission() noexcept {
    for (std::size_t index = 0; index < listeners_.size(); ++index) {
        start_listener(index);
    }
}
void worker_connections::start_listener(std::size_t index) noexcept {
    auto& configured = *listeners_[index];
    configured.admitting_ = true;
    gauges_[index]->serving_.store(true, std::memory_order_release);
    gauges_[index]->published_.store(true, std::memory_order_release);
    configured.activated_.notify();
#if defined(RUVIA_ENABLE_HTTP3)
    if (configured.http3_) {
        configured.http3_->start();
    }
#endif
}
void worker_connections::prepare_listeners(std::span<const listener_entry> entries, http_server_listener_sessions sessions
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    http3_worker_directory* directory
#endif
) {
    assert(worker_.is_current());
    if (!http_server_worker_running(state_)) {
        throw std::logic_error("the worker is stopping");
    }
    if (!entries.empty() && listeners_.size() <= entries.back().slot_) {
        listeners_.resize(entries.back().slot_ + 1);
    }
    for (std::size_t index = 0; index != entries.size(); ++index) {
        auto session = sessions.empty() ? prepared_http_server_session{} : std::move(sessions[index]);
        prepare_listener(entries[index], std::move(session)
#if defined(RUVIA_ENABLE_HTTP3)
                                             ,
            directory
#endif
        );
    }
}
void worker_connections::prepare_listener(const listener_entry& entry, prepared_http_server_session session
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    http3_worker_directory* directory
#endif
) {
    const auto index = entry.slot_;
    auto configured = std::make_unique<listener>(io_, worker_, entry.definition_, std::move(session));
    prepare_listener_gauge(index, entry.definition_.endpoint_);
    configured->externally_accepted_ = entry.external_;
    listeners_[index] = std::move(configured);
    try {
#if defined(RUVIA_ENABLE_HTTP3)
        if (entry.http3_slot_) {
            // The application creates the directory with its first HTTP/3 listener.
            if (http3_services_.placement_.directory_ == nullptr) {
                http3_services_.placement_.directory_ = directory;
            }
            add_http3_endpoint(index, *entry.http3_slot_);
        }
#endif
        prepare_listener_resources(index, entry.sources_);
    } catch (...) {
        if (listeners_[index]->prepared_) {
            discard_listener(index);
            throw;
        }
        // No task owns the listener yet.
        listeners_[index].reset();
        throw;
    }
}
void worker_connections::prepare_routes(const compiled_route_plan& plan) {
    assert(worker_.is_current() && !pending_routes_);
    auto candidate = std::make_unique<route_table>(plan);
    if (!http_server_worker_running(state_)) {
        throw std::logic_error("the worker is stopping");
    }
    pending_routes_ = std::move(candidate);
}

void worker_connections::decide_routes(bool commit) noexcept {
    auto candidate = std::move(pending_routes_);
    if (candidate && commit) {
        routes_.swap(*candidate);
    }
}

void worker_connections::open_listener(std::size_t index) noexcept {
    assert(worker_.is_current());
    // A stopping worker admits nothing; its stop retires the listener.
    if (!http_server_worker_running(state_) || index >= listeners_.size() || listeners_[index] == nullptr) {
        return;
    }
    start_listener(index);
}
void worker_connections::discard_listener(std::size_t index, std::shared_ptr<void> receipt) noexcept {
    assert(worker_.is_current());
    if (index >= listeners_.size() || listeners_[index] == nullptr) {
        return;
    }
    // A listener in a slot was prepared, so a task awaits its retirement.
    auto& configured = *listeners_[index];
    configured.retirement_receipt_ = std::move(receipt);
    configured.admission_stop_.request_stop();
    gauges_[index]->serving_.store(false, std::memory_order_release);
    gauges_[index]->published_.store(false, std::memory_order_release);
    registry_.close_listener(&configured.session_);
    close_listener_sockets(configured);
    configured.retired_.notify();
}
void worker_connections::remove_listener(std::size_t index, [[maybe_unused]] std::shared_ptr<void> receipt, listener_remove_options options) noexcept {
    assert(worker_.is_current());
    // Not admitting: the worker's stop already retired it.
    if (index >= listeners_.size() || listeners_[index] == nullptr || !listeners_[index]->admitting_) {
        return;
    }
    auto& configured = *listeners_[index];
    configured.admitting_ = false;
    configured.admission_stop_.request_stop();
    gauges_[index]->serving_.store(false, std::memory_order_release);
    if (options.close_connections_) {
        registry_.close_listener(&configured.session_);
    }
#if !defined(_WIN32)
    // Closing cancels the pending accept; the loop then exits.
    asio::error_code ignored;
    configured.socket_.close(ignored);
    if (configured.accepting_) {
        configured.removal_receipt_ = std::move(receipt);
    }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    if (configured.http3_) {
        configured.http3_->retire();
    }
#endif
    configured.retired_.notify();
}
#if !defined(_WIN32)
listener_socket_duplicates worker_connections::duplicate_listener(std::size_t index) {
    assert(worker_.is_current());
    if (index >= listeners_.size() || listeners_[index] == nullptr || !listeners_[index]->admitting_ || !listeners_[index]->socket_.is_open()) {
        throw std::logic_error("the listener no longer accepts on this worker");
    }
    auto& configured = *listeners_[index];
    listener_socket_duplicates duplicates;
    duplicates.tcp_ = duplicate_native_socket(configured.socket_.native_handle(), socket_duplication::export_for_exec);
#if defined(RUVIA_ENABLE_HTTP3)
    if (configured.http3_) {
        duplicates.udp_ = configured.http3_->duplicate_socket();
    }
#endif
    return duplicates;
}
#endif
void worker_connections::close_listener_sockets(listener& configured) noexcept {
    configured.admitting_ = false;
    configured.activated_.notify();
#if !defined(_WIN32)
    asio::error_code ignored;
    configured.socket_.close(ignored);
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    if (configured.http3_) {
        configured.http3_->close();
    }
#endif
}
task<void> worker_connections::retire_listener(std::size_t index) {
    auto& configured = *listeners_[index];
    co_await configured.retired_.wait();
    std::exception_ptr failure;
    try {
        co_await configured.tasks_.join();
    } catch (...) {
        failure = std::current_exception();
    }
    // A child failure is reported after retirement. Release the rollback
    // receipt and slot before propagating it to the worker's task group.
    listeners_[index].reset();
    while (!listeners_.empty() && listeners_.back() == nullptr) {
        listeners_.pop_back();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}
void worker_connections::stop() noexcept {
    pending_routes_.reset();
    {
        std::lock_guard lock(gauges_mutex_);
        for (const auto& gauge : gauges_) {
            if (gauge) {
                gauge->serving_.store(false, std::memory_order_release);
            }
        }
    }
    for (auto& configured : listeners_) {
        if (configured != nullptr) {
            configured->admitting_ = false;
            configured->admission_stop_.request_stop();
        }
    }
#if !defined(_WIN32)
    close_listeners();
#endif
    scanner_.stop();
    scanner_.close_all();
#if defined(RUVIA_ENABLE_HTTP3)
    // After close_all() sent each QUIC connection's CONNECTION_CLOSE.
    const auto& placement = http3_services_.placement_;
    if (placement.directory_) {
        placement.directory_->stop_receiving(placement.worker_index_);
    }
#endif
    // Each listener retires once the tasks these closes end have unwound.
    for (auto& configured : listeners_) {
        if (!configured) {
            continue;
        }
#if defined(RUVIA_ENABLE_HTTP3)
        if (configured->http3_) {
            configured->http3_->close();
        }
#endif
        if (configured->prepared_) {
            configured->activated_.notify();
            configured->retired_.notify();
        }
    }
}
void worker_connections::retire_tls() noexcept {
    for (auto& configured : listeners_) {
        if (configured != nullptr) {
            auto& session = configured->session_;
            session.tls_context_.reset();
            session.quic_tls_context_.reset();
            session.ticket_keys_.reset();
        }
    }
}
void worker_connections::adopt_tls_identities(std::size_t listener_index, std::shared_ptr<const http_server_tls_identities> identities) noexcept {
    assert(worker_.is_current());
    if (listener_index < listeners_.size() && listeners_[listener_index] != nullptr) {
        listeners_[listener_index]->session_.adopt_tls_identities(std::move(identities));
    }
}
// RFC 9325 §3.4: adopts each TLS listener's next ticket key epoch as it begins.
// It keeps running while the worker serves a TLS listener and ends when its
// timers stop, so this worker holds no key past its validity by more than the
// timer latency. The keys change between handshakes on this thread, never
// during one. Every listener of the run shares one key epoch origin, so a
// listener added while this waits rotates at the instant it waits for.
task<void> worker_connections::rotate_tls_ticket_keys() {
    rotating_ticket_keys_ = true;
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        auto next = (std::chrono::steady_clock::time_point::max)();
        for (auto& configured : listeners_) {
            if (configured == nullptr) {
                continue;
            }
            auto& session = configured->session_;
            const auto* tls = session.tls();
            if (tls == nullptr || !session.ticket_keys_.has_value()) {
                continue;
            }
            auto& ring = tls_session_ticket_keys(*tls);
            if (!ring.copy_to(now, *session.ticket_keys_)) {
                // This worker issues no tickets until a copy succeeds; retry
                // soon rather than waiting out the epoch, since another worker
                // may already have generated the shared key.
                std::exception_ptr failure;
                try {
                    failure = std::make_exception_ptr(std::runtime_error("failed to generate TLS session ticket keys"));
                } catch (...) {
                    failure = std::current_exception();
                }
                ruvia::report_unhandled_failure("TLS session ticket key rotation", std::move(failure));
                next = (std::min)(next, deadline_after(now, tls_ticket_key_retry_delay));
            }
            next = (std::min)(next, ring.next_rotation(now));
        }
        if (next == (std::chrono::steady_clock::time_point::max)()) {
            break;
        }
        if (co_await sleep_until(worker_, next, stop_token_) != sleep_status::elapsed) {
            break;
        }
    }
    // A TLS listener added later starts the next one.
    rotating_ticket_keys_ = false;
}
void worker_connections::prepare_listener_gauge(std::size_t index, const asio::ip::tcp::endpoint& endpoint) {
    auto gauge = std::make_shared<listener_gauge>(endpoint, connection_count_);
    std::shared_ptr<listener_gauge> retired;
    std::vector<std::shared_ptr<listener_gauge>> grown;
    {
        std::unique_lock lock(gauges_mutex_);
        if (gauges_.size() <= index) {
            lock.unlock();
            grown.resize(index + 1);
            lock.lock();
            if (gauges_.size() <= index) {
                for (std::size_t i = 0; i < gauges_.size(); ++i) {
                    grown[i].swap(gauges_[i]);
                }
                gauges_.swap(grown);
            }
        }
        retired = std::exchange(gauges_[index], std::move(gauge));
    }
}

std::shared_ptr<connection_count> worker_connections::listener_connections(const asio::ip::tcp::endpoint& endpoint) const {
    std::shared_ptr<connection_count> found;
    {
        std::lock_guard lock(gauges_mutex_);
        for (auto it = gauges_.rbegin(); it != gauges_.rend(); ++it) {
            if (*it && (*it)->published_.load(std::memory_order_acquire) && (*it)->endpoint_ == endpoint) {
                found = std::shared_ptr<connection_count>(*it, &(*it)->count_);
                break;
            }
        }
    }
    if (!found) {
        throw std::invalid_argument("no listener serves this endpoint");
    }
    return found;
}

http_server_stats worker_connections::stats() const {
    http_server_stats result;
    result.active_connections_ = connection_count_.active();
    result.connections_refused_ = refused_.load(std::memory_order_relaxed);
    result.connection_failures_ = failures_.load(std::memory_order_relaxed);
    result.accept_failures_ = accept_failures_.load(std::memory_order_relaxed);
    for (;;) {
        std::size_t expected = 0;
        {
            std::lock_guard lock(gauges_mutex_);
            if (result.listeners_.capacity() >= gauges_.size()) {
                for (const auto& gauge : gauges_) {
                    if (!gauge) {
                        continue;
                    }
                    const bool serving = gauge->serving_.load(std::memory_order_acquire);
                    const auto active = gauge->count_.active();
                    if (serving || active != 0) {
                        result.listeners_.push_back({.address_ = to_ip_address(gauge->endpoint_.address()), .port_ = gauge->endpoint_.port(), .active_connections_ = active});
                    }
                }
                return result;
            }
            expected = gauges_.size();
        }
        result.listeners_.reserve(expected);
    }
}

#if !defined(_WIN32)
void worker_connections::close_listeners() noexcept {
    for (auto& configured : listeners_) {
        if (configured != nullptr) {
            asio::error_code ignored;
            configured->socket_.close(ignored);
        }
    }
}

task<void> worker_connections::run_accept_loop(std::size_t index) {
    auto& configured = *listeners_[index];
    co_await configured.activated_.wait();
    configured.accepting_ = true;
    try {
        while (http_server_worker_running(state_) && configured.socket_.is_open()) {
            // The accepted socket is born on this worker and never changes
            // executor. Only the long-lived listener task wraps acceptance.
            tcp_socket_type socket(io_);
#if defined(__APPLE__)
            const auto completion = co_await ruvia::async_asio([&configured](auto handler) {
                configured.socket_.async_wait(asio::socket_base::wait_read, std::move(handler));
            });
#else
            const auto completion = co_await ruvia::async_asio([&configured, &socket](auto handler) {
                configured.socket_.async_accept(socket, std::move(handler));
            });
#endif
            if (!http_server_worker_running(state_) || !configured.socket_.is_open()) {
                break;
            }
            auto error = completion.code();
#if defined(__APPLE__)
            if (!error) {
                if (configured.inherited_) {
                    configured.inherited_->try_accept(configured.socket_, socket, error);
                } else {
                    configured.socket_.accept(socket, error);
                }
            }
#endif
            if (!error) {
                accept_socket(index, std::move(socket));
                continue;
            }
#if defined(__APPLE__)
            // A peer can reset a queued connection on Darwin before accept
            // completes. Only retry EINVAL if the socket is still listening.
            if (error == asio::error::invalid_argument && tcp_socket_listening(configured.socket_.native_handle())) {
                continue;
            }
#endif
            const auto action = classify_accept_error(error);
            if (action == accept_error_action::fail) {
                throw std::system_error(error, "fatal TCP accept error");
            }
            if (action == accept_error_action::retry) {
                continue;
            }
            report_recoverable_accept_error(accept_failures_, error, "recoverable TCP accept error");
            if (co_await sleep_for(worker_, std::chrono::milliseconds(25), stop_token_) != sleep_status::elapsed) {
                break;
            }
        }
    } catch (...) {
        accept_failures_.fetch_add(1, std::memory_order_relaxed);
        close_listeners();
        failure_.notify(std::current_exception());
    }
    // A removal waits for this loop to exit.
    configured.accepting_ = false;
    configured.removal_receipt_.reset();
}
#endif

task<void> worker_connections::serve_plain_stream(http_server_session_config& listener_value, inbound_socket_stream& input, tcp_socket_type& socket, connection_lifecycle& lifecycle, std::uint64_t connection_id, std::string_view remote_address, std::uint16_t remote_port) {
    if (listener_value.connection_.has_value()) {
        co_await serve_connection(input, socket, server_connection_fields{.endpoints_ = lifecycle.endpoint_snapshot(), .tls_ = std::nullopt, .state_ = &lifecycle.state(), .lifecycle_ = &lifecycle});
        ruvia::close_socket(socket);
        co_return;
    }
    server_byte_stream byte_stream(input);
    const auto close_mode = co_await run_stream(listener_value, byte_stream, socket, capabilities_.make_connection_context_services(stop_token_).with_plain_transport(connection_id, remote_address, remote_port).with_connection_lifecycle(lifecycle).with_request_stream(listener_value.request_stream_ ? options_.request_stream_ : request_stream_callback_ref{}));
    // Plain TCP has no close alert: only a lingering close differs from an
    // immediate one. A worker stop closes at once; scanner close_all
    // reaches a lingering close that is already running.
    if (close_mode == http_connection_close::linger && !stop_token_.stop_requested()) {
        co_await linger_http_connection(socket, scanner_, worker_);
    }
    ruvia::close_socket(socket);
}

// Plain and TLS sessions are separate coroutines so a plain connection's frame
// carries none of the TLS stream, handshake and certificate state. Both keep
// the remote address outside their try so the failure report can name the
// peer; it stays empty if the failure happened before the address was resolved.
task<void> worker_connections::run_session(http_server_session_config& listener_value, accepted_connection_lease connection, std::optional<asio::ip::tcp::endpoint> remote, std::uint64_t connection_id) {
    auto& socket = connection.socket();
    auto& lifecycle = connection.lifecycle();
    inbound_socket_stream input(socket, connection.take_prefix(), &lifecycle);
    std::string remote_address;
    std::uint16_t remote_port = 0;
    try {
        name_remote_endpoint(remote, remote_address, remote_port);
        if (!http_server_worker_running(state_) || !socket.is_open()) {
            co_return;
        }
        co_await serve_plain_stream(listener_value, input, socket, lifecycle, connection_id, remote_address, remote_port);
    } catch (...) {
        lifecycle.note_exception(std::current_exception());
        report_session_failure(socket, remote_address, std::current_exception());
    }
}

task<void> worker_connections::run_tls_session(http_server_session_config& listener_value, accepted_connection_lease connection, std::optional<asio::ip::tcp::endpoint> remote, std::uint64_t connection_id) {
    auto& socket = connection.socket();
    auto& lifecycle = connection.lifecycle();
    std::string remote_address;
    std::uint16_t remote_port = 0;
    try {
        name_remote_endpoint(remote, remote_address, remote_port);
        // A stopping worker admits no new request, and a handshake leads only to one.
        if (!http_server_worker_running(state_) || !socket.is_open()) {
            co_return;
        }
        auto& handshake_entry = connection.scanner_entry();
        std::optional<connection_scanner::guard> handshake_guard;
        handshake_guard.emplace(scanner_, handshake_entry, lifecycle.transport());
        handshake_entry.read_request_head(connection_scanner::phase::reading_initial);
        inbound_socket_stream input(socket, connection.take_prefix(), &lifecycle);
        if (listener_value.accepts_plaintext()) {
            // Peek one byte under the same initial-read clocks used by TLS.
            // The TLS handshake below does not receive a fresh deadline.
            const auto initial_prefix = input.prefix();
            unsigned char first = initial_prefix.empty() ? 0 : std::to_integer<unsigned char>(initial_prefix.front());
            if (initial_prefix.empty()) {
                const auto completion = co_await ruvia::async_asio<std::size_t>([&socket, &first](auto handler) {
                    socket.async_receive(asio::buffer(&first, 1), asio::socket_base::message_peek, std::move(handler));
                });
                if (completion.code() || completion.value() == 0 || handshake_entry.close_requested()) {
                    lifecycle.note_error(completion.code());
                    co_return;
                }
            }
            if (first != 0x16) {
                handshake_guard.reset();
                co_await serve_plain_stream(listener_value, input, socket, lifecycle, connection_id, remote_address, remote_port);
                co_return;
            }
        }
        // Declared before the TLS stream: its SSL borrows them while it lives.
        // Identity selection matches the local address; the ClientHello
        // observer names it.
        const auto local_address = to_asio_address(lifecycle.local().address());
        std::optional<tls_client_hello_observation> client_hello;
        if (options_.tls_client_hello_ || tls_certificate_selection_enabled(listener_value)) {
            client_hello.emplace(tls_client_hello_observation{.callback_ = options_.tls_client_hello_, .fields_ = {.endpoints_ = lifecycle.endpoint_snapshot(), .carrier_ = connection_carrier::tcp, .message_ = {}}});
        }
        server_tls_stream tls_stream(input, *listener_value.tls_context_);
        // Fill the existing bounded BIO before flushing, rather than forcing
        // a socket write per TLS record. No larger connection buffers are needed.
        SSL_clear_mode(tls_stream.native_handle(), SSL_MODE_ENABLE_PARTIAL_WRITE);
        bind_tls_local_address(*tls_stream.native_handle(), local_address);
        if (client_hello.has_value()) {
            observe_tls_client_hello(*tls_stream.native_handle(), *client_hello);
        }
        const auto handshake_completion = co_await ruvia::async_asio([&tls_stream](auto handler) {
            tls_stream.async_handshake(asio::ssl::stream_base::server, std::move(handler));
        });
        if (handshake_completion.code() || handshake_entry.close_requested()) {
            lifecycle.note_error(handshake_completion.code());
            ruvia::close_socket(socket);
            co_return;
        }
        // Never retain the handshake clocks while dispatching HTTP requests.
        handshake_guard.reset();
        std::string client_certificate;
        std::optional<std::string_view> client_subject;
        if (listener_value.tls()->client_certificates_.has_value()) {
            client_subject = extract_tls_client_certificate(tls_stream.native_handle(), client_certificate);
        }
        auto& native_tls = *tls_stream.native_handle();
        const auto alpn = tls_selected_alpn(native_tls);
        const auto server_name = tls_server_name(native_tls);
        const tls_connection_transport tls_transport(client_subject, alpn, server_name, tls_stream.ktls_send(), tls_stream.ktls_recv());
        if (listener_value.connection_.has_value()) {
            co_await serve_connection(tls_stream, socket, server_connection_fields{.endpoints_ = lifecycle.endpoint_snapshot(), .tls_ = tls_transport, .state_ = &lifecycle.state(), .lifecycle_ = &lifecycle});
            ruvia::close_socket(socket);
            co_return;
        }
        tls_served_certificate served_certificate(SSL_get_certificate(&native_tls));
        const auto services = capabilities_.make_connection_context_services(stop_token_).with_tls_transport(connection_id, remote_address, remote_port, tls_transport, served_certificate).with_connection_lifecycle(lifecycle).with_alternative_service(listener_value.alternative_service_).with_request_stream(listener_value.request_stream_ ? options_.request_stream_ : request_stream_callback_ref{});
        server_byte_stream byte_stream(tls_stream);
#if defined(RUVIA_ENABLE_HTTP2)
        const auto close_mode = alpn == "h2" ? co_await run_http2(tls_stream, socket, services) : co_await run_stream(listener_value, byte_stream, socket, services);
#else
        const auto close_mode = co_await run_stream(listener_value, byte_stream, socket, services);
#endif
        // A worker stop keeps the immediate close; scanner close_all reaches a
        // graceful close that is already running.
        if (close_mode != http_connection_close::abort && !stop_token_.stop_requested()) {
            co_await close_http_connection_gracefully(tls_stream, close_mode, scanner_, worker_);
        }
        ruvia::close_socket(socket);
    } catch (...) {
        lifecycle.note_exception(std::current_exception());
        report_session_failure(socket, remote_address, std::current_exception());
    }
}

void worker_connections::report_session_failure(tcp_socket_type& socket, std::string_view remote_address, std::exception_ptr failure) noexcept {
    // Last-resort safety net: any exception that escapes the session
    // body (including bad_alloc, error-handler failures, or framework
    // bugs) must not reach tasks_, where a child failure stops the scope.
    // Socket state may be partially written or completely fine; we
    // cannot safely emit anything new, so just drop the connection.
    //
    // Dropping the connection must not also drop the reason: this is the
    // only place that reason exists, so it goes to the connection-failure
    // sink before the frame unwinds.
    ruvia::close_socket(socket);
    options_.connection_failure_.invoke(remote_address, std::move(failure));
}

void worker_connections::adopt_connection(const listener_endpoint& endpoint, native_socket native, adopt_options options) {
    socket_owner owner(native);
    assert(worker_.is_current() && http_server_worker_running(state_));
    // Synchronous owner-local adoption cannot acquire the host's async gate.
    // Resolve against the worker's actual admission state, never a second catalog.
    const auto target = listener_target(endpoint);
    std::size_t index = 0;
    for (; index != listeners_.size(); ++index) {
        const auto& current = listeners_[index];
        if (current && current->admitting_ && current->endpoint_ == target) {
            break;
        }
    }
    if (index == listeners_.size()) {
        throw std::invalid_argument("no connection service serves this endpoint");
    }
    tcp_socket_type socket(io_);
    std::move(owner).assign_to(socket, target.protocol(), "failed to adopt an accepted connection");
    std::error_code error;
    (void)socket.remote_endpoint(error);
    if (error) {
        throw std::invalid_argument("adopted connection must be a connected TCP socket");
    }
    accept_socket(index, std::move(socket), options);
}

bool worker_connections::close_connection(std::uint64_t id) noexcept {
    assert(worker_.is_current());
    return registry_.close_connection(id);
}

void worker_connections::accept_socket(std::size_t index, tcp_socket_type socket, adopt_options options) {
    if (options.prefix_.size() > options_.server_.max_inbound_buffer_bytes_per_connection_) {
        throw std::length_error("adopted prefix exceeds the connection input budget");
    }
    if (!http_server_worker_running(state_) || index >= listeners_.size() || listeners_[index] == nullptr || !listeners_[index]->admitting_) {
        return;
    }
    adopted_prefix prefix(options_.inbound_budget_, options_.server_.max_inbound_buffer_bytes_per_connection_, options.prefix_);
    if (listeners_[index]->session_.proxy_protocol_) {
        const auto& max_connections = options_.server_.max_connections_per_worker_;
        if (max_connections.has_value() && saturating_add(connection_count_.active(), pending_preparations_) >= *max_connections && !scanner_.evict_oldest_reusable()) {
            refused_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        pending_preparation_lease pending(pending_preparations_);
        listeners_[index]->tasks_.spawn(prepare_connection(index, std::move(pending), std::move(socket), std::move(prefix), options.remote_));
    } else {
        const auto bytes_read = prefix.size();
        admit_socket(index, std::move(socket), options.remote_, std::move(prefix), bytes_read);
    }
}

task<void> worker_connections::prepare_connection(std::size_t index, pending_preparation_lease pending, tcp_socket_type socket, adopted_prefix prefix, std::optional<ip_endpoint> remote) {
    try {
        stop_group stop{stop_token_, listeners_[index]->admission_stop_.token()};
        const auto header_completion = options_.server_.header_completion_timeout_;
        const auto request = options_.server_.request_header_timeout_;
        const auto limit = request && request->value() < header_completion.value() ? *request : header_completion;
        auto close = [&socket]() noexcept {
            ruvia::close_socket(socket);
        };
        operation_abort_guard interrupt(worker_, {.timeout_ = operation_timeout(limit), .stop_token_ = stop.token()}, close, "PROXY protocol header");
        proxy_protocol_decoder decoder;
        std::array<std::byte, 1024> buffer;
        std::span<const std::byte> input = prefix.span();
        auto bytes_read = input.size();
        for (;;) {
            const auto parsed = decoder.parse(input, nullptr);
            // A malformed preface, or a datagram transport on this TCP
            // listener, is untrusted input: drop only this connection.
            if (parsed.holds<proxy_protocol_parse_failure>()) {
                co_return;
            }
            if (parsed.holds<decode_complete>()) {
                const auto& header = decoder.header();
                if (header.transport() == proxy_protocol_transport::datagram) {
                    co_return;
                }
                if (const auto source_endpoint = header.source()) {
                    remote = source_endpoint;
                }
                adopted_prefix remaining;
                if (!prefix.empty()) {
                    prefix.consume(parsed.consumed_bytes());
                    remaining = std::move(prefix);
                } else {
                    const auto tail = input.subspan(parsed.consumed_bytes());
                    remaining = adopted_prefix(options_.inbound_budget_, options_.server_.max_inbound_buffer_bytes_per_connection_, tail);
                }
                interrupt.throw_if_interrupted();
                pending.release();
                admit_socket(index, std::move(socket), remote, std::move(remaining), bytes_read);
                co_return;
            }
            // Release the consumed adopt prefix before suspending on socket I/O.
            prefix.clear();
            const auto completion = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                socket.async_read_some(asio::buffer(buffer), std::move(handler));
            });
            interrupt.throw_if_interrupted();
            if (const auto error = completion.code()) {
                if (!is_inbound_connection_end(error)) {
                    throw inbound_transport_error(error, "failed to read PROXY protocol header");
                }
                co_return;
            }
            if (completion.value() == 0) {
                co_return;
            }
            bytes_read += completion.value();
            input = std::span<const std::byte>(buffer.data(), completion.value());
        }
    } catch (const std::system_error& error) {
        if (error.code() != std::errc::timed_out && error.code() != std::errc::operation_canceled) {
            report_session_failure(socket, {}, std::current_exception());
        }
    } catch (...) {
        report_session_failure(socket, {}, std::current_exception());
    }
}

void worker_connections::admit_socket(std::size_t listener_index, tcp_socket_type socket, std::optional<ip_endpoint> effective_remote, adopted_prefix prefix, std::size_t bytes_read) {
    assert(worker_.is_current());
    if (!http_server_worker_running(state_) || listener_index >= listeners_.size() || listeners_[listener_index] == nullptr || !listeners_[listener_index]->admitting_) {
        return;
    }

    // Read the peer before the socket moves into the lease: a failure to
    // start the session destroys the lease, and its socket, with it.
    std::optional<asio::ip::tcp::endpoint> remote;
    std::error_code remote_error;
    if (auto endpoint = socket.remote_endpoint(remote_error); !remote_error) {
        remote = endpoint;
    }
    std::optional<ip_address> socket_peer;
    if (remote) {
        socket_peer = to_ip_address(remote->address());
    }
    if (effective_remote) {
        remote.emplace(to_asio_address(effective_remote->address()), effective_remote->port().value());
    }
    try {
        configure_accepted_socket(socket);
        std::error_code local_error;
        const auto& listener_endpoint = listeners_[listener_index]->endpoint_;
        const auto local = !listeners_[listener_index]->externally_accepted_ && !listener_endpoint.address().is_unspecified() && listener_endpoint.port() != 0
            ? listener_endpoint
            : socket.local_endpoint(local_error);
        if (local_error || !remote.has_value()) {
            return;
        }
        const auto connection_id = connection_ids_.next();
        connection_event event(connection_id, {to_ip_address(local.address()), port_number(local.port())}, {to_ip_address(remote->address()), port_number(remote->port())}, connection_carrier::tcp);
        if (!pass_connection_admission(options_.connection_admission_, event, state_, refused_)) {
            return;
        }
        const auto& max_connections = options_.server_.max_connections_per_worker_;
        // Rejected peers must not evict an existing reusable connection.
        if (max_connections.has_value() && saturating_add(connection_count_.active(), pending_preparations_) >= *max_connections && !scanner_.evict_oldest_reusable()) {
            refused_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        connection_lifecycle lifecycle(registry_, &listeners_[listener_index]->session_, std::move(event), options_.connection_open_, options_.connection_close_, 0, connection_transport::tcp(socket), options_.inbound_budget_, options_.server_.max_inbound_buffer_bytes_per_connection_);
        if (listeners_[listener_index]->session_.proxy_protocol_) {
            lifecycle.restrict_forwarding_trust(socket_peer);
        }
        lifecycle.note_read(bytes_read);
        accepted_connection_lease connection(std::move(socket), gauges_[listener_index]->count_, std::move(lifecycle), std::move(prefix));
        if (!http_server_worker_running(state_)) {
            connection.lifecycle().set_reason(connection_close_reason::cancelled);
            return;
        }
        // The session borrows its listener, whose scope joins it before the
        // listener retires.
        auto& configured = *listeners_[listener_index];
        auto& listener_value = configured.session_;
        configured.tasks_.spawn(listener_value.tls() != nullptr ? run_tls_session(listener_value, std::move(connection), remote, connection_id) : run_session(listener_value, std::move(connection), remote, connection_id));
    } catch (...) {
        auto failure = std::current_exception();
        std::string remote_address;
        std::uint16_t remote_port = 0;
        try {
            name_remote_endpoint(remote, remote_address, remote_port);
        } catch (...) {
            remote_address.clear();
        }
        accept_failures_.fetch_add(1, std::memory_order_relaxed);
        options_.connection_failure_.invoke(remote_address, std::move(failure));
    }
}

}  // namespace ruvia::detail
