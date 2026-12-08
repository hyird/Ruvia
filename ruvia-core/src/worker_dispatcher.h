#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include "intrusive_fifo.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

// The dispatcher's state, declared ahead of it: the dispatcher queue and the
// worker's lifecycle (worker_dispatcher.cpp), and the timer heap that shares
// its mutex (worker_timer.cpp).
inline constexpr std::size_t no_timer_slot = static_cast<std::size_t>(-1);

// One pending deadline in the indexed min-heap. `slot_` indexes `timer_slots_`,
// whose `heap_index_` tracks the entry's current position for O(log N) / O(1) tail removal.
struct timer_entry final {
    std::chrono::steady_clock::time_point deadline_;
    std::uint64_t sequence_{0};
    std::size_t slot_{no_timer_slot};
};

// A registration slot, reused through a free list; `generation` invalidates every
// external handle that referred to a previous occupant. Slots never move or die
// before the dispatcher, so a bound registration may read `active_generation_`
// from any thread: it holds the occupant's generation while the timer is
// pending and 0 otherwise, and is released before any completion runs.
struct timer_slot final {
    std::uint64_t generation_{0};
    std::atomic<std::uint64_t> active_generation_{0};
    std::size_t next_free_{no_timer_slot};
    std::size_t heap_index_{no_timer_slot};
    bool occupied_{false};
    bool cancel_requested_{false};
    move_only_function<void(worker_timer_status)> completion_;
};

// The worker whose run_context() is executing on this thread, or nullptr. A
// plain thread-local read: worker-affine paths use it to skip the dispatcher
// mutex once they know they run on their own worker.
[[nodiscard]] const worker_dispatcher* current_worker_dispatcher() noexcept;

inline constexpr std::size_t no_dispatcher_node = static_cast<std::size_t>(-1);

struct dispatcher_waiter_node final {
    explicit dispatcher_waiter_node(move_only_function<void()>&& callback_value) noexcept :
        callback_(std::move(callback_value)) {}

    move_only_function<void()> callback_;
    dispatcher_waiter_node* next_{nullptr};
};

struct dispatcher_node final {
    move_only_function<void()> task_;
    std::size_t next_{no_dispatcher_node};
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
class worker_dispatcher final : public std::enable_shared_from_this<worker_dispatcher> {
public:
    // The blocking pool is borrowed until context detachment. Null leaves the
    // worker without one; detached dispatcher endpoints may outlive the pool.
    worker_dispatcher(asio::io_context& io_context, std::size_t capacity, ruvia::blocking_pool* pool);
    ~worker_dispatcher();

    worker_dispatcher(const worker_dispatcher&) = delete;
    worker_dispatcher& operator=(const worker_dispatcher&) = delete;

    // The endpoint `worker` shares; null for an empty worker_ref.
    [[nodiscard]] static worker_dispatcher* of(const worker_ref& worker) noexcept;
    // A worker_ref sharing `dispatcher`.
    [[nodiscard]] static worker_ref make_ref(std::shared_ptr<worker_dispatcher> dispatcher) noexcept;

