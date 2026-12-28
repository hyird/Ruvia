#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_status.h"
#include "ruvia/ip_address.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/validation_issue.h"
namespace ruvia {

// The HTTP versions a request may use: at least one, each built into this
// library (std::invalid_argument otherwise).
// https: TCP connections offer TLS ALPN for http1_ and http2_. http3_ alone
// dials QUIC directly; beside a TCP version it follows an Alt-Svc h3 that an
// authenticated response of the same route advertised. insecure_skip_verify
// never learns alternatives but still permits explicit HTTP/3-only requests.
// Without http3_ Alt-Svc never upgrades a request.
// http: http1_ uses HTTP/1.1, http2_ alone prior-knowledge h2c; http3_ needs
// https.
struct http_client_versions final {
    bool http1_{true};
#ifdef RUVIA_ENABLE_HTTP2
    bool http2_{true};
#else
    bool http2_{false};
#endif
    bool http3_{false};

    friend constexpr bool operator==(const http_client_versions&, const http_client_versions&) noexcept = default;
};

enum class http_client_received_cookie_policy : std::uint8_t {
    ignore,
    retain_and_send,
};

// Unset fields inherit the origin's limit. Positive supplied values can only
// tighten it; disabling a phase requires changing the origin configuration.
struct http_client_phase_timeouts final {
    std::optional<timeout_duration> connect_{};
    std::optional<timeout_duration> read_{};
    std::optional<timeout_duration> write_{};
    std::optional<timeout_duration> acquire_{};
};

// 按线序 await；字段借用只持续到回调完成。回调应响应 stop，不得等待本次
// exchange 或依赖其释放池容量的操作；异常使该 exchange 失败。HTTP/2/3 只背压
// 本响应，不阻塞其他流；总截止期不因回调挂起而暂停。重定向的每一跳共用同一回调。
using http_client_informational_callback = move_only_function<task<void>(http_status_code, const http_header_block&, stop_token)>;

// Validates each numeric candidate address (ip_address, port) before it is dialed.
// Every worker serving the alias calls the same shared target, possibly concurrently.
using http_client_address_validator = move_only_function<bool(const ip_address&, port_number) const>;
// Move-only: it owns the request's informational callback.
struct http_client_request_options final {
    // nullopt 继承 origin 默认；false 为保留编码字段的原样流。
    std::optional<bool> decode_content_{};
    http_request_field_source field_source_{http_request_field_source::generated};
    // 独立物理连接，既不借业务连接，也不归还业务复用池。
    bool fresh_connection_{false};
    // Whether an idempotent request that fails before receiving any response
    // bytes on a reused keep-alive connection may be automatically replayed on
    // a fresh connection. Set false for proxy/webhook requests whose upstream
    // side effects must not be re-sent automatically.
    bool allow_replay_{true};
    http_client_phase_timeouts timeouts_{};
    http_client_informational_callback informational_{};
    // 请求级路由覆盖；未设字段继承 alias，scheme 始终来自 alias 的 base_url_。
    // authority_：逻辑 Host / :authority（host[:port]，无 userinfo）。不同于
    // alias authority 时 Cookie jar 不参与，跨 origin 重定向丢弃全部覆盖；
    // Alt-Svc 按实际路由（拨号 host、拨号端口、server name）记录与使用。
    std::optional<std::string> authority_{};
    // 物理拨号目标；域名只在新建连接时解析，并经 address_validator_ 校验。
    std::optional<std::string> dial_host_{};
    std::optional<port_number> dial_port_{};
    // TLS SNI 与证书校验名，默认取有效 authority 的 host（IP 字面量不发 SNI，
    // 按 IP SAN 校验）。连接按 (拨号 host, 拨号端口, server name, ALPN) 复用，
    // Host / :authority 不入键：HTTP/2/3 连接上发送其他 authority 时，调用方
    // 负责该证书覆盖它（RFC 9113 §9.1.1、RFC 9114 §3.3）。
    std::optional<std::string> server_name_{};
    // Replaces the alias's versions_ for this request; part of its connection key.
    std::optional<http_client_versions> versions_{};
};

enum class http_client_response_framing : std::uint8_t { none,
    fixed_length,
    chunked,
    close_delimited,
    stream,
    tunnel,
    protocol_upgrade };

class http_client_request;

struct http_client_connection_info final {
    // 物理连接身份，不是槽位。重新拨号产生新 id，旧 id 不能关闭新连接。
    std::uint64_t id_{};
    // 本连接的对端（服务器）地址与端口。
    ip_endpoint remote_{};
    bool reused_{false};
    bool ktls_send_{false};
    bool ktls_recv_{false};
    std::chrono::steady_clock::duration connect_duration_{};
    std::chrono::steady_clock::duration tls_duration_{};
};

// Per-hop redirect observation passed to on_redirect / redirect_policy before
// following a redirect response. The observation and its views are valid only
// until the callback completes, including across its suspensions.
class http_client_redirect_hop final {
    friend class http_client_request;

