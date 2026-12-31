#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/dispatch_configuration.h"
#include "ruvia/env.h"
#include "ruvia/function_ref.h"
#include "ruvia/listen_config.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/request_stream.h"
#include "ruvia/routes.h"
#include "ruvia/server_config.h"
#include "ruvia/server_connection.h"
#include "ruvia/server_observation.h"
#include "ruvia/static_root.h"
#include "ruvia/task.h"
#include "ruvia/tls_config.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

class application;

namespace detail {
class prepared_listener_state;
struct prepared_listener_access;
}  // namespace detail

// 拥有一批已绑定但尚未接入的监听事务。TCP 握手可能完成，但处理器不会执行。
// prepare 成功时 TLS、QUIC 与全部 worker 资源已就绪；同宿主的其他监听
// 控制等待该事务结束。多个端点须用 prepare_listeners 同批准备，不能在持有
// 票据时再 await 本宿主监听控制。先发布业务配置，再 activate()。
// 任一项准备失败、放弃票据或宿主关闭均回滚整批，不影响原有监听。
// 可跨线程移动、析构；activate/cancel 必须在 prepare 的 caller worker 上 await。
// 消耗型操作在调用时接管句柄；丢弃冷任务或析构句柄均请求回滚。
// 析构不阻塞；cancel() 等待回滚完成。caller 与宿主循环须驱动至操作完成。
class prepared_listener final {
public:
    prepared_listener(prepared_listener&&) noexcept;
    prepared_listener& operator=(prepared_listener&&) noexcept;
    prepared_listener(const prepared_listener&) = delete;
    prepared_listener& operator=(const prepared_listener&) = delete;
    ~prepared_listener();

    // 只提交已完成的准备；已关闭宿主或空句柄抛 logic_error。
    [[nodiscard]] task<void> activate() &&;
    [[nodiscard]] task<void> cancel() &&;
    [[nodiscard]] bool valid() const noexcept;

private:
    explicit prepared_listener(std::shared_ptr<detail::prepared_listener_state>) noexcept;
    std::shared_ptr<detail::prepared_listener_state> state_;
    friend struct detail::prepared_listener_access;
};

namespace detail {
class http_server_group_state;
class listener_backend;

// Shared non-template implementation behind listener_controls<Derived, ...>.
class listener_controls_base {
public:
    // Summed across every worker; any thread.
    [[nodiscard]] http_server_stats stats() const;

protected:
    explicit listener_controls_base(std::shared_ptr<listener_backend> backend) noexcept;
    ~listener_controls_base();
    listener_controls_base(const listener_controls_base&) = delete;
    listener_controls_base& operator=(const listener_controls_base&) = delete;

    [[nodiscard]] task<prepared_listener> do_prepare_listeners(worker_ref caller, argument_list<listen_config> configs) &;
    [[nodiscard]] task<void> do_add_listener(worker_ref caller, listen_config config) &;
    [[nodiscard]] task<void> do_remove_listener(worker_ref caller, const listener_endpoint& endpoint, listener_remove_options options) &;
    [[nodiscard]] task<void> do_replace_listener(worker_ref caller, const listener_endpoint& endpoint, listen_config config, listener_remove_options options) &;
    [[nodiscard]] task<void> do_wait_connections_closed(worker_ref caller, const listener_endpoint& endpoint, operation_options options) &;
    [[nodiscard]] task<void> do_replace_tls_identities(worker_ref caller, const listener_endpoint& endpoint, server_tls_config config) &;
    [[nodiscard]] task<bool> do_close_connection(worker_ref caller, std::uint64_t connection_id) &;
#ifndef _WIN32
    [[nodiscard]] task<listener_sockets> do_duplicate_listener_sockets(worker_ref caller, const listener_endpoint& endpoint) const&;
#endif

private:
    friend class ::ruvia::application;
    std::shared_ptr<listener_backend> backend_;
};
}  // namespace detail

