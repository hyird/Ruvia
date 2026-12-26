#pragma once

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

// Intrusive, allocation-free wake primitive for one worker. Every operation
// which touches its waiter list is worker-affine; the worker_ref is therefore
// the dispatch target and the affinity capability, not an optional fast path.
class worker_signal final {
    enum class await_state_type : std::uint8_t {
        idle,
        linked,
        scheduled,
    };

public:
    class wait_operation final : private worker_completion_node {
    public:
        wait_operation(const wait_operation&) = delete;
        wait_operation& operator=(const wait_operation&) = delete;
        // Only a cold operation may move; a linked waiter must stay address-stable.
        wait_operation(wait_operation&& other) noexcept;
        wait_operation& operator=(wait_operation&&) = delete;
        void operator&() const = delete;
        ~wait_operation();

        [[nodiscard]] bool await_ready();
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> value) noexcept;
        void await_resume() noexcept;

    private:
        explicit wait_operation(worker_signal& signal) noexcept;
        static void run_completion(worker_completion_node* raw);
        void release_reservation() noexcept;

        worker_signal* signal_;
        wait_operation* wait_next_{nullptr};
        std::coroutine_handle<> continuation_{};
        await_state_type state_{await_state_type::idle};
        bool started_{false};
        friend class worker_signal;
    };

public:
    explicit worker_signal(const worker_ref& worker_value RUVIA_LIFETIMEBOUND);
    worker_signal(worker_ref&&) = delete;
    worker_signal(const worker_ref&&) = delete;
    ~worker_signal();

    worker_signal(const worker_signal&) = delete;
    worker_signal& operator=(const worker_signal&) = delete;
    worker_signal(worker_signal&&) = delete;
    worker_signal& operator=(worker_signal&&) = delete;

    // A cold single-use awaiter reserves the signal until completion or destruction.
    // Creation and starting the wait both require the bound worker.
    [[nodiscard]] wait_operation wait() & RUVIA_LIFETIMEBOUND;
    wait_operation wait() && = delete;

    // Coroutine adapter for wait(), suitable for task_group, when_all or as_awaitable.
    // Reserves this signal and validates worker affinity synchronously at the call.
    [[nodiscard]] task<void> wait_task() & RUVIA_LIFETIMEBOUND {
        return await_operation(wait());
    }
    task<void> wait_task() && = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return worker_;
    }
    const worker_ref& worker() const&& = delete;

    // Wakes every waiter, or leaves one pending wake when none waits. Like
    // wait(), it must run on the bound worker and throws std::logic_error
    // elsewhere. A failed resume dispatch after waiters were detached has no
    // recoverable owner and terminates.
    void notify() &;
    void notify() && = delete;

private:
    [[nodiscard]] static task<void> await_operation(wait_operation operation) {
        co_await std::move(operation);
    }
    [[nodiscard]] static const worker_ref& require_worker(const worker_ref& worker_value);
    void require_current_worker() const;
    void resume_scheduled(wait_operation* waiter, std::coroutine_handle<> continuation);

    // The owning session/connection keeps its stable worker_ref alive until
    // every signal waiter and scheduled resumption has joined.
    const worker_ref& worker_;
    detail::intrusive_fifo<wait_operation, &wait_operation::wait_next_> waiters_;
    std::size_t scheduled_waiters_{0};
    std::size_t reserved_waits_{0};
    bool pending_{false};
};

}  // namespace ruvia
