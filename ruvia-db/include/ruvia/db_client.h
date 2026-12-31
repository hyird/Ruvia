#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <memory>

#include "ruvia/db_config.h"
#include "ruvia/db_executor.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

#ifdef RUVIA_ENABLE_REDIS
class redis_executor;
#endif

namespace detail {
class db_client_state;
struct db_executor_access;
}  // namespace detail

// One database pool bound to one Ruvia event loop. It is the standalone
// counterpart of db(host): application-created and attached workers use
// the same worker-local backend without an HTTP application or a special context.
class db_client final {
public:
    db_client(event_loop_ref loop, const db_config& config);
    // Cache operations delegate to a caller-supplied db_query_cache_store on
    // the same worker. Shut this client down before retiring the store's dependencies.
    db_client(event_loop_ref loop, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy);
#ifdef RUVIA_ENABLE_REDIS
    // Cache operations borrow an existing Redis capability on the same worker.
    // Connect Redis first and shut this client down before its Redis owner.
    db_client(event_loop_ref loop, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy);
#endif
    ~db_client();

    db_client(const db_client&) = delete;
    db_client& operator=(const db_client&) = delete;
    db_client(db_client&&) = delete;
    db_client& operator=(db_client&&) = delete;

    // Lazy and worker-affine. Options are owned at call time; the timeout
    // starts with the task and covers DNS, connection and initialization.
    // It may only tighten configuration. Only the first starter may connect.
    [[nodiscard]] task<void> connect(operation_options options = {}) &;

    // Handles and operations borrow this client's open lifecycle. A temporary
    // client would begin pool shutdown at the end of the full expression.
    // Each call registers one allocation-free capability with the client
    // operation scope, so keep the returned handle for a sequence of commands
    // instead of calling executor() per command. A standalone handle has
    // no request deadline; derive operation options with with_options().
    [[nodiscard]] db_executor executor() const& RUVIA_LIFETIMEBOUND;
    db_executor executor() const&& = delete;

    // Idempotent and callable from any thread. Pool teardown runs on the bound
    // event loop; use shutdown() when its completion must be awaited.
    void request_stop() noexcept;
    // Pending pool waiters report backend_error_code::closing, distinct from
    // user-token cancellation (backend_error_code::cancelled).
    // Requests cancellation, joins worker-owned operations, and completes on
    // the bound event loop after the client teardown is finished.
    [[nodiscard]] task<void> shutdown() &;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

private:
    friend struct detail::db_executor_access;
    std::shared_ptr<detail::db_client_state> state_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
