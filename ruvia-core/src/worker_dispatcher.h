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
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_capacity.h"

namespace ruvia::detail {

class worker_dispatcher;

inline constexpr std::size_t no_timer_slot = static_cast<std::size_t>(-1);

// One pending deadline in the indexed min-heap. `slot_` indexes `slots_`,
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
    // The worker publishes and clears the generation under timer_mutex_; only
    // the worker may read it unlocked. Remote requests race with claim under
    // that same mutex, never with the callback move or invocation.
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

    [[nodiscard]] std::size_t next_growth_capacity() const noexcept {
        const std::size_t current = ring_.size();
        const std::size_t max_size = ring_.max_size();
        return current > max_size / 2 ? max_size : current * 2;
    }

    // The caller releases the previous storage after unlocking.
    void adopt_grown_storage(std::vector<std::coroutine_handle<>>& next) noexcept {
        const std::size_t current = ring_.size();
        for (std::size_t i = 0; i < count_; ++i) {
            const std::size_t source = head_ + i;
            next[i] = ring_[source >= current ? source - current : source];
        }
        ring_.swap(next);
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

// Bounded MPSC task admission queue embedded in worker_dispatcher.
// All `*_locked` operations are serialized by worker_dispatcher::mutex_.
class bounded_task_queue final {
public:
    struct node_chain final {
        std::size_t head_{no_dispatcher_node};
        std::size_t tail_{no_dispatcher_node};
    };

    explicit bounded_task_queue(worker_queue_capacity capacity);

    bounded_task_queue(const bounded_task_queue&) = delete;
    bounded_task_queue& operator=(const bounded_task_queue&) = delete;

    [[nodiscard]] dispatcher_node& node_at(std::size_t index) noexcept {
        return nodes_[index];
    }
    [[nodiscard]] single_slot_storage& drain_wakeup_slot() noexcept {
        return drain_wakeup_slot_;
    }
    [[nodiscard]] bool idle_locked() const noexcept {
        return pending_count_ == 0 && active_count_ == 0;
    }
    [[nodiscard]] bool has_reservations_locked() const noexcept {
        return pending_count_ != 0;
    }

    [[nodiscard]] post_status reserve_locked(std::size_t& index) noexcept;
    [[nodiscard]] bool publish_locked(std::size_t index, bool& need_post_drain) noexcept;
    void rollback_drain_post_locked(std::size_t rollback_index, bool& removed, bool& has_orphaned_ready) noexcept;
    void begin_abandon_locked() noexcept;
    // Returns true when pending_count_ reaches zero.
    [[nodiscard]] bool release_abandoned_node_locked(std::size_t index, bool detached_and_closed, std::vector<dispatcher_node>& retired_nodes) noexcept;
    [[nodiscard]] std::size_t take_all_ready_locked() noexcept;
    void take_drain_batch_locked(std::size_t max_batch, node_chain& batch, std::size_t& batch_count, bool& abandon) noexcept;
    void fail_drain_batch_locked(node_chain batch, std::size_t failed_index, std::size_t batch_count, std::size_t completed) noexcept;
    void finish_drain_batch_locked(node_chain batch, std::size_t batch_count, bool attached, bool accepting, bool& post_next_drain, bool& abandon, std::vector<dispatcher_node>& retired_nodes) noexcept;
    [[nodiscard]] std::vector<dispatcher_node> try_reclaim_detached_locked(bool detached_and_closed) noexcept;

private:
    void push_ready_locked(std::size_t index) noexcept;
    [[nodiscard]] bool remove_ready_node_locked(std::size_t target) noexcept;
    [[nodiscard]] node_chain take_ready_prefix_locked(std::size_t count) noexcept;
    void prepend_free_nodes_locked(node_chain chain) noexcept;

    const std::size_t capacity_;
    std::vector<dispatcher_node> nodes_;
    std::size_t free_head_{no_dispatcher_node};
    std::size_t ready_head_{no_dispatcher_node};
    std::size_t ready_tail_{no_dispatcher_node};
    std::size_t ready_count_{0};
    std::size_t pending_count_{0};
    std::size_t active_count_{0};
    bool drain_scheduled_{false};
    bool abandon_drain_{false};
    single_slot_storage drain_wakeup_slot_{};
};

// Completion & coroutine-resume lane embedded in worker_dispatcher.
// All `*_locked` operations are serialized by worker_dispatcher::mutex_.
class completion_lane final {
public:
    static constexpr std::size_t max_batch = 128;
    using completion_fifo_type = intrusive_fifo<worker_completion_node, &worker_completion_node::next_>;

    struct drained_batch final {
        completion_fifo_type completions_{};
        std::size_t completion_count_{0};
        std::array<std::coroutine_handle<>, max_batch> resumes_{};
        std::size_t resume_count_{0};
        bool prefer_resume_{false};
    };

    explicit completion_lane(std::size_t initial_resume_capacity) :
        resumes_(initial_resume_capacity) {}

    completion_lane(const completion_lane&) = delete;
    completion_lane& operator=(const completion_lane&) = delete;

    [[nodiscard]] single_slot_storage& wakeup_slot() noexcept {
        return wakeup_slot_;
    }
    [[nodiscard]] bool idle_locked() const noexcept {
        return !wakeup_scheduled_ && callable_completions_ == 0;
    }
    [[nodiscard]] bool wakeup_scheduled_locked() const noexcept {
        return wakeup_scheduled_;
    }
    [[nodiscard]] bool has_pending_work_locked() const noexcept {
        return wakeup_scheduled_ || callable_completions_ != 0;
    }
    [[nodiscard]] std::size_t resume_capacity_locked() const noexcept {
        return resumes_.capacity();
    }
    [[nodiscard]] std::size_t next_resume_growth_capacity_locked() const noexcept {
        return resumes_.next_growth_capacity();
    }
    void adopt_grown_resumes_locked(std::vector<std::coroutine_handle<>>& candidate) noexcept {
        resumes_.adopt_grown_storage(candidate);
    }
    void begin_callable_completion_locked() noexcept {
        ++callable_completions_;
    }

    [[nodiscard]] bool enqueue_node_locked(worker_completion_node& node) noexcept;
    [[nodiscard]] bool try_enqueue_resume_locked(std::coroutine_handle<> continuation, bool& need_wakeup) noexcept;
    [[nodiscard]] bool finish_callable_completion_locked(bool on_context, bool attached, bool retirement_requested) noexcept;
    [[nodiscard]] drained_batch take_batch_locked() noexcept;
    [[nodiscard]] bool return_unconsumed_locked(drained_batch& batch, std::size_t resumed_count, bool next_prefer_resume, bool attached, std::vector<std::coroutine_handle<>>& retired_resumes) noexcept;
    [[nodiscard]] std::vector<std::coroutine_handle<>> try_reclaim_detached_locked() noexcept;

private:
    [[nodiscard]] bool claim_wakeup_locked() noexcept;

    completion_fifo_type completions_{};
    std::size_t completion_count_{0};
    resume_ring resumes_;
    bool prefer_resume_{false};
    bool wakeup_scheduled_{false};
    std::size_t callable_completions_{0};
    single_slot_storage wakeup_slot_{};
};

// Registered shutdown hooks in registration order. Owns its own leaf mutex
// (`hooks_mutex_`), never nested with worker_dispatcher::mutex_ or timer_mutex_.
class worker_shutdown_registry final {
public:
    worker_shutdown_registry() noexcept = default;
    worker_shutdown_registry(const worker_shutdown_registry&) = delete;
    worker_shutdown_registry& operator=(const worker_shutdown_registry&) = delete;

    [[nodiscard]] bool register_hook(worker_dispatcher& dispatcher, const std::atomic_bool& accepting, worker_shutdown_registration& hook, std::weak_ptr<void> owner, const worker_shutdown_operations_type& operations);
    void unlink(worker_shutdown_registration& hook) noexcept;
    void notify_all() noexcept;
    void detach_all() noexcept;

private:
    std::mutex hooks_mutex_;
    worker_shutdown_registration* hooks_head_{nullptr};
    worker_shutdown_registration* hooks_tail_{nullptr};
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
// Worker-affine timer heap isolated on its own cache line with a dedicated
// leaf `timer_mutex_`. Never nests with worker_dispatcher::mutex_ or hooks_mutex_.
class alignas(64) worker_timer_queue final {
public:
    worker_timer_queue(asio::io_context& io_context, std::size_t baseline_capacity);

    worker_timer_queue(const worker_timer_queue&) = delete;
    worker_timer_queue& operator=(const worker_timer_queue&) = delete;

    [[nodiscard]] bool schedule(worker_dispatcher& dispatcher, worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept>&& completion, timer_kind kind);
    [[nodiscard]] bool has_occupied_timer_on_worker(std::size_t slot, std::uint64_t generation) const noexcept;
    [[nodiscard]] bool has_occupied_timer_foreign(std::size_t slot, std::uint64_t generation) const noexcept;
    // Step 1 of the two-step lock-free-nesting remote cancel protocol: records
    // cancellation under timer_mutex_ only and returns true when the caller
    // must follow up with a detached-safe wakeup post after unlocking.
    [[nodiscard]] bool record_remote_cancel(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept;
    // On the worker: discards quietly (returning false) or erases the heap
    // entry for deferred notification (returning true).
    [[nodiscard]] bool prepare_local_cancel(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept;
    void complete_cancellation(std::size_t slot, std::uint64_t generation) noexcept;
    void on_wait_complete(worker_dispatcher& dispatcher, std::uint64_t generation, const std::error_code& error);

    void keep_io_timers_until_finalize() noexcept {
        keep_io_timers_ = true;
    }
    [[nodiscard]] bool acquire_retained_io(const worker_dispatcher& dispatcher);
    void release_retained_io(const worker_dispatcher& dispatcher) noexcept;
    [[nodiscard]] bool has_retained_io() const noexcept {
        return keep_io_timers_ || retained_io_leases_.load(std::memory_order_acquire) != 0;
    }
    [[nodiscard]] bool retained_io_available() const noexcept {
        return has_retained_io() && !stopping();
    }
    [[nodiscard]] bool stopping() const noexcept {
        return stopping_.load(std::memory_order_acquire);
    }
    void stop_admission() noexcept;
    void stop(timer_cancel_delivery delivery = timer_cancel_delivery::notify_cancelled) noexcept;

private:
    [[nodiscard]] bool has_occupied_timer_locked(std::size_t slot, std::uint64_t generation) const noexcept;
    [[nodiscard]] bool due_this_round(const timer_entry& entry) const noexcept;
    [[nodiscard]] bool entry_earlier(const timer_entry& left, const timer_entry& right) const noexcept;
    void place_entry(std::size_t index, const timer_entry& entry) noexcept;
    void sift_up(std::size_t index, timer_entry entry_value) noexcept;
    void sift_down(std::size_t index, timer_entry entry_value) noexcept;
    void erase_heap_entry(std::size_t slot_index) noexcept;
    void release_drained_heap() noexcept;
    void release_slot(std::size_t slot_index, std::optional<worker_timer_status> outcome) noexcept;
    void arm(worker_dispatcher& dispatcher);
    void fire(worker_dispatcher& dispatcher);
    void fail(std::string_view context_value, std::exception_ptr failure) noexcept;

    // Dedicated leaf mutex for slots_ growth/shrink and shared slot fields
    // (generation_, remote_cancel_). Never nested with worker_dispatcher::mutex_.
    mutable std::mutex timer_mutex_;
    std::optional<asio::steady_timer> timer_;
    single_slot_storage timer_wait_slot_{};
    const std::size_t baseline_capacity_;
    std::vector<timer_entry> heap_;
    std::deque<timer_slot> slots_;
    std::size_t free_slot_{no_timer_slot};
    // Includes reservations and callbacks being moved out, until slot reuse is safe.
    std::size_t slots_in_use_{0};
    std::uint64_t next_sequence_{1};
    std::uint64_t arm_generation_{0};
    // The deadline the asio timer waits for while `armed_`; every live heap
    // entry is due no earlier, so later schedules need not re-arm.
    std::chrono::steady_clock::time_point armed_deadline_{};
    bool armed_{false};
    bool dispatching_{false};
    std::chrono::steady_clock::time_point round_deadline_{};
    std::uint64_t round_sequence_limit_{0};
    std::atomic<std::size_t> retained_io_leases_{0};
    bool keep_io_timers_{false};
    bool regular_stopping_{false};
    std::atomic_bool stopping_{false};
};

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

    asio::io_context& io_context_;
    ruvia::blocking_pool* const blocking_pool_;
    mutable std::mutex mutex_;
    std::condition_variable pending_changed_;
    // Off-worker defers admitted while attached that are still queuing into
    // the context without the mutex; detach_context() waits for zero.
    std::size_t defer_count_{0};
    waiter_list_type idle_waiters_{};
    worker_id worker_id_{0};
    std::atomic_bool accepting_{true};
    std::atomic_bool context_attached_{true};
    std::atomic_bool external_runner_{false};
    move_only_function<void(std::exception_ptr) noexcept> attached_failure_handler_;
    std::thread::id shutdown_notification_thread_{};
    waiter_list_type shutdown_notification_waiters_{};
    single_slot_storage task_release_slot_{};
    // Runner-only. Each completion batch yields after the first local Asio post.
    bool local_defer_posted_{false};
    bool retirement_requested_{false};
    // Runner-only; until the last drain, even a producer still publishing a
    // wakeup into an otherwise empty io_context is guaranteed a runner.
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> retirement_work_;
    move_only_function<void()> retired_;
    // Owner-only, distinct from queued completions: a suspended task may need
    // stop_admission_ to run before it can finish.
    std::size_t started_tasks_{0};
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> task_work_;
    // 4 embedded value sub-components (zero extra heap allocations):
    bounded_task_queue task_queue_;
    completion_lane completions_;
    worker_shutdown_registry shutdown_hooks_;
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
        if (!context_attached_) {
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

inline bool worker_timer_queue::due_this_round(const timer_entry& entry) const noexcept {
    return entry.deadline_ <= round_deadline_ && entry.sequence_ < round_sequence_limit_;
}

inline bool worker_timer_queue::entry_earlier(const timer_entry& left, const timer_entry& right) const noexcept {
    // A callback can add overdue timers ahead of the next eligible one.
    // Without rewriting deadlines, keep this round's expirations first.
    if (dispatching_) {
        const bool left_due = due_this_round(left);
        if (left_due != due_this_round(right)) {
            return left_due;
        }
    }
    return left.deadline_ < right.deadline_ || (left.deadline_ == right.deadline_ && left.sequence_ < right.sequence_);
}

}  // namespace ruvia::detail