    // The one bounded admission; see worker_ref::post_factory(), which has
    // already rejected an empty `factory`.
    [[nodiscard]] post_status post_factory(move_only_function<move_only_function<void()>()> factory);
    // Queues `task` on the io_context; false, dropping it, once the context
    // was detached. Off the worker an admitted defer delays detach_context(),
    // after which the context may be destroyed, until it is queued.
    [[nodiscard]] bool defer_if_attached(move_only_function<void()> task, bool report_attached_failure = false);
    // On this worker's own run_context() thread the callable goes straight to
    // the io_context without the dispatcher mutex or type erasure; elsewhere it
    // takes defer_if_attached(). Dispatch failure is terminal.
    template <typename fn_type>
    void defer_or_terminate(fn_type&& fn) noexcept;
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
    [[nodiscard]] bool schedule_timer(worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status)> completion);
    enum class timer_cancel_delivery : std::uint8_t {
        notify_cancelled,
        discard,
    };
    // From any thread. A notified cancellation of a still-live timer delivers
    // `cancelled` inline from the handler a foreign thread posts, or deferred
    // when the caller is already running on this worker.
    void request_timer_cancellation(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept;
    // On the worker, or after detachment has serialized its timer activity.
    void stop_timers(timer_cancel_delivery delivery = timer_cancel_delivery::notify_cancelled) noexcept;
    // Runs the owned/attached io_context with a thread-local worker identity so
    // worker-affine hot paths do not lock merely to prove their current worker.
    // External owners that run an attached context directly retain the safe
    // executor-based fallback in is_current().
    // Invokes failure_handler exactly once for the first escaping handler
    // exception while worker identity is still active, then re-enters run() to
    // drain shutdown continuations. A successfully returning handler consumes
    // the failure; a throwing handler, or the first failure when no handler is
    // given, is rethrown only after the drain ends.
    // Runs startup after worker identity is established and shutdown after the
    // context has drained but before that identity is cleared. Startup failures
    // enter the same first-failure path as handler failures. Shutdown is a
    // terminal cleanup hook and must not throw.
    void run_context(move_only_function<void()> startup_handler, move_only_function<void(std::exception_ptr)> failure_handler, move_only_function<void()> shutdown_handler);
    void close() noexcept;
    // Called after worker activity is serialized with teardown (by a joined
    // pool thread, an attached context's terminal handler, or its context
    // service). Worker refs remain safe terminal endpoints. It never runs inside
    // run_context(): the owned runtime detaches after run_context() returns,
    // and attached contexts are driven without worker identity. The lock-free
    // on-worker paths rely on this.
    void detach_context() noexcept;
    void wait_for_reservations() noexcept;
    [[nodiscard]] bool attached() const noexcept;
    [[nodiscard]] asio::io_context& io_context() const noexcept;
    [[nodiscard]] asio::io_context::executor_type executor() const;
    [[nodiscard]] bool timers_stopping() const noexcept;
    [[nodiscard]] bool is_current() const noexcept;
    // Publish the fully attached worker and its failure route before native
    // Asio handlers can discover it through worker_ref::current().
    void enable_external_runner(move_only_function<void(std::exception_ptr) noexcept> failure_handler);
    [[nodiscard]] bool accepting() const noexcept;
    [[nodiscard]] worker_id_type id() const noexcept;
    [[nodiscard]] ruvia::blocking_pool* blocking_pool() const noexcept;

private:
    friend class ::ruvia::worker_shutdown_registration;
    friend class external_runner_registry;

    struct external_runner_link final {
        std::weak_ptr<worker_dispatcher> owner_;
        external_runner_link* previous_{nullptr};
        external_runner_link* next_{nullptr};
        std::uint64_t sequence_{0};
    };

    static constexpr std::size_t no_node = no_dispatcher_node;
    using waiter_node_type = dispatcher_waiter_node;
    using waiter_list_type = intrusive_fifo<waiter_node_type>;
    using node_type = dispatcher_node;

    struct node_chain final {
        std::size_t head_{no_node};
        std::size_t tail_{no_node};
    };

    [[nodiscard]] static std::size_t checked_queue_capacity(std::size_t capacity);

    // True only inside this worker's run_context(), where the io_context is
    // alive and detach_context() cannot run concurrently (see its contract).
    [[nodiscard]] bool running_on_worker() const noexcept;
    enum class waiter_readiness : std::uint8_t {
        ready,
        pending,
        detached,
    };
    template <typename probe_type>
    [[nodiscard]] bool register_waiter_or_run(waiter_list_type& waiters, move_only_function<void()>& callback, const probe_type& probe_locked);

    [[nodiscard]] waiter_node_type* take_idle_callbacks_locked() noexcept;
    static void notify_waiters(waiter_node_type* head, bool invoke = true) noexcept;
    // Returns whether this call opened the (single) stopping batch.
    [[nodiscard]] bool begin_stopping(bool abandon_drain) noexcept;
    [[nodiscard]] bool begin_stopping_locked(bool abandon_drain) noexcept;
    void notify_stopping(bool batch_active) noexcept;
    void unlink_shutdown(worker_shutdown_registration& registration) noexcept;
    void abandon_queued() noexcept;
    void post_drain_unlocked(bool track_defer, std::size_t rollback_index = no_node);
    // Claims one free node against capacity; the caller owns it until it
    // publishes or releases it.
    [[nodiscard]] post_status reserve(std::size_t& index) noexcept;
    void push_ready_locked(std::size_t index) noexcept;
    [[nodiscard]] bool remove_ready_node_locked(std::size_t target) noexcept;
    // Detaches the first count ready nodes; count is zero only for an empty
    // chain. The caller accounts for the detached nodes as active or pending.
    [[nodiscard]] node_chain take_ready_prefix_locked(std::size_t count) noexcept;
    // The nonempty chain's payloads have already been removed.
    void prepend_free_nodes_locked(node_chain chain) noexcept;
    void publish(std::size_t index);
    void release_abandoned_node(std::size_t index) noexcept;
    void release_abandoned_chain(std::size_t index) noexcept;
    void finish_defer() noexcept;
    void disable_external_runner() noexcept;
    void drain();
    void arm_timer();
    void fire_timers();
    void fail_timers(std::string_view context_value, std::exception_ptr failure) noexcept;
    [[nodiscard]] bool has_occupied_timer(std::size_t slot, std::uint64_t generation) const noexcept;
    [[nodiscard]] bool timer_due_this_round(const timer_entry& entry) const noexcept;
    [[nodiscard]] bool timer_entry_earlier(const timer_entry& left, const timer_entry& right) const noexcept;
    void place_timer_entry(std::size_t index, const timer_entry& entry) noexcept;
    void sift_timer_up(std::size_t index, timer_entry entry_value) noexcept;
    void sift_timer_down(std::size_t index, timer_entry entry_value) noexcept;
    void erase_timer_heap_entry(std::size_t slot_index) noexcept;
    // Gives an empty heap's storage back when it outgrew the startup
    // reservation, so a timer burst is not retained for the worker's lifetime.
    void release_drained_timer_heap() noexcept;
    // Unlinks and deactivates the slot before moving its callback, then recycles
    // the slot and hands the completion back to the caller.
    [[nodiscard]] move_only_function<void(worker_timer_status)> release_timer_slot(std::size_t slot) noexcept;
    // Removes a live timer from the queue and hands back its completion; empty
    // when the timer already expired or was cancelled.
    [[nodiscard]] move_only_function<void(worker_timer_status)> take_timer(std::size_t slot, std::uint64_t generation) noexcept;
    void complete_timer_cancellation(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery);

    asio::io_context& io_context_;
    std::optional<asio::steady_timer> timer_;
    std::size_t capacity_;
    ruvia::blocking_pool* const blocking_pool_;
    std::vector<node_type> nodes_;
    mutable std::mutex mutex_;
    std::condition_variable pending_changed_;
    std::size_t free_head_{no_node};
    std::size_t ready_head_{no_node};
    std::size_t ready_tail_{no_node};
    std::size_t ready_count_{0};
    std::size_t pending_count_{0};
    std::size_t active_count_{0};
    // Off-worker defers admitted while attached that are still queuing into
    // the context without the mutex; detach_context() waits for zero.
    std::size_t defer_count_{0};
    waiter_list_type idle_waiters_{};
    worker_id_type worker_id_{0};
    std::atomic_bool accepting_{true};
    std::atomic_bool context_attached_{true};
    std::atomic_bool external_runner_{false};
    external_runner_link external_runner_link_;
    move_only_function<void(std::exception_ptr) noexcept> attached_failure_handler_;
    bool drain_scheduled_{false};
    bool abandon_drain_{false};
    std::thread::id shutdown_notification_thread_{};
    waiter_list_type shutdown_notification_waiters_{};
    // Registered shutdown hooks in registration order. A separate mutex keeps
    // registration and unlinking off the admission lock.
    std::mutex hooks_mutex_;
    worker_shutdown_registration* hooks_head_{nullptr};
    worker_shutdown_registration* hooks_tail_{nullptr};
    // Worker-affine timer heap state isolated from cross-thread admission fields.
    alignas(64) std::vector<timer_entry> timers_;
    std::deque<timer_slot> timer_slots_;
    std::size_t free_timer_slot_{no_timer_slot};
    std::uint64_t next_timer_sequence_{0};
    std::uint64_t timer_generation_{0};
    // The deadline the asio timer waits for while `timer_armed_`; every live
    // heap entry is due no earlier, so later schedules need not re-arm.
    std::chrono::steady_clock::time_point armed_deadline_{};
    bool timer_armed_{false};
    bool dispatching_timers_{false};
    std::chrono::steady_clock::time_point timer_round_deadline_{};
    std::uint64_t timer_round_sequence_limit_{0};
    std::atomic_bool timers_stopping_{false};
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
        } else if (!defer_if_attached(move_only_function<void()>(std::forward<fn_type>(fn)))) {
            std::terminate();
        }
    } catch (...) {
        report_unhandled_failure("worker_dispatcher::defer_or_terminate", std::current_exception());
        std::terminate();
    }
}

