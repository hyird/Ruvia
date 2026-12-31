#pragma once

#ifdef RUVIA_ENABLE_POSTGRESQL

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/capability_scope.h"
#include "ruvia/db_config.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

class db_executor;

namespace detail {
class pg_listener_state;
struct pg_listener_binding;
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
// Create via `pg_listen(db, options)` to reuse an installed PostgreSQL alias's
// configuration, worker, capability scope, and default operation bounds
// (parallel to `redis_executor::subscription()`), or construct directly with
// `(worker_ref, db_config)` for standalone usage.
//
// Only one operation (connect / listen / unlisten / unlisten_all / receive) may
// be in flight at a time; start each task on the bound worker. Destroying
// the listener (or expiring its bound capability scope) retires even unstarted
// tasks: receive() returns nullopt and connect / subscription operations fail
// with backend_error_code::closing.
class pg_listener final {
public:
    pg_listener(worker_ref worker, const db_config& config);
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
    // close() is called before or during receive(), the bound listener stop
    // token triggers, the capability scope expires, or the worker stops.
    // Otherwise per-call cancellation, then expiry, take precedence over a
    // queued notification without consuming it. Each socket wait is also
    // bounded by db_config::read_timeout_; an unbounded receive (no stoppable
    // token, no operation timeout, and no db_config::read_timeout_) throws
    // std::invalid_argument. Timeout and cancellation throw db_error and leave
    // the subscription active; a transport error disconnects it.
    [[nodiscard]] task<std::optional<pg_notification>> receive(operation_options options = {}) &;

    // Idempotent, callable from any thread. The worker cancels the pending
    // operation and releases the connection. Reconnect after it completes.
    void close() noexcept;

private:
    friend pg_listener pg_listen(const db_executor& db, operation_options options);

    explicit pg_listener(detail::pg_listener_binding&& binding);
    void expire_capability() noexcept;

    std::shared_ptr<detail::pg_listener_state> state_;
    // Declared last so it unlinks from the capability scope before closing.
    ::ruvia::capability_registration<&pg_listener::expire_capability> registration_{};
};

// Opens a dedicated PostgreSQL LISTEN / NOTIFY listener bound to `db`'s
// installed PostgreSQL configuration, worker, capability scope, and default
// operation bounds (parallel to `redis_executor::subscription()`). Requires
// `db.driver() == db_driver::postgresql` and either a stoppable stop_token or
// a finite operation timeout (throws std::invalid_argument otherwise).
[[nodiscard]] pg_listener pg_listen(const db_executor& db, operation_options options = {});

}  // namespace ruvia

#endif  // RUVIA_ENABLE_POSTGRESQL
