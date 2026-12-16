#include "worker_dispatcher.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

#include <asio/bind_allocator.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include "join_dependency.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_capacity.h"
#include "worker_io_timer.h"

namespace ruvia {

worker_shutdown_registration::~worker_shutdown_registration() {
    if (registry_) {
        registry_->unlink_shutdown(*this);
    }
}

}  // namespace ruvia

namespace ruvia::detail {

namespace {

std::atomic<worker_id> g_next_worker_id{1};
thread_local const worker_dispatcher* g_current_worker = nullptr;
thread_local asio::io_context* g_running_io_context = nullptr;

class io_context_run_guard final {
public:
    explicit io_context_run_guard(asio::io_context& context) noexcept :
        previous_(std::exchange(g_running_io_context, &context)) {}

    ~io_context_run_guard() {
        g_running_io_context = previous_;
    }

    io_context_run_guard(const io_context_run_guard&) = delete;
    io_context_run_guard& operator=(const io_context_run_guard&) = delete;

private:
    asio::io_context* previous_;
};

class current_worker_guard final {
public:
    explicit current_worker_guard(const worker_dispatcher& worker_value) :
        worker_(worker_value),
        previous_(worker_.enter_worker()) {}

    ~current_worker_guard() {
        worker_.leave_worker(previous_);
    }

