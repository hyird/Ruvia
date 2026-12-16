#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <variant>

#include "ruvia/blocking_pool_options.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/worker_runtime.h"

namespace ruvia {

class blocking_pool;

struct worker_pool_options final {
    std::size_t loop_count_{0};
    std::size_t queue_capacity_{1024};
    worker_io_policy io_policy_{worker_io_policy::single_owner};
    // Pool shared by every loop for run_blocking() and client host lookups.
    // Options make this pool own one; a pointer borrows a caller-owned pool
    // that must outlive this pool; nullptr leaves the loops without one.
    std::variant<blocking_pool_options, blocking_pool*> blocking_pool_{blocking_pool_options{.thread_count_ = 1}};
};

class worker_pool final {
public:
    explicit worker_pool(worker_pool_options options = {});
    ~worker_pool();

    worker_pool(const worker_pool&) = delete;
    worker_pool& operator=(const worker_pool&) = delete;
    worker_pool(worker_pool&&) = delete;
    worker_pool& operator=(worker_pool&&) = delete;

    void start();
    // Closes admission on every loop without waiting; safe from any thread.
    void request_stop() noexcept;
    // Stops the pool and waits for every worker to finish its managed cleanup.
    // If join() happens before start(), it creates short-lived owner threads to
    // drain accepted work and run stop callbacks. Loop handles become invalid
    // once joined. A member worker, a shutdown observer, the joining thread's
    // diagnostics, or a caller whose own thread or reservation would have to
    // drain gets logic_error before join changes the pool's state.
    void join();

    [[nodiscard]] std::size_t loop_count() const noexcept;
    [[nodiscard]] event_loop_ref loop(std::size_t index) const;
    [[nodiscard]] event_loop_ref next_loop() noexcept;
    [[nodiscard]] event_loop_ref loop_for(std::uint64_t key) const noexcept;
    [[nodiscard]] event_loop_ref loop_for(std::string_view key) const noexcept;

private:
    struct impl_type;
    std::shared_ptr<impl_type> impl_;
};

}  // namespace ruvia