    http_client_redirect_hop(std::size_t hop_index, http_origin_view source_origin, std::string_view source_target, std::string_view source_url, const http_client_connection_info& connection_info, http_status_code status, std::string_view location, http_origin_view target_origin, std::string_view target, std::string_view target_url, bool cross_origin) noexcept :
        hop_index_(hop_index),
        source_origin_(source_origin),
        source_target_(source_target),
        source_url_(source_url),
        connection_info_(&connection_info),
        status_(status),
        location_(location),
        target_origin_(target_origin),
        target_(target),
        target_url_(target_url),
        cross_origin_(cross_origin) {}

public:
    http_client_redirect_hop(const http_client_redirect_hop&) = delete;
    http_client_redirect_hop& operator=(const http_client_redirect_hop&) = delete;

    [[nodiscard]] constexpr std::size_t hop_index() const noexcept {
        return hop_index_;
    }
    [[nodiscard]] http_origin_view source_origin() const& noexcept RUVIA_LIFETIMEBOUND {
        return source_origin_;
    }
    [[nodiscard]] http_origin_view source_origin() const&& = delete;
    [[nodiscard]] constexpr std::string_view source_target() const& noexcept RUVIA_LIFETIMEBOUND {
        return source_target_;
    }
    [[nodiscard]] std::string_view source_target() const&& = delete;
    [[nodiscard]] constexpr std::string_view source_url() const& noexcept RUVIA_LIFETIMEBOUND {
        return source_url_;
    }
    [[nodiscard]] std::string_view source_url() const&& = delete;
    [[nodiscard]] const http_client_connection_info& connection_info() const& noexcept RUVIA_LIFETIMEBOUND {
        return *connection_info_;
    }
    [[nodiscard]] const http_client_connection_info& connection_info() const&& = delete;
    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }
    [[nodiscard]] constexpr std::string_view location() const& noexcept RUVIA_LIFETIMEBOUND {
        return location_;
    }
    [[nodiscard]] std::string_view location() const&& = delete;
    [[nodiscard]] http_origin_view target_origin() const& noexcept RUVIA_LIFETIMEBOUND {
        return target_origin_;
    }
    [[nodiscard]] http_origin_view target_origin() const&& = delete;
    [[nodiscard]] constexpr std::string_view target() const& noexcept RUVIA_LIFETIMEBOUND {
        return target_;
    }
    [[nodiscard]] std::string_view target() const&& = delete;
    [[nodiscard]] constexpr std::string_view target_url() const& noexcept RUVIA_LIFETIMEBOUND {
        return target_url_;
    }
    [[nodiscard]] std::string_view target_url() const&& = delete;
    [[nodiscard]] constexpr bool cross_origin() const noexcept {
        return cross_origin_;
    }

private:
    std::size_t hop_index_{0};
    http_origin_view source_origin_;
    std::string_view source_target_{};
    std::string_view source_url_{};
    const http_client_connection_info* connection_info_{nullptr};
    http_status_code status_;
    std::string_view location_{};
    http_origin_view target_origin_;
    std::string_view target_{};
    std::string_view target_url_{};
    bool cross_origin_{false};
};

