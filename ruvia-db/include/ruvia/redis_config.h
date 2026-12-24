#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "ruvia/borrowed_text.h"
#include "ruvia/checked_integer.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/ip_address.h"
#include "ruvia/timeout_duration.h"

namespace ruvia {

enum class redis_protocol_version : std::uint8_t {
    resp2 = 2,
    resp3 = 3,
};

struct redis_config final {
    // Validated unbracketed transport host; DNS names may retain one trailing dot.
    std::string host_{"127.0.0.1"};
    // Checked before narrowing; must be non-zero.
    port_number port_{6379};
    std::string username_{};
    std::string password_{};
    // Redis requires peer identity verification whenever TLS is enabled.
    client_tls_config tls_{};
    std::uint32_t database_{0};
    // Must be greater than zero. Ordinary commands share pooled connections via
    // bounded pipelining when eligible; explicit pipeline and transaction
    // batches acquire one exclusive pooled connection lease for their duration.
    positive_size pool_size_per_worker_{4};
    // Blocking commands are routed to a separate lazy-connect pool under the
    // same alias, so they cannot consume ordinary request/reply connections.
    // Set to 0 to disable the blocking pool when no blocking commands are used.
    std::size_t blocking_pool_size_per_worker_{1};
    // Absence explicitly disables the corresponding timeout. connect_timeout is one
    // deadline shared by DNS resolution, TCP establishment, AUTH, and SELECT.
    // command_timeout bounds a whole logical command or pipeline on the ordinary
    // pool, including write and every reply read, rather than restarting for
    // each I/O wait; startup commands honor the earlier of both deadlines.
    // The isolated blocking pool does not inherit this timeout: typed finite
    // waits bound the reply by their Redis wait plus a one-second grace, armed
    // when the command is written, so slot acquisition (acquire_timeout) and a
    // lazy connect (connect_timeout) do not consume the server-side window.
    // Infinite waits require an explicit stop_token or operation timeout.
    std::optional<timeout_duration> connect_timeout_{std::chrono::seconds(5)};
    std::optional<timeout_duration> command_timeout_{std::chrono::seconds(30)};
    std::optional<timeout_duration> acquire_timeout_{std::chrono::seconds(5)};
    // Absence disables the reply byte limit.
    std::optional<positive_size> max_reply_bytes_{std::size_t{64} * 1024 * 1024};
    // Must be greater than zero.
    positive_size max_array_depth_{64};
    client_tcp_config tcp_{.keep_alive_ = tcp_keep_alive_policy::system_default};
    // Liveness of a redis_subscription's dedicated connection while a read()
    // waits: after one interval without input it sends PING (unless a command
    // written since the last input is still awaiting its reply), and after one
    // more interval without input it closes the subscription, failing the
    // read with redis_error(timeout). Any received byte restarts the interval;
    // PING replies are consumed and never surface as events. Absence disables
    // the probe; a configured interval must be greater than zero.
    std::optional<timeout_duration> subscription_ping_interval_{std::chrono::seconds(30)};
    // Optional RESP protocol version negotiated on connect via HELLO (2 or 3).
    // When unset, legacy AUTH/SELECT startup is preserved without HELLO.
    std::optional<redis_protocol_version> protocol_version_{};
};

struct redis_registration_config final {
    borrowed_text alias_{"default"};
    redis_config config_{};
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
