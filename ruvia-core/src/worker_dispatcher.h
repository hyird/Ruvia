#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>

#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_capacity.h"
#include "worker_lanes.h"
#include "worker_shutdown_registry.h"
#include "worker_timer_queue.h"

namespace ruvia::detail {

// The worker whose run_context() is executing on this thread, or nullptr. A
// plain thread-local read: worker-affine paths use it to skip the dispatcher
// mutex once they know they run on their own worker.
[[nodiscard]] const worker_dispatcher* current_worker_dispatcher() noexcept;

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
class worker_dispatcher final : public std::enable_shared_from_this<worker_dispatcher> {
public:
    // The blocking pool is borrowed until context detachment. Null leaves the
    // worker without one; detached dispatcher endpoints may outlive the pool.
    worker_dispatcher(asio::io_context& io_context, worker_queue_capacity capacity, ruvia::blocking_pool* pool);
    ~worker_dispatcher();

    worker_dispatcher(const worker_dispatcher&) = delete;
    worker_dispatcher& operator=(const worker_dispatcher&) = delete;

    // The endpoint `worker` shares; null for an empty worker_ref.
    [[nodiscard]] static worker_dispatcher* of(const worker_ref& worker) noexcept;
    // A worker_ref sharing `dispatcher`.
    [[nodiscard]] static worker_ref make_ref(std::shared_ptr<worker_dispatcher> dispatcher) noexcept;