using http_client_redirect_observer = move_only_function<bool(const http_client_redirect_hop&)>;
using http_client_async_redirect_observer = move_only_function<task<bool>(const http_client_redirect_hop&, stop_token)>;

struct http_client_endpoint_address final {
    http_client_endpoint_address() noexcept = default;
    constexpr http_client_endpoint_address(ip_address ip, port_number port) noexcept :
        ip_(ip),
        port_(port) {}
    http_client_endpoint_address(std::string_view ip, port_number port) :
        ip_(parse_ip(ip)),
        port_(port) {}

    ip_address ip_{};
    port_number port_{};

private:
    [[nodiscard]] static ip_address parse_ip(std::string_view text) {
        const auto parsed = ip_address::try_parse(text);
        if (!parsed.has_value()) {
            throw std::invalid_argument("HTTP client endpoint IP must be a valid IP literal");
        }
        return *parsed;
    }
};

// Connection advertisements are optional observations. They do not change the
// fixed registered origin, connection coalescing, TLS identity or cache policy.
struct http_client_advertisement_config final {
    bool receive_origins_{false};
    bool receive_alternative_services_{false};
    std::size_t max_queued_advertisements_{32};
    // Includes observations retained by callers after polling the client.
    std::size_t max_retained_bytes_{64 * 1024};
};

struct http_client_push_config final {
    bool enabled_{false};
    std::size_t max_queued_pushes_{16};
    std::size_t max_concurrent_pushes_{16};
    std::optional<timeout_duration> timeout_{std::chrono::seconds(30)};
};

struct http_client_upload_config final {
    // A known length must be fulfilled exactly; HTTP/1 trailers require chunked
    // framing. Without trailers, HTTP/1 finalization uses fixed-size wire storage.
    std::optional<http_content_length> content_length_{};
    http_client_request_expectation expectation_{http_client_request_expectation::none};
    std::size_t max_chunk_bytes_{64 * 1024};
    timeout_duration continue_timeout_{std::chrono::seconds(1)};
};

// connect(...).open(), connect_udp(...).open() and an HTTP/1.1 Upgrade
// request's upgrade() select the protocol; this policy bounds
// the size of one transport write, independently of Capsule payload limits.
struct http_client_tunnel_config final {
    std::size_t max_chunk_bytes_{64 * 1024};
    // Once accepted, the tunnel closes with timeout after this long without
    // bytes in either direction; read_timeout_ no longer applies. nullopt
    // leaves it unbounded except by request_timeout_.
    std::optional<timeout_duration> idle_timeout_{};
};
// The collected body's byte count remains charged while a bytes() or
// json() result lives. JSON is charged by its input, not by model heap usage.
// All aliases of a standalone client or application worker share the limit.
struct http_client_result_budget_config final {
    std::size_t max_retained_bytes_{std::size_t{64} * 1024 * 1024};
    // Worker-local live response allocations, including compressed input,
    // decoder output, metadata and simultaneous buffer growth.
    std::size_t max_in_flight_bytes_{std::size_t{64} * 1024 * 1024};
};

// Shared by every alias of one standalone http_client, or of one application
// worker. Alias connection_limits_ still apply: the tighter bound wins.
struct http_client_worker_config final {
    http_client_result_budget_config result_budget_{};
    // Idle connections kept across all aliases; beyond these the least
    // recently used idle connection of that kind, of any alias, closes.
    std::size_t max_idle_http1_{256};
    // HTTP/2 and HTTP/3 connections without streams.
    std::size_t max_idle_multiplexed_{256};
    // Background DNS refresh lookups (dns_refresh_interval_) running at once;
    // a refresh period finding none free defers to the next period.
    std::size_t max_concurrent_dns_refreshes_{8};
};

struct http_client_http3_config final {
    std::size_t max_concurrent_streams_{100};
    std::size_t max_alt_svc_entries_{16};
    bool enable_early_data_{false};
    std::size_t max_datagram_bytes_{1350};
    std::size_t max_stream_output_bytes_{256 * 1024};
};