inline asio::io_context& worker_dispatcher::io_context() const noexcept {
    return io_context_;
}

inline bool worker_dispatcher::timers_stopping() const noexcept {
    return timers_stopping_.load(std::memory_order_acquire);
}

inline ruvia::blocking_pool* worker_dispatcher::blocking_pool() const noexcept {
    return attached() ? blocking_pool_ : nullptr;
}

inline std::size_t worker_dispatcher::checked_queue_capacity(std::size_t capacity) {
    if (capacity == 0 || capacity > (std::numeric_limits<std::size_t>::max)() / 2) {
        throw std::invalid_argument("worker queue capacity is out of range");
    }
    return capacity;
}

inline bool worker_dispatcher::running_on_worker() const noexcept {
    return current_worker_dispatcher() == this && attached();
}

inline bool worker_dispatcher::timer_due_this_round(const timer_entry& entry) const noexcept {
    return entry.deadline_ <= timer_round_deadline_ && entry.sequence_ < timer_round_sequence_limit_;
}

inline bool worker_dispatcher::timer_entry_earlier(const timer_entry& left, const timer_entry& right) const noexcept {
    // A callback can add overdue timers ahead of the next eligible one.
    // Without rewriting deadlines, keep this round's expirations first.
    if (dispatching_timers_) {
        const bool left_due = timer_due_this_round(left);
        if (left_due != timer_due_this_round(right)) {
            return left_due;
        }
    }
    return left.deadline_ < right.deadline_ || (left.deadline_ == right.deadline_ && left.sequence_ < right.sequence_);
}