// The one runtime listener-control surface shared via CRTP by application,
// http_server, and http_server_group. Multi-worker hosts take an explicit
// caller worker_ref; single-worker hosts (implicit_caller == true) bind
// automatically to derived.worker(). Controls take effect one at a time.
// Inputs (configurations, inherited sockets, TLS secrets, endpoint text) are
// owned or resolved when the call returns, before the task starts; secrets are
// cleansed when the task completes or is dropped. An endpoint that is not a
// numeric address with a nonzero port, or that no running listener serves,
// throws std::invalid_argument. Every control requires a running host and
// throws std::logic_error otherwise, or when the host starts stopping before
// every worker accepted it; the host then serves as before.
template <typename derived_type, bool implicit_caller = false>
class listener_controls : public detail::listener_controls_base {
public:
    // Compiles `configs` and takes custody of inherited sockets at the call.
    // An endpoint a listener already serves throws std::invalid_argument.
    // TLS and route preparation use caller's blocking pool; owner threads bind or
    // adopt the sockets. Returns once every worker prepared the whole batch;
    // nothing accepts before activate(). Any failure rolls the whole batch
    // back. One configuration is a one-element span.
    [[nodiscard]] task<prepared_listener> prepare_listeners(worker_ref caller, argument_list<listen_config> configs) &
        requires(!implicit_caller)
    {
        return do_prepare_listeners(std::move(caller), configs.span());
    }
    [[nodiscard]] task<prepared_listener> prepare_listeners(argument_list<listen_config> configs) &
        requires(implicit_caller)
    {
        return do_prepare_listeners(implicit_worker(), configs.span());
    }

    // prepare_listeners() of one configuration, then activate(). The host
    // keeps the listener for later runs.
    [[nodiscard]] task<void> add_listener(worker_ref caller, listen_config config) &
        requires(!implicit_caller)
    {
        return do_add_listener(std::move(caller), std::move(config));
    }
    [[nodiscard]] task<void> add_listener(listen_config config) &
        requires(implicit_caller)
    {
        return do_add_listener(implicit_worker(), std::move(config));
    }

    // Completes once every worker stopped admitting the TCP service
    // `endpoint` names (and its HTTP/3 service), closed the TCP listener and
    // exited its accept loop. Established connections keep their transports
    // (including QUIC's UDP socket) until they end or the host stops;
    // close_connections_ closes them now, their sessions
    // retiring independently (a connection's own handler may remove it).
    [[nodiscard]] task<void> remove_listener(worker_ref caller, const listener_endpoint& endpoint, listener_remove_options options = {}) &
        requires(!implicit_caller)
    {
        return do_remove_listener(std::move(caller), endpoint, options);
    }
    [[nodiscard]] task<void> remove_listener(const listener_endpoint& endpoint, listener_remove_options options = {}) &
        requires(implicit_caller)
    {
        return do_remove_listener(implicit_worker(), endpoint, options);
    }

    // Atomically replaces the serving listener `endpoint` names with `config`
    // under one serialized runtime-control gate (e.g. switching between http,
    // https, and mixed mode). The old service and its connections remain live
    // until every replacement endpoint, TLS context and owner is ready. A
    // failure rolls back the entire candidate, even with close_connections_.
    // Matching endpoints with unchanged bind policy reuse the listening queue
    // unless explicit sockets were provided. Existing connections (including
    // QUIC) continue on the old generation unless close_connections_ is set.
    [[nodiscard]] task<void> replace_listener(worker_ref caller, const listener_endpoint& endpoint, listen_config config, listener_remove_options options = {}) &
        requires(!implicit_caller)
    {
        return do_replace_listener(std::move(caller), endpoint, std::move(config), options);
    }
    [[nodiscard]] task<void> replace_listener(const listener_endpoint& endpoint, listen_config config, listener_remove_options options = {}) &
        requires(implicit_caller)
    {
        return do_replace_listener(implicit_worker(), endpoint, std::move(config), options);
    }

    // Completes once the serving or latest removed listener `endpoint` names
    // has no live TCP/TLS or QUIC connection (at once when it has none). A
    // timeout or stop in `options`, or the host stopping, throws
    // std::system_error (timed_out or operation_canceled) and leaves the
    // connections alone.
    [[nodiscard]] task<void> wait_connections_closed(worker_ref caller, const listener_endpoint& endpoint, operation_options options = {}) &
        requires(!implicit_caller)
    {
        return do_wait_connections_closed(std::move(caller), endpoint, std::move(options));
    }
    [[nodiscard]] task<void> wait_connections_closed(const listener_endpoint& endpoint, operation_options options = {}) &
        requires(implicit_caller)
    {
        return do_wait_connections_closed(implicit_worker(), endpoint, std::move(options));
    }

    // Replaces the identity source (server_tls_config::identities_) of the
    // HTTPS listener `endpoint` names, for TLS over TCP and its HTTP/3
    // service; client_certificates_, minimum_version_, max_outgoing_records_
    // and ktls_ must equal the listener's (std::invalid_argument otherwise).
    // Credentials load on caller's blocking pool. Handshakes whose ClientHello
    // a worker processes afterwards select from the new set; established
    // connections keep their identity, and session caches and ticket keys stay.
    [[nodiscard]] task<void> replace_tls_identities(worker_ref caller, const listener_endpoint& endpoint, server_tls_config config) &
        requires(!implicit_caller)
    {
        return do_replace_tls_identities(std::move(caller), endpoint, std::move(config));
    }
    [[nodiscard]] task<void> replace_tls_identities(const listener_endpoint& endpoint, server_tls_config config) &
        requires(implicit_caller)
    {
        return do_replace_tls_identities(implicit_worker(), endpoint, std::move(config));
    }

