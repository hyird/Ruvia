#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <array>
#include <cstddef>
#include <optional>

#include "ruvia/byte_view.h"
#include "ruvia/quic_types.h"

// Server-chosen QUIC connection IDs (RFC 9000 §5.1) that route themselves to
// the worker owning the connection without exposing a linkable worker prefix
// on the wire (RFC 9000 §9.5), and stateless reset tokens (RFC 9000 §10.3).
// Each routed ID names its owner worker, masked and authenticated by the
// endpoint secret and the ID's random suffix, so sibling IDs of one
// connection share no fixed bytes and a client-chosen ID passes the tag check
// only by chance (one in 2^16):
//
//   bytes 0..1   (owner worker index) ^ mask, big endian
//   bytes 2..3   keyed 16-bit tag over the worker index and the random bytes
//   bytes 4..19  random (16 CSPRNG bytes)
//
// Every function is a pure function of the secret and its inputs, so every
// worker (or process) sharing one secret routes and resets identically.
namespace ruvia {

inline constexpr std::size_t quic_routed_cid_bytes = 20;

// One QUIC endpoint's key, shared by every worker serving the endpoint:
// generate it once with fill_random_bytes() and keep it secret.
using quic_endpoint_secret = std::array<std::byte, 32>;

// A fresh routed ID owned by `worker_index`. nullopt when `worker_index`
// exceeds 65535 or the CSPRNG fails.
[[nodiscard]] std::optional<quic_cid> make_routed_quic_cid(const quic_endpoint_secret& secret, std::size_t worker_index) noexcept;

// The worker a destination ID names, or nullopt when it is not a routed ID of
// `secret` (wrong length, bad tag) or names no worker below `worker_count`.
[[nodiscard]] std::optional<std::size_t> routed_quic_cid_owner(const quic_endpoint_secret& secret, byte_view cid, std::size_t worker_count) noexcept;

// The worker below `worker_count` (which must be positive) that opens the
// connection whose client Initial carries the client-chosen destination ID
// `cid`: a hash of it keyed by `secret`. Retransmissions of that Initial
// carry the same ID and reach the same worker without per-connection state,
// and a client that does not know the secret cannot choose its worker.
[[nodiscard]] std::size_t quic_initial_worker(const quic_endpoint_secret& secret, byte_view cid, std::size_t worker_count) noexcept;

// The stateless reset token of `cid` (RFC 9000 §10.3.2), derived from
// `secret`. nullopt when `cid` exceeds quic_max_cid_bytes or the derivation
// fails.
[[nodiscard]] std::optional<http3_quic_stateless_reset_token> make_quic_stateless_reset_token(const quic_endpoint_secret& secret, byte_view cid) noexcept;

}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP3
