#pragma once

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "ruvia/http_client_ip.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_protocol.h"
#include "ruvia/timeout_duration.h"

namespace ruvia {

struct compression_config final {
    // Only text-like media types are encoded (text/*, JSON, XML and their +json
    // / +xml suffixes, JavaScript, WebAssembly, SVG, icons, uncompressed fonts);
    // a missing or other Content-Type, or one naming a zip container, stays
    // identity. A streamed response whose head declares Content-Length follows
    // the same min_bytes_ / max_bytes_ rule as a buffered body.
    // Buffered in-memory responses below this size remain identity, unless the
    // request refuses identity (e.g. "gzip, identity;q=0"): then any size is
    // encoded rather than answered with 406. File responses (context::file,
    // context::static_file) are never encoded at request time, whether their
    // bytes are read from disk or memory, so GET and HEAD describe the same
    // representation.
    std::size_t min_bytes_{1024};
    // Eligible bodies through this size are encoded synchronously on the
    // worker. It is the inline ceiling: larger bodies are offloaded to the
    // bounded blocking pool when it is enabled, and otherwise stay identity
    // (406 when the request refuses identity).
    std::size_t sync_bytes_{std::size_t{64} * 1024};
    // Buffered bodies above this size remain identity. Static files use their
    // own document-root precompression thresholds and still prefer checked-in
    // precompressed sidecars when present.
    std::size_t max_bytes_{std::size_t{64} * 1024 * 1024};
};

// The Web server runtime configuration every host honours: application,
// test_app, http_server and http_server_group validate this aggregate as one
// unit and publish the same normalized values to every worker. Optional fields
// disable only the policy they name. Worker scheduling is not part of it:
// application owns its workers (application_worker_config), a standalone host
// runs on the caller's loops.
// A final response that closes HTTP/1, and an HTTP/2 session that ends with
// GOAWAY, close lingering (RFC 9112 §9.6): TLS sends close_notify, TCP shuts
// down its send side, and peer input is read and discarded until the peer ends
// it, for at most 2 s and 4 MiB (fixed product limits), before TCP closes.
// Unread peer input therefore cannot reset the connection ahead of the final
// response; a lingering connection still counts as active and is closed by
// a worker stop. Idle and request-head timeout closes of a connection
// awaiting a request send TLS close_notify (RFC 9112 §9.8); write timeouts,
// transport errors and application::request_stop() close immediately.
// An HTTP/2 connection ends gracefully on its own (RFC 9113 §6.8) when it
// reaches max_requests_per_connection_ or a connection timeout fires: a
// first GOAWAY with a PING, then the final GOAWAY after the PING round trip
// or 1 s, whichever comes first (product limit). A timeout's drain ends the
// session at its final GOAWAY, cancelling streams still open; a write still
// blocked then is closed 2 s after the timeout. HTTP/3 does the same with its
// shutdown-notice and final GOAWAY (RFC 9114 §5.2).
// On Linux, a final buffered plain response may share its last TCP segment with
// FIN. Reusable, streamed and TLS output do not use this send hint.
// TCP may close before the session task is reclaimed. Worker shutdown still
// joins session tasks before retiring their worker-local resources.
struct server_config final {
    // HTTP connection inactivity: the keep-alive wait for the next request,
    // and a handler -- buffered or response-stream -- that neither reads nor
    // writes the connection (for a stream, the wait between two writes).
    // An HTTP/2 connection with no stream is idle from the end of its last
    // stream (or its readiness): frames that open no stream and this side's
    // writes do not renew it, as with Pingora's h2_idle_timeout; it then
    // drains with GOAWAY. Upgraded WebSockets and tunnels use their own
    // deadlines instead: websocket_lifecycle_options (idle, message
    // completion, heartbeat and close handshake) and
    // http_tunnel_route_config::idle_timeout_.
    std::optional<timeout_duration> idle_timeout_{std::chrono::seconds(75)};
    // How often connection timeouts are checked. A timeout fires once at least
    // its duration has passed, and at most about two intervals later. A worker
    // with no connection stops scanning until its next connection.
    timeout_duration connection_scan_interval_{std::chrono::seconds(1)};
    // Request-head inactivity; also bounds an HTTP/2 connection until the
    // client preface and SETTINGS arrive (with header_completion_timeout_).
    std::optional<timeout_duration> request_header_timeout_{std::chrono::seconds(10)};
    // Request-body inactivity. HTTP/2 times each stream's body on its own: a
    // stream that receives no DATA for this long (or whose body outlasts
    // body_completion_timeout_) is reset with RST_STREAM(CANCEL), leaving the
    // connection and its other streams untouched.
    std::optional<timeout_duration> request_body_timeout_{std::chrono::seconds(30)};
    // Absolute phase deadlines: progress does not renew these limits. The
    // connection's initial phase -- PROXY header, TLS or QUIC handshake,
    // request head and HTTP/2 preface -- is always bounded, so this one has no
    // "unset" (as Pingora always bounds the downstream handshake).
    timeout_duration header_completion_timeout_{std::chrono::seconds(30)};
    std::optional<timeout_duration> body_completion_timeout_{std::chrono::seconds(120)};
    // Inactivity of a connection write in progress: a buffered response, one
    // write of a response stream, a WebSocket or CONNECT tunnel write, or
    // HTTP/2 frame output (its RFC 8441 WebSockets and tunnels included).
    // Only write progress renews this limit -- input does not -- and it is not
    // a deadline for completing the whole response. It applies whatever the
    // read side is doing (idle, reading a body, a long-lived upgrade) and
    // whether or not a WebSocket heartbeat is configured: a peer that stops
    // reading has its connection closed. Time between response-stream writes
    // is governed by idle_timeout_. An HTTP/2 stream that waits this long for
    // peer flow-control window (send window 0) is reset with
    // RST_STREAM(CANCEL); its connection and other streams continue. A file
    // body read the next write waits on (on the blocking pool) is bounded by
    // the same limit: when it expires the response is answered with 503
    // before its head, or its connection (HTTP/1) or stream (HTTP/2) ends.
    // Also bounds the open awaited by context::file() and static_file():
    // an expired open returns a 503 file_read_unavailable response.
    std::optional<timeout_duration> write_timeout_{std::chrono::seconds(30)};
    // Absolute deadline for one write operation, counted from its start and
    // not renewed by progress, so a peer draining a byte per write_timeout_
    // cannot hold a write open: one buffered response (head and in-memory
    // body), one response-stream or upgrade write, one slice of a file body
    // (at most 64 KiB after the head), one HTTP/2 / HTTP/3 transport write,
    // or one HTTP/2 / HTTP/3 stream write across its flow-control waits (that
    // stream is reset with CANCEL / H3_REQUEST_CANCELLED). The default gives
    // a single 64 MiB write about 220 KiB/s; a larger in-memory body to a
    // slower client needs a longer limit (or a response stream / file body).
    std::optional<timeout_duration> write_completion_timeout_{std::chrono::minutes(5)};
    // One cooperative deadline for middleware and handler execution, shared
    // with downstream operations and subrequests. Successful SSE commit or
    // WebSocket/tunnel establishment ends it. Disabled unless configured.
    std::optional<timeout_duration> handler_timeout_{};
    // Bounded by default so a connection flood cannot exhaust FDs or memory.
    // At the cap, a new connection takes the slot of the connection that has
    // been idle between requests longest -- an HTTP/1 keep-alive connection
    // awaiting its next request, or an HTTP/2 connection without a stream --
    // whose socket is closed at once (as nginx reuses keep-alive connections
    // when worker_connections run out); active_connections_ may exceed the cap
    // by such closes until their sessions unwind. With no idle connection the
    // new socket is closed before TLS or HTTP protocol detection, so admission
    // never fabricates a response, and counted in connections_refused_.
    std::optional<std::size_t> max_connections_per_worker_{1024};
    // Cumulative request cap for each connection. HTTP/2 then drains gracefully
    // (RFC 9113 section 6.8): streams the client had in flight before the final
    // GOAWAY are still served, at most 128 beyond the cap. HTTP/3 sends its
    // shutdown-notice GOAWAY and the final one alike (RFC 9114 §5.2).
    std::optional<std::size_t> max_requests_per_connection_{1000};
    std::size_t max_buffered_body_bytes_{default_max_buffered_body_bytes};
    // Live inbound buffer allocations across buffered and streamed HTTP request
    // bodies, CONNECT tunnel reads (including chunks a handler still holds),
    // HTTP/3 tunnel datagrams waiting for their reader and websocket sessions.
    // Includes capacity and reallocation overlap; the limits cannot be
    // disabled. An allocation past either limit fails with std::bad_alloc,
    // which an unhandled request answers with 503. An HTTP/2 or HTTP/3 tunnel
    // whose unread bytes pass a limit is reset; a datagram past it is dropped.
    std::size_t max_inbound_buffer_bytes_per_worker_{256 * 1024 * 1024};
    std::size_t max_inbound_buffer_bytes_per_connection_{64 * 1024 * 1024};
    std::optional<std::size_t> max_stream_body_bytes_{};
    std::size_t max_websocket_message_bytes_{default_max_websocket_message_bytes};
    // Shared by all registered outbound HTTP client aliases on each worker.
    http_client_worker_config http_client_worker_{};
    // Host-wide representation policies applied to every HTTP response this
    // host prepares: routes, router::dispatch() and request_stream callbacks
    // alike. Absence disables the policy. compression_ also enables
    // negotiation of indexed precompressed static variants.
    std::optional<compression_config> compression_{};
    // Static policy, including early errors and subrequests. Owns all CORS
    // grants just like cors_middleware; use one or the other, not both.
    std::optional<http_cors_policy_options> cors_{};
    // Validation policy applied to inbound HTTP/1, HTTP/2 and HTTP/3 request targets.
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
};

struct trusted_proxy_config final {
    // CIDR lengths count bits in the literal's address family. For example,
    // 127.0.0.0/8 and ::ffff:127.0.0.0/104 describe the same mapped network.
    std::vector<std::string> cidrs_{};
    // Priority-ordered forwarding headers. When empty, defaults to
    // {"X-Forwarded-For", "Forwarded"}.
    std::vector<http_forwarded_header_spec> forwarding_headers_{};
    // Enable only when every trusted proxy sanitizes and appends matching
    // X-Forwarded-For / X-Forwarded-Proto elements.
    bool trust_x_forwarded_proto_{false};
};

}  // namespace ruvia