    // Closes every protocol stream of the connection; false means no live
    // connection has this ID. IDs never name another connection.
    [[nodiscard]] task<bool> close_connection(worker_ref caller, std::uint64_t connection_id) &
        requires(!implicit_caller)
    {
        return do_close_connection(std::move(caller), connection_id);
    }
    [[nodiscard]] task<bool> close_connection(std::uint64_t connection_id) &
        requires(implicit_caller)
    {
        return do_close_connection(implicit_worker(), connection_id);
    }

#ifndef _WIN32
    // Duplicates (dup()) every worker's socket of the TCP service `endpoint`
    // names, and of its HTTP/3 service, into http_ or https_ and http3_ in
    // worker order -- what a process exec'd to take over the service passes as
    // listen_config::inherited_sockets_. The duplicates are not close-on-exec
    // and belong to the caller. QUIC connections do not move with the UDP
    // sockets. POSIX only: on Windows the acceptor owns one exclusive socket.
    [[nodiscard]] task<listener_sockets> duplicate_listener_sockets(worker_ref caller, const listener_endpoint& endpoint) const&
        requires(!implicit_caller)
    {
        return do_duplicate_listener_sockets(std::move(caller), endpoint);
    }
    task<listener_sockets> duplicate_listener_sockets(worker_ref, const listener_endpoint&) const&& = delete;

    [[nodiscard]] task<listener_sockets> duplicate_listener_sockets(const listener_endpoint& endpoint) const&
        requires(implicit_caller)
    {
        return do_duplicate_listener_sockets(implicit_worker(), endpoint);
    }
    task<listener_sockets> duplicate_listener_sockets(const listener_endpoint&) const&& = delete;
#endif

protected:
    explicit listener_controls(std::shared_ptr<detail::listener_backend> backend) noexcept :
        detail::listener_controls_base(std::move(backend)) {}
    ~listener_controls() = default;
    listener_controls(const listener_controls&) = delete;
    listener_controls& operator=(const listener_controls&) = delete;

private:
    [[nodiscard]] worker_ref implicit_worker() const noexcept {
        return static_cast<const derived_type&>(*this).worker();
    }
};

// Every observation and dispatch callback of one host: http_server's
// constructor, each http_server_group member's factory result, or
// application::callbacks(). An empty member installs nothing, and its path
// does no observation work.
struct http_server_callbacks final {
    // Serves every http_dispatch::request_stream listener (see
    // request_stream); a host with such a listener requires it.
    request_stream_callback request_stream_{};
    // Serves every connection_service (see
    // server_connection); a host with such a listener requires it.
    connection_callback connection_{};
    access_log_callback access_{};
    // Connections lost to an exception that escaped their session -- the
    // failures on_error cannot answer because the response is already
    // committed or the error handler itself failed. Without a callback they
    // are reported to stderr. A peer reset or close, or I/O this server
    // cancelled (stop, timeouts), is a normal end: neither delivered nor counted.
    connection_failure_callback connection_failure_{};
    // Every ClientHello a TLS listener receives, over TCP and for HTTP/3,
    // before certificate selection; a HelloRetryRequest yields a second record.
    tls_client_hello_callback tls_client_hello_{};
#if defined(RUVIA_ENABLE_HTTP2)
    // The decrypted input of every HTTP/2 connection -- TLS with ALPN h2 and
    // cleartext prior knowledge alike -- once per read, before parsing.
    http2_input_callback http2_input_{};
    // Typed frame and HPACK facts from the protocol parser, in wire order.
    http2_frame_callback http2_frame_{};
    http2_headers_callback http2_headers_{};
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    http3_frame_callback http3_frame_{};
    http3_field_callback http3_field_{};
#endif
    // Admission precedes TLS/HTTP processing. Open may return owned
    // per-connection state; close runs after retirement on the owning worker.
    connection_admission_callback connection_admission_{};
    connection_open_callback connection_open_{};
    connection_close_callback connection_close_{};
};

