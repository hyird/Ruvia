#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <memory>

#include "ruvia/event_loop_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/redis_config.h"
#include "ruvia/redis_executor.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

namespace detail {
class redis_client_state;
struct redis_executor_access;
}  // namespace detail

// One Redis client bound to one event_loop_ref, independent of HTTP and application.
// Handles, repositories and operations are worker-affine capabilities. shutdown()
// retires their scope and joins started operations. Owning command results use
// standard containers and may outlive the client; Pub/Sub events still borrow
// their subscription's current reply.
class redis_client final {
public:
    redis_client(event_loop_ref loop, const redis_config& config);
    ~redis_client();
    redis_client(const redis_client&) = delete;
    redis_client& operator=(const redis_client&) = delete;
    redis_client(redis_client&&) = delete;
    redis_client& operator=(redis_client&&) = delete;

    // Owns options at the call; lazy, single-start and worker-affine. The
    // relative budget starts when awaited and bounds all ordinary connections,
    // including DNS, TCP/TLS, AUTH and SELECT. Configuration limits still apply.
    [[nodiscard]] task<void> connect(operation_options options = {}) &;
    // Each call registers one allocation-free capability with the client
    // operation scope, so keep the returned handle for a sequence of commands
    // instead of calling executor() per command. A standalone handle has
    // no request deadline and defaults to the client's lifetime token.
    [[nodiscard]] redis_executor executor() const& RUVIA_LIFETIMEBOUND;
    redis_executor executor() const&& = delete;

    // Immediate, non-blocking, thread-safe stop request; socket I/O runs only
    // on the bound loop. Await shutdown() to finish retiring resources.
    void request_stop() noexcept;
    // Await on the bound loop to cancel and join all started operations.
    [[nodiscard]] task<void> shutdown() &;
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

private:
    friend struct detail::redis_executor_access;
    std::shared_ptr<detail::redis_client_state> state_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
