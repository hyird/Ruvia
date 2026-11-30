#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>

#include "connection_lifecycle.h"
#include "connection_scanner.h"
#include "http1_session_state.h"
#include "http_server.h"
#include "server_listener.h"
#include "server_options.h"
#include "server_socket_stream.h"
#include "stop_token.h"
#include "task.h"
#include "task_scope.h"
#include "tls_server.h"
#include "worker_ref.h"
#include "worker_signal.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "context_access.h"
#endif
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "windows_acceptor.h"
#endif

// One worker's listeners, admitted connections and session assembly.
namespace ruvia::detail {

using tcp_socket_type = asio::ip::tcp::socket;
class accepted_connection_lease;
class context_services;
template <typename stream_type>
struct http1_connection_session;
class route_table;
struct server_connection_fields;
class worker_capabilities;

// Owns one admitted socket and its connection_slot as one linear value. The
// slot is acquired only after socket configuration succeeds, then moves into
// the lazy session task before task_scope::spawn. If coroutine allocation or
// spawn throws, destroying that cold ownership chain closes the socket first
// and releases the count second.
class accepted_connection_lease final {
public:
    accepted_connection_lease(asio::ip::tcp::socket socket, connection_count& count, connection_lifecycle lifecycle) noexcept :
        slot_(count),
        socket_(std::move(socket)),
        lifecycle_(std::move(lifecycle)) {
        lifecycle_.bind_transport(connection_transport::tcp(socket_));
    }

    accepted_connection_lease(const accepted_connection_lease&) = delete;
    accepted_connection_lease& operator=(const accepted_connection_lease&) = delete;
    accepted_connection_lease(accepted_connection_lease&& other) noexcept :
        slot_(std::move(other.slot_)),
        socket_(std::move(other.socket_)),
        lifecycle_(std::move(other.lifecycle_)) {
        lifecycle_.bind_transport(connection_transport::tcp(socket_));
    }
    accepted_connection_lease& operator=(accepted_connection_lease&&) = delete;

    ~accepted_connection_lease() {
        // Session bodies may close their socket before deferred frame retirement.
        // Keep the count until retirement, and close cold tasks or early exits here.
        if (socket_.is_open()) {
            std::error_code ignored;
            socket_.close(ignored);
        }
    }