// Connections are created on demand per route (dial host, dial port, TLS server
// name, ALPN offer); none exist before the first request.
struct http_client_connection_limits final {
    // Physical connections of every route and protocol, including dialing and
    // idle ones (like Go's MaxConnsPerHost). At the limit, the least recently
    // used idle connection is closed for a new dial; without one, requests wait
    // within acquire_timeout_. Defaults to 256; nullopt leaves the count unbounded.
    std::optional<std::size_t> max_open_{256};
    // Idle connections retained across all routes; beyond these, the least
    // recently used idle connection of that kind closes at once.
    std::size_t max_idle_http1_{64};
    // HTTP/2 and HTTP/3 connections without streams.
    std::size_t max_idle_multiplexed_{64};
};

// Per-origin configuration. Standalone owners and application workers use the
// same isolated transport, TLS, cookie and connection limits for each alias.
struct http_client_config final {
    borrowed_text alias_{"default"};
    borrowed_text base_url_{};
    // 仅控制物理拨号；逻辑 origin、默认 SNI 和证书验证名来自 base_url_，
    // 请求可经 http_client_request_options 逐请求覆盖。
    std::optional<borrowed_text> dial_host_{};
    std::optional<port_number> dial_port_{};
    // 接收已经解析的数值地址；拒绝的候选绝不交给 connect。配置可复制并由
    // 多个 worker 共享，故共享同一目标。
    std::shared_ptr<const http_client_address_validator> address_validator_{};
    // Each period looks up again only the DNS dial targets that still have a
    // live connection (the alias's and request dial_host_ overrides), within
    // http_client_worker_config::max_concurrent_dns_refreshes_, and retires
    // connections to addresses an answer no longer contains.
    std::optional<timeout_duration> dns_refresh_interval_{};
    bool decode_content_{true};
    http_client_connection_limits connection_limits_{};
    std::size_t max_concurrent_http2_streams_per_connection_{100};
    std::size_t max_buffered_requests_{1024};
    std::size_t max_cookies_{256};
    std::size_t max_cookie_bytes_{std::size_t{32} * 1024};
    // Bound of DNS, TCP/QUIC dial and TLS handshake per connection attempt,
    // starting after admission. nullopt leaves only the total request deadline
    // and any per-request timeouts_.connect_.
    std::optional<timeout_duration> connect_timeout_{std::chrono::seconds(5)};
    // Bound of each transport write. An ordinary HTTP/1 request head and
    // immediate content share one write; streamed upload chunks remain separate.
    std::optional<timeout_duration> write_timeout_{std::chrono::seconds(30)};
    // Inactivity bound of a response read, restarted by every read that
    // receives bytes: the response head, body, or an HTTP/2/3 stream's DATA.
    // Until the final response head, sending request content restarts it too:
    // an origin may read the complete request before it answers. A response
    // read that waits for this client's consumer to drain buffered body
    // (HTTP/2/3: to return flow-control credit) is not inactive. Accepted
    // tunnels use http_client_tunnel_config::idle_timeout_ instead. Expiry
    // fails the response with timeout within request_timeout_.
    std::optional<timeout_duration> read_timeout_{std::chrono::seconds(30)};
    // Total deadline of one exchange, from admission through connect,
    // request transfer, response head and the complete body, including the
    // time the body producer waits for a slow consumer (read(), pipe_to()) to
    // drain max_response_bytes_ of buffered body. Expiry fails the response
    // with timeout and discards its connection. An operation's own timeout can
    // only tighten it; nullopt leaves no configured total upper bound.
    // Accepted WebSockets have no implicit total lifetime limit; their active
    // operations retain read/write, heartbeat, close and explicit operation bounds.
    std::optional<timeout_duration> request_timeout_{std::chrono::seconds(30)};
    // Bound of each admission phase within request_timeout_: waiting for a
    // max_open_ slot, another request's connection negotiation, a draining
    // session to retire, or HTTP/2 or HTTP/3 stream capacity. This request's
    // own dial and handshake use connect_timeout_ instead; stream admission
    // starts a new wait after connecting. Applies even without a total limit.
    std::optional<timeout_duration> acquire_timeout_{std::chrono::seconds(5)};
    // A pooled HTTP/1 connection between exchanges, or an HTTP/2 connection
    // without streams, closes once idle this long. Independently, an idle
    // HTTP/1 connection closes as soon as its peer ends it or sends bytes.
    std::optional<timeout_duration> idle_timeout_{std::chrono::seconds(90)};
    // HTTP/2 connection liveness: after this long without any received frame
    // the client sends a PING, and fails the connection with timeout if
    // another interval passes without input; nullopt sends no PING.
    std::optional<timeout_duration> http2_ping_interval_{};
    std::size_t max_response_bytes_{default_max_buffered_body_bytes};
    // Incremental decompression bomb guards for streamed Content-Encoding
    // responses (gzip, deflate, br, zstd). The expansion ratio applies once
    // decoded output exceeds 1 MiB.
    std::size_t max_decompression_ratio_{100};
    std::size_t max_decompressed_response_bytes_{std::size_t{64} * 1024 * 1024};
    // Default versions of the alias's requests.
    http_client_versions versions_{};
    http_client_advertisement_config advertisements_{};
    http_client_push_config push_{};
    http_client_http3_config http3_{};
    // Used for https; client_tls_mode::disabled is rejected (select http instead).
    client_tls_config tls_{};
    client_tcp_config tcp_{};
    http_client_received_cookie_policy received_cookies_{http_client_received_cookie_policy::ignore};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    // Sent as the User-Agent of a request or handshake that carries no
    // User-Agent field; a caller field replaces it and an empty value sends
    // none. Must be a valid header field value.
    borrowed_text user_agent_{"Ruvia"};
    // Client-stored like retained cookies: never sent with TRACE (RFC 9110
    // §9.3.8) or with a tunnel to another authority (RFC 6265 §5.4). A later
    // entry replaces an earlier one of the same name; max_cookies_ and
    // max_cookie_bytes_ bound the result. Explicit caller Cookie fields are
    // combined independently of the stored jar.
    std::vector<http_header> cookies_{};
};

