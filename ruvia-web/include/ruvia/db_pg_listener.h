#pragma once

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/db_config.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

namespace detail {
class pg_listener_state;
}  // namespace detail

// One asynchronous PostgreSQL NOTIFY message received by pg_listener.
struct pg_notification final {
    std::string channel_;
    std::string payload_;
    std::int32_t backend_pid_{0};
};

// Dedicated non-pooled PostgreSQL connection for asynchronous LISTEN / NOTIFY
// bound to one Ruvia event loop (worker-affine).
//
// Only one operation (connect / listen / unlisten / unlisten_all / receive) may
// be in flight at a time; start each task on the bound worker. Destroying
// the listener retires even unstarted tasks: receive() returns nullopt and
// connect / subscription operations fail with backend_error_code::closing.
class pg_listener final {
public:
    pg_listener(event_loop_ref loop, const db_config& config);
    ~pg_listener();

    pg_listener(const pg_listener&) = delete;
    pg_listener& operator=(const pg_listener&) = delete;
    pg_listener(pg_listener&&) = delete;
    pg_listener& operator=(pg_listener&&) = delete;

    [[nodiscard]] bool connected() const noexcept;
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

    // Opens (or re-opens after close/disconnect) the dedicated libpq session.
    [[nodiscard]] task<void> connect(operation_options options = {}) &;

    // Subscribes to / unsubscribes from PostgreSQL notification channels.
    // Channel identifiers are validated and safely quoted. Interrupting
    // an undrained command disconnects the session: reconnect and subscribe
    // again. Cancellation before sending preserves the current session.
    [[nodiscard]] task<void> listen(std::string_view channel, operation_options options = {}) &;
    [[nodiscard]] task<void> unlisten(std::string_view channel, operation_options options = {}) &;
    [[nodiscard]] task<void> unlisten_all(operation_options options = {}) &;

    // Awaits the next asynchronous notification. Returns std::nullopt if
    // close() is called before or during receive(), or the worker stops.
    // Otherwise cancellation, then expiry, take precedence over a queued
    // notification without consuming it. Each socket wait is also bounded by
    // db_config::read_timeout_. Timeout and cancellation throw db_error and
    // leave the subscription active; a transport error disconnects it.
    [[nodiscard]] task<std::optional<pg_notification>> receive(operation_options options = {}) &;

    // Idempotent, callable from any thread. The worker cancels the pending
    // operation and releases the connection. Reconnect after it completes.
    void close() noexcept;

private:
    std::shared_ptr<detail::pg_listener_state> state_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