// The one stop/finalize sequence of a worker, shared by worker_runtime and by
// event loops attached to a caller-owned io_context.
//
// request_stop() closes dispatcher admission. Once the shutdown notification
// batch has completed, the owner thread runs the stop control: stop_admission_
// (or an immediate finalize() without one), then timer cancellation.
// finalize() makes the owner run finalize_ and then release the work guard
// that keeps the context running. The io_context is never stopped.
class worker_stop_chain final {
public:
    struct hooks_type final {
        move_only_function<void()> stop_admission_{};
        // The chain's last access to itself happens before this hook, which
        // may destroy the chain; the work guard is released after it returns.
        move_only_function<void()> finalize_{};
    };

    explicit worker_stop_chain(worker_dispatcher& dispatcher);

    worker_stop_chain(const worker_stop_chain&) = delete;
    worker_stop_chain& operator=(const worker_stop_chain&) = delete;
    worker_stop_chain(worker_stop_chain&&) = delete;
    worker_stop_chain& operator=(worker_stop_chain&&) = delete;

    // Once, before the chain is published or stopped; nothing else touches
    // the hooks yet, so they move in without the chain mutex.
    void configure(hooks_type hooks) noexcept;
    void request_stop() noexcept;
    // The first call wins; it also requests stop.
    void finalize() noexcept;
    // Cold-path owner control. Returns false once the work guard is released;
    // an accepted control is queued while the guard still keeps the context
    // running, but moves into the queue without the chain mutex.
    [[nodiscard]] bool post_control(move_only_function<void()> control) noexcept;
    // The context is shutting down and will run no further handler: cancels
    // timers and releases the work guard without finalize_.
    void abandon() noexcept;

private:
    using work_guard_type = asio::executor_work_guard<asio::io_context::executor_type>;

    // Queues a control whose post was counted in control_posts_ under the
    // chain mutex; the post itself runs unlocked.
    void post_counted_control(move_only_function<void()>&& control) noexcept;
    void post_stop_control() noexcept;
    // Refuses further controls, waits out accepted ones still being queued,
    // and hands the work guard to the caller to release unlocked.
    void release_work_locked(std::unique_lock<std::mutex>& lock, std::optional<work_guard_type>& work) noexcept;
    void apply_stop() noexcept;

    worker_dispatcher& dispatcher_;
    std::mutex mutex_;
    work_guard_type work_;
    hooks_type hooks_;
    bool stop_requested_{};
    // At most one stop control is pending at a time, so finalize_ may destroy
    // the chain: finalize() defers another only after the first one has run.
    bool stop_control_ran_{};
    bool finalization_requested_{};
    bool work_released_{};
    // Accepted post_control() calls still queuing their control unlocked.
    std::size_t control_posts_{};
    std::condition_variable control_posts_drained_;
    // Owner thread only.
    bool stop_applied_{};
};

}  // namespace ruvia::detail