class application;
class http_client;
class router;
class test_app;
class worker_capability_catalog;

// Immediate installer. Text borrowed by the config must remain valid through
// install(); the resulting catalog owns the normalized origin and policy.
class http_client_installer final {
public:
    void operator()(application& app) &&;
    void operator()(test_app& app) &&;
    void operator()(worker_capability_catalog& catalog) const;
    void operator&() const = delete;

private:
    friend http_client_installer use_http_client(http_client_config config);
    friend http_client_installer clear_http_clients() noexcept;

    http_client_installer() = default;
    explicit http_client_installer(http_client_config&& config) :
        config_(std::move(config)) {}

    std::optional<http_client_config> config_;
};

// Immediate host installer for `host.install(bind_http_client(alias, client))`.
class borrowed_http_client_installer final {
public:
    void operator()(router& target) &&;
    void operator()(test_app& target) &&;
    void operator&() const = delete;

private:
    friend borrowed_http_client_installer bind_http_client(borrowed_text alias, const http_client& client) noexcept;

    borrowed_http_client_installer(borrowed_text alias, const http_client& client) noexcept :
        alias_(alias),
        client_(&client) {}

    borrowed_text alias_;
    const http_client* client_;
};

[[nodiscard]] http_client_installer use_http_client(http_client_config config);
[[nodiscard]] http_client_installer clear_http_clients() noexcept;
[[nodiscard]] inline borrowed_http_client_installer bind_http_client(borrowed_text alias, const http_client& client RUVIA_LIFETIMEBOUND) noexcept {
    return borrowed_http_client_installer(alias, client);
}
borrowed_http_client_installer bind_http_client(borrowed_text, const http_client&&) = delete;

