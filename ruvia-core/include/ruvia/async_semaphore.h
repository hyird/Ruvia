#pragma once

#include <cstddef>
#include <memory>
#include <optional>

#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

// A fixed, cross-worker quota. Each wait resumes on its own caller worker;
// neither waiting nor handing off a permit occupies a blocking pool thread.
class async_semaphore final {
    struct state;

public:
    // A single admission. May outlive the semaphore and be returned on any thread.
    class permit final {
    public:
        permit(const permit&) = delete;
        permit& operator=(const permit&) = delete;
        permit(permit&&) noexcept = default;
        permit& operator=(permit&& other) noexcept;
        ~permit();

        [[nodiscard]] bool valid() const noexcept;
        void release() noexcept;

    private:
        friend class async_semaphore;
        explicit permit(std::shared_ptr<state> owner) noexcept;

        std::shared_ptr<state> owner_;
    };

    explicit async_semaphore(std::size_t capacity);
    async_semaphore(const async_semaphore&) = delete;
    async_semaphore& operator=(const async_semaphore&) = delete;
    async_semaphore(async_semaphore&&) = delete;
    async_semaphore& operator=(async_semaphore&&) = delete;
    ~async_semaphore();

    [[nodiscard]] std::size_t capacity() const noexcept;
    [[nodiscard]] std::size_t available() const noexcept;
    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] std::optional<permit> try_acquire() const noexcept;

    // The cold task owns the state, worker and options. Only starting the task
    // on `worker` attempts admission; queued requests receive permits in FIFO order.
    [[nodiscard]] task<wait_result<permit>> acquire(worker_ref worker, operation_options options = {}) const&;
    task<wait_result<permit>> acquire(worker_ref, operation_options = {}) const&& = delete;

    // For cleanup of already admitted work only. Joins the same FIFO even
    // during worker shutdown; only close() can reject it. The caller must
    // keep its event loop running until the cleanup completes.
    [[nodiscard]] task<wait_result<permit>> acquire_for_cleanup(worker_ref worker) const&;
    task<wait_result<permit>> acquire_for_cleanup(worker_ref) const&& = delete;

    // Also called by destruction. Cancels no grant already committed to a waiter.
    void close() noexcept;

private:
    enum class admission {
        regular,
        cleanup,
    };
    [[nodiscard]] static task<wait_result<permit>> acquire_task(std::shared_ptr<state> owner, worker_ref worker, operation_options options, admission mode);

    std::shared_ptr<state> state_;
};

}  // namespace ruvia