    [[nodiscard]] asio::ip::tcp::socket& socket() & noexcept {
        return socket_;
    }
    asio::ip::tcp::socket& socket() && = delete;
    [[nodiscard]] connection_lifecycle& lifecycle() noexcept {
        return lifecycle_;
    }

private:
    // Declared first: released after the socket closes.
    connection_slot slot_;
    asio::ip::tcp::socket socket_;
    connection_lifecycle lifecycle_;
};

// What serve_requests hands back to run_stream when the connection stays open:
// no input is left buffered (the next request is awaited without a work set),
// or a complete prior-knowledge HTTP/2 preface is pending in the work set's
// read buffer (RFC 9113 §3.3).
enum class http1_serve_handoff : std::uint8_t {
    await_request,
    cleartext_http2,
};

#if !defined(_WIN32)
// One worker's dup()s of a listener's sockets; udp_ is invalid without an
// HTTP/3 service.
struct listener_socket_duplicates final {
    native_socket tcp_{invalid_native_socket};
    native_socket udp_{invalid_native_socket};
};
#endif

// Worker-local listeners, connection resources and session assembly. The
// surrounding runtime owns lifecycle phases and the scope joining every task.
// Admission runs open -> stop, and stopping closes every connection at once:
// there is no drain. On POSIX each worker binds every TCP listener with
// SO_REUSEPORT and accepts on its own event loop; on Windows the
// application's acceptor accepts and hands each socket over (adopt_socket).
// A TLS listener with an HTTP/3 service also gets a QUIC endpoint
// (http3_endpoint), which admits and stops the same way.
//
// Listener slots are numbered alike on every worker (and in the Windows
// acceptor) and never reused within a run, so a hand-over queued for a
// removed listener cannot reach another. A listener added while running is
// prepared (bound, not admitting) on every worker before any opens it; a
// removed one stops admitting at once and retires -- slot emptied, its
// session configuration destroyed -- once every task it owns has ended.
class worker_connections final {
public:
    worker_connections(asio::io_context& io, const worker_ref& worker_value, const route_table& routes_value, worker_capabilities& capabilities, http_server_options& options, const stop_token& stop_token_value, http_server_worker_state& state_value, task_scope& tasks, std::span<const http_server_listener_definition> listeners, worker_failure_sink failure, std::size_t worker_index
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        http3_worker_placement http3_placement
#endif
    );
    worker_connections(const worker_connections&) = delete;
    worker_connections& operator=(const worker_connections&) = delete;
    void prepare();
    void open_admission() noexcept;
    // Worker thread, once the worker state left running: stops admission and
    // closes every connection at once.
    void stop() noexcept;
    void retire_tls() noexcept;
    // Worker thread: listener `listener_index` -- TLS over TCP and its
    // HTTP/3 service alike -- selects every later handshake's identity from
    // `identities`.
    void adopt_tls_identities(std::size_t listener_index, std::shared_ptr<const http_server_tls_identities> identities) noexcept;
    // Worker thread, the controls of application::add_listener(): prepares
    // `definition` in slot `index` as prepare() would -- TLS contexts, bound
    // or adopted sockets, the HTTP/3 endpoint in slot `http3_index` -- without
    // admitting, or throws with the slot left empty.
    void prepare_listener(std::size_t index, std::optional<std::size_t> http3_index, const http_server_listener_definition& definition, bool externally_accepted = false
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        http3_worker_directory* directory = nullptr
#endif
    );
    void prepare_listener(std::size_t index, std::optional<std::size_t> http3_index, const http_server_listener_definition& definition, bool externally_accepted, prepared_http_server_session session
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        http3_worker_directory* directory = nullptr
#endif
    );
    // 唤醒准备阶段已经创建的接入任务；提交不再分配监听资源。
    void open_listener(std::size_t index) noexcept;
    // Closes the sockets of a listener prepared but never opened and retires
    // it; an empty slot is left alone.
    void discard_listener(std::size_t index, std::shared_ptr<void> receipt = {}) noexcept;
    // application::remove_listener(): stops admitting listener `index` and
    // closes its TCP socket at once, holding `receipt` until its accept loop
    // exited. Its connections are served on; its HTTP/3 endpoint stops
    // admitting and closes its socket after its last connection.
    void remove_listener(std::size_t index, std::shared_ptr<void> receipt, listener_remove_options options = {}) noexcept;
#if !defined(_WIN32)
    // application::duplicate_listener_sockets(): this worker's sockets of
    // listener `index`, duplicated. Throws std::logic_error when it no longer
    // admits.
    [[nodiscard]] listener_socket_duplicates duplicate_listener(std::size_t index);
#endif
    // Takes an already accepted native socket, including ownership on failure.
    // It first binds that socket to this worker's execution context.
    void adopt_connection(std::size_t index, native_socket socket, adopt_options options = {});
    [[nodiscard]] http_server_stats stats() const;
    [[nodiscard]] std::shared_ptr<connection_count> listener_connections(const asio::ip::tcp::endpoint& endpoint) const;
    // Owning worker only; false for an unknown or retired connection ID.
    [[nodiscard]] bool close_connection(std::uint64_t id) noexcept;
#if defined(_WIN32)
    // This worker as the acceptor's hand-over target.
    [[nodiscard]] windows_acceptor::business_worker acceptor_target() noexcept;
    void bind_acceptor(windows_acceptor& acceptor) noexcept {
#if defined(RUVIA_ENABLE_HTTP3)
        http3_placement_.acceptor_ = &acceptor;
        http3_services_.placement_.acceptor_ = &acceptor;
#else
        (void)acceptor;
#endif
    }
#endif

private:
    struct listener final {
        listener(asio::io_context& io, const worker_ref& worker_value, const http_server_listener_definition& definition, prepared_http_server_session session = {}) :
            session_owner_(std::move(session)),
            session_(session_owner_ ? *session_owner_ : inline_session_.emplace(definition)),
            endpoint_(definition.endpoint_),
            tasks_(worker_value),
            retired_(worker_value),
            activated_(worker_value)
#if !defined(_WIN32)
            ,
            socket_(io),
            inherited_(definition.inherited_sockets_)
#endif
        {
#if defined(_WIN32)
            (void)io;
#endif
        }