    current_worker_guard(const current_worker_guard&) = delete;
    current_worker_guard& operator=(const current_worker_guard&) = delete;

private:
    const worker_dispatcher& worker_;
    const worker_dispatcher* previous_;
};

}  // namespace

const worker_dispatcher* current_worker_dispatcher() noexcept {
    return g_current_worker;
}

bounded_task_queue::bounded_task_queue(worker_queue_capacity capacity) :
    capacity_(capacity.value()),
    nodes_(capacity.storage_size()) {
    for (std::size_t index = 0; index + 1 < nodes_.size(); ++index) {
        nodes_[index].next_ = index + 1;
    }
    free_head_ = 0;
}

void bounded_task_queue::push_ready_locked(std::size_t index) noexcept {
    nodes_[index].next_ = no_dispatcher_node;
    if (ready_tail_ == no_dispatcher_node) {
        ready_head_ = index;
    } else {
        nodes_[ready_tail_].next_ = index;
    }
    ready_tail_ = index;
    ++ready_count_;
}

bool bounded_task_queue::remove_ready_node_locked(std::size_t target) noexcept {
    std::size_t previous = no_dispatcher_node;
    std::size_t current = ready_head_;
    while (current != no_dispatcher_node) {
        if (current == target) {
            const auto next = nodes_[current].next_;
            if (previous == no_dispatcher_node) {
                ready_head_ = next;
            } else {
                nodes_[previous].next_ = next;
            }
            if (ready_tail_ == current) {
                ready_tail_ = previous;
            }
            nodes_[current].next_ = no_dispatcher_node;
            --ready_count_;
            return true;
        }
        previous = current;
        current = nodes_[current].next_;
    }
    return false;
}

bounded_task_queue::node_chain bounded_task_queue::take_ready_prefix_locked(std::size_t count) noexcept {
    node_chain taken{.head_ = ready_head_, .tail_ = ready_tail_};
    if (count == ready_count_) {
        ready_head_ = no_dispatcher_node;
        ready_tail_ = no_dispatcher_node;
    } else {
        taken.tail_ = taken.head_;
        for (std::size_t remaining = count - 1; remaining != 0; --remaining) {
            taken.tail_ = nodes_[taken.tail_].next_;
        }
        ready_head_ = nodes_[taken.tail_].next_;
        nodes_[taken.tail_].next_ = no_dispatcher_node;
    }
    ready_count_ -= count;
    return taken;
}

void bounded_task_queue::prepend_free_nodes_locked(node_chain chain) noexcept {
    nodes_[chain.tail_].next_ = free_head_;
    free_head_ = chain.head_;
}

post_status bounded_task_queue::reserve_locked(std::size_t& index) noexcept {
    if (pending_count_ == capacity_) {
        return post_status::queue_full;
    }
    index = free_head_;
    free_head_ = nodes_[index].next_;
    ++pending_count_;
    return post_status::accepted;
}

bool bounded_task_queue::publish_locked(std::size_t index, bool& need_post_drain) noexcept {
    if (abandon_drain_) {
        return false;
    }
    push_ready_locked(index);
    if (!drain_scheduled_) {
        drain_scheduled_ = true;
        need_post_drain = true;
    }
    return true;
}

void bounded_task_queue::rollback_drain_post_locked(std::size_t rollback_index, bool& removed, bool& has_orphaned_ready) noexcept {
    drain_scheduled_ = false;
    if (rollback_index != no_dispatcher_node) {
        removed = remove_ready_node_locked(rollback_index);
    }
    has_orphaned_ready = ready_count_ != 0 && !abandon_drain_;
}

void bounded_task_queue::begin_abandon_locked() noexcept {
    drain_scheduled_ = false;
    abandon_drain_ = true;
}

bool bounded_task_queue::release_abandoned_node_locked(std::size_t index, bool detached_and_closed, std::vector<dispatcher_node>& retired_nodes) noexcept {
    prepend_free_nodes_locked({.head_ = index, .tail_ = index});
    const bool all_pending_released = --pending_count_ == 0;
    if (all_pending_released) {
        retired_nodes = try_reclaim_detached_locked(detached_and_closed);
    }
    return all_pending_released;
}

std::size_t bounded_task_queue::take_all_ready_locked() noexcept {
    return take_ready_prefix_locked(ready_count_).head_;
}

void bounded_task_queue::take_drain_batch_locked(std::size_t max_batch, node_chain& batch, std::size_t& batch_count, bool& abandon) noexcept {
    if (abandon_drain_) {
        drain_scheduled_ = false;
        abandon = true;
        return;
    }
    if (ready_count_ == 0) {
        drain_scheduled_ = false;
        return;
    }
    batch_count = (std::min)(ready_count_, max_batch);
    batch = take_ready_prefix_locked(batch_count);
    pending_count_ -= batch_count;
    active_count_ += batch_count;
}

void bounded_task_queue::fail_drain_batch_locked(node_chain batch, std::size_t failed_index, std::size_t batch_count, std::size_t completed) noexcept {
    // The completed prefix through the failed node returns to the free list;
    // the unstarted remainder is pending again and is released like queued
    // work. The remainder can push pending past capacity, so admission closes
    // in the same critical section before any reservation observes it.
    prepend_free_nodes_locked({.head_ = batch.head_, .tail_ = failed_index});
    active_count_ -= batch_count;
    pending_count_ += batch_count - completed - 1;
}

void bounded_task_queue::finish_drain_batch_locked(node_chain batch, std::size_t batch_count, bool attached, bool accepting, bool& post_next_drain, bool& abandon, std::vector<dispatcher_node>& retired_nodes) noexcept {
    prepend_free_nodes_locked(batch);
    active_count_ -= batch_count;
    abandon = abandon_drain_;
    if (!abandon && attached && ready_count_ != 0) {
        post_next_drain = true;
    } else {
        drain_scheduled_ = false;
        if (!abandon) {
            retired_nodes = try_reclaim_detached_locked(!attached && !accepting);
        }
    }
}

std::vector<dispatcher_node> bounded_task_queue::try_reclaim_detached_locked(bool detached_and_closed) noexcept {
    if (detached_and_closed && pending_count_ == 0 && active_count_ == 0 && !nodes_.empty()) {
        free_head_ = no_dispatcher_node;
        ready_head_ = no_dispatcher_node;
        ready_tail_ = no_dispatcher_node;
        ready_count_ = 0;
        return std::move(nodes_);
    }
    return {};
}

bool completion_lane::claim_wakeup_locked() noexcept {
    if (wakeup_scheduled_) {
        return false;
    }
    wakeup_scheduled_ = true;
    return true;
}

bool completion_lane::enqueue_node_locked(worker_completion_node& node) noexcept {
    completions_.push_back(node);
    ++completion_count_;
    return claim_wakeup_locked();
}

bool completion_lane::try_enqueue_resume_locked(std::coroutine_handle<> continuation, bool& need_wakeup) noexcept {
    if (!resumes_.has_space()) {
        return false;
    }
    resumes_.push_back_unchecked(continuation);
    need_wakeup = claim_wakeup_locked();
    return true;
}

bool completion_lane::finish_callable_completion_locked(bool on_context, bool attached, bool retirement_requested) noexcept {
    --callable_completions_;
    // A failed off-thread post can release the last reservation. Hand terminal
    // cleanup back to the runner, just like a successful post.
    if (!on_context && attached && retirement_requested && callable_completions_ == 0 && !wakeup_scheduled_) {
        wakeup_scheduled_ = true;
        return true;
    }
    return false;
}

completion_lane::drained_batch completion_lane::take_batch_locked() noexcept {
    drained_batch batch;
    batch.prefer_resume_ = prefer_resume_;
    // Reserve at most half for resumes, then give either FIFO the other's slack.
    const auto reserved = (std::min)(resumes_.size(), max_batch / 2);
    batch.completion_count_ = (std::min)(completion_count_, max_batch - reserved);
    batch.resume_count_ = (std::min)(resumes_.size(), max_batch - batch.completion_count_);
    if (batch.completion_count_ != 0) {
        batch.completions_ = completions_.take_prefix(batch.completion_count_, completion_count_);
        completion_count_ -= batch.completion_count_;
    }
    for (std::size_t i = 0; i < batch.resume_count_; ++i) {
        batch.resumes_[i] = resumes_.pop_front();
    }
    resumes_.add_in_flight(batch.resume_count_);
    return batch;
}

bool completion_lane::return_unconsumed_locked(drained_batch& batch, std::size_t resumed_count, bool next_prefer_resume, bool attached, std::vector<std::coroutine_handle<>>& retired_resumes) noexcept {
    prefer_resume_ = next_prefer_resume;
    resumes_.finish_in_flight(batch.resume_count_);
    for (std::size_t i = batch.resume_count_; i > resumed_count; --i) {
        resumes_.push_front_unchecked(batch.resumes_[i - 1]);
    }
    if (!batch.completions_.empty()) {
        completions_.splice_front(batch.completions_);
        completion_count_ += batch.completion_count_;
    }
    if (!completions_.empty() || !resumes_.empty()) {
        return true;
    }
    wakeup_scheduled_ = false;
    if (!attached && resumes_.idle_for_reclaim()) {
        retired_resumes = resumes_.release_storage();
    }
    return false;
}

std::vector<std::coroutine_handle<>> completion_lane::try_reclaim_detached_locked() noexcept {
    if (resumes_.idle_for_reclaim()) {
        return resumes_.release_storage();
    }
    return {};
}

bool worker_shutdown_registry::register_hook(worker_dispatcher& dispatcher, const std::atomic_bool& accepting_flag, worker_shutdown_registration& hook, std::weak_ptr<void> owner, const worker_shutdown_operations_type& operations) {
    // begin_stopping() clears accepting under the admission mutex before
    // notify_stopping() first takes this mutex on the same thread, so a
    // registration that still observes accepting here is linked before the
    // stopping batch walks the list.
    const std::lock_guard lock(hooks_mutex_);
    // Prepare the owning registry before claiming so that the commit cannot
    // throw. A stopped registry checks for a duplicate without taking the claim.
    const bool accepting = accepting_flag.load(std::memory_order_acquire);
    auto registry = accepting ? dispatcher.shared_from_this() : std::shared_ptr<worker_dispatcher>{};
    const bool claimed = accepting ? hook.claimed_.test_and_set(std::memory_order_acq_rel) : hook.claimed_.test(std::memory_order_acquire);
    if (claimed) {
        throw std::logic_error("worker shutdown registration is already linked");
    }
    if (!accepting) {
        return false;
    }
    hook.operations_ = &operations;
    hook.registry_ = std::move(registry);
    hook.owner_ = std::move(owner);
    hook.previous_ = hooks_tail_;
    if (hooks_tail_ != nullptr) {
        hooks_tail_->next_ = &hook;
    } else {
        hooks_head_ = &hook;
    }
    hooks_tail_ = &hook;
    return true;
}

void worker_shutdown_registry::unlink(worker_shutdown_registration& hook) noexcept {
    const std::lock_guard lock(hooks_mutex_);
    if (hook.previous_ != nullptr) {
        hook.previous_->next_ = hook.next_;
    } else if (hooks_head_ == &hook) {
        hooks_head_ = hook.next_;
    } else {
        return;  // Detachment already unlinked it.
    }
    if (hook.next_ != nullptr) {
        hook.next_->previous_ = hook.previous_;
    } else {
        hooks_tail_ = hook.previous_;
    }
}

void worker_shutdown_registry::notify_all() noexcept {
    // No hook can join once accepting is false, so the batch is the registry
    // itself. Each step pins the owner of the hook it notifies, which keeps
    // that node linked while the mutex is released for the callback; an owner
    // already being destroyed is skipped. References are dropped outside the
    // mutex because the last one runs the hook's unlink.
    struct pinned_hook final {
        worker_shutdown_registration* hook_{nullptr};
        std::shared_ptr<void> owner_;
    };
    const auto first_live = [](worker_shutdown_registration* hook) noexcept {
        pinned_hook pinned;
        while (hook != nullptr && !(pinned.owner_ = hook->owner_.lock())) {
            hook = hook->next_;
        }
        pinned.hook_ = hook;
        return pinned;
    };
    using operations_type = worker_shutdown_operations_type;
    const auto notify_each = [this, &first_live](operations_type::phase_type operations_type::* phase) noexcept {
        pinned_hook current;
        {
            const std::lock_guard lock(hooks_mutex_);
            current = first_live(hooks_head_);
        }
        while (current.owner_) {
            if (const auto callback = current.hook_->operations_->*phase) {
                callback(current.owner_.get());
            }
            pinned_hook next;
            {
                const std::lock_guard lock(hooks_mutex_);
                next = first_live(current.hook_->next_);
            }
            current = std::move(next);
        }
    };
    notify_each(&operations_type::stopping_);
    notify_each(&operations_type::stopping_complete_);
}

void worker_shutdown_registry::detach_all() noexcept {
    // Detached hooks are never notified; their destructors find them unlinked.
    const std::lock_guard lock(hooks_mutex_);
    auto* hook = std::exchange(hooks_head_, nullptr);
    hooks_tail_ = nullptr;
    while (hook != nullptr) {
        auto* const next = hook->next_;
        hook->previous_ = nullptr;
        hook->next_ = nullptr;
        hook = next;
    }
}

const worker_dispatcher* worker_dispatcher::enter_worker() const {
    const auto* const previous = std::exchange(g_current_worker, this);
    if (previous != nullptr && previous != this) {
        g_current_worker = previous;
        throw std::logic_error("one thread cannot run multiple Ruvia workers concurrently");
    }
    return previous;
}

void worker_dispatcher::leave_worker(const worker_dispatcher* previous) const noexcept {
    // Nested entry is only allowed for the current worker. Its exit must
    // leave both detachment and replacement by a new attachment intact.
    if (previous == nullptr && g_current_worker == this) {
        g_current_worker = nullptr;
    }
}

worker_dispatcher::worker_dispatcher(asio::io_context& io_context, worker_queue_capacity capacity, ruvia::blocking_pool* pool) :
    io_context_(io_context),
    blocking_pool_(pool),
    worker_id_(g_next_worker_id.fetch_add(1, std::memory_order_relaxed)),
    task_queue_(capacity),
    completions_((std::clamp)(capacity.value(), std::size_t{16}, initial_resume_capacity_cap)),
    timers_(io_context, (std::min)(capacity.value(), initial_timer_capacity_cap)) {}

worker_dispatcher::~worker_dispatcher() {
    disable_external_runner();
    notify_waiters(idle_waiters_.take_all(), false);
    notify_waiters(shutdown_notification_waiters_.take_all(), false);
}

bool worker_dispatcher::track_defer_for_wakeup_locked() noexcept {
    const bool track_defer = !running_on_worker();
    if (track_defer) {
        ++defer_count_;
    }
    return track_defer;
}

void worker_dispatcher::post_drain_unlocked(bool track_defer, std::size_t rollback_index) {
    try {
        asio::post(
            io_context_,
            asio::bind_allocator(
                single_slot_allocator<std::byte>(task_queue_.drain_wakeup_slot()),
                [self = shared_from_this()] {
            self->drain();
        }));
    } catch (...) {
        bool notify_pending = false;
        bool removed = false;
        bool stop_orphaned = false;
        bool batch_active = false;
        {
            const std::lock_guard lock(mutex_);
            if (track_defer && --defer_count_ == 0 && !context_attached_) {
                notify_pending = true;
            }
            bool has_orphaned_ready = false;
            task_queue_.rollback_drain_post_locked(rollback_index, removed, has_orphaned_ready);
            // Another producer may have been accepted while this drain was
            // pending; with no drain queued its node would never run. Fail
            // closed, as a failed repost inside drain() does.
            if (has_orphaned_ready && context_attached_) {
                stop_orphaned = true;
                batch_active = begin_stopping_locked(true);
            }
        }
        if (removed) {
            release_abandoned_node(rollback_index);
        }
        if (stop_orphaned) {
            abandon_after_failure(batch_active);
        }
        if (notify_pending) {
            pending_changed_.notify_all();
        }
        throw;
    }
    if (track_defer) {
        finish_defer();
    }
}

post_status worker_dispatcher::reserve(std::size_t& index) noexcept {
    const std::lock_guard lock(mutex_);
    if (!context_attached_ || !accepting_) {
        return post_status::stopping;
    }
    return task_queue_.reserve_locked(index);
}

// Building the task and moving it into its node run the caller's factory and
// the callable's own move constructor, either of which may reenter this
// worker (post, close, detach). Admission and publication are therefore two
// critical sections with that code between them, never under the mutex; the
// reserved node counts against capacity throughout.
post_status worker_dispatcher::post(function_ref<void(move_only_function<void()>&)> prepare) {
    std::size_t index = no_node;
    if (const auto status = reserve(index); status != post_status::accepted) {
        return status;
    }
    const join_dependency reservation(*this);
    try {
        prepare(task_queue_.node_at(index).task_);
    } catch (...) {
        release_abandoned_node(index);
        throw;
    }
    publish(index);
    return post_status::accepted;
}

void worker_dispatcher::publish(std::size_t index) {
    bool published = false;
    bool post_drain = false;
    bool track_defer = false;
    {
        const std::lock_guard lock(mutex_);
        if (context_attached_ && task_queue_.publish_locked(index, post_drain)) {
            published = true;
            if (post_drain) {
                track_defer = track_defer_for_wakeup_locked();
            }
        }
    }
    if (!published) {
        release_abandoned_node(index);
        return;
    }
    if (post_drain) {
        post_drain_unlocked(track_defer, index);
    }
}

void worker_dispatcher::release_abandoned_node(std::size_t index) noexcept {
    // The caller exclusively claimed this pending node. Move its payload out
    // before returning the slot; user destruction can reenter admission or
    // reconcile higher-level work, and must run unlocked before idle callbacks.
    const join_dependency reservation(*this);
    auto abandoned = std::move(task_queue_.node_at(index).task_);
    // Retire user payload unlocked while pending_count_ still blocks
    // wait_for_reservations() and idle callbacks.
    function_access::retire_task(abandoned);
    waiter_node_type* callbacks = nullptr;
    std::vector<dispatcher_node> retired_nodes;
    bool all_pending_released = false;
    {
        const std::lock_guard lock(mutex_);
        all_pending_released = task_queue_.release_abandoned_node_locked(index, !context_attached_ && !accepting_, retired_nodes);
        callbacks = take_idle_callbacks_locked();
    }
    notify_waiters(callbacks);
    if (all_pending_released) {
        pending_changed_.notify_all();
    }
}

void worker_dispatcher::release_abandoned_chain(std::size_t index) noexcept {
    // The spliced chain is exclusively owned here; each node stays pending
    // until release_abandoned_node returns it.
    while (index != no_node) {
        const auto next = task_queue_.node_at(index).next_;
        release_abandoned_node(index);
        index = next;
    }
}

bool worker_dispatcher::defer_if_attached(move_only_function<void()>&& task_value, defer_kind kind) {
    const auto post_task = [this, &task_value, kind] {
        if (kind == defer_kind::control) {
            asio::post(io_context_, std::move(task_value));
            return;
        }
        asio::post(io_context_, [self = shared_from_this(), task = std::move(task_value)]() mutable {
            std::exception_ptr failure;
            try {
                task();
                function_access::retire_task(task);
            } catch (...) {
                failure = std::current_exception();
                const bool batch_active = self->begin_stopping(true);
                function_access::retire_task(task);
                if (self->fail_work_item(failure, batch_active)) {
                    failure = nullptr;
                }
            }
            self->finish_callable_completion(true);
            if (failure) {
                std::rethrow_exception(failure);
            }
        });
    };
    // Local controls take the direct path in defer_or_terminate().
    const bool local = kind == defer_kind::completion && running_on_worker();
    // Off the worker, admission under the mutex orders this defer before
    // detach_context(), which waits for admitted defers before the context
    // may be destroyed. The task's move into the context runs unlocked, since
    // its move constructor may reenter this worker (see post()).
    {
        const std::lock_guard lock(mutex_);
        if (!context_attached_) {
            return false;
        }
        if (kind == defer_kind::completion) {
            completions_.begin_callable_completion_locked();
        }
        if (!local) {
            ++defer_count_;
        }
    }
    const join_dependency reservation(*this);
    try {
        post_task();
    } catch (...) {
        if (kind == defer_kind::completion) {
            finish_callable_completion(false);
        }
        if (!local) {
            finish_defer();
        }
        throw;
    }
    if (!local) {
        finish_defer();
    } else {
        local_defer_posted_ = true;
    }
    return true;
}

void worker_dispatcher::finish_defer() noexcept {
    const std::lock_guard lock(mutex_);
    if (--defer_count_ == 0 && !context_attached_) {
        pending_changed_.notify_all();
    }
}

void worker_dispatcher::finish_callable_completion(bool on_context) noexcept {
    waiter_node_type* callbacks = nullptr;
    bool wake_runner = false;
    {
        const std::lock_guard lock(mutex_);
        if (completions_.finish_callable_completion_locked(on_context, context_attached_.load(std::memory_order_relaxed), retirement_requested_)) {
            ++defer_count_;
            wake_runner = true;
        }
        callbacks = take_idle_callbacks_locked();
    }
    if (wake_runner) {
        post_completion_wakeup_unlocked(true);
    }
    notify_waiters(callbacks);
    if (on_context && retirement_work_) {
        try_finish_retirement(retirement_check::after_completion);
    }
}

bool worker_dispatcher::register_shutdown(worker_shutdown_registration& hook, std::weak_ptr<void> owner, const worker_shutdown_operations_type& operations) {
    return shutdown_hooks_.register_hook(*this, accepting_, hook, std::move(owner), operations);
}

void worker_dispatcher::unlink_shutdown(worker_shutdown_registration& hook) noexcept {
    shutdown_hooks_.unlink(hook);
}

template <typename probe_type>
bool worker_dispatcher::register_waiter_or_run(waiter_list_type& waiters, move_only_function<void()>& callback, const probe_type& probe_locked) {
    auto readiness = [this, &probe_locked] {
        const std::lock_guard lock(mutex_);
        return probe_locked();
    }();
    std::unique_ptr<waiter_node_type> node;
    if (readiness == waiter_readiness::pending) {
        // A callable move can reenter the dispatcher. Recheck readiness
        // after constructing the node outside the lock.
        node = std::make_unique<waiter_node_type>(std::move(callback));
        const std::lock_guard lock(mutex_);
        readiness = probe_locked();
        if (readiness == waiter_readiness::pending) {
            waiters.push_back(*node.release());
            return true;
        }
    }
    if (readiness == waiter_readiness::detached) {
        return false;
    }
    (node ? node->callback_ : callback)();
    return true;
}

void worker_dispatcher::when_shutdown_notifications_complete(move_only_function<void()> callback_value) {
    if (!callback_value) {
        throw std::invalid_argument("shutdown notification callback requires a callable");
    }
    (void)register_waiter_or_run(shutdown_notification_waiters_, callback_value, [this] {
        return shutdown_notification_thread_ == std::thread::id{} ? waiter_readiness::ready : waiter_readiness::pending;
    });
}

bool worker_dispatcher::when_idle(move_only_function<void()> callback_value) {
    if (!callback_value) {
        throw std::invalid_argument("worker idle callback requires a callable");
    }
    return register_waiter_or_run(idle_waiters_, callback_value, [this] {
        if (!context_attached_) {
            return waiter_readiness::detached;
        }
        return idle_locked() ? waiter_readiness::ready : waiter_readiness::pending;
    });
}

bool worker_dispatcher::idle_locked() const noexcept {
    // The wakeup stays claimed through execution and across spliced batches,
    // including local nodes that are deliberately not accessed off-worker.
    return task_queue_.idle_locked() && completions_.idle_locked();
}

worker_dispatcher::waiter_node_type* worker_dispatcher::take_idle_callbacks_locked() noexcept {
    if (idle_locked()) {
        return idle_waiters_.take_all();
    }
    return nullptr;
}

void worker_dispatcher::notify_waiters(waiter_node_type* head, bool invoke) noexcept {
    while (head != nullptr) {
        std::unique_ptr<waiter_node_type> current(head);
        head = current->next_;
        if (!invoke) {
            continue;
        }
        try {
            current->callback_();
        } catch (...) {
            std::terminate();
        }
    }
}

void worker_dispatcher::run_context(move_only_function<void()> startup_handler, move_only_function<void(std::exception_ptr) noexcept> failure_handler, move_only_function<void() noexcept> shutdown_handler) {
    io_context_run_guard running_context(io_context_);
    current_worker_guard current(*this);
    std::exception_ptr first_failure;
    const auto deliver_failure = [this, &first_failure, &failure_handler](std::exception_ptr failure) {
        notify_stopping(begin_stopping(true));
        abandon_queued();
        if (!first_failure) {
            first_failure = std::move(failure);
            if (failure_handler) {
                failure_handler(first_failure);
            }
        } else if (!equivalent_failures(failure, first_failure)) {
            // Only the first failure is delivered; later ones would vanish.
            report_unhandled_failure("additional worker failure", failure);
        }
        stop_timers();
    };

    try {
        if (startup_handler) {
            startup_handler();
        }
    } catch (...) {
        deliver_failure(std::current_exception());
    }
    const auto drain_context = [this, &deliver_failure] {
        bool progressed = false;
        for (;;) {
            try {
                return io_context_.run() != 0 || progressed;
            } catch (...) {
                progressed = true;
                deliver_failure(std::current_exception());
            }
        }
    };
    drain_context();
    if (shutdown_handler) {
        // An Asio handler can stop run() after publishing more native work.
        // Even after the tracked lanes drain, keep this endpoint attached
        // until a restarted run returns without dispatching anything.
        do {
            io_context_.restart();
        } while (drain_context() || !retire_context({}));
        const current_worker_guard owner(*this);
        shutdown_handler();
    }
    if (first_failure && !failure_handler) {
        std::rethrow_exception(first_failure);
    }
}

void worker_dispatcher::close() noexcept {
    if (!accepting_.load(std::memory_order_acquire)) {
        return;
    }
    notify_stopping(begin_stopping(false));
}

void worker_dispatcher::retain_task_worker() noexcept {
    if (started_tasks_++ == 0) {
        task_work_.emplace(io_context_.get_executor());
    }
}

void worker_dispatcher::release_task_worker() noexcept {
    if (started_tasks_ == 1 && retirement_work_) {
        // A handler just posted to this same worker must see its identity.
        // Keep the last lease charged until the subsequent owner turn.
        // The still-charged lease prevents another release post from being
        // outstanding. Use its own storage and do not overtake the native
        // handler by joining a completion drain already queued before it.
        try {
            asio::post(io_context_, asio::bind_allocator(single_slot_allocator<std::byte>(task_release_slot_), [self = shared_from_this()] {
                if (--self->started_tasks_ == 0) {
                    self->task_work_.reset();
                    self->try_finish_retirement(retirement_check::after_completion);
                }
            }));
        } catch (...) {
            report_unhandled_failure("worker task lease retirement", std::current_exception());
            std::terminate();
        }
    } else if (--started_tasks_ == 0) {
        task_work_.reset();
    }
}

bool worker_dispatcher::retire_context(move_only_function<void()> retired) noexcept {
    retired_ = std::move(retired);
    if (!retirement_work_) {
        retirement_work_.emplace(io_context_.get_executor());
    }
    return try_finish_retirement(retirement_check::terminal);
}

bool worker_dispatcher::try_finish_retirement(retirement_check check) noexcept {
    // An attached context has its own runner; only an owned runtime can
    // wait for a native drain boundary before detaching.
    const bool detach = check == retirement_check::terminal || static_cast<bool>(retired_);
    {
        const std::lock_guard lock(mutex_);
        if (completions_.has_pending_work_locked() || started_tasks_ != 0) {
            retirement_requested_ = true;
            return false;
        }
        retirement_requested_ = false;
        if (detach) {
            accepting_ = false;
            context_attached_ = false;
            task_queue_.begin_abandon_locked();
        }
    }
    auto work = std::move(*retirement_work_);
    retirement_work_.reset();
    if (!detach) {
        return false;
    }
    auto retired = std::move(retired_);
    finish_detaching_context();
    if (retired) {
        retired();
    }
    return true;
}

void worker_dispatcher::detach_context() noexcept {
    bool unfinished = false;
    {
        const std::lock_guard lock(mutex_);
        if (!context_attached_) {
            return;
        }
        // If the host destroys an external context with an outstanding
        // intrusive wake, no handler can return ownership to its caller.
        unfinished = completions_.wakeup_scheduled_locked() || started_tasks_ != 0;
        accepting_ = false;
        context_attached_ = false;
        retirement_requested_ = false;
        task_queue_.begin_abandon_locked();
    }
    if (unfinished) {
        report_unhandled_failure("worker context destroyed with pending completions",
            std::make_exception_ptr(std::logic_error("keep running the context until its worker retires")));
        std::terminate();
    }
    retirement_work_.reset();
    retired_ = nullptr;
    finish_detaching_context();
}

void worker_dispatcher::finish_detaching_context() noexcept {
    {
        std::unique_lock lock(mutex_);
        pending_changed_.wait(lock, [this] {
            return defer_count_ == 0;
        });
    }
    shutdown_hooks_.detach_all();

    // Worker timer activity is serialized with detachment. Destroy any
    // remaining closures outside the mutex without invoking them.
    stop_timers(timer_cancel_delivery::discard);
    disable_external_runner();
    abandon_queued();
    std::vector<dispatcher_node> retired_nodes;
    std::vector<std::coroutine_handle<>> retired_resumes;
    {
        const std::lock_guard lock(mutex_);
        retired_nodes = task_queue_.try_reclaim_detached_locked(!context_attached_ && !accepting_);
        retired_resumes = completions_.try_reclaim_detached_locked();
    }
    // An attached worker can retire while its caller-owned io_context keeps
    // running. Release its identity before that context can host a new worker.
    if (g_current_worker == this) {
        g_current_worker = nullptr;
    }
}

void worker_dispatcher::wait_for_reservations() noexcept {
    std::unique_lock lock(mutex_);
    pending_changed_.wait(lock, [this] {
        return !task_queue_.has_reservations_locked();
    });
}

bool worker_dispatcher::attached() const noexcept {
    return context_attached_.load(std::memory_order_acquire);
}

asio::io_context::executor_type worker_dispatcher::executor() const {
    const std::lock_guard lock(mutex_);
    if (!context_attached_) {
        throw std::logic_error("worker execution context is detached");
    }
    return io_context_.get_executor();
}

bool worker_dispatcher::begin_stopping(bool abandon_drain) noexcept {
    const std::lock_guard lock(mutex_);
    return begin_stopping_locked(abandon_drain);
}

bool worker_dispatcher::begin_stopping_locked(bool abandon_drain) noexcept {
    if (abandon_drain) {
        task_queue_.begin_abandon_locked();
    }
    if (!accepting_) {
        return false;
    }
    accepting_ = false;
    shutdown_notification_thread_ = std::this_thread::get_id();
    return true;
}

bool worker_dispatcher::notifying_shutdown_on_current_thread() const noexcept {
    const std::lock_guard lock(mutex_);
    return shutdown_notification_thread_ == std::this_thread::get_id();
}

void worker_dispatcher::notify_stopping(bool batch_active) noexcept {
    if (!batch_active) {
        return;
    }
    shutdown_hooks_.notify_all();

    waiter_node_type* waiters = nullptr;
    {
        const std::lock_guard lock(mutex_);
        if (shutdown_notification_thread_ != std::this_thread::get_id()) {
            std::terminate();
        }
        shutdown_notification_thread_ = {};
        waiters = shutdown_notification_waiters_.take_all();
    }
    notify_waiters(waiters);
}

void worker_dispatcher::abandon_queued() noexcept {
    std::size_t index = no_node;
    {
        const std::lock_guard lock(mutex_);
        index = task_queue_.take_all_ready_locked();
    }
    release_abandoned_chain(index);
}

void worker_dispatcher::abandon_after_failure(bool batch_active, std::size_t abandoned_batch_head) noexcept {
    notify_stopping(batch_active);
    if (abandoned_batch_head != no_node) {
        release_abandoned_chain(abandoned_batch_head);
    }
    abandon_queued();
    waiter_node_type* callbacks = nullptr;
    {
        const std::lock_guard lock(mutex_);
        callbacks = take_idle_callbacks_locked();
    }
    notify_waiters(callbacks);
}

bool worker_dispatcher::fail_work_item(const std::exception_ptr& failure, bool batch_active, std::size_t abandoned_batch_head) noexcept {
    abandon_after_failure(batch_active, abandoned_batch_head);
    if (attached_failure_handler_) {
        attached_failure_handler_(failure);
        return true;
    }
    return false;
}

bool worker_dispatcher::is_current() const noexcept {
    if (g_current_worker != nullptr || !external_runner_.load(std::memory_order_acquire)) {
        return g_current_worker == this;
    }
    const std::lock_guard lock(mutex_);
    return context_attached_ && io_context_.get_executor().running_in_this_thread();
}

void worker_dispatcher::enable_external_runner(move_only_function<void(std::exception_ptr) noexcept> failure_handler) {
    attached_failure_handler_ = std::move(failure_handler);
    external_runner_.store(true, std::memory_order_release);
    if (g_current_worker == nullptr && g_running_io_context == &io_context_ && attached()) {
        g_current_worker = this;
    }
}

void worker_dispatcher::disable_external_runner() noexcept {
    external_runner_.store(false, std::memory_order_release);
}

bool worker_dispatcher::accepting() const noexcept {
    return accepting_.load(std::memory_order_acquire);
}

worker_id worker_dispatcher::id() const noexcept {
    return context_attached_.load(std::memory_order_acquire) ? worker_id_ : 0;
}

void worker_dispatcher::drain() {
    // Each handler runs at most `max_drain_batch` spliced tasks and then yields
    // back to the io_context. Any remaining or newly published work is left to
    // a freshly posted handler, so I/O completions, timers, and deferred
    // continuations interleave with a busy queue instead of starving behind it.
    constexpr std::size_t max_drain_batch = worker_queue_capacity::max_batch;
    bounded_task_queue::node_chain batch;
    std::size_t batch_count = 0;
    bool abandon = false;
    waiter_node_type* callbacks = nullptr;
    {
        const std::lock_guard lock(mutex_);
        task_queue_.take_drain_batch_locked(max_drain_batch, batch, batch_count, abandon);
        if (batch_count == 0) {
            callbacks = take_idle_callbacks_locked();
        }
    }
    if (batch_count == 0) {
        notify_waiters(callbacks);
        if (abandon) {
            abandon_queued();
        }
        return;
    }

    std::size_t index = batch.head_;
    std::size_t completed = 0;
    while (index != no_node) {
        auto& node = task_queue_.node_at(index);
        const auto next = node.next_;
        try {
            node.task_();
        } catch (...) {
            function_access::retire_task(node.task_);
            bool batch_active = false;
            {
                const std::lock_guard lock(mutex_);
                task_queue_.fail_drain_batch_locked(batch, index, batch_count, completed);
                batch_active = begin_stopping_locked(true);
            }
            // Attached loops report failures from their own queued callbacks
            // even when the host drives Asio directly. An owned runtime still
            // observes the exception through run_context().
            if (fail_work_item(std::current_exception(), batch_active, next)) {
                return;
            }
            throw;
        }
        function_access::retire_task(node.task_);
        ++completed;
        index = next;
    }

    bool post_next_drain = false;
    bool track_defer = false;
    std::vector<dispatcher_node> retired_nodes;
    {
        // The finished batch returns to the free list. A post failure leaves
        // drain unscheduled and escapes as a worker failure, whose handling
        // abandons the ready list.
        const std::lock_guard lock(mutex_);
        task_queue_.finish_drain_batch_locked(batch, batch_count, context_attached_, accepting_, post_next_drain, abandon, retired_nodes);
        if (post_next_drain) {
            track_defer = track_defer_for_wakeup_locked();
        }
        callbacks = take_idle_callbacks_locked();
    }
    if (post_next_drain) {
        post_drain_unlocked(track_defer);
    }
    notify_waiters(callbacks);
    if (abandon) {
        abandon_queued();
        const std::lock_guard lock(mutex_);
        retired_nodes = task_queue_.try_reclaim_detached_locked(!context_attached_ && !accepting_);
    }
}

void worker_dispatcher::post_completion_wakeup_unlocked(bool track_defer) noexcept {
    try {
        asio::post(
            io_context_,
            asio::bind_allocator(
                single_slot_allocator<std::byte>(completions_.wakeup_slot()),
                [self = shared_from_this()] {
            self->drain_completions();
        }));
    } catch (...) {
        report_unhandled_failure("worker_dispatcher::post_completion_wakeup", std::current_exception());
        if (track_defer) {
            finish_defer();
        }
        std::terminate();
    }
    if (track_defer) {
        finish_defer();
    }
}

bool worker_dispatcher::enqueue_completion(worker_completion_node& node) noexcept {
    if (node.run_ == nullptr) {
        std::terminate();
    }
    bool post_wakeup = false;
    bool track_defer = false;
    {
        const std::lock_guard lock(mutex_);
        if (!context_attached_) {
            return false;
        }
        post_wakeup = completions_.enqueue_node_locked(node);
        if (post_wakeup) {
            track_defer = track_defer_for_wakeup_locked();
        }
    }
    if (post_wakeup) {
        post_completion_wakeup_unlocked(track_defer);
    }
    return true;
}

void worker_dispatcher::enqueue_completion_or_terminate(worker_completion_node& node) noexcept {
    if (!enqueue_completion(node)) {
        std::terminate();
    }
}

bool worker_dispatcher::enqueue_resume(std::coroutine_handle<> continuation) noexcept {
    if (!continuation) {
        std::terminate();
    }
    bool post_wakeup = false;
    bool track_defer = false;
    std::vector<std::coroutine_handle<>> candidate;
    {
        std::unique_lock lock(mutex_);
        for (;;) {
            if (!context_attached_) {
                return false;
            }
            if (completions_.try_enqueue_resume_locked(continuation, post_wakeup)) {
                if (post_wakeup) {
                    track_defer = track_defer_for_wakeup_locked();
                }
                break;
            }
            const std::size_t next_capacity = completions_.next_resume_growth_capacity_locked();
            if (next_capacity <= completions_.resume_capacity_locked()) {
                return false;
            }
            lock.unlock();
            try {
                candidate.resize(next_capacity);
            } catch (const std::bad_alloc&) {
                return false;
            } catch (const std::length_error&) {
                return false;
            }
            lock.lock();
            if (!context_attached_) {
                return false;
            }
            if (candidate.size() > completions_.resume_capacity_locked()) {
                completions_.adopt_grown_resumes_locked(candidate);
            }
        }
    }
    if (post_wakeup) {
        post_completion_wakeup_unlocked(track_defer);
    }
    return true;
}

void worker_dispatcher::drain_completions() {
    auto batch = [this] {
        const std::lock_guard lock(mutex_);
        return completions_.take_batch_locked();
    }();

    std::exception_ptr failure;
    std::size_t resume_index = 0;
    bool next_prefer_resume = batch.prefer_resume_;
    // The wakeup stays reserved through dispatch, so a reentrant post cannot
    // start a second batch before this one returns its unconsumed suffix.
    local_defer_posted_ = false;
    while (!batch.completions_.empty() || resume_index < batch.resume_count_) {
        if (resume_index < batch.resume_count_ && (next_prefer_resume || batch.completions_.empty())) {
            const auto resume = batch.resumes_[resume_index++];
            next_prefer_resume = false;
            try {
                resume.resume();
            } catch (...) {
                failure = std::current_exception();
                break;
            }
        } else {
            auto& node = batch.completions_.pop_front();
            --batch.completion_count_;
            next_prefer_resume = true;
            try {
                node.run_(&node);
            } catch (...) {
                failure = std::current_exception();
                break;
            }
        }
        if (local_defer_posted_) {
            break;
        }
    }

    bool post_next = false;
    bool track_defer = false;
    waiter_node_type* callbacks = nullptr;
    std::vector<std::coroutine_handle<>> retired_resumes;
    {
        const std::lock_guard lock(mutex_);
        post_next = completions_.return_unconsumed_locked(batch, resume_index, next_prefer_resume, context_attached_.load(std::memory_order_relaxed), retired_resumes);
        if (post_next) {
            track_defer = track_defer_for_wakeup_locked();
        } else {
            callbacks = take_idle_callbacks_locked();
        }
    }
    if (post_next) {
        post_completion_wakeup_unlocked(track_defer);
    }
    notify_waiters(callbacks);
    const bool rethrow = failure && !fail_work_item(failure, begin_stopping(true));
    if (retirement_work_) {
        try_finish_retirement(retirement_check::after_completion);
    }
    if (rethrow) {
        std::rethrow_exception(failure);
    }
}

bool worker_dispatcher::acquire_retained_io() {
    return timers_.acquire_retained_io(*this);
}

void worker_dispatcher::release_retained_io() noexcept {
    timers_.release_retained_io(*this);
}

}  // namespace ruvia::detail