    // Borrow prepare synchronously outside the mutex, after reserving a slot.
    // Only the resulting task is retained.
    [[nodiscard]] post_status post(function_ref<void(move_only_function<void()>&)> prepare);
    enum class defer_kind : std::uint8_t {
        control,
        completion,
    };
    // A target move can run stop handlers. Reserve the handoff before moving
    // the caller's task; a detached context leaves it with the caller.
    [[nodiscard]] bool defer_if_attached(move_only_function<void()>&& task, defer_kind kind);
    // On this worker's own run_context() thread the callable goes straight to
    // the io_context without the dispatcher mutex or type erasure; elsewhere it
    // takes defer_if_attached(). Dispatch failure is terminal.
    template <typename fn_type>
    void defer_or_terminate(fn_type&& fn) noexcept;
    [[nodiscard]] bool enqueue_completion(worker_completion_node& node) noexcept;
    void enqueue_completion_or_terminate(worker_completion_node& node) noexcept;
    // False only if detached or ring growth failed before publication.
    [[nodiscard]] bool enqueue_resume(std::coroutine_handle<> continuation) noexcept;
    void retain_task_worker() noexcept;
    void release_task_worker() noexcept;
    // Links `registration`, a member of the object `owner` aliases, for both
    // stop phases; false once the worker stops accepting.
    [[nodiscard]] bool register_shutdown(worker_shutdown_registration& registration, std::weak_ptr<void> owner, const worker_shutdown_operations_type& operations);
    // Runs after the first stopping batch has notified every hook, or now if
    // no batch is active. Its owner is published with accepting=false.
    void when_shutdown_notifications_complete(move_only_function<void()> callback);
    [[nodiscard]] bool notifying_shutdown_on_current_thread() const noexcept;
    // Runs `callback` once the worker is idle, inline if it already is; false,
    // without running it, once the execution context is detached.
    [[nodiscard]] bool when_idle(move_only_function<void()> callback);
    [[nodiscard]] bool schedule_timer(worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept>&& completion, timer_kind kind);
    void keep_io_timers_until_finalize() noexcept {
        timers_.keep_io_timers_until_finalize();
    }
    [[nodiscard]] bool acquire_retained_io();
    void release_retained_io() noexcept;
    [[nodiscard]] bool retained_io_available() const noexcept {
        return timers_.retained_io_available();
    }
    void stop_admission_timers() noexcept;
    // Foreign callers record cancellation under timer_mutex_ and then post a
    // wakeup under mutex_ (never nested). The worker may claim the outcome
    // first in an already running timer turn.
    void request_timer_cancellation(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept;
    // On the worker, or after detachment has serialized its timer activity.
    void stop_timers(timer_cancel_delivery delivery = timer_cancel_delivery::notify_cancelled) noexcept;
    void run_context(move_only_function<void()> startup_handler, move_only_function<void(std::exception_ptr) noexcept> failure_handler, move_only_function<void() noexcept> shutdown_handler);
    void close() noexcept;
    // Normal retirement closes the completion lane atomically with observing
    // its last drain. When delayed, the dispatcher keeps the context running
    // and invokes retired on the runner after detaching.
    bool retire_context(move_only_function<void()> retired) noexcept;
    // Forced detachment at destruction (no more context turns available).
    void detach_context() noexcept;
    void wait_for_reservations() noexcept;
    [[nodiscard]] bool attached() const noexcept;
    [[nodiscard]] asio::io_context& io_context() const noexcept;
    [[nodiscard]] asio::io_context::executor_type executor() const;
    [[nodiscard]] bool timers_stopping() const noexcept;
    [[nodiscard]] bool is_current() const noexcept;
    // Publish the attached worker's external failure route before native Asio
    // handlers run on its context.
    void enable_external_runner(move_only_function<void(std::exception_ptr) noexcept> failure_handler);
    [[nodiscard]] const worker_dispatcher* enter_worker() const;
    void leave_worker(const worker_dispatcher* previous) const noexcept;
    [[nodiscard]] bool accepting() const noexcept;
    [[nodiscard]] worker_id id() const noexcept;
    [[nodiscard]] ruvia::blocking_pool* blocking_pool() const noexcept;

private:
    friend class ::ruvia::worker_shutdown_registration;
    friend class ::ruvia::worker_timer_registration;
    friend class worker_timer_queue;

    static constexpr std::size_t no_node = no_dispatcher_node;
    static constexpr std::size_t initial_resume_capacity_cap = 64;
    static constexpr std::size_t initial_timer_capacity_cap = 64;
    using waiter_node_type = dispatcher_waiter_node;
    using waiter_list_type = intrusive_fifo<waiter_node_type, &waiter_node_type::next_>;

    // All writes to context_attached_ and accepting_ hold mutex_; reads under
    // mutex_ therefore need only relaxed ordering, while lock-free readers use
    // acquire paired with release stores under mutex_.
    [[nodiscard]] bool attached_locked() const noexcept {
        return context_attached_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool accepting_locked() const noexcept {
        return accepting_.load(std::memory_order_relaxed);
    }

    // True only inside this worker's run_context(), where the io_context is
    // alive and detach_context() cannot run concurrently (see its contract).
    [[nodiscard]] bool running_on_worker() const noexcept;
    // Step 2 of detached-safe cross-thread posting (takes mutex_ only).
    template <typename fn_type>
    void try_post_detached_safe(fn_type&& fn, std::string_view failure_context) noexcept;

    enum class waiter_readiness : std::uint8_t {
        ready,
        pending,
        detached,
    };
    template <typename probe_type>
    [[nodiscard]] bool register_waiter_or_run(waiter_list_type& waiters, move_only_function<void()>& callback, const probe_type& probe_locked);

    [[nodiscard]] waiter_node_type* take_idle_callbacks_locked() noexcept;
    [[nodiscard]] bool idle_locked() const noexcept;
    static void notify_waiters(waiter_node_type* head, bool invoke = true) noexcept;
    // Returns whether this call opened the (single) stopping batch.
    [[nodiscard]] bool begin_stopping(bool abandon_drain) noexcept;
    [[nodiscard]] bool begin_stopping_locked(bool abandon_drain) noexcept;
    void notify_stopping(bool batch_active) noexcept;
    void unlink_shutdown(worker_shutdown_registration& registration) noexcept;
    void abandon_queued() noexcept;
    // Shared post-failure sequence: notify shutdown hooks, release any
    // unstarted batch tail and queued tasks, then notify newly idle waiters.
    void abandon_after_failure(bool batch_active, std::size_t abandoned_batch_head = no_node) noexcept;
    // Runs abandon_after_failure() and delivers to attached_failure_handler_ if set.
    [[nodiscard]] bool fail_work_item(const std::exception_ptr& failure, bool batch_active, std::size_t abandoned_batch_head = no_node) noexcept;

    void post_drain_unlocked(bool track_defer, std::size_t rollback_index = no_node);
    [[nodiscard]] post_status reserve(std::size_t& index) noexcept;
    void publish(std::size_t index);
    void release_abandoned_node(std::size_t index) noexcept;
    void release_abandoned_chain(std::size_t index) noexcept;
    void finish_defer() noexcept;
    void finish_callable_completion(bool on_context) noexcept;
    enum class retirement_check : std::uint8_t {
        terminal,
        after_completion,
    };
    bool try_finish_retirement(retirement_check check) noexcept;
    void finish_detaching_context() noexcept;
    void disable_external_runner() noexcept;
    void drain();
    [[nodiscard]] bool track_defer_for_wakeup_locked() noexcept;
    void post_completion_wakeup_unlocked(bool track_defer) noexcept;
    void drain_completions();
    [[nodiscard]] bool has_occupied_timer(std::size_t slot, std::uint64_t generation) const noexcept;
    [[nodiscard]] bool has_occupied_timer_foreign(std::size_t slot, std::uint64_t generation) const noexcept;
    void complete_timer_cancellation(std::size_t slot, std::uint64_t generation) noexcept;
    void on_timer_fired(std::uint64_t generation, const std::error_code& error);

    // Cache-line domain 1: immutable identity/pointers and mostly-read atomics.
    // Isolated from mutex_-contended fields so lock-free queries stay shared in L1.
    asio::io_context& io_context_;
    ruvia::blocking_pool* const blocking_pool_;
    const worker_id worker_id_;
    std::atomic_bool accepting_{true};
    std::atomic_bool context_attached_{true};
    std::atomic_bool external_runner_{false};

    // Cache-line domain 2: cross-thread mutex-protected submission, completion & control state.
    alignas(64) mutable std::mutex mutex_;
    std::condition_variable pending_changed_;
    // Off-worker defers admitted while attached that are still queuing into
    // the context without the mutex; detach_context() waits for zero.
    std::size_t defer_count_{0};
    waiter_list_type idle_waiters_{};
    std::thread::id shutdown_notification_thread_{};
    waiter_list_type shutdown_notification_waiters_{};
    bool retirement_requested_{false};
    bounded_task_queue task_queue_;
    completion_lane completions_;

    // Cache-line domain 3: worker-exclusive hot-path & retirement state.
    // Runner-only. Each completion batch yields after the first local Asio post.
    alignas(64) bool local_defer_posted_{false};
    // Owner-only, distinct from queued completions: a suspended task may need
    // stop_admission_ to run before it can finish.
    std::size_t started_tasks_{0};
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> task_work_;
    // Runner-only; until the last drain, even a producer still publishing a
    // wakeup into an otherwise empty io_context is guaranteed a runner.
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> retirement_work_;
    move_only_function<void()> retired_;
    move_only_function<void(std::exception_ptr) noexcept> attached_failure_handler_;
    single_slot_storage task_release_slot_{};

    // Cache-line domain 4: independent leaf-mutex sub-components (never nested with mutex_).
    alignas(64) worker_shutdown_registry shutdown_hooks_;
    alignas(64) worker_timer_queue timers_;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

inline worker_dispatcher* worker_dispatcher::of(const worker_ref& worker) noexcept {
    return worker.dispatcher_.get();
}

inline worker_ref worker_dispatcher::make_ref(std::shared_ptr<worker_dispatcher> dispatcher) noexcept {
    return worker_ref(std::move(dispatcher));
}

template <typename fn_type>
inline void worker_dispatcher::defer_or_terminate(fn_type&& fn) noexcept {
    try {
        if (running_on_worker()) {
            asio::post(io_context_, std::forward<fn_type>(fn));
            local_defer_posted_ = true;
        } else if (!defer_if_attached(std::forward<fn_type>(fn), defer_kind::control)) {
            std::terminate();
        }
    } catch (...) {
        report_unhandled_failure("worker_dispatcher::defer_or_terminate", std::current_exception());
        std::terminate();
    }
}

template <typename fn_type>
inline void worker_dispatcher::try_post_detached_safe(fn_type&& fn, std::string_view failure_context) noexcept {
    {
        const std::lock_guard lock(mutex_);
        if (!attached_locked()) {
            return;
        }
        ++defer_count_;
    }
    try {
        asio::post(io_context_, std::forward<fn_type>(fn));
    } catch (...) {
        report_unhandled_failure(failure_context, std::current_exception());
        finish_defer();
        std::terminate();
    }
    finish_defer();
}

inline asio::io_context& worker_dispatcher::io_context() const noexcept {
    return io_context_;
}

inline bool worker_dispatcher::timers_stopping() const noexcept {
    return timers_.stopping();
}

inline ruvia::blocking_pool* worker_dispatcher::blocking_pool() const noexcept {
    return attached() ? blocking_pool_ : nullptr;
}

inline bool worker_dispatcher::running_on_worker() const noexcept {
    return current_worker_dispatcher() == this && attached();
}

}  // namespace ruvia::detail
