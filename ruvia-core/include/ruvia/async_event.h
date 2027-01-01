#pragma once

#include <memory>
#include <optional>

#include "ruvia/operation_options.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

// One publication for all present and future waiters. Only a waiter is
// interrupted by its deadline, stop token or worker shutdown, never the event.
class async_event final {
    struct state;
    using queue_type = detail::bounded_wait_fifo<>;

    // Owned by the wait operation, including before it starts. Closing the
    // publisher cannot invalidate the queue or its cancellation callbacks.
    struct probe final {
        std::shared_ptr<state> owner_;
        [[nodiscard]] std::optional<wait_status> operator()(queue_type::batch&) const noexcept;
    };

public:
    using wait_operation = queue_type::operation<probe>;

    async_event();
    async_event(const async_event&) = delete;
    async_event& operator=(const async_event&) = delete;
    ~async_event();

    void set() noexcept;
    [[nodiscard]] bool is_set() const noexcept;
    [[nodiscard]] wait_operation wait(worker_ref worker, operation_options options = {}) const&;
    wait_operation wait(worker_ref, operation_options = {}) const&& = delete;

    // Required retirement of already admitted work. Worker shutdown must
    // not release borrowed state before the publisher sets or closes the event.
    [[nodiscard]] wait_operation wait_for_cleanup(worker_ref worker) const&;
    wait_operation wait_for_cleanup(worker_ref) const&& = delete;

private:
    std::shared_ptr<state> state_;
};

}  // namespace ruvia