        prepared_http_server_session session_owner_;
        std::optional<http_server_session_config> inline_session_;
        http_server_session_config& session_;
        asio::ip::tcp::endpoint endpoint_;
        // Its accept loop, sessions and HTTP/3 endpoint tasks, all joined
        // before the listener is destroyed: they borrow session_.
        task_scope tasks_;
        // Notified once removal or the worker's stop ended admission.
        worker_signal retired_;
        worker_signal activated_;
        // Stops un-admitted PROXY-protocol preface reads on listener removal.
        stop_source admission_stop_;
        // 取消准备持有至该监听的全部任务已 join；强制移除不等待调用它的会话自身。
        std::shared_ptr<void> retirement_receipt_;
#if defined(RUVIA_ENABLE_HTTP3)
        std::optional<std::size_t> http3_index_;
#endif
#if !defined(_WIN32)
        asio::ip::tcp::acceptor socket_;
        // Until preparation claimed this worker's sockets.
        std::shared_ptr<inherited_listener_sockets> inherited_;
        // A removal's, until the accept loop exited.
        std::shared_ptr<void> removal_receipt_;
        bool accepting_{false};
#endif
        // From preparation on, a task awaits retired_ to retire the listener.
        bool prepared_{false};
        // From opening until removal or the worker's stop.
        bool admitting_{false};
        bool externally_accepted_{false};
    };
#if defined(RUVIA_ENABLE_HTTP3)
    void add_http3_endpoint(std::size_t listener_index, std::size_t http3_index);
    void receive_http3_handoff(std::size_t listener_index, http3_handoff_datagram& datagram) noexcept;
#endif
    // Builds the listener's TLS contexts, binds or adopts its sockets and
    // starts the task that retires it.
    void prepare_listener_resources(std::size_t index);
    void start_listener(std::size_t index) noexcept;
    void close_listener_sockets(listener& configured) noexcept;
    // Awaits the listener's retired_, joins its tasks, then empties its slot.
    task<void> retire_listener(std::size_t index);
#if defined(_WIN32)
    // The worker thread: binds a socket the acceptor accepted to this
    // worker's io_context (its first IOCP association) and serves it.
    void adopt_socket(std::size_t listener_index, windows_accepted_socket accepted);
#else
    void close_listeners() noexcept;
    task<void> run_accept_loop(std::size_t index);
#endif
    void report_accept_failure(std::exception_ptr failure, bool fatal) noexcept;
    task<void> rotate_tls_ticket_keys();
    class pending_preparation_lease final {
    public:
        explicit pending_preparation_lease(std::size_t& count) noexcept :
            count_(&count) {
            ++*count_;
        }
        pending_preparation_lease(pending_preparation_lease&& other) noexcept :
            count_(std::exchange(other.count_, nullptr)) {}
        pending_preparation_lease(const pending_preparation_lease&) = delete;
        pending_preparation_lease& operator=(const pending_preparation_lease&) = delete;
        pending_preparation_lease& operator=(pending_preparation_lease&&) = delete;
        ~pending_preparation_lease() {
            release();
        }
        void release() noexcept {
            if (auto* target = std::exchange(count_, nullptr)) {
                --*target;
            }
        }