// Protocol and connection-pool failures of the HTTP client. An operation's
// timeout or cancellation is not among them: the client reports it as
// std::errc::timed_out / std::errc::operation_canceled (generic_category),
// exactly like server operations, so one std::system_error handler covers both.
enum class http_client_errc : std::uint8_t {
    not_configured = 1,
    invalid_request,
    resolve_failed,
    connect_failed,
    tls_failed,
    protocol_unavailable,
    io_error,
    protocol_error,
    response_too_large,
    queue_full,
    closing,
    result_budget_exceeded,
    handshake_rejected,
    message_too_large,
    websocket_eof_before_close,
    invalid_json,
};

[[nodiscard]] const std::error_category& http_client_category() noexcept;

[[nodiscard]] inline std::error_code make_error_code(http_client_errc value) noexcept {
    return {static_cast<int>(value), http_client_category()};
}

namespace detail {

struct http_client_error_payload final {
    http_client_error_payload(std::optional<http_status_code> status = std::nullopt, const http_client_connection_info* connection = nullptr, bool request_written = true, std::size_t redirect_hops = 0) noexcept :
        status_(status),
        redirect_hops_(redirect_hops),
        request_written_(request_written) {
        if (connection != nullptr) {
            connection_.emplace(*connection);
        }
    }

    [[nodiscard]] const http_client_connection_info* connection_info() const& noexcept RUVIA_LIFETIMEBOUND {
        return connection_ ? &*connection_ : nullptr;
    }
    const http_client_connection_info* connection_info() const&& = delete;
    [[nodiscard]] bool followed_redirect() const noexcept {
        return redirect_hops_ != 0;
    }

    std::optional<http_status_code> status_{};
    std::optional<http_client_connection_info> connection_{};
    std::size_t redirect_hops_{0};
    bool request_written_{true};
};

}  // namespace detail

class http_client_failure;

// code() is an http_client_errc, or std::errc::timed_out /
// std::errc::operation_canceled for an interrupted operation.
class http_client_error final : public std::system_error {
public:
    http_client_error(std::error_code code, std::string_view message, std::optional<http_status_code> status = std::nullopt, const http_client_connection_info* connection = nullptr, bool request_written = true, std::size_t redirect_hops = 0) :
        std::system_error(code, std::string(message)),
        payload_(status, connection, request_written, redirect_hops) {}
    http_client_error(const http_client_error&) noexcept = default;
    http_client_error(http_client_error&&) noexcept = default;
    http_client_error& operator=(const http_client_error&) noexcept = default;
    http_client_error& operator=(http_client_error&&) noexcept = default;

    [[nodiscard]] std::optional<http_status_code> status() const noexcept {
        return payload_.status_;
    }
    /// 已建立连接的失败保留快照；拨号尚未建立连接时为空。
    [[nodiscard]] const http_client_connection_info* connection_info() const& noexcept RUVIA_LIFETIMEBOUND {
        return payload_.connection_info();
    }
    const http_client_connection_info* connection_info() const&& = delete;
    /// false 保证本请求尚未向 transport 提交任何字节（排队、拨号、TLS 阶段）。
    /// true 表示可能已有字节到达对端，超时与取消同样保留该保守状态。
    /// HTTP/2 REFUSED_STREAM / GOAWAY 与 HTTP/3 request_unprocessed 只保证
    /// 请求未被处理，不抹去已有写出进度；协议层的安全重试独立遵循此声明。
    [[nodiscard]] bool request_written() const noexcept {
        return payload_.request_written_;
    }
    [[nodiscard]] std::size_t redirect_hops() const noexcept {
        return payload_.redirect_hops_;
    }
    [[nodiscard]] bool followed_redirect() const noexcept {
        return payload_.followed_redirect();
    }

private:
    friend class http_client_failure;

    detail::http_client_error_payload payload_{};
};

// Non-throwing value error returned by tl::expected<T, http_client_failure>
// client operations (send, response head, body read/aggregation, pipe, upload).
class http_client_failure final {
public:
    http_client_failure(std::error_code code, std::string_view message, std::optional<http_status_code> status = std::nullopt, const http_client_connection_info* connection = nullptr, bool request_written = true, std::size_t redirect_hops = 0, std::vector<validation_issue> issues = {}) :
        code_(code),
        message_(message),
        payload_(status, connection, request_written, redirect_hops),
        issues_(std::move(issues)) {}

