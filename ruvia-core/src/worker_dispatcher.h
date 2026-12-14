#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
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
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_capacity.h"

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

enum class timer_kind : std::uint8_t {
    regular,
    io,
};

enum class timer_cancel_delivery : std::uint8_t {
    notify_cancelled,
    discard,
};

struct timer_slot final {
    // The worker publishes and clears the generation under mutex_; only the
    // worker may read it unlocked. Remote requests race with claim under that
    // same mutex, never with the callback move or invocation.
    std::uint64_t generation_{0};
    std::optional<timer_cancel_delivery> remote_cancel_;
    timer_kind kind_{timer_kind::regular};
    std::size_t next_free_{no_timer_slot};
    std::size_t heap_index_{no_timer_slot};
    move_only_function<void(worker_timer_status) noexcept> completion_;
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

struct single_slot_storage final {
    static constexpr std::size_t alignment = 64;
    alignas(alignment) std::array<std::byte, 256> buffer_{};
    std::atomic_bool in_use_{false};
};

template <typename item_type>
class single_slot_allocator {
public:
    using value_type = item_type;
    template <typename other_type>
    struct rebind {
        using other = single_slot_allocator<other_type>;
    };

    explicit single_slot_allocator(single_slot_storage& storage) noexcept :
        storage_(&storage) {}
    template <typename other_type>
    single_slot_allocator(const single_slot_allocator<other_type>& other) noexcept :
        storage_(other.storage_) {}

    [[nodiscard]] value_type* allocate(std::size_t count) {
        if constexpr (alignof(value_type) <= single_slot_storage::alignment) {
            if (count <= storage_->buffer_.size() / sizeof(value_type) && !storage_->in_use_.exchange(true, std::memory_order_acq_rel)) {
                return static_cast<value_type*>(static_cast<void*>(storage_->buffer_.data()));
            }
        }
        return std::allocator<value_type>{}.allocate(count);
    }

    void deallocate(value_type* pointer, std::size_t count) noexcept {
        if (static_cast<const void*>(pointer) == static_cast<const void*>(storage_->buffer_.data())) {
            storage_->in_use_.store(false, std::memory_order_release);
            return;
        }
        std::allocator<value_type>{}.deallocate(pointer, count);
    }

    template <typename other_type>
    [[nodiscard]] bool operator==(const single_slot_allocator<other_type>& other) const noexcept {
        return storage_ == other.storage_;
    }

private:
    template <typename>
    friend class single_slot_allocator;

    single_slot_storage* storage_;
};

class resume_ring final {
public:
    explicit resume_ring(std::size_t initial_capacity) :
        ring_(initial_capacity) {}

    [[nodiscard]] bool empty() const noexcept {
        return count_ == 0;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return count_;
    }

    [[nodiscard]] std::size_t capacity() const noexcept {
        return ring_.size();
    }

    [[nodiscard]] bool has_space() const noexcept {
        return count_ + in_flight_ < ring_.size();
    }

    [[nodiscard]] std::size_t next_growth_capacity(std::size_t minimum_initial = 16) const noexcept {
        const std::size_t current = ring_.size();
        const std::size_t max_size = ring_.max_size();
        if (current >= max_size) {
            return 0;
        }
        if (current == 0) {
            return (std::min)(max_size, (std::max)(std::size_t{1}, minimum_initial));
        }
        return current > max_size / 2 ? max_size : current * 2;
    }

    void adopt_grown_storage(std::vector<std::coroutine_handle<>>&& next, std::vector<std::coroutine_handle<>>& retired_storage) noexcept {
        const std::size_t current = ring_.size();
        for (std::size_t i = 0; i < count_; ++i) {
            const std::size_t source = head_ + i;
            next[i] = ring_[source >= current ? source - current : source];
        }
        retired_storage = std::move(ring_);
        ring_ = std::move(next);
        head_ = 0;
    }

    void push_back_unchecked(std::coroutine_handle<> continuation) noexcept {
        const std::size_t cap = ring_.size();
        const std::size_t tail = head_ + count_;
        ring_[tail >= cap ? tail - cap : tail] = continuation;
        ++count_;
    }

    void push_front_unchecked(std::coroutine_handle<> continuation) noexcept {
        head_ = (head_ == 0 ? ring_.size() : head_) - 1;
        ring_[head_] = continuation;
        ++count_;
    }

    [[nodiscard]] std::coroutine_handle<> pop_front() noexcept {
        const auto continuation = ring_[head_];
        ++head_;
        if (head_ == ring_.size()) {
            head_ = 0;
        }
        --count_;
        return continuation;
    }

    void add_in_flight(std::size_t count) noexcept {
        in_flight_ += count;
    }

    void finish_in_flight(std::size_t count) noexcept {
        in_flight_ -= count;
    }

    [[nodiscard]] bool idle_for_reclaim() const noexcept {
        return count_ == 0 && in_flight_ == 0;
    }

