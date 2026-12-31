#pragma once

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_status.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/task.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_ref.h"
namespace ruvia {
struct websocket_heartbeat_config final {
    // Absence disables heartbeat. When ping is present and pong is absent,
    // pong defaults to the ping interval during configuration normalization.
    std::optional<timeout_duration> ping_interval_{};
    std::optional<timeout_duration> pong_timeout_{};
};

// Runtime-only liveness policy. Wire framing and close-handshake state remain in
// ruvia-http; timers and transport abort policy belong to the Web runtime.
struct websocket_lifecycle_options final {
    websocket_heartbeat_config heartbeat_{};
    // A locally initiated Close waits for the peer Close before the underlying
    // transport is ended. The timeout starts when the Close is submitted, so it
    // also bounds writing the Close frame. nullopt disables this guard.
    std::optional<timeout_duration> close_handshake_timeout_{std::chrono::seconds(5)};
    // While the session is open, aborts it (termination() timeout) once no
    // frame byte has been read or written for this long; a write in progress
    // is not idle. Heartbeat Pings and Pongs count, so a heartbeat whose
    // interval is shorter keeps a responsive quiet peer connected. Peer bytes
    // count only when a read takes them off the transport.
    std::optional<timeout_duration> idle_timeout_{std::chrono::minutes(5)};
    // Absolute bound on receiving one message, from its first received byte
    // to its final fragment; neither Pings, Pongs nor further fragments extend
    // it. It runs only while a read is pending, so a slow consumer is not
    // charged for bytes it has not asked for. A lapse aborts the session
    // (termination() timeout).
    std::optional<timeout_duration> message_completion_timeout_{std::chrono::seconds(60)};
};

struct websocket_route_config final {
    // Server preference order. Every entry must be a nonempty, unique HTTP token.
    std::vector<std::string> subprotocols_{};
    // By default a client offering none of subprotocols_ is still accepted,
    // with no Sec-WebSocket-Protocol response field (RFC 6455 4.2.2). When
    // set, such an upgrade is refused with 400 before any middleware or
    // handler runs; subprotocols_ must then be nonempty.
    bool require_subprotocol_{false};
    websocket_lifecycle_options lifecycle_{};
    websocket_server_deflate_options deflate_{};
    // 单会话接收消息上限（含解压后）；unlimited 继承服务器上限，只能收紧。
    protocol_byte_limit max_message_bytes_{};
    // 单会话发送消息上限（压缩前）；unlimited 继承服务器上限，设值时独立于接收上限生效。
    protocol_byte_limit max_send_message_bytes_{};
};

// Owning copy of a received WebSocket data message, safe to keep across
// subsequent read() calls or forward across workers/channels.
struct websocket_owned_message final {
    websocket_opcode opcode_{websocket_opcode::text};
    std::string payload_{};

    [[nodiscard]] bool is_text() const noexcept {
        return opcode_ == websocket_opcode::text;
    }
    [[nodiscard]] bool is_binary() const noexcept {
        return opcode_ == websocket_opcode::binary;
    }
    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND {
        return payload_;
    }
    std::string_view text() const&& = delete;
    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return as_bytes(payload_);
    }
    byte_view bytes() const&& = delete;
};

struct websocket_send_options final {
    // False bypasses compression and never adds payload bytes to its dictionary.
    bool compress_{true};
};

struct websocket_close_options final {
    websocket_close_code code_{websocket_close_status::normal_closure};
    ::ruvia::borrowed_text reason_{};
};

class websocket;
class websocket_runtime;

namespace detail {
struct websocket_accept_access;
class websocket_state;
}  // namespace detail

class websocket_message_writer;

// A handshake the server refused. The server sends the selected response,
// with this status, after the request callback returns.
struct websocket_rejection final {
    http_status_code status_;
    // The failed handshake check, as in the error response's code:
    // invalid_websocket_handshake, unsupported_websocket_version or
    // unsupported_websocket_subprotocol.
    std::string_view code_;
};

