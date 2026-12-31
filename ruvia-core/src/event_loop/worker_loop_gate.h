#pragma once

#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>

#include "ruvia/blocking_pool_options.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {
class blocking_pool;
}  // namespace ruvia

namespace ruvia::detail {

class worker_stop_listener;

using worker_blocking_pool_holder = std::variant<blocking_pool*, std::shared_ptr<blocking_pool>>;

[[nodiscard]] worker_blocking_pool_holder resolve_blocking_pool(const std::variant<blocking_pool_options, blocking_pool*>& choice);
[[nodiscard]] blocking_pool* observe_blocking_pool(const worker_blocking_pool_holder& pool) noexcept;

enum class loop_work : unsigned char {
    root,
    stop_callback,
    cleanup,
};

struct worker_loop_gate_hooks final {
    move_only_function<void() noexcept> request_stop_{};
    move_only_function<void() noexcept> finalize_{};
    move_only_function<void(std::exception_ptr) noexcept> failure_sink_{};
    bool track_stop_listeners_{false};
};

// Unified retirement gate shared by worker_runtime, worker_pool, and
// worker_attachment. Stop closes root admission; the owner's idle notification
// seals stop callbacks. Cleanup can join until the sealed gate drains and
// claims finalization.
class worker_loop_gate final : public std::enable_shared_from_this<worker_loop_gate> {
public:
    worker_loop_gate(worker_dispatcher& dispatcher, worker_ref worker, worker_loop_gate_hooks hooks);

    worker_loop_gate(const worker_loop_gate&) = delete;
    worker_loop_gate& operator=(const worker_loop_gate&) = delete;

    void install_shutdown_registration();
    void set_failure_sink(move_only_function<void(std::exception_ptr) noexcept> sink) noexcept;

    void worker_stopping_complete() noexcept;

    void route_failure(std::exception_ptr failure, const char* unbound_context) noexcept;
    [[noreturn]] void fail_teardown_start(std::exception_ptr failure) noexcept;

    void stop() noexcept;
    void complete_stop_admission() noexcept;
    [[nodiscard]] bool try_begin_work(loop_work kind) noexcept;
    void finish_work() noexcept;

    // External context forced shutdown: marks gate closed, cancels unstarted
    // stop listeners, and returns the count of still-pending work items.
    [[nodiscard]] std::size_t force_close_and_drain_unstarted() noexcept;

    void track_stop_listener(const std::shared_ptr<worker_stop_listener>& listener);

    [[nodiscard]] worker_dispatcher& dispatcher() noexcept {
        return dispatcher_;
    }
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    enum class retirement_phase : unsigned char {
        open,
        stopping,
        sealed,
        closed,
    };

    void seal_retirement() noexcept;
    void defer_finalize_stop() noexcept;
    void finalize_stop() noexcept;
    void cancel_unstarted_stop_listeners() noexcept;

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_dispatcher& dispatcher_;
    worker_ref worker_;
    worker_loop_gate_hooks hooks_;
    mutable std::mutex failure_sink_mutex_;
    std::shared_ptr<move_only_function<void(std::exception_ptr) noexcept>> failure_sink_;
    std::mutex stop_listeners_mutex_;
    std::vector<std::weak_ptr<worker_stop_listener>> stop_listeners_;
    std::mutex retirement_mutex_;
    retirement_phase phase_{retirement_phase::open};
    std::size_t pending_work_{};
};

}  // namespace ruvia::detail