    [[nodiscard]] std::vector<std::coroutine_handle<>> release_storage() noexcept {
        head_ = 0;
        count_ = 0;
        in_flight_ = 0;
        return std::move(ring_);
    }

private:
    std::vector<std::coroutine_handle<>> ring_;
    std::size_t head_{0};
    std::size_t count_{0};
    std::size_t in_flight_{0};
};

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
        keep_io_timers_ = true;
    }
    [[nodiscard]] bool acquire_retained_io();
    void release_retained_io() noexcept;
    [[nodiscard]] bool has_retained_io() const noexcept {
        return keep_io_timers_ || retained_io_leases_ != 0;
    }
    [[nodiscard]] bool retained_io_available() const noexcept {
        return has_retained_io() && !timers_stopping_.load(std::memory_order_acquire);
    }
    void stop_admission_timers() noexcept;
    // Foreign callers record cancellation before posting a wakeup. The worker
    // may claim the outcome first in an already running timer turn.
    void request_timer_cancellation(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept;
    // On the worker, or after detachment has serialized its timer activity.
    void stop_timers(timer_cancel_delivery delivery = timer_cancel_delivery::notify_cancelled) noexcept;
    // Runs the owned/attached io_context with a thread-local worker identity so
    // worker-affine hot paths do not lock merely to prove their current worker.
    // External owners that run an attached context directly retain the safe
    // executor-based fallback in is_current().
    // Delivers the first escaping exception on the owner and drains any
    // shutdown continuations. Without failure_handler, rethrows it after
    // the drain. Startup failures use the same path.
    // An owned runtime supplies shutdown_handler: close and drain completion
    // admission before running this terminal hook under owner identity.
    // An attached context retires independently and supplies no shutdown hook.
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

    static constexpr std::size_t no_node = no_dispatcher_node;
    static constexpr std::size_t initial_resume_capacity_cap = 64;
    static constexpr std::size_t initial_timer_capacity_cap = 64;
    using waiter_node_type = dispatcher_waiter_node;
    using waiter_list_type = intrusive_fifo<waiter_node_type>;
    using node_type = dispatcher_node;

    struct node_chain final {
        std::size_t head_{no_node};
        std::size_t tail_{no_node};
    };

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
    [[nodiscard]] bool idle_locked() const noexcept;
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
    [[nodiscard]] std::vector<node_type> try_reclaim_detached_nodes_locked() noexcept;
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
    [[nodiscard]] bool schedule_completion_wakeup_locked(bool& track_defer) noexcept;
    void post_completion_wakeup_unlocked(bool track_defer) noexcept;
    void drain_completions();
    bool route_completion_failure(const std::exception_ptr& failure) noexcept;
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
    // Claim, unlink and recycle before delivery. No outcome means quiet removal.
    void release_timer_slot(std::size_t slot, std::optional<worker_timer_status> outcome) noexcept;
    void complete_timer_cancellation(std::size_t slot, std::uint64_t generation) noexcept;

    asio::io_context& io_context_;
    std::optional<asio::steady_timer> timer_;
    const std::size_t capacity_;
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
    worker_id worker_id_{0};
    std::atomic_bool accepting_{true};
    std::atomic_bool context_attached_{true};
    std::atomic_bool external_runner_{false};
    move_only_function<void(std::exception_ptr) noexcept> attached_failure_handler_;
    bool drain_scheduled_{false};
    bool abandon_drain_{false};
    std::thread::id shutdown_notification_thread_{};
    waiter_list_type shutdown_notification_waiters_{};
    single_slot_storage completion_wakeup_slot_{};
    single_slot_storage drain_wakeup_slot_{};
    single_slot_storage task_release_slot_{};
    single_slot_storage timer_wait_slot_{};
    // Runner-only tracking of early yields to work posted directly to Asio.
    bool draining_completions_{false};
    bool defer_posted_during_drain_{false};
    // Both FIFOs serialize publication under mutex_, regardless of runner identity.
    worker_completion_node* completion_head_{nullptr};
    worker_completion_node* completion_tail_{nullptr};
    std::size_t completion_count_{0};
    resume_ring resumes_;
    bool prefer_resume_{false};
    bool completion_wakeup_scheduled_{false};
    std::size_t callable_completions_{0};
    bool retirement_requested_{false};
    // Runner-only; until the last drain, even a producer still publishing a
    // wakeup into an otherwise empty io_context is guaranteed a runner.
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> retirement_work_;
    move_only_function<void()> retired_;
    // Owner-only, distinct from queued completions: a suspended task may need
    // stop_admission_ to run before it can finish.
    std::size_t started_tasks_{0};
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> task_work_;
    // Registered shutdown hooks in registration order. A separate mutex keeps
    // registration and unlinking off the admission lock.
    std::mutex hooks_mutex_;
    worker_shutdown_registration* hooks_head_{nullptr};
    worker_shutdown_registration* hooks_tail_{nullptr};
    // Worker-affine timer heap state isolated from cross-thread admission fields.
    alignas(64) std::vector<timer_entry> timers_;
    // Foreign readers need mutex_ for deque growth/shrink and the two shared
    // slot fields. Only the worker touches the free list and reservation count.
    std::deque<timer_slot> timer_slots_;
    std::size_t free_timer_slot_{no_timer_slot};
    // Includes reservations and callbacks being moved out, until slot reuse is safe.
    std::size_t timer_slots_in_use_{0};
    std::uint64_t next_timer_sequence_{1};
    std::uint64_t timer_generation_{0};
    // The deadline the asio timer waits for while `timer_armed_`; every live
    // heap entry is due no earlier, so later schedules need not re-arm.
    std::chrono::steady_clock::time_point armed_deadline_{};
    bool timer_armed_{false};
    bool dispatching_timers_{false};
    std::chrono::steady_clock::time_point timer_round_deadline_{};
    std::uint64_t timer_round_sequence_limit_{0};
    std::size_t retained_io_leases_{0};
    bool keep_io_timers_{false};
    bool regular_timers_stopping_{false};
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
            if (draining_completions_) {
                defer_posted_during_drain_ = true;
            }
        } else if (!defer_if_attached(std::forward<fn_type>(fn), defer_kind::control)) {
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
        move_only_function<void() noexcept> stop_admission_{};
        // The chain's last access to itself happens before this hook, which
        // may destroy the chain; the work guard is released after it returns.
        move_only_function<void() noexcept> finalize_{};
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
    [[nodiscard]] bool post_control(move_only_function<void()>&& control) noexcept;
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