// Outcome of accepting a WebSocket upgrade, fixed at construction: the
// established session, borrowed until the request callback ends, or the
// rejection.
class websocket_accept_result final {
public:
    websocket_accept_result(const websocket_accept_result&) = delete;
    websocket_accept_result& operator=(const websocket_accept_result&) = delete;
    websocket_accept_result(websocket_accept_result&&) noexcept = default;
    websocket_accept_result& operator=(websocket_accept_result&&) = delete;

    // nullptr when the handshake was rejected.
    [[nodiscard]] websocket* session() const noexcept {
        const auto* accepted = std::get_if<websocket*>(&value_);
        return accepted != nullptr ? *accepted : nullptr;
    }
    // nullptr when the session was established.
    [[nodiscard]] const websocket_rejection* rejection() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<websocket_rejection>(&value_);
    }
    const websocket_rejection* rejection() const&& = delete;

private:
    friend struct detail::websocket_accept_access;
    explicit websocket_accept_result(websocket& session) noexcept :
        value_(&session) {}
    explicit websocket_accept_result(websocket_rejection rejection) noexcept :
        value_(rejection) {}
    std::variant<websocket*, websocket_rejection> value_;
};

// One worker-affine session API for both roles. Client handshakes return an owning
// handle; server acceptance borrows the request lifetime. Moving preserves writers
// and cold/running operations, but never extends a server request lifetime.
class websocket final {
public:
    websocket(const websocket&) = delete;
    websocket& operator=(const websocket&) = delete;
    websocket(websocket&&) noexcept;
    websocket& operator=(websocket&&) noexcept;
    ~websocket();

    /// Only one read operation may run at a time. Starting another before the
    /// current operation completes throws std::logic_error. Unstarted operations may coexist.
    /// One reader may overlap one writer. A reader waiting behind an in-flight
    /// message polls control frames at message boundaries before the writer's
    /// next operation; the current complete message is never interrupted.
    /// nullopt is a clean session end (peer/local close handshake, server EOF,
    /// protocol close, abort or heartbeat/idle timeout; termination() tells which).
    /// A stop request or timeout in `operation` ends only this read with
    /// tl::unexpected(operation_canceled / timed_out); buffered input, the read
    /// lane and the session stay usable. Transport I/O errors and client EOF
    /// before Close also return tl::unexpected(std::error_code).
    [[nodiscard]] task<tl::expected<std::optional<websocket_message>, std::error_code>> read(operation_options operation = {}) &;
    // Reads the next message and copies its payload into an owning value before
    // returning, so callers can safely retain it across subsequent reads or
    // forward it to channels/other workers.
    [[nodiscard]] task<tl::expected<std::optional<websocket_owned_message>, std::error_code>> read_owned(operation_options operation = {}) &;

    /// Payloads are owned before returning: borrowed bytes are copied, an
    /// exact std::string rvalue transfers its existing allocation.
    /// Output operations share one write lane: starting a second before the
    /// current operation completes throws std::logic_error. A stop request or
    /// timeout in `operation` aborts the session (a partly written frame
    /// cannot be withdrawn) and returns tl::unexpected(operation_canceled /
    /// timed_out); an already-stopped token fails before any output.
    [[nodiscard]] task<tl::expected<void, std::error_code>> text(outbound_bytes payload, websocket_send_options options = {}, operation_options operation = {}) &;
    [[nodiscard]] task<tl::expected<void, std::error_code>> binary(outbound_bytes payload, websocket_send_options options = {}, operation_options operation = {}) &;
    [[nodiscard]] task<tl::expected<void, std::error_code>> pong(outbound_bytes payload = {}, operation_options operation = {}) &;
    [[nodiscard]] task<tl::expected<void, std::error_code>> ping(outbound_bytes payload = {}, operation_options operation = {}) &;

    /// Zero-copy send of a message returned by this connection's read(), with
    /// the message's own opcode (for example an echo). The frame borrows the
    /// payload from the connection's read storage, so this call claims the
    /// read lane immediately and holds it until the operation completes or is
    /// destroyed: read() and close() throw std::logic_error meanwhile, and this
    /// call throws std::logic_error while a read is pending. A message built
    /// with websocket_message::borrow over caller storage must keep that
    /// storage alive and unchanged until the operation completes.
    [[nodiscard]] task<tl::expected<void, std::error_code>> send_borrowed(websocket_message message, websocket_send_options options = {}, operation_options operation = {}) &;

