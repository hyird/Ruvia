#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/connection_transport.h"
#include "ruvia/http_message.h"
#include "ruvia/http_status.h"
#include "ruvia/ip_address.h"
#include "ruvia/move_only_function.h"
#include "ruvia/response_send.h"

#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_observation.h"
#endif
#if defined(RUVIA_ENABLE_HTTP3)
#include "ruvia/http3_observation.h"
#endif

namespace ruvia {

namespace detail {
struct access_log_record_access;
struct connection_failure_record_access;
}  // namespace detail

// One request-scoped key/value attribute attached to an access_log_record
// (such as trace_id or tenant_id). Views are valid only for the callback.
struct access_log_attribute final {
    std::string_view key_{};
    std::string_view value_{};
};

// Cumulative count and elapsed duration (microseconds) of outbound I/O
// operations under one static category name (such as "db", "redis", "http")
// executed within a single downstream HTTP request.
struct outbound_io_metric final {
    std::string_view category_{};
    std::uint64_t count_{0};
    std::uint64_t duration_micros_{0};
};

// Fixed-capacity, allocation-free request outbound I/O counter table owned by
// the request frame and exposed to capability extensions via worker_services.
class request_io_metrics final {
public:
    static constexpr std::size_t max_categories = 8;

    constexpr request_io_metrics() noexcept = default;

    constexpr request_io_metrics(const request_io_metrics& other) noexcept :
        size_(other.size_) {
        for (std::size_t i = 0; i < size_; ++i) {
            entries_[i] = other.entries_[i];
        }
    }

    constexpr request_io_metrics& operator=(const request_io_metrics& other) noexcept {
        if (this != &other) {
            size_ = other.size_;
            for (std::size_t i = 0; i < size_; ++i) {
                entries_[i] = other.entries_[i];
            }
        }
        return *this;
    }

    constexpr request_io_metrics(request_io_metrics&& other) noexcept :
        request_io_metrics(static_cast<const request_io_metrics&>(other)) {}

    constexpr request_io_metrics& operator=(request_io_metrics&& other) noexcept {
        return *this = static_cast<const request_io_metrics&>(other);
    }

    constexpr void record(borrowed_text category, std::uint64_t duration_micros) noexcept {
        const auto category_view = category.view();
        if (category_view.empty()) {
            return;
        }
        for (std::size_t i = 0; i < size_; ++i) {
            if (entries_[i].category_ == category_view) {
                if (entries_[i].count_ < (std::numeric_limits<std::uint64_t>::max)()) {
                    ++entries_[i].count_;
                }
                const auto max_val = (std::numeric_limits<std::uint64_t>::max)();
                entries_[i].duration_micros_ = max_val - entries_[i].duration_micros_ < duration_micros ? max_val : entries_[i].duration_micros_ + duration_micros;
                return;
            }
        }
        if (size_ < max_categories) {
            entries_[size_++] = outbound_io_metric{
                .category_ = category_view,
                .count_ = 1,
                .duration_micros_ = duration_micros,
            };
        }
    }

    [[nodiscard]] constexpr std::span<const outbound_io_metric> entries() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::span<const outbound_io_metric>(entries_.data(), size_);
    }
    std::span<const outbound_io_metric> entries() const&& = delete;

    [[nodiscard]] constexpr outbound_io_metric find(std::string_view category) const& noexcept RUVIA_LIFETIMEBOUND {
        for (std::size_t i = 0; i < size_; ++i) {
            if (entries_[i].category_ == category) {
                return entries_[i];
            }
        }
        return outbound_io_metric{};
    }
    outbound_io_metric find(std::string_view) const&& = delete;

private:
    std::array<outbound_io_metric, max_categories> entries_{};
    std::size_t size_{0};
};

// RAII timer that records one outbound I/O operation into `metrics` under a
// static `category` name upon scope exit; null `metrics` disables timing.
class scoped_request_io_timer final {
public:
    scoped_request_io_timer(request_io_metrics* metrics, borrowed_text category) noexcept :
        metrics_(metrics),
        category_(category.view()),
        started_at_(metrics_ != nullptr ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}

