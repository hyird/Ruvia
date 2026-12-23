#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/ip_address.h"
#include "ruvia/tls_config.h"

namespace ruvia {

// A socket handle as the platform names it: a file descriptor on POSIX, a
// SOCKET on Windows.
#ifdef _WIN32
using native_socket = std::uintptr_t;
#else
using native_socket = int;
#endif

// Already-bound sockets of one listen_config's services: listening TCP
// sockets for http_ and https_, bound UDP sockets for http3_. On POSIX a
// non-empty vector holds one descriptor per worker in worker order. On
// macOS the TCP descriptors can share an accept queue. On Windows the
// vector holds the one socket the acceptor thread owns. See listen_config::inherited_sockets_ and
// application::duplicate_listener_sockets().
// When http_ and https_ name the same port there is one TCP socket group,
// held only in https_; http_ must be empty for inheritance.
struct listener_sockets final {
    std::vector<native_socket> http_{};
    std::vector<native_socket> https_{};
    std::vector<native_socket> http3_{};
};

// What a listener serves on the connections it accepts.
enum class listener_dispatch : std::uint8_t {
    // HTTP through the application's routes, middleware and controllers.
    // Only application has routes; http_server and http_server_group reject
    // it (their request_stream callback may await router::dispatch()).
    routes,
    // The host's request_stream callback (http_server_callbacks::request_stream_)
    // receives each HTTP request --
    // HTTP/1.1, HTTP/2 and HTTP/3 alike -- as a request_stream.
    request_stream,
    // The host's connection callback (http_server_callbacks::connection_)
    // receives each accepted connection
    // -- on a TLS listener once its handshake completed -- as a byte stream
    // (server_connection); the server parses no HTTP on it.
    connection,
};

// One bind address with optional HTTP, HTTPS and HTTP/3 service ports,
// independent of the wire protocol. application validates and expands this
// value atomically. An omitted port disables that service. auto_https_redirect_
// targets the HTTPS service port. POSIX listeners require SO_REUSEADDR and
// SO_REUSEPORT. Workers bind independently except for TCP on macOS, where
// they share an accept queue. On Windows the acceptor binds exclusively
// (SO_EXCLUSIVEADDRUSE, see application_worker_config::worker_count_). inherited_sockets_
// replaces either binding with sockets bound elsewhere.
struct listen_config final {
    // Numeric IPv4 or IPv6 bind address, normalized when application::listen consumes
    // this configuration.
    borrowed_text address_{"0.0.0.0"};
    // 未设置时保留操作系统默认；显式值仅接受 IPv6 地址，绑定前同时
    // 应用于 TCP 与 QUIC UDP。继承 socket 必须已经具有相同的值。
    std::optional<bool> ipv6_only_{};
    // Values are checked before narrowing; an enabled service must be non-zero.
    std::optional<port_number> http_{};
    std::optional<port_number> https_{};
    // Equal HTTP and HTTPS ports share one physical TCP listener. Before
    // consuming input, first byte 0x16 selects TLS; every other byte selects
    // plaintext, including for connection dispatch. Detection shares the TLS
    // handshake deadlines; TLS failures never retry as plaintext. Distinct
    // ports keep their strict plaintext / TLS behavior.
    // HTTP/3 (RFC 9114) over QUIC on this UDP port, serving the HTTPS
    // listener's tls_ identities with TLS 1.3 and ALPN "h3" only. Requires
    // https_ and a build with RUVIA_ENABLE_HTTP3; it may equal the https_
    // number, since UDP and TCP ports are distinct. Every response of the
    // HTTPS listener (HTTP/1.1 and HTTP/2) then advertises it with
    // `Alt-Svc: h3=":<port>"; ma=<http3_alt_svc_max_age_>` (RFC 7838 §3)
    // unless the application set its own Alt-Svc field. POSIX workers each
    // bind the UDP port with SO_REUSEPORT and steer packets of a connection
    // to the worker that owns it by its connection ID. On Windows the
    // acceptor thread owns the UDP socket exclusively: it steers each packet
    // to the worker its connection ID names, a new connection's Initial to
    // the worker a keyed hash of the client's chosen ID selects (so its
    // retransmissions reach the same worker), and sends the datagrams workers
    // hand back through a bounded queue -- one past the bound is lost, as UDP
    // may lose any. Active client connection migration and NAT rebinding are
    // supported, 0-RTT is opt-in via http3_early_data_, stateless Retry address
    // validation is opt-in via http3_retry_, Stateless Reset is sent for
    // retired server connection IDs, and CONNECT, RFC 9220 WebSocket and
    // RFC 9297/9298 CONNECT-UDP / HTTP Datagrams are supported. The server
    // limits apply per request stream as for HTTP/2: idle_timeout_ governs an
    // idle connection, the advertised QUIC max_idle_timeout exceeds it by two
    // connection_scan_interval_ plus the 2 s close grace so the drain below
    // ends first (a peer advertising less still bounds it, RFC 9000 §10.1),
    // header_completion_timeout_ bounds the handshake, and a request body or an
    // output wait (the peer not acknowledging) that outlasts its timeout
    // resets only that stream with H3_REQUEST_CANCELLED. A request cap or
    // connection timeout sends the shutdown-notice GOAWAY, the final GOAWAY
    // after min(1 s, three probe timeouts), then CONNECTION_CLOSE with
    // H3_NO_ERROR once every admitted stream closed (RFC 9114 §5.2);
    // application::request_stop() sends CONNECTION_CLOSE(H3_NO_ERROR) at once.
    std::optional<port_number> http3_{};
    // Alt-Svc freshness lifetime (RFC 7838 §3 "ma"); must be positive.
    std::chrono::seconds http3_alt_svc_max_age_{std::chrono::hours(24)};
    // Enable replayable QUIC 0-RTT; unsafe methods are rejected with 425.
    bool http3_early_data_{false};
    // Require stateless QUIC Retry address validation before opening a session.
    bool http3_retry_{false};
    tls_config tls_{};
    bool auto_https_redirect_{false};
    // On a shared HTTP/HTTPS port only plaintext connections redirect; TLS
    // connections serve normally, including HTTP/2 and any paired HTTP/3.
    // Applies to the http_, https_ and http3_ services alike; with
    // auto_https_redirect_ the http_ service only redirects.
    // listener_dispatch::connection rejects http3_ and auto_https_redirect_
    // (std::invalid_argument), since neither serves a byte stream.
    // Unset: application serves routes; http_server and http_server_group
    // derive it from their callbacks -- request_stream when only
    // request_stream_ is set, connection when only connection_ is set -- and
    // reject (std::invalid_argument) a listener whose host sets both or
    // neither. An explicit value whose callback is absent is rejected too.
    // Standalone hosts resolve and check it when the listener is loaded:
    // start() for listen(), the call itself for add_listener(),
    // prepare_listeners() and add_connection_service().
    std::optional<listener_dispatch> dispatch_{};
    // Every connection of the TCP services must begin with a PROXY protocol
    // header (HAProxy PROXY protocol v1 or v2); nothing is guessed, and a
    // connection without a valid header is closed before TLS or HTTP. The
    // Header limit: 4096 bytes (v1: 107 bytes). The absolute deadline is the
    // smaller of header_completion_timeout_ and a configured
    // request_header_timeout_. A PROXY command's
    // source becomes the connection's remote endpoint for every consumer --
    // admission, open/close events, connection_info, access logs, rate limiting and
    // the trusted-proxy check; a LOCAL command, or an address family without
    // IP endpoints, keeps the real peer. The local endpoint stays the
    // socket's. Rejected (std::invalid_argument) with http3_, which has no
    // byte stream to carry it.
    bool proxy_protocol_{false};
    // Sockets that replace binding the services they name, for example ones
    // another process exported with application::duplicate_listener_sockets()
    // and passed across exec. Each must already serve its service on address_
    // and the configured port -- http_ and https_ sockets listening TCP,
    // http3_ sockets bound UDP; a wildcard address_ matches a wildcard bind --
    // and a non-empty vector requires its service. Listener configuration
    // calls take custody and mark new handles close-on-exec (non-inheritable
    // on Windows). A duplicate handle or failed check throws
    // std::invalid_argument. Failure closes only the new handles from that
    // call, never a handle the host already holds for a staged listener.
    // An empty vector binds as usual.
    // The next run() consumes them, whatever its outcome, and later runs
    // bind; handles listen() replaces unconsumed close. On POSIX a vector
    // holds one socket per worker, else run() (or add_listener()) throws
    // std::invalid_argument; socket i serves worker i, and for http3_ it must
    // be the i-th member of its SO_REUSEPORT group, as
    // duplicate_listener_sockets() returns them, or QUIC packets reach their
    // connection's worker only through the user-space hand-over. On Windows a
    // vector holds at most one socket (std::invalid_argument otherwise), which
    // the acceptor thread uses as it would a socket it bound; a socket another
    // process associated with an I/O completion port cannot be adopted, which
    // fails startup.
    // A shared HTTP/HTTPS port accepts TCP handles only in https_; a non-empty
    // http_ vector is rejected.
    std::optional<listener_sockets> inherited_sockets_{};
};

// Names one TCP service a listen_config enabled: its address_, normalized
// the same way, and its http_ or https_ port. A paired HTTP/3 service is
// reached through its HTTPS endpoint.
struct listener_endpoint final {
    borrowed_text address_{"0.0.0.0"};
    port_number port_{};
};

struct listener_remove_options final {
    // 按稳定监听身份立即关闭所有既有连接（包括 TLS、多路复用与升级）。
    // 默认只停止新接入；相同端点后来新增的监听不受影响。
    bool close_connections_{false};
};

// How adopt() takes over a connection something else accepted, and possibly
// already read from.
struct adopt_options final {
    // Bytes already read from the socket, in order, before any byte still in
    // it. The service consumes them first, exactly as if read from the socket:
    // a PROXY header on a proxy_protocol_ service, TLS detection and the
    // ClientHello, or HTTP/1, HTTP/2 or connection-callback input. Copied
    // before adopt() returns (before its task starts, for the group).
    std::span<const std::byte> prefix_{};
    // Replaces the socket's peer as the connection's remote endpoint, for
    // example after the caller parsed a PROXY header itself. A PROXY header
    // the service itself parses still takes precedence.
    std::optional<ip_endpoint> remote_{};
};

// Live connections of one serving or removed-but-not-retired listener, named
// as its listener_endpoint: the normalized address_ text and its http_ or
// https_ port. A paired HTTP/3 service's QUIC connections count under its
// HTTPS endpoint.
struct listener_stats final {
    ip_address address_{};
    port_number port_{};
    std::size_t active_connections_{0};
};

// HTTP serving counters, for health checks and metrics. Cumulative since the
// worker started and never reset, except active_connections_ and listeners_,
// which are gauges. Every host's stats() sums these across its workers; each
// field is sampled independently, so treat them as a set of gauges rather
// than one snapshot.
//
// These make a server observable without installing any callback: on_error sees
// request failures and connection_failure_ sees lost connections, but neither
// answers "how many, since when".
struct http_server_stats final {
    // One entry per listener in listener order, with the connections it
    // admitted that are still live. A removed listener stays listed until
    // its last connection ended.
    std::vector<listener_stats> listeners_{};
    // Connections held right now, against server_config::max_connections_per_worker_.
    std::size_t active_connections_{0};
    // Connections closed on accept because that budget was full and no idle
    // connection could give up its slot (an idle one evicted to admit a new
    // connection is not counted). A rising count means the server is shedding
    // load rather than queueing it.
    std::size_t connections_refused_{0};
    // Connections lost to an exception, as delivered to connection_failure_
    // (peer resets and closes and server-cancelled I/O are not failures).
    std::size_t connection_failures_{0};
    // Accept attempts or session starts that failed, excluding peer disconnects
    // and our own cancellation. Fatal listener failures also stop the worker.
    std::size_t accept_failures_{0};
    // Failures that escaped to the worker's io_context and stopped it.
    std::size_t worker_failures_{0};
    // Document-root refresh passes whose replacement index could not be built
    // or adopted. The application runs one refresher however many workers it
    // has, so each failed pass counts once. The previous complete snapshot
    // remains active; this counter makes filesystem/permission failures
    // observable without taking a worker down, and each failure's cause goes
    // to the rate-limited unhandled-failure report (stderr).
    std::size_t document_root_refresh_failures_{0};
};

}  // namespace ruvia
