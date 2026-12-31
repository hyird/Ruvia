#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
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

// A freshly bound ephemeral TCP listener socket group (port 0 resolved by the
// OS) ready to hand directly into listen_config::inherited_sockets_ without a
// bind/close port-reservation race. Destroying an unconsumed object closes any
// sockets still owned by it.
class ephemeral_tcp_listener final {
public:
    ephemeral_tcp_listener() noexcept = default;
    ephemeral_tcp_listener(const ephemeral_tcp_listener&) = delete;
    ephemeral_tcp_listener& operator=(const ephemeral_tcp_listener&) = delete;
    ephemeral_tcp_listener(ephemeral_tcp_listener&& other) noexcept;
    ephemeral_tcp_listener& operator=(ephemeral_tcp_listener&& other) noexcept;
    ~ephemeral_tcp_listener();

    [[nodiscard]] port_number port() const noexcept {
        return port_;
    }

    // Transfers the listening sockets into listener_sockets::http_ (for a
    // plaintext listener) or listener_sockets::https_ (for a TLS or shared
    // mixed listener), leaving this holder empty.
    [[nodiscard]] listener_sockets take_http_sockets() && noexcept;
    [[nodiscard]] listener_sockets take_https_sockets() && noexcept;

private:
    friend ephemeral_tcp_listener bind_ephemeral_tcp_listener(borrowed_text address, std::size_t worker_count, std::optional<bool> ipv6_only);

    void close_all() noexcept;

    port_number port_{0};
    std::vector<native_socket> sockets_{};
};

// Binds an OS-assigned ephemeral TCP port on `address` for `worker_count`
// workers (one SO_REUSEPORT socket per worker on Linux, one on Windows,
// one shared accept queue on macOS). Handles are non-inheritable across exec.
// Use take_http_sockets() / take_https_sockets()
// to pass the sockets into listen_config::inherited_sockets_.
[[nodiscard]] ephemeral_tcp_listener bind_ephemeral_tcp_listener(borrowed_text address = "127.0.0.1", std::size_t worker_count = 1, std::optional<bool> ipv6_only = std::nullopt);

// 省略时，application 和启动时已配置 routes() 的独立宿主使用 routes，
// 其余独立宿主使用 request_stream。显式选择只作用于该服务，不做回退。
// 原始连接是独立服务，不参与 HTTP 分派。
enum class http_dispatch : std::uint8_t {
    routes,
    request_stream,
};

struct http_service final {
    port_number port_{};
    std::optional<http_dispatch> dispatch_{};
    bool proxy_protocol_{false};
};

// TCP 必须先接收完整的 PROXY v1/v2 头，再检测 TLS 或解析 HTTP；不猜测、不降级。
// PROXY 命令的源地址替代真实对端，LOCAL 或没有 IP 端点时保留真实对端。
struct proxy_protocol final {};

#if defined(RUVIA_ENABLE_HTTP3)
// 与 HTTPS 共用身份；独立 UDP 端口可以与 TCP 同号。QUIC 仅用 TLS 1.3 和 h3。
struct http3_service final {
    port_number port_{};
    // HTTPS 响应未显式设置 Alt-Svc 时自动通告此服务；ma 必须为正。
    std::chrono::seconds alt_svc_max_age_{std::chrono::hours(24)};
    // 0-RTT 可重放；不安全方法返回 425。
    bool early_data_{false};
    bool retry_{false};
};
#endif

struct https_service final {
    port_number port_{};
    tls_config tls_{};
    std::optional<http_dispatch> dispatch_{};
    // 默认直接接入 TCP。强制 PROXY 前缀和配对 HTTP/3 互斥。
#if defined(RUVIA_ENABLE_HTTP3)
    using transport = std::variant<std::monostate, proxy_protocol, http3_service>;
#else
    using transport = std::variant<std::monostate, proxy_protocol>;
#endif
    transport transport_{};
};

// 两端共用 HTTPS 的分派与 PROXY 策略。端口相同时只绑定一个 TCP socket，
// 首字节 0x16 选 TLS，其余选明文；TLS 失败绝不回退。仅明文端可自动重定向。
struct mixed_http_service final {
    port_number http_port_{};
    https_service https_{};
    bool auto_https_redirect_{false};
};

struct connection_tls final {
    tls_config config_{};
    // 仅原始 TLS 可自定 ALPN，按服务器偏好排列，每个名称 1..255 字节。
    // 空列表默认 h2、http/1.1；对端提供 ALPN 却无交集时握手失败。
    std::vector<std::string> alpn_{};
    // 同时接入明文；与 TLS 端口相等时按首字节分流。
    std::optional<port_number> plaintext_port_{};
};

// 只调用 connection_，不解析 HTTP。未设 tls_ 时 port_ 为明文端口，
// 否则为 TLS 端口，握手完成后才交给回调。
struct connection_service final {
    port_number port_{};
    std::optional<connection_tls> tls_{};
    bool proxy_protocol_{false};
};

using listener_service = std::variant<http_service, https_service, mixed_http_service, connection_service>;

// POSIX 要求 SO_REUSEADDR 和 SO_REUSEPORT；各 Worker 独立绑定，
// 仅 macOS 的 TCP 监听共享接入队列。Windows 由 acceptor 独占绑定。
struct listen_config final {
    // 同步消费数字 IPv4/IPv6 地址；每个启用的端口必须非零。
    borrowed_text address_{"0.0.0.0"};
    // 未设置时保留操作系统默认；显式值仅接受 IPv6 地址，绑定前同时
    // 应用于 TCP 与 QUIC UDP。继承 socket 必须已经具有相同的值。
    std::optional<bool> ipv6_only_{};
    listener_service service_{};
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
    // bind; replacing staged listeners closes unconsumed handles. On POSIX a vector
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
// the same way, and its plaintext or TLS port. A paired HTTP/3 service is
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
// as its listener_endpoint: the normalized address_ text and its plaintext
// or TLS port. A paired HTTP/3 service's QUIC connections count under its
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