    private:
        std::size_t* count_{nullptr};
    };
    void accept_socket(std::size_t index, tcp_socket_type socket, adopt_options options = {});
    task<void> prepare_connection(std::size_t index, pending_preparation_lease pending, tcp_socket_type socket, std::vector<std::byte> prefix, std::optional<ip_endpoint> remote);
    void admit_socket(std::size_t index, tcp_socket_type socket, std::optional<ip_endpoint> remote, std::vector<std::byte> prefix, std::size_t bytes_read = 0);
    // `remote` is the peer accept_socket() read before the socket moved into
    // the lease; absent when the socket no longer knew its peer.
    task<void> run_session(http_server_session_config& listener, accepted_connection_lease connection, std::optional<asio::ip::tcp::endpoint> remote, std::uint64_t connection_id, std::vector<std::byte> prefix);
    task<void> run_tls_session(http_server_session_config& listener, accepted_connection_lease connection, std::optional<asio::ip::tcp::endpoint> remote, std::uint64_t connection_id, std::vector<std::byte> prefix);
    void report_session_failure(tcp_socket_type& socket, std::string_view remote_address, std::exception_ptr failure) noexcept;
    template <typename stream_type>
    task<http_connection_close> run_stream(http_server_session_config& listener_value, stream_type& stream, tcp_socket_type& socket, context_services services);
#if defined(RUVIA_ENABLE_HTTP2)
    template <typename stream_type>
    task<http_connection_close> run_http2(stream_type& stream, tcp_socket_type& socket, context_services services);
#endif
    // A listener_dispatch::connection listener's connection: the host's connection_ callback
    // owns it until its task completes. `fields` names everything but the
    // local endpoint, which this reads from `socket`.
    template <typename stream_type>
    task<void> serve_connection(stream_type& stream, tcp_socket_type& socket, server_connection_fields fields);
    template <typename stream_type>
    task<std::variant<http1_serve_handoff, http_connection_close>> serve_requests(http1_connection_session<stream_type>& session, connection_work_set& work_set);
    asio::io_context& io_;
    const worker_ref& worker_;
    const route_table& routes_;
    worker_capabilities& capabilities_;
    http_server_options& options_;
    const stop_token& stop_token_;
    http_server_worker_state& state_;
    task_scope& tasks_;
    worker_failure_sink failure_;
    // This worker's position among the application's workers: the inherited
    // socket of each listener it claims.
    std::size_t worker_index_;
    // Indexed by listener slot; empty once a listener retired or failed to
    // prepare.
    std::vector<std::unique_ptr<listener>> listeners_;
    connection_scanner scanner_;
    // Caller-thread statistics and the Windows acceptor's balancing read it.
    connection_count connection_count_;
    struct listener_gauge final {
        listener_gauge(const asio::ip::tcp::endpoint& endpoint, connection_count& total) :
            endpoint_(endpoint),
            count_(&total) {}
        asio::ip::tcp::endpoint endpoint_;
        connection_count count_;
        std::atomic<bool> serving_{false};
        std::atomic<bool> published_{false};
    };
    void prepare_listener_gauge(std::size_t index, const asio::ip::tcp::endpoint& endpoint);
    mutable std::mutex gauges_mutex_;
    std::vector<std::shared_ptr<listener_gauge>> gauges_{};
    connection_id_sequence connection_ids_;
    connection_registry registry_;
    std::atomic<std::size_t> refused_{};
    std::atomic<std::size_t> failures_{};
    std::atomic<std::size_t> accept_failures_{};
    std::size_t pending_preparations_{0};
    bool rotating_ticket_keys_{false};
#if defined(RUVIA_ENABLE_HTTP3)
    http3_worker_placement http3_placement_;
    http3_worker_services http3_services_;
    bool http3_attached_{false};
    // Indexed by HTTP/3 slot, like listeners_. Declared last: destroyed
    // before every service its connections borrow.
    std::vector<std::unique_ptr<http3_endpoint>> http3_endpoints_;
#endif
};

}  // namespace ruvia::detail

#if defined(RUVIA_ENABLE_HTTP2)

namespace ruvia::detail {

// What an HTTP/2 session needs from the server that accepted the connection.
// context_services is copied per session; the remaining dependencies are stable
// server-owned borrows that cannot be absent or rebound.
class http2_sans_io_session_context final {
public:
    http2_sans_io_session_context(context_services services, const http_server_options& options, connection_scanner::entry& scanner_entry) :
        services_(std::move(services)),
        options_(options),
        scanner_entry_(scanner_entry) {}

    [[nodiscard]] const http_server_options& options() const& noexcept RUVIA_LIFETIMEBOUND {
        return options_;
    }
    const http_server_options& options() const&& = delete;

    [[nodiscard]] connection_scanner::entry& scanner_entry() const& noexcept RUVIA_LIFETIMEBOUND {
        return scanner_entry_;
    }
    connection_scanner::entry& scanner_entry() const&& = delete;

    [[nodiscard]] const context_services& services() const& noexcept RUVIA_LIFETIMEBOUND {
        return services_;
    }
    const context_services& services() const&& = delete;

private:
    context_services services_;
    const http_server_options& options_;
    connection_scanner::entry& scanner_entry_;
};

// HTTP/2 supports exactly the two transports owned by the Web server. Keeping
// these concrete overloads out of headers prevents every server/test consumer
// from instantiating the complete session coroutine again. The result is
// notify when the peer ended its input cleanly, linger when the session ended
// with GOAWAY (a completed drain or a connection error), otherwise abort.
[[nodiscard]] task<http_connection_close> run_http2_sans_io_session(inbound_socket_stream& stream, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes = {});

[[nodiscard]] task<http_connection_close> run_http2_sans_io_session(server_tls_stream& stream, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes = {});

}  // namespace ruvia::detail

#endif
