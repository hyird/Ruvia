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
    timer_(std::in_place, io_context),
    capacity_(capacity.value()),
    blocking_pool_(pool),
    nodes_(capacity.storage_size()),
    worker_id_(g_next_worker_id.fetch_add(1, std::memory_order_relaxed)),
    resumes_((std::clamp)(capacity_, std::size_t{16}, initial_resume_capacity_cap)) {
    for (std::size_t index = 0; index + 1 < nodes_.size(); ++index) {
        nodes_[index].next_ = index + 1;
    }
    free_head_ = 0;
    timers_.reserve((std::min)(capacity_, initial_timer_capacity_cap));
    // Timer slots are address-stable (deque); they grow on demand.
}

worker_dispatcher::~worker_dispatcher() {
    disable_external_runner();
    notify_waiters(idle_waiters_.take_all(), false);
    notify_waiters(shutdown_notification_waiters_.take_all(), false);
}

void worker_dispatcher::post_drain_unlocked(bool track_defer, std::size_t rollback_index) {
    try {
        asio::post(
            io_context_,
            asio::bind_allocator(
                single_slot_allocator<std::byte>(drain_wakeup_slot_),
                [self = shared_from_this()] {
            self->drain();
        }));
    } catch (...) {
        bool notify_pending = false;
        bool removed = false;
        bool stop_orphaned = false;
        bool batch_active = false;
        {
            std::lock_guard lock(mutex_);
            drain_scheduled_ = false;
            if (track_defer && --defer_count_ == 0 && !context_attached_) {
                notify_pending = true;
            }
            if (rollback_index != no_node) {
                removed = remove_ready_node_locked(rollback_index);
            }
            // Another producer may have been accepted while this drain was
            // pending; with no drain queued its node would never run. Fail
            // closed, as a failed repost inside drain() does.
            if (ready_count_ != 0 && !abandon_drain_ && context_attached_) {
                stop_orphaned = true;
                batch_active = begin_stopping_locked(true);
            }
        }
        if (removed) {
            release_abandoned_node(rollback_index);
        }
        if (stop_orphaned) {
            notify_stopping(batch_active);
            abandon_queued();
            waiter_node_type* callbacks = nullptr;
            {
                std::lock_guard lock(mutex_);
                callbacks = take_idle_callbacks_locked();
            }
            notify_waiters(callbacks);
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

void worker_dispatcher::push_ready_locked(std::size_t index) noexcept {
    nodes_[index].next_ = no_node;
    if (ready_tail_ == no_node) {
        ready_head_ = index;
    } else {
        nodes_[ready_tail_].next_ = index;
    }
    ready_tail_ = index;
    ++ready_count_;
}

bool worker_dispatcher::remove_ready_node_locked(std::size_t target) noexcept {
    std::size_t previous = no_node;
    std::size_t current = ready_head_;
    while (current != no_node) {
        if (current == target) {
            const auto next = nodes_[current].next_;
            if (previous == no_node) {
                ready_head_ = next;
            } else {
                nodes_[previous].next_ = next;
            }
            if (ready_tail_ == current) {
                ready_tail_ = previous;
            }
            nodes_[current].next_ = no_node;
            --ready_count_;
            return true;
        }
        previous = current;
        current = nodes_[current].next_;
    }
    return false;
}

worker_dispatcher::node_chain worker_dispatcher::take_ready_prefix_locked(std::size_t count) noexcept {
    node_chain taken{.head_ = ready_head_, .tail_ = ready_tail_};
    if (count == ready_count_) {
        ready_head_ = no_node;
        ready_tail_ = no_node;
    } else {
        taken.tail_ = taken.head_;
        for (std::size_t remaining = count - 1; remaining != 0; --remaining) {
            taken.tail_ = nodes_[taken.tail_].next_;
        }
        ready_head_ = nodes_[taken.tail_].next_;
        nodes_[taken.tail_].next_ = no_node;
    }
    ready_count_ -= count;
    return taken;
}

void worker_dispatcher::prepend_free_nodes_locked(node_chain chain) noexcept {
    nodes_[chain.tail_].next_ = free_head_;
    free_head_ = chain.head_;
}

post_status worker_dispatcher::reserve(std::size_t& index) noexcept {
    std::lock_guard lock(mutex_);
    if (!context_attached_ || !accepting_) {
        return post_status::stopping;
    }
    if (pending_count_ == capacity_) {
        return post_status::queue_full;
    }
    index = free_head_;
    free_head_ = nodes_[index].next_;
    ++pending_count_;
    return post_status::accepted;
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
        prepare(nodes_[index].task_);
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
        std::lock_guard lock(mutex_);
        if (!abandon_drain_ && context_attached_) {
            push_ready_locked(index);
            published = true;
            if (!drain_scheduled_) {
                drain_scheduled_ = true;
                track_defer = !running_on_worker();
                if (track_defer) {
                    ++defer_count_;
                }
                post_drain = true;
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

std::vector<worker_dispatcher::node_type> worker_dispatcher::try_reclaim_detached_nodes_locked() noexcept {
    if (!context_attached_ && !accepting_ && pending_count_ == 0 && active_count_ == 0 && !nodes_.empty()) {
        free_head_ = no_node;
        ready_head_ = no_node;
        ready_tail_ = no_node;
        ready_count_ = 0;
        return std::move(nodes_);
    }
    return {};
}

void worker_dispatcher::release_abandoned_node(std::size_t index) noexcept {
    // The caller exclusively claimed this pending node. Move its payload out
    // before returning the slot; user destruction can reenter admission or
    // reconcile higher-level work, and must run unlocked before idle callbacks.
    const join_dependency reservation(*this);
    auto abandoned = std::move(nodes_[index].task_);
    waiter_node_type* callbacks = nullptr;
    std::vector<node_type> retired_nodes;
    bool all_pending_released = false;
    {
        std::lock_guard lock(mutex_);
        prepend_free_nodes_locked({.head_ = index, .tail_ = index});
        all_pending_released = (--pending_count_ == 0);
        if (all_pending_released) {
            retired_nodes = try_reclaim_detached_nodes_locked();
        }
        callbacks = take_idle_callbacks_locked();
    }
    function_access::retire_task(abandoned);
    notify_waiters(callbacks);
    if (all_pending_released) {
        pending_changed_.notify_all();
    }
}

void worker_dispatcher::release_abandoned_chain(std::size_t index) noexcept {
    // The spliced chain is exclusively owned here; each node stays pending
    // until release_abandoned_node returns it.
    while (index != no_node) {
        const auto next = nodes_[index].next_;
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
                self->notify_stopping(batch_active);
                self->abandon_queued();
                if (self->attached_failure_handler_) {
                    self->attached_failure_handler_(failure);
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
        std::lock_guard lock(mutex_);
        if (!context_attached_) {
            return false;
        }
        if (kind == defer_kind::completion) {
            ++callable_completions_;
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
    } else if (draining_completions_) {
        defer_posted_during_drain_ = true;
    }
    return true;
}

void worker_dispatcher::finish_defer() noexcept {
    std::lock_guard lock(mutex_);
    if (--defer_count_ == 0 && !context_attached_) {
        pending_changed_.notify_all();
    }
}

void worker_dispatcher::finish_callable_completion(bool on_context) noexcept {
    waiter_node_type* callbacks;
    bool wake_runner = false;
    {
        const std::lock_guard lock(mutex_);
        --callable_completions_;
        // A failed off-thread post can release the last reservation. Hand
        // terminal cleanup back to the runner, just like a successful post.
        if (!on_context && retirement_requested_ && callable_completions_ == 0 && !completion_wakeup_scheduled_) {
            completion_wakeup_scheduled_ = true;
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
    // begin_stopping() clears accepting under the admission mutex before
    // notify_stopping() first takes this mutex on the same thread, so a
    // registration that still observes accepting here is linked before the
    // stopping batch walks the list.
    std::lock_guard lock(hooks_mutex_);
    // Prepare the owning registry before claiming so that the commit cannot
    // throw. A stopped registry checks for a duplicate without taking the claim.
    const bool accepting = accepting_;
    auto registry = accepting ? shared_from_this() : std::shared_ptr<worker_dispatcher>{};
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

void worker_dispatcher::unlink_shutdown(worker_shutdown_registration& hook) noexcept {
    std::lock_guard lock(hooks_mutex_);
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
    return pending_count_ == 0 && active_count_ == 0 && !completion_wakeup_scheduled_ && callable_completions_ == 0;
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
    bool failure_delivered = false;
    std::exception_ptr deferred_failure;
    std::exception_ptr delivered_failure;
    const auto deliver_failure = [this, &failure_delivered, &deferred_failure, &delivered_failure, &failure_handler](std::exception_ptr failure) {
        notify_stopping(begin_stopping(true));
        abandon_queued();
        if (!failure_delivered) {
            failure_delivered = true;
            delivered_failure = failure;
            if (failure_handler) {
                failure_handler(failure);
            } else {
                deferred_failure = std::move(failure);
            }
        } else if (!equivalent_failures(failure, delivered_failure)) {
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
    if (deferred_failure != nullptr) {
        std::rethrow_exception(deferred_failure);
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
        if (completion_wakeup_scheduled_ || callable_completions_ != 0 || started_tasks_ != 0) {
            retirement_requested_ = true;
            return false;
        }
        retirement_requested_ = false;
        if (detach) {
            accepting_ = false;
            context_attached_ = false;
            abandon_drain_ = true;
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
    bool unfinished;
    {
        const std::lock_guard lock(mutex_);
        if (!context_attached_) {
            return;
        }
        // If the host destroys an external context with an outstanding
        // intrusive wake, no handler can return ownership to its caller.
        unfinished = completion_wakeup_scheduled_ || started_tasks_ != 0;
        accepting_ = false;
        context_attached_ = false;
        abandon_drain_ = true;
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
    {
        // Detached hooks are never notified; their destructors find them
        // unlinked.
        std::lock_guard lock(hooks_mutex_);
        auto* hook = std::exchange(hooks_head_, nullptr);
        hooks_tail_ = nullptr;
        while (hook != nullptr) {
            auto* next = hook->next_;
            hook->previous_ = nullptr;
            hook->next_ = nullptr;
            hook = next;
        }
    }

    // Worker timer activity is serialized with detachment. Destroy any
    // remaining closures outside the mutex without invoking them.
    stop_timers(timer_cancel_delivery::discard);
    disable_external_runner();
    abandon_queued();
    std::vector<node_type> retired_nodes;
    std::vector<std::coroutine_handle<>> retired_resumes;
    {
        std::lock_guard lock(mutex_);
        retired_nodes = try_reclaim_detached_nodes_locked();
        if (resumes_.idle_for_reclaim()) {
            retired_resumes = resumes_.release_storage();
        }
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
        return pending_count_ == 0;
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
    std::lock_guard lock(mutex_);
    return begin_stopping_locked(abandon_drain);
}

bool worker_dispatcher::begin_stopping_locked(bool abandon_drain) noexcept {
    if (abandon_drain) {
        drain_scheduled_ = false;
        abandon_drain_ = true;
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
            std::lock_guard lock(hooks_mutex_);
            current = first_live(hooks_head_);
        }
        while (current.owner_) {
            if (const auto callback = current.hook_->operations_->*phase) {
                callback(current.owner_.get());
            }
            pinned_hook next;
            {
                std::lock_guard lock(hooks_mutex_);
                next = first_live(current.hook_->next_);
            }
            current = std::move(next);
        }
    };
    notify_each(&operations_type::stopping_);
    notify_each(&operations_type::stopping_complete_);

    waiter_node_type* waiters = nullptr;
    {
        std::lock_guard lock(mutex_);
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
        std::lock_guard lock(mutex_);
        index = take_ready_prefix_locked(ready_count_).head_;
    }
    release_abandoned_chain(index);
}

bool worker_dispatcher::is_current() const noexcept {
    if (g_current_worker != nullptr || !external_runner_.load(std::memory_order_acquire)) {
        return g_current_worker == this;
    }
    std::lock_guard lock(mutex_);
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
    node_chain batch;
    std::size_t batch_count = 0;
    bool abandon = false;
    waiter_node_type* callbacks = nullptr;
    {
        std::lock_guard lock(mutex_);
        if (abandon_drain_) {
            drain_scheduled_ = false;
            abandon = true;
        } else if (ready_count_ == 0) {
            drain_scheduled_ = false;
        } else {
            batch_count = (std::min)(ready_count_, max_drain_batch);
            batch = take_ready_prefix_locked(batch_count);
            pending_count_ -= batch_count;
            active_count_ += batch_count;
        }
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
        auto& node = nodes_[index];
        const auto next = node.next_;
        try {
            node.task_();
        } catch (...) {
            function_access::retire_task(node.task_);
            bool batch_active = false;
            {
                // The completed prefix through the failed node returns to
                // the free list; the unstarted remainder is pending again
                // and is released below like queued work. The remainder can
                // push pending past capacity, so admission closes in this
                // same critical section before any reservation observes it.
                std::lock_guard lock(mutex_);
                prepend_free_nodes_locked({.head_ = batch.head_, .tail_ = index});
                active_count_ -= batch_count;
                pending_count_ += batch_count - completed - 1;
                batch_active = begin_stopping_locked(true);
            }
            notify_stopping(batch_active);
            release_abandoned_chain(next);
            abandon_queued();
            waiter_node_type* failure_callbacks = nullptr;
            {
                std::lock_guard lock(mutex_);
                failure_callbacks = take_idle_callbacks_locked();
            }
            notify_waiters(failure_callbacks);
            // Attached loops report failures from their own queued callbacks
            // even when the host drives Asio directly. An owned runtime still
            // observes the exception through run_context().
            if (attached_failure_handler_) {
                attached_failure_handler_(std::current_exception());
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
    std::vector<node_type> retired_nodes;
    {
        // The finished batch returns to the free list. A post failure leaves
        // drain unscheduled and escapes as a worker failure, whose handling
        // abandons the ready list.
        std::lock_guard lock(mutex_);
        prepend_free_nodes_locked(batch);
        active_count_ -= batch_count;
        abandon = abandon_drain_;
        if (!abandon && context_attached_ && ready_count_ != 0) {
            track_defer = !running_on_worker();
            if (track_defer) {
                ++defer_count_;
            }
            post_next_drain = true;
        } else {
            drain_scheduled_ = false;
            if (!abandon) {
                retired_nodes = try_reclaim_detached_nodes_locked();
            }
        }
        callbacks = take_idle_callbacks_locked();
    }
    if (post_next_drain) {
        post_drain_unlocked(track_defer);
    }
    notify_waiters(callbacks);
    if (abandon) {
        abandon_queued();
        std::lock_guard lock(mutex_);
        retired_nodes = try_reclaim_detached_nodes_locked();
    }
}

bool worker_dispatcher::schedule_completion_wakeup_locked(bool& track_defer) noexcept {
    if (completion_wakeup_scheduled_) {
        return false;
    }
    completion_wakeup_scheduled_ = true;
    track_defer = !running_on_worker();
    if (track_defer) {
        ++defer_count_;
    }
    return true;
}

void worker_dispatcher::post_completion_wakeup_unlocked(bool track_defer) noexcept {
    try {
        asio::post(
            io_context_,
            asio::bind_allocator(
                single_slot_allocator<std::byte>(completion_wakeup_slot_),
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
        std::lock_guard lock(mutex_);
        if (!context_attached_) {
            return false;
        }
        node.next_ = nullptr;
        if (completion_tail_ != nullptr) {
            completion_tail_->next_ = &node;
        } else {
            completion_head_ = &node;
        }
        completion_tail_ = &node;
        ++completion_count_;
        post_wakeup = schedule_completion_wakeup_locked(track_defer);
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
    std::vector<std::coroutine_handle<>> retired_resumes;
    {
        std::unique_lock lock(mutex_);
        for (;;) {
            if (!context_attached_) {
                return false;
            }
            if (resumes_.has_space()) {
                resumes_.push_back_unchecked(continuation);
                post_wakeup = schedule_completion_wakeup_locked(track_defer);
                break;
            }
            const std::size_t next_capacity = resumes_.next_growth_capacity();
            if (next_capacity <= resumes_.capacity()) {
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
            if (candidate.size() > resumes_.capacity()) {
                resumes_.adopt_grown_storage(std::move(candidate), retired_resumes);
            }
            candidate.clear();
        }
    }
    if (post_wakeup) {
        post_completion_wakeup_unlocked(track_defer);
    }
    return true;
}

bool worker_dispatcher::route_completion_failure(const std::exception_ptr& failure) noexcept {
    const bool batch_active = begin_stopping(true);
    notify_stopping(batch_active);
    abandon_queued();
    if (attached_failure_handler_) {
        attached_failure_handler_(failure);
        return true;
    }
    return false;
}

void worker_dispatcher::drain_completions() {
    constexpr std::size_t max_completion_batch = 128;
    struct drain_guard final {
        explicit drain_guard(bool& flag, bool& defer_flag) noexcept :
            flag_(flag),
            defer_flag_(defer_flag),
            previous_(std::exchange(flag, true)),
            previous_defer_(std::exchange(defer_flag, false)) {}
        drain_guard(const drain_guard&) = delete;
        drain_guard& operator=(const drain_guard&) = delete;
        void finish() noexcept {
            if (std::exchange(active_, false)) {
                flag_ = previous_;
                defer_flag_ = previous_defer_;
            }
        }
        ~drain_guard() {
            finish();
        }
        bool& flag_;
        bool& defer_flag_;
        bool active_{true};
        bool previous_;
        bool previous_defer_;
    } active_guard(draining_completions_, defer_posted_during_drain_);

    // Splice up to max_completion_batch items in one critical section while
    // preserving alternating fairness between intrusive completions and resumes.
    worker_completion_node* spliced_head = nullptr;
    std::size_t spliced_completions = 0;
    std::array<std::coroutine_handle<>, max_completion_batch> spliced_resumes{};
    std::size_t spliced_resume_count = 0;
    bool next_prefer_resume = false;
    {
        const std::lock_guard lock(mutex_);
        next_prefer_resume = prefer_resume_;
        const std::size_t avail_c = completion_count_;
        const std::size_t avail_r = resumes_.size();
        std::size_t take_c = 0;
        std::size_t take_r = 0;
        if (avail_r == 0) {
            take_c = (std::min)(avail_c, max_completion_batch);
        } else if (avail_c == 0) {
            take_r = (std::min)(avail_r, max_completion_batch);
        } else {
            constexpr std::size_t half_batch = max_completion_batch / 2;
            if (avail_c + avail_r <= max_completion_batch) {
                take_c = avail_c;
                take_r = avail_r;
            } else if (avail_r < half_batch) {
                take_r = avail_r;
                take_c = max_completion_batch - take_r;
            } else if (avail_c < half_batch) {
                take_c = avail_c;
                take_r = max_completion_batch - take_c;
            } else {
                take_c = half_batch;
                take_r = half_batch;
            }
        }
        if (take_c != 0) {
            spliced_head = completion_head_;
            spliced_completions = take_c;
            if (take_c == completion_count_) {
                completion_head_ = nullptr;
                completion_tail_ = nullptr;
            } else {
                auto* tail = spliced_head;
                for (std::size_t rem = take_c - 1; rem != 0; --rem) {
                    tail = tail->next_;
                }
                completion_head_ = std::exchange(tail->next_, nullptr);
            }
            completion_count_ -= take_c;
        }
        if (take_r != 0) {
            for (std::size_t i = 0; i < take_r; ++i) {
                spliced_resumes[i] = resumes_.pop_front();
            }
            resumes_.add_in_flight(take_r);
            spliced_resume_count = take_r;
        }
    }

    std::exception_ptr failure;
    std::size_t resume_index = 0;
    std::size_t remaining_completions = spliced_completions;
    while (spliced_head != nullptr || resume_index < spliced_resume_count) {
        if (resume_index < spliced_resume_count && (next_prefer_resume || spliced_head == nullptr)) {
            const auto resume = spliced_resumes[resume_index++];
            next_prefer_resume = false;
            try {
                resume.resume();
            } catch (...) {
                failure = std::current_exception();
                break;
            }
        } else {
            auto* const node = spliced_head;
            spliced_head = std::exchange(node->next_, nullptr);
            --remaining_completions;
            next_prefer_resume = true;
            node->run_(node);
        }
        if (std::exchange(defer_posted_during_drain_, false)) {
            break;
        }
    }

    active_guard.finish();
    bool post_next = false;
    bool track_defer = false;
    waiter_node_type* callbacks = nullptr;
    std::vector<std::coroutine_handle<>> retired_resumes;
    {
        std::lock_guard lock(mutex_);
        prefer_resume_ = next_prefer_resume;
        resumes_.finish_in_flight(spliced_resume_count);
        if (resume_index < spliced_resume_count) {
            for (std::size_t i = spliced_resume_count; i > resume_index; --i) {
                resumes_.push_front_unchecked(spliced_resumes[i - 1]);
            }
        }
        if (spliced_head != nullptr) {
            auto* tail = spliced_head;
            while (tail->next_ != nullptr) {
                tail = tail->next_;
            }
            tail->next_ = completion_head_;
            completion_head_ = spliced_head;
            if (completion_tail_ == nullptr) {
                completion_tail_ = tail;
            }
            completion_count_ += remaining_completions;
        }
        if (completion_head_ != nullptr || !resumes_.empty()) {
            track_defer = !running_on_worker();
            if (track_defer) {
                ++defer_count_;
            }
            post_next = true;
        } else {
            completion_wakeup_scheduled_ = false;
            if (!context_attached_ && resumes_.idle_for_reclaim()) {
                retired_resumes = resumes_.release_storage();
            }
            callbacks = take_idle_callbacks_locked();
        }
    }
    if (post_next) {
        post_completion_wakeup_unlocked(track_defer);
    }
    notify_waiters(callbacks);
    const bool rethrow = failure && !route_completion_failure(failure);
    if (retirement_work_) {
        try_finish_retirement(retirement_check::after_completion);
    }
    if (rethrow) {
        std::rethrow_exception(failure);
    }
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

namespace {

// Moving an inline callback can rebind worker or reschedule timer. Forward
// the entry point's owned callback untouched until the slot is reserved.
bool schedule_worker_timer(worker_timer_registration& timer, const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept>&& completion, detail::timer_kind kind) {
    if (!completion) {
        throw std::invalid_argument("worker timer completion must be callable");
    }
    auto* const dispatcher = detail::worker_dispatcher::of(worker);
    if (dispatcher == nullptr) {
        throw std::invalid_argument("worker timer requires a valid worker");
    }
    return dispatcher->schedule_timer(timer, deadline, std::move(completion), kind);
}

}  // namespace

bool worker_timer_registration::schedule(const worker_ref& worker_value, std::chrono::steady_clock::time_point deadline_value, move_only_function<void(worker_timer_status) noexcept> completion) & {
    return schedule_worker_timer(*this, worker_value, deadline_value, std::move(completion), detail::timer_kind::regular);
}

bool detail::worker_dispatcher::acquire_retained_io() {
    if (!is_current()) {
        throw std::logic_error("retained I/O lease must be acquired on its bound worker");
    }
    if (timers_stopping()) {
        return false;
    }
    ++retained_io_leases_;
    return true;
}

void detail::worker_dispatcher::release_retained_io() noexcept {
    if (retained_io_leases_ == 0) {
        std::terminate();
    }
    if (!is_current()) {
        if (attached()) {
            std::terminate();
        }
        --retained_io_leases_;
        return;
    }
    --retained_io_leases_;
    if (!has_retained_io() && regular_timers_stopping_ && !timers_stopping()) {
        stop_timers();
    }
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

bool detail::retained_io_token::schedule_timer(worker_timer_registration& timer, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) const {
    if (!completion) {
        throw std::invalid_argument("worker timer completion must be callable");
    }
    if (dispatcher_ == nullptr) {
        return false;
    }
    return dispatcher_->schedule_timer(timer, deadline, std::move(completion), detail::timer_kind::io);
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

bool detail::schedule_io_timer(worker_timer_registration& timer, const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) {
    return schedule_worker_timer(timer, worker, deadline, std::move(completion), detail::timer_kind::io);
}

bool detail::schedule_io_timer(worker_timer_registration& timer, retained_io_token retained_io, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) {
    return retained_io.schedule_timer(timer, deadline, std::move(completion));
}

}  // namespace ruvia