    ~scoped_request_io_timer() noexcept {
        if (metrics_ == nullptr) {
            return;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started_at_).count();
        const auto micros = elapsed < 0 ? std::uint64_t{0} : static_cast<std::uint64_t>(elapsed);
        metrics_->record(category_, micros);
    }

    scoped_request_io_timer(const scoped_request_io_timer&) = delete;
    scoped_request_io_timer& operator=(const scoped_request_io_timer&) = delete;

private:
    request_io_metrics* metrics_{nullptr};
    std::string_view category_{};
    std::chrono::steady_clock::time_point started_at_{};
};

// One terminal response outcome with a committed final status, passed to the
// access-log callback after a complete buffered response head has reached the
// transport, a stream head is committed, or a CONNECT/WebSocket handshake head
// has reached the transport (before the long-lived handler runs). The record
// and all returned views are valid only for the callback.
class access_log_record final {
public:
    [[nodiscard]] constexpr std::string_view method() const& noexcept RUVIA_LIFETIMEBOUND {
        return method_;
    }
    std::string_view method() const&& = delete;

    [[nodiscard]] constexpr http_known_method known_method() const noexcept {
        return known_method_;
    }

    [[nodiscard]] constexpr std::string_view path() const& noexcept RUVIA_LIFETIMEBOUND {
        return path_;
    }
    std::string_view path() const&& = delete;

    [[nodiscard]] constexpr ip_address client_address() const noexcept {
        return client_address_;
    }

    [[nodiscard]] constexpr ip_address remote_address() const noexcept {
        return remote_address_;
    }

    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }

    [[nodiscard]] constexpr std::uint64_t duration_micros() const noexcept {
        return duration_micros_;
    }

    [[nodiscard]] constexpr std::span<const outbound_io_metric> outbound_io() const& noexcept RUVIA_LIFETIMEBOUND {
        return outbound_io_;
    }
    std::span<const outbound_io_metric> outbound_io() const&& = delete;

    [[nodiscard]] constexpr outbound_io_metric outbound_io(std::string_view category) const& noexcept RUVIA_LIFETIMEBOUND {
        for (const auto& metric : outbound_io_) {
            if (metric.category_ == category) {
                return metric;
            }
        }
        return outbound_io_metric{};
    }
    outbound_io_metric outbound_io(std::string_view) const&& = delete;

    [[nodiscard]] constexpr http_protocol_version protocol_version() const noexcept {
        return protocol_version_;
    }

    [[nodiscard]] constexpr std::uint64_t bytes_sent() const noexcept {
        return send_progress_.body_bytes_;
    }

    [[nodiscard]] constexpr response_send_progress send_progress() const noexcept {
        return send_progress_;
    }

    // Matched route template (for example "/users/:id"); empty when no route
    // matched or the request was served outside routing.
    [[nodiscard]] constexpr std::string_view route_pattern() const& noexcept RUVIA_LIFETIMEBOUND {
        return route_pattern_;
    }
    std::string_view route_pattern() const&& = delete;

    [[nodiscard]] constexpr std::span<const access_log_attribute> attributes() const& noexcept RUVIA_LIFETIMEBOUND {
        return attributes_;
    }
    std::span<const access_log_attribute> attributes() const&& = delete;