namespace ruvia {

worker_ref::worker_ref(std::shared_ptr<detail::worker_dispatcher> dispatcher) noexcept :
    dispatcher_(std::move(dispatcher)) {}

bool worker_ref::valid() const noexcept {
    return dispatcher_ && dispatcher_->attached();
}

bool worker_ref::accepting() const noexcept {
    return dispatcher_ && dispatcher_->accepting();
}

bool worker_ref::is_current() const noexcept {
    return dispatcher_ && dispatcher_->is_current();
}

worker_id worker_ref::id() const noexcept {
    return dispatcher_ ? dispatcher_->id() : 0;
}

blocking_pool* worker_ref::blocking_pool() const noexcept {
    return dispatcher_ ? dispatcher_->blocking_pool() : nullptr;
}

asio::io_context::executor_type asio_executor(const worker_ref& worker_value) {
    auto* dispatcher = detail::worker_dispatcher::of(worker_value);
    if (dispatcher == nullptr) {
        throw std::logic_error("worker has no execution context");
    }
    return dispatcher->executor();
}

worker_ref worker_ref::current() noexcept {
    if (const auto* dispatcher = detail::current_worker_dispatcher(); dispatcher != nullptr) {
        if (!dispatcher->attached()) {
            return {};
        }
        return detail::worker_dispatcher::make_ref(std::const_pointer_cast<detail::worker_dispatcher>(dispatcher->shared_from_this()));
    }
    return {};
}

post_status worker_ref::post_factory(move_only_function<move_only_function<void()>()> factory) const {
    if (!factory) {
        throw std::invalid_argument("worker post factory requires a callable");
    }
    // Moving an inline factory can itself post work before admission.
    // Keep it here and pin the endpoint across its synchronous invocation.
    const auto dispatcher = dispatcher_;
    const auto prepare = [&factory](move_only_function<void()>& slot) {
        slot = factory();
        if (!slot) {
            throw std::invalid_argument("worker post factory produced an empty task");
        }
    };
    return dispatcher ? dispatcher->post(prepare) : post_status::stopping;
}

post_result<> worker_ref::post_task(move_only_function<void()> task_value) const {
    if (!task_value) {
        throw std::invalid_argument("worker post requires a callable task");
    }
    // post() already pinned the endpoint if moving the callable can run user code.
    const auto prepare = [&task_value](move_only_function<void()>& slot) noexcept {
        slot = std::move(task_value);
    };
    const auto status = dispatcher_ ? dispatcher_->post(prepare) : post_status::stopping;
    if (status != post_status::accepted) {
        return detail::delivery_access::reject<post_result<>>(status, std::move(task_value));
    }
    return detail::delivery_access::accept<post_result<>>();
}

void worker_ref::defer_resume(std::coroutine_handle<> continuation) const noexcept {
    if (!dispatcher_ || !dispatcher_->enqueue_resume(continuation)) {
        std::terminate();
    }
}

bool worker_ref::enqueue_completion(worker_completion_node& node) const noexcept {
    return dispatcher_ && dispatcher_->enqueue_completion(node);
}

void worker_ref::enqueue_completion_or_terminate(worker_completion_node& node) const noexcept {
    if (!dispatcher_ || !dispatcher_->enqueue_completion(node)) {
        std::terminate();
    }
}

bool worker_ref::defer_completion(move_only_function<void()> completion) const {
    if (!completion) {
        throw std::invalid_argument("worker completion requires a callable task");
    }
    // The completion's move may release the last owner of this worker_ref.
    const auto dispatcher = dispatcher_;
    return dispatcher && dispatcher->defer_if_attached(std::move(completion), detail::worker_dispatcher::defer_kind::completion);
}

void detail::worker_ref_access::retain_task_worker(const worker_ref& worker) noexcept {
    detail::worker_dispatcher::of(worker)->retain_task_worker();
}

void detail::worker_ref_access::release_task_worker(const worker_ref& worker) noexcept {
    detail::worker_dispatcher::of(worker)->release_task_worker();
}

void detail::worker_ref_access::defer_or_terminate(const worker_ref& worker_value, move_only_function<void()> task_value) noexcept {
    auto* const dispatcher = detail::worker_dispatcher::of(worker_value);
    if (dispatcher == nullptr) {
        std::terminate();
    }
    dispatcher->defer_or_terminate(std::move(task_value));
}

void detail::worker_ref_access::resume_later_or_inline(const worker_ref& worker_value, std::coroutine_handle<> continuation) noexcept {
    auto* const dispatcher = detail::worker_dispatcher::of(worker_value);
    if (dispatcher == nullptr || !dispatcher->enqueue_resume(continuation)) {
        continuation.resume();
    }
}

bool worker_ref::link_shutdown(worker_shutdown_registration& registration, std::weak_ptr<void> owner, const detail::worker_shutdown_operations_type& operations) const {
    if (!dispatcher_) {
        return false;
    }
    return dispatcher_->register_shutdown(registration, std::move(owner), operations);
}

detail::retained_io_lease::retained_io_lease(const worker_ref& worker) {
    auto* const dispatcher = detail::worker_dispatcher::of(worker);
    if (dispatcher == nullptr) {
        throw std::invalid_argument("retained I/O lease requires a valid worker");
    }
    if (dispatcher->acquire_retained_io()) {
        dispatcher_ = dispatcher->shared_from_this();
    }
}

void detail::retained_io_lease::reset() noexcept {
    if (auto dispatcher = std::exchange(dispatcher_, nullptr)) {
        dispatcher->release_retained_io();
    }
}

bool detail::retained_io_token::available() const noexcept {
    return dispatcher_ != nullptr && dispatcher_->retained_io_available();
}

worker_ref detail::retained_io_token::worker() const noexcept {
    if (dispatcher_ == nullptr) {
        return {};
    }
    return detail::worker_dispatcher::make_ref(dispatcher_->shared_from_this());
}

bool detail::retained_io_available(retained_io_token token) noexcept {
    return token.available();
}

worker_ref detail::retained_io_worker(retained_io_token token) noexcept {
    return token.worker();
}

void detail::keep_io_timers_until_finalize(const worker_ref& worker) noexcept {
    detail::worker_dispatcher::of(worker)->keep_io_timers_until_finalize();
}

bool detail::retained_io_available(const worker_ref& worker) noexcept {
    auto* const dispatcher = detail::worker_dispatcher::of(worker);
    return dispatcher != nullptr && dispatcher->retained_io_available();
}

}  // namespace ruvia