    [[nodiscard]] static http_client_failure from_error(const http_client_error& error) {
        return http_client_failure(error.code(), error.what(), error.payload_);
    }

    http_client_failure(const http_client_failure&) = default;
    http_client_failure(http_client_failure&&) noexcept = default;
    http_client_failure& operator=(const http_client_failure&) = default;
    http_client_failure& operator=(http_client_failure&&) noexcept = default;

    [[nodiscard]] std::error_code code() const noexcept {
        return code_;
    }
    [[nodiscard]] std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::string_view message() const&& = delete;
    [[nodiscard]] std::optional<http_status_code> status() const noexcept {
        return payload_.status_;
    }
    [[nodiscard]] const http_client_connection_info* connection_info() const& noexcept RUVIA_LIFETIMEBOUND {
        return payload_.connection_info();
    }
    const http_client_connection_info* connection_info() const&& = delete;
    [[nodiscard]] bool request_written() const noexcept {
        return payload_.request_written_;
    }
    [[nodiscard]] std::size_t redirect_hops() const noexcept {
        return payload_.redirect_hops_;
    }
    [[nodiscard]] bool followed_redirect() const noexcept {
        return payload_.followed_redirect();
    }
    [[nodiscard]] const std::vector<validation_issue>& issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return issues_;
    }
    const std::vector<validation_issue>& issues() const&& = delete;

private:
    http_client_failure(std::error_code code, std::string_view message, const detail::http_client_error_payload& payload) :
        code_(code),
        message_(message),
        payload_(payload) {}

    std::error_code code_{};
    std::string message_{};
    detail::http_client_error_payload payload_{};
    std::vector<validation_issue> issues_{};
};

// Extracts an http_client_failure if `error` holds an http_client_error (for
// example thrown by http_tunnel); returns nullopt for null or unrelated
// exception types.
[[nodiscard]] std::optional<http_client_failure> classify_http_client_exception(const std::exception_ptr& error) noexcept;

struct http_client_stats final {
    // Requests waiting for a connection: a max_open_ slot, a connection of
    // their route still negotiating, HTTP/2/3 stream capacity, or an HTTP/1
    // connection's serial exchange. Bounded by max_buffered_requests_.
    std::size_t buffered_requests_{0};
    // Requests a connection carries.
    std::size_t in_flight_requests_{0};
    std::size_t completed_requests_{0};
    std::size_t failed_requests_{0};
    // Plaintext application octets completed at the transport's HTTP/tunnel
    // boundary, including a completed prefix reported with an I/O error. Includes
    // HTTP framing and tunnel payload; excludes TLS handshake/record overhead and
    // content-decoding expansion.
    std::size_t plaintext_bytes_sent_{0};
    std::size_t plaintext_bytes_received_{0};
    // Idle HTTP/1 connections retired because transport bytes or a buffered TLS
    // record arrived while they idled, observed at once or before the next
    // request. A TLS record can carry close_notify, post-handshake control data
    // or an unsolicited response.
    std::size_t idle_connections_with_pending_input_{0};
    // Connection owners of every route and protocol: dialing, in use, idle, or
    // closed while a request still unwinds; reclaimed once nothing borrows them.
    std::size_t open_connections_{0};
    // HTTP/1 connections between exchanges and HTTP/2/3 ones without streams.
    std::size_t idle_connections_{0};
    // Background DNS refresh lookups started: one per refresh period for each
    // DNS dial target that still has a live connection.
    std::size_t dns_refreshes_{0};
    std::size_t dropped_advertisements_{0};
    std::size_t received_pushes_{0};
    std::size_t rejected_pushes_{0};
};

}  // namespace ruvia

template <>
struct std::is_error_code_enum<ruvia::http_client_errc> : std::true_type {};