private:
    friend struct detail::access_log_record_access;

    struct fields_type final {
        std::string_view method_;
        http_known_method known_method_;
        std::string_view path_;
        http_protocol_version protocol_version_;
        ip_address remote_address_{};
        ip_address client_address_{};
        http_status_code status_;
        std::uint64_t duration_micros_;
        std::span<const outbound_io_metric> outbound_io_{};
        response_send_progress send_progress_{};
        std::string_view route_pattern_{};
        std::span<const access_log_attribute> attributes_{};
    };

    explicit constexpr access_log_record(const fields_type& fields) noexcept :
        method_(fields.method_),
        path_(fields.path_),
        route_pattern_(fields.route_pattern_),
        attributes_(fields.attributes_),
        outbound_io_(fields.outbound_io_),
        remote_address_(fields.remote_address_),
        client_address_(fields.client_address_),
        duration_micros_(fields.duration_micros_),
        send_progress_(fields.send_progress_),
        status_(fields.status_),
        known_method_(fields.known_method_),
        protocol_version_(fields.protocol_version_) {}

    std::string_view method_;
    std::string_view path_;
    std::string_view route_pattern_{};
    std::span<const access_log_attribute> attributes_{};
    std::span<const outbound_io_metric> outbound_io_{};
    ip_address remote_address_{};
    ip_address client_address_{};
    std::uint64_t duration_micros_;
    response_send_progress send_progress_{};
    http_status_code status_;
    http_known_method known_method_;
    http_protocol_version protocol_version_;
};

// application-owned access-log listener. Request dispatch receives only an internal,
// allocation-free callback_ref and never participates in this owner's lifetime.
// 空函数指针构造空回调；未配置时不得调用。所有权与退役语义同 move_only_function。
using access_log_callback = move_only_function<void(const access_log_record&) const noexcept>;

// One connection lost to an exception that escaped its session: a handler bug
// past the response's point of no return, an error handler that itself failed,
// or resource exhaustion. The server closes that connection and keeps serving;
// this record is how the failure becomes visible instead of vanishing with the
// connection. A request that fails before its response is committed is
// answered with a 5xx through on_error and never gets here, with one
// exception: a failed write of an interim head or 100 Continue on the
// connection's own transport ends the connection and is reported here unless
// it is a peer reset/close or server-cancelled I/O.
//
// Views and the record itself are valid only for the callback invocation.
class connection_failure_record final {
public:
    // Empty when the peer address could not be read (the connection was
    // already gone) or when the failure happened before it was resolved.
    [[nodiscard]] constexpr ip_address remote_address() const noexcept {
        return remote_address_;
    }

    // Never null. Rethrow it to inspect the failure.
    [[nodiscard]] std::exception_ptr exception() const noexcept {
        return exception_;
    }

private:
    friend struct detail::connection_failure_record_access;

    connection_failure_record(ip_address remote_address, std::exception_ptr exception) noexcept :
        remote_address_(remote_address),
        exception_(std::move(exception)) {}

    ip_address remote_address_{};
    std::exception_ptr exception_;
};

// application-owned connection-failure listener. The listener must not throw: it runs on the last
// line of defense for a connection, where a second failure would have nowhere
// left to go, so the requirement is enforced at compile time rather than
// swallowed at runtime.
// 空函数指针与目标析构重入的契约同 access_log_callback。
using connection_failure_callback = move_only_function<void(const connection_failure_record&) const noexcept>;

class connection_event final {
public:
    constexpr connection_event(std::uint64_t id, ip_endpoint local, ip_endpoint remote, connection_carrier carrier = connection_carrier::tcp) noexcept :
        endpoints_(id, local, remote),
        carrier_(carrier) {}

    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return endpoints_.connection_id();
    }
    [[nodiscard]] constexpr ip_endpoint local() const noexcept {
        return endpoints_.local();
    }
    [[nodiscard]] constexpr ip_endpoint remote() const noexcept {
        return endpoints_.remote();
    }
    [[nodiscard]] constexpr connection_endpoints endpoint_snapshot() const noexcept {
        return endpoints_;
    }

    [[nodiscard]] constexpr connection_carrier carrier() const noexcept {
        return carrier_;
    }
    [[nodiscard]] constexpr bool quic() const noexcept {
        return carrier_ == connection_carrier::quic;
    }

private:
    connection_endpoints endpoints_;
    connection_carrier carrier_{connection_carrier::tcp};
};

enum class connection_close_reason : std::uint8_t {
    normal,
    peer_eof,
    timeout,
    cancelled,
    aborted,
    protocol_error,
    transport_error,
    handler_error,
};

