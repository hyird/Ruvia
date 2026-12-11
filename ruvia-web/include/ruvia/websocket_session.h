#pragma once

#include <memory>
#include <string>

#include "ruvia/borrowed_text.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_connection.h"
#include "ruvia/worker_ref.h"

namespace ruvia {
class duplex_byte_transport;
class inbound_buffer_account;
namespace detail {
class websocket_session_core;
struct websocket_session_access;
}  // namespace detail

// What a completed opening handshake fixed, plus the runtime policy.
struct websocket_session_options final {
    // Role, negotiated permessage-deflate parameters and message limits. A
    // client without mask_key_generator_ masks frames with the CSPRNG (RFC
    // 6455 section 5.3). receive_storage_ is replaced when inbound_ is set.
    websocket_connection_options protocol_{};
    // The subprotocol the handshake selected; empty when none.
    std::string subprotocol_{};
    // Validated and normalized like a route's: an unset pong timeout takes
    // the ping interval.
    websocket_lifecycle_options lifecycle_{};
    // Frame bytes the handshake already read past the HTTP head; copied
    // before the constructor returns.
    borrowed_text initial_bytes_{};
    // Charges frame buffering, fragment reassembly and inflate output. An
    // exhausted frame buffer throws std::bad_alloc; reassembly or inflate
    // exceeding the budget closes with 1009. Null leaves them uncharged.
    inbound_buffer_account* inbound_{nullptr};
};

// The WebSocket runtime over a caller-provided duplex_byte_transport: read
// and write lanes, automatic control frames, heartbeat, idle, message and
// close-handshake timeouts. It borrows the transport and stays at a stable
// address; construct, use and destroy it on its worker. Liveness is measured
// from completed transport reads and writes and runs from open() on.
class websocket_session final {
public:
    // Throws std::logic_error off `worker`, leaving the transport untouched;
    // any other failure, such as std::invalid_argument for invalid options,
    // aborts the transport first.
    websocket_session(duplex_byte_transport transport, const worker_ref& worker, websocket_session_options options);
    websocket_session(const websocket_session&) = delete;
    websocket_session& operator=(const websocket_session&) = delete;
    // A session whose websocket was opened must complete join() first.
    ~websocket_session();

    // The session's websocket, borrowing this session: after join() its
    // operations throw std::logic_error and its accessors return none and
    // zero. A second call throws std::logic_error.
    [[nodiscard]] websocket open() & RUVIA_LIFETIMEBOUND;
    websocket open() && = delete;

    // Ends the session gracefully: sends a Close with `options` unless one
    // was sent or the session ended, then waits for the peer's Close within
    // the close-handshake timeout. Throws like websocket::close(), and
    // std::logic_error while a websocket output operation is running.
    [[nodiscard]] task<void> close(websocket_close_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> close(websocket_close_options = {}) && = delete;

    // Ends a session that is still open by aborting the transport, then waits
    // for every websocket operation and heartbeat write to finish, and
    // rethrows the failure of a heartbeat write, which no caller observed. A
    // completed close handshake leaves the transport to its owner: a server
    // closes the TCP connection first (RFC 6455 section 7.1.1).
    [[nodiscard]] task<void> join() & RUVIA_LIFETIMEBOUND;
    task<void> join() && = delete;

private:
    friend struct detail::websocket_session_access;
    std::unique_ptr<detail::websocket_session_core> core_;
};

}  // namespace ruvia