// Pre-start listener/trusted-proxy configuration and stop-request surface
// shared by http_server and http_server_group. Members are defined in the
// library and instantiated there for both standalone hosts.
template <typename derived_type>
class standalone_host_configuration {
public:
    // Before start only: stages owned listener configuration without loading
    // credentials; start() loads credentials and checks required callbacks.
    // append_listener(config) appends one staged listener; set_listeners()
    // replaces staged listeners; clear_listeners() clears staged listeners.
    // Runtime additions use add_listener().
    derived_type& append_listener(listen_config config) & RUVIA_LIFETIMEBOUND;
    derived_type& set_listeners(argument_list<listen_config> configs) & RUVIA_LIFETIMEBOUND;
    derived_type& clear_listeners() & RUVIA_LIFETIMEBOUND;

    // Before start only: assembles domain route declarations
    // (`void(ruvia::routes&)`) served by this host. Routes are compiled once
    // into one shared immutable plan; each worker constructs and owns its own
    // controller and middleware instances on its own event loop. Can be
    // combined with an http_dispatch::request_stream listener and a custom
    // `http_server_callbacks::request_stream_` callback on the same host.
    template <detail::route_configurator_callable fn_type>
    derived_type& routes(fn_type&& configure) & RUVIA_LIFETIMEBOUND {
        auto&& ref = configure;
        return apply_routes(detail::bind_route_configurator(ref));
    }
    derived_type& clear_routes() & RUVIA_LIFETIMEBOUND;

    // Before start only. Replaces the complete trusted set atomically on every
    // worker; invalid CIDRs leave it unchanged. An empty config or
    // clear_trusted_proxies() trusts no forwarded headers.
    derived_type& set_trusted_proxies(trusted_proxy_config config) & RUVIA_LIFETIMEBOUND;
    derived_type& clear_trusted_proxies() & RUVIA_LIFETIMEBOUND;

    // Before start only. Mounts or clears a shared static_root_publisher
    // served by routed listeners on this host.
    derived_type& set_static_root(static_root_publisher publisher) & RUVIA_LIFETIMEBOUND;
    derived_type& clear_static_root() & RUVIA_LIFETIMEBOUND;

    // Before start only. Replaces the host's environment snapshot exposed via
    // context::env() / worker_services::env() (empty by default).
    derived_type& set_env(ruvia::env environment) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const ruvia::env& env() const& noexcept RUVIA_LIFETIMEBOUND;
    const ruvia::env& env() const&& = delete;

    // Any thread; requests the stop of this host only, not of unrelated work
    // on the loop(s). Destruction requests the same stop. Caller loops must
    // keep running until shutdown() completes, or their own retirement has
    // joined the stop callback. shutdown() also requests it, then waits for
    // retirement.
    void request_stop() & noexcept;

private:
    friend derived_type;

    derived_type& apply_routes(route_configurator configure) &;

    standalone_host_configuration() = default;
    ~standalone_host_configuration() = default;
    standalone_host_configuration(const standalone_host_configuration&) = delete;
    standalone_host_configuration& operator=(const standalone_host_configuration&) = delete;
    standalone_host_configuration(standalone_host_configuration&&) = delete;
    standalone_host_configuration& operator=(standalone_host_configuration&&) = delete;
};

// One inbound service host on a caller-owned event loop. No application,
// business thread or process signal handler is involved. Windows listeners
// reuse the dedicated native acceptor. Runtime scheduling fields in
// server_config belong to the caller's loop; limits apply here to this one
// worker. The host owns callbacks until every session has retired; they are
// released on the loop once shutdown has joined every session.
// Runtime listener controls come from listener_controls<http_server, true>;
// middleware, worker capabilities, worker state, fallback handlers and rate
// limits come from dispatch_configuration<http_server>; pre-start listener,
// route, static-root, env, trusted-proxy configuration and request_stop() come
// from standalone_host_configuration<http_server>.
class http_server final
    : public listener_controls<http_server, true>,
      public dispatch_configuration<http_server>,
      public standalone_host_configuration<http_server> {
public:
    explicit http_server(worker_ref worker);
    http_server(worker_ref worker, http_server_callbacks callbacks, server_config config = {});
    ~http_server();
    http_server(const http_server&) = delete;
    http_server& operator=(const http_server&) = delete;
    http_server(http_server&&) = delete;
    http_server& operator=(http_server&&) = delete;

    // Stages or adds a TCP/TLS service without binding a listening socket.
    // Its TCP endpoints identify it for adopt(); HTTP/3, inherited listeners and
    // automatic redirects require append_listener() / set_listeners() instead.
    [[nodiscard]] task<void> add_connection_service(listen_config config) &;
    // Takes ownership even on failure. The socket must be connected and not
    // associated with another Windows IOCP; it is first bound to this loop.
    // Serves any running TCP service `service` names -- a connection service
    // or a listener -- with the same admission, PROXY header, TLS handshake,
    // budgets, timeouts and session drivers as a connection it accepted
    // itself. Owner loop, after start().
    [[nodiscard]] task<void> adopt(const listener_endpoint& service, native_socket socket, adopt_options options = {}) &;

    // Owner loop only. Starts every staged service once; a failure closes and
    // joins all prepared resources before propagating. An empty host may start
    // and have services added later.
    [[nodiscard]] task<void> start() &;
    [[nodiscard]] task<void> shutdown() &;
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

private:
    friend class dispatch_configuration<http_server>;
    friend class standalone_host_configuration<http_server>;
    friend struct detail::capability_host_access;

    explicit http_server(std::shared_ptr<detail::http_server_group_state> state);
    void edit_configuration(function_ref<void(detail::app_configuration&)> edit);
    void require_stopped(const char* running_message = "cannot configure capability after HTTP server startup") const;
    [[nodiscard]] worker_capability_catalog capabilities() const;
    [[nodiscard]] bool try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) &;

    // A one-member http_server_group_state: one implementation serves both hosts.
    std::shared_ptr<detail::http_server_group_state> state_;
};