struct connection_close_info final {
    connection_close_reason reason_{connection_close_reason::normal};
    // Transport bytes actually received/sent, including TLS ciphertext and
    // QUIC retransmissions; replayed prefixes never count twice.
    std::uint64_t bytes_in_{};
    std::uint64_t bytes_out_{};
    // New HTTP request heads, once per request; raw connections remain zero.
    std::uint64_t requests_{};
};

// Synchronous worker callbacks; targets must support concurrent workers. False
// admission silently rejects before creating TLS or protocol session resources.
// Rejected connections have no open/close events. Every admitted connection has
// one open and one close, including failed handshakes and cancelled cold tasks.
// The optional shared state returned by open is retained through close. Contexts
// borrow its connection slot; connection_state() copies its shared ownership.
// The close argument borrows that shared_ptr only for the callback; copy it to
// retain the object beyond connection retirement.
// Close runs after ID retirement, outside locks, before the server releases its
// state reference. Admission and close must not throw. If open throws, close
// still runs once with empty state, and the failure reaches the failure sink.
using connection_admission_callback = move_only_function<bool(const connection_event&) const noexcept>;
using connection_open_callback = move_only_function<std::shared_ptr<void>(const connection_event&) const>;
using connection_close_callback = move_only_function<void(const connection_event&, const std::shared_ptr<void>&, const connection_close_info&) const noexcept>;

namespace detail {
struct server_observation_access;
}  // namespace detail

// One ClientHello a server TLS connection received, passed to
// tls_client_hello_ before the server selects its certificate. The record
// and every view are valid only for the callback.
class tls_client_hello_record final {
public:
    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return endpoints_.connection_id();
    }
    [[nodiscard]] constexpr ip_endpoint local() const noexcept {
        return endpoints_.local();
    }
    [[nodiscard]] constexpr ip_endpoint remote() const noexcept {
        return endpoints_.remote();
    }
    [[nodiscard]] constexpr connection_endpoints endpoint_snapshot() const noexcept {
        return endpoints_;
    }

    // Transport carrier of this TLS handshake (TCP vs HTTP/3 QUIC).
    [[nodiscard]] constexpr connection_carrier carrier() const noexcept {
        return carrier_;
    }
    [[nodiscard]] constexpr bool quic() const noexcept {
        return carrier_ == connection_carrier::quic;
    }

    // The complete handshake message (RFC 9846 §4.1.2, RFC 5246 §7.4.1.2):
    // msg_type 1, the 3-byte length and the body, reassembled from however
    // many records or CRYPTO frames carried it. The second ClientHello after a
    // HelloRetryRequest is delivered again, as its own record.
    [[nodiscard]] constexpr std::span<const std::byte> message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::span<const std::byte> message() const&& = delete;

private:
    friend struct detail::server_observation_access;

    struct fields_type final {
        connection_endpoints endpoints_;
        connection_carrier carrier_{connection_carrier::tcp};
        std::span<const std::byte> message_;
    };

    explicit constexpr tls_client_hello_record(const fields_type& fields) noexcept :
        endpoints_(fields.endpoints_),
        message_(fields.message_),
        carrier_(fields.carrier_) {}

    connection_endpoints endpoints_;
    std::span<const std::byte> message_;
    connection_carrier carrier_{connection_carrier::tcp};
};

#if defined(RUVIA_ENABLE_HTTP2)
// One read of decrypted HTTP/2 connection input, passed to http2_input_
// before the server parses it. The record and its view are valid only for the
// callback.
class http2_input_record final {
public:
    // connection_info::connection_id() of every request the connection carries.
    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return connection_id_;
    }

    // The connection's inbound bytes in wire order: the records of one
    // connection concatenate to its input from the client connection preface
    // (RFC 9113 §3.4) on. Boundaries are read boundaries, not frame boundaries.
    [[nodiscard]] constexpr std::span<const std::byte> bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return bytes_;
    }
    std::span<const std::byte> bytes() const&& = delete;