    /// Claims the write lane only, so it may start while a read is pending:
    /// that read returns nullopt once the peer answers (termination()
    /// local_close) or the close-handshake timeout aborts the transport
    /// (timeout). Without a pending read, close() itself reads until the peer
    /// Close and a read started meanwhile throws std::logic_error. A handshake
    /// timeout returns tl::unexpected(timed_out); `operation` bounds the
    /// whole close like an output operation.
    [[nodiscard]] task<tl::expected<void, std::error_code>> close(websocket_close_options options = {}, operation_options operation = {}) &;
    void abort() & noexcept;

    /// Starts a data message sent as several frames; see websocket_message_writer.
    /// Throws std::logic_error while another such message is open.
    [[nodiscard]] websocket_message_writer begin_text(websocket_send_options options = {}) &;
    [[nodiscard]] websocket_message_writer begin_binary(websocket_send_options options = {}) &;

    [[nodiscard]] std::string_view subprotocol() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view subprotocol() const&& = delete;

    [[nodiscard]] std::optional<websocket_close_code> peer_close_code() const noexcept;
    [[nodiscard]] std::string_view peer_close_reason() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view peer_close_reason() const&& = delete;

    /// Why the session ended; none while it is active. The first cause wins
    /// and stays readable once read() has returned nullopt.
    [[nodiscard]] websocket_termination termination() const noexcept;
    /// RFC 6455 frame bytes on the wire (header, mask key and payload, after
    /// permessage-deflate) of data and control frames; the HTTP upgrade and
    /// the HTTP/2 or HTTP/3 framing that carries the frames are excluded.
    [[nodiscard]] std::uint64_t bytes_received() const noexcept;
    [[nodiscard]] std::uint64_t bytes_sent() const noexcept;

    [[nodiscard]] bool connected() const noexcept;
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

private:
    friend class http_client_websocket_request;
    friend class websocket_runtime;
    explicit websocket(std::shared_ptr<detail::websocket_state> state) noexcept;
    std::shared_ptr<detail::websocket_state> state_;
};

/// A data message sent as several frames (RFC 6455 section 5.4), so that a
/// caller can pace a large message, for example under a shared bandwidth
/// budget. Each write() sends one non-final frame and completes once the
/// transport accepted it; finish() sends the final frame. Fragments of a
/// compressed message continue one permessage-deflate stream. Until finish()
/// completes the message owns the data lane: text(), binary(), send() and
/// another begin_*() throw std::logic_error, while ping(), pong(), close() and
/// automatic control frames may go out between fragments. Fragment operations
/// share the write lane with them and accept the same operation_options.
/// Destroying or abort()ing an unfinished message aborts the session, since
/// the peer could not tell where the message ends. The writer borrows the
/// websocket and expires with it.
class websocket_message_writer final {
public:
    websocket_message_writer(websocket_message_writer&& other) noexcept;
    websocket_message_writer& operator=(websocket_message_writer&&) = delete;
    websocket_message_writer(const websocket_message_writer&) = delete;
    websocket_message_writer& operator=(const websocket_message_writer&) = delete;
    ~websocket_message_writer();

    [[nodiscard]] task<tl::expected<void, std::error_code>> write(outbound_bytes chunk, operation_options operation = {}) &;
    [[nodiscard]] task<tl::expected<void, std::error_code>> finish(outbound_bytes last_chunk = {}, operation_options operation = {}) &&;
    void abort() & noexcept;

private:
    friend class detail::websocket_state;
    websocket_message_writer(detail::websocket_state& owner, websocket_opcode opcode, bool compress) noexcept;
    [[nodiscard]] task<tl::expected<void, std::error_code>> submit(outbound_bytes chunk, bool final, operation_options operation);
    [[nodiscard]] bool message_open() const noexcept;
    void expire_capability() noexcept;

    detail::websocket_state* owner_;
    std::uint64_t message_id_;
    websocket_opcode opcode_;
    bool compress_;
    ::ruvia::capability_registration<&websocket_message_writer::expire_capability> registration_;
};

}  // namespace ruvia