// Builds one worker's callbacks; see http_server_group.
using http_server_callbacks_factory = move_only_function<http_server_callbacks(const worker_ref&)>;
// A service shared by caller-owned loops. Configuration before start does not
// require the loops to be driven. Controls suspend without blocking member
// loops and resume on the explicit caller worker (which may itself be a
// member). Drive live loops until shutdown completes. request_stop() never stops
// caller loops; member retirement stops the group.
// Runtime listener controls come from listener_controls<http_server_group>;
// middleware, worker capabilities, worker state, fallback handlers and rate
// limits come from dispatch_configuration<http_server_group>; pre-start
// listener, route, static-root, env, trusted-proxy configuration and
// request_stop() come from standalone_host_configuration<http_server_group>.
//
// Each member serves its connections with its own callbacks, which the
// factory builds. The first start() or add_connection_service() builds
// callbacks once per member, in member order, on each member's own loop
// thread before preparing any listener (never concurrently). It destroys the
// factory before that first operation completes or fails. Every member must
// set the same callback members (presence, not targets), or the operation
// throws std::invalid_argument. Shared thread-safe targets remain supported.
// A throwing factory fails that operation and closes every member; callbacks
// already built retire on their own loops after their sessions, as at shutdown.
class http_server_group final
    : public listener_controls<http_server_group>,
      public dispatch_configuration<http_server_group>,
      public standalone_host_configuration<http_server_group> {
public:
    explicit http_server_group(argument_list<worker_ref> workers);
    http_server_group(argument_list<worker_ref> workers, http_server_callbacks_factory callbacks, server_config config = {});
    ~http_server_group();
    http_server_group(const http_server_group&) = delete;
    http_server_group& operator=(const http_server_group&) = delete;
    http_server_group(http_server_group&&) = delete;
    http_server_group& operator=(http_server_group&&) = delete;

    [[nodiscard]] task<void> add_connection_service(worker_ref caller, listen_config config) &;
    // Ensures every member's callbacks are built, then prepares every worker
    // before opening any listener; failure rolls back the whole host without
    // cancelling unrelated caller work.
    [[nodiscard]] task<void> start(worker_ref caller) &;
    // Explicit target worker; takes socket ownership even when rejected.
    // As http_server::adopt() otherwise.
    [[nodiscard]] task<void> adopt(worker_ref caller, std::size_t worker_index, const listener_endpoint& service, native_socket socket, adopt_options options = {}) &;
    [[nodiscard]] task<void> shutdown(worker_ref caller) &;
    [[nodiscard]] std::size_t worker_count() const noexcept;
    [[nodiscard]] const worker_ref& worker(std::size_t index) const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker(std::size_t) const&& = delete;

private:
    friend class dispatch_configuration<http_server_group>;
    friend class standalone_host_configuration<http_server_group>;
    friend struct detail::capability_host_access;

    explicit http_server_group(std::shared_ptr<detail::http_server_group_state> state);
    void edit_configuration(function_ref<void(detail::app_configuration&)> edit);
    void require_stopped(const char* running_message = "cannot configure capability after HTTP server group startup") const;
    [[nodiscard]] worker_capability_catalog capabilities() const;
    [[nodiscard]] bool try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) &;

    std::shared_ptr<detail::http_server_group_state> state_;
};

}  // namespace ruvia