private:
    friend struct detail::server_observation_access;

    constexpr http2_input_record(std::uint64_t connection_id, std::span<const std::byte> bytes) noexcept :
        connection_id_(connection_id),
        bytes_(bytes) {}

    std::uint64_t connection_id_;
    std::span<const std::byte> bytes_;
};

// Typed facts produced by the one protocol parser/HPACK decoder, not TCP read
// boundaries. Records and decoded field views live only for the callback.
// observation_sequence_ counts parser-exposed frame headers, not transport reads.
// Frames are observed before processing their final payload fragment; headers
// are observed at decoder begin/field/end points before HTTP validation.
// Observers cannot change input, cancel validation, or imply frame acceptance.
class http2_frame_record final {
public:
    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return connection_id_;
    }
    [[nodiscard]] const http2_frame_metadata& metadata() const& noexcept RUVIA_LIFETIMEBOUND {
        return metadata_;
    }
    const http2_frame_metadata& metadata() const&& = delete;

private:
    friend struct detail::server_observation_access;
    constexpr http2_frame_record(std::uint64_t connection_id, const http2_frame_metadata& metadata) noexcept :
        connection_id_(connection_id),
        metadata_(metadata) {}
    std::uint64_t connection_id_;
    const http2_frame_metadata& metadata_;
};

class http2_headers_record final {
public:
    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return connection_id_;
    }
    [[nodiscard]] const http2_header_metadata& metadata() const& noexcept RUVIA_LIFETIMEBOUND {
        return metadata_;
    }
    const http2_header_metadata& metadata() const&& = delete;

private:
    friend struct detail::server_observation_access;
    constexpr http2_headers_record(std::uint64_t connection_id, const http2_header_metadata& metadata) noexcept :
        connection_id_(connection_id),
        metadata_(metadata) {}
    std::uint64_t connection_id_;
    const http2_header_metadata& metadata_;
};
#endif
#if defined(RUVIA_ENABLE_HTTP3)
class http3_frame_record final {
public:
    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return connection_id_;
    }
    [[nodiscard]] const http3_frame_metadata& metadata() const& noexcept RUVIA_LIFETIMEBOUND {
        return metadata_;
    }
    const http3_frame_metadata& metadata() const&& = delete;

private:
    friend struct detail::server_observation_access;
    constexpr http3_frame_record(std::uint64_t connection_id, const http3_frame_metadata& metadata) noexcept :
        connection_id_(connection_id),
        metadata_(metadata) {}
    std::uint64_t connection_id_;
    const http3_frame_metadata& metadata_;
};

class http3_field_record final {
public:
    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return connection_id_;
    }
    [[nodiscard]] const http3_field_metadata& metadata() const& noexcept RUVIA_LIFETIMEBOUND {
        return metadata_;
    }
    const http3_field_metadata& metadata() const&& = delete;

private:
    friend struct detail::server_observation_access;
    constexpr http3_field_record(std::uint64_t connection_id, const http3_field_metadata& metadata) noexcept :
        connection_id_(connection_id),
        metadata_(metadata) {}
    std::uint64_t connection_id_;
    const http3_field_metadata& metadata_;
};
#endif

// application-owned observers, invoked synchronously on the worker thread that
// owns the connection; workers call the same target concurrently, so it must
// be thread-safe. Connections only borrow an allocation-free callback_ref.
// 空函数指针与目标析构重入的契约同 access_log_callback。
using tls_client_hello_callback = move_only_function<void(const tls_client_hello_record&) const noexcept>;
#if defined(RUVIA_ENABLE_HTTP2)
using http2_input_callback = move_only_function<void(const http2_input_record&) const noexcept>;
using http2_frame_callback = move_only_function<void(const http2_frame_record&) const noexcept>;
using http2_headers_callback = move_only_function<void(const http2_headers_record&) const noexcept>;
#endif
#if defined(RUVIA_ENABLE_HTTP3)
using http3_frame_callback = move_only_function<void(const http3_frame_record&) const noexcept>;
using http3_field_callback = move_only_function<void(const http3_field_record&) const noexcept>;
#endif

}  // namespace ruvia
