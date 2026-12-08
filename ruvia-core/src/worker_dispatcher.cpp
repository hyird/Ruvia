#include "worker_dispatcher.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include "join_dependency.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

worker_shutdown_registration::~worker_shutdown_registration() {
    if (registry_) {
        registry_->unlink_shutdown(*this);
    }
}

}  // namespace ruvia

namespace ruvia::detail {

class external_runner_registry final {
public:
    [[nodiscard]] bool link(worker_dispatcher& dispatcher) {
        const std::scoped_lock lock(mutex_);
        if (last_sequence_ == (std::numeric_limits<std::uint64_t>::max)()) {
            return false;
        }
        auto& link = dispatcher.external_runner_link_;
        link.sequence_ = ++last_sequence_;
        link.previous_ = tail_;
        dispatcher.external_runner_.store(true, std::memory_order_release);
        if (tail_ == nullptr) {
            head_ = &link;
            has_runners_.store(true, std::memory_order_release);
        } else {
            tail_->next_ = &link;
        }
        tail_ = &link;
        return true;
    }

    void unlink(worker_dispatcher& dispatcher) noexcept {
        auto& link = dispatcher.external_runner_link_;
        {
            const std::scoped_lock lock(mutex_);
            if (link.previous_ == nullptr) {
                head_ = link.next_;
            } else {
                link.previous_->next_ = link.next_;
            }
            if (link.next_ == nullptr) {
                tail_ = link.previous_;
            } else {
                link.next_->previous_ = link.previous_;
            }
            link.previous_ = nullptr;
            link.next_ = nullptr;
            dispatcher.external_runner_.store(false, std::memory_order_release);
            if (head_ == nullptr) {
                has_runners_.store(false, std::memory_order_release);
            }
        }
        link.owner_.reset();
    }

    [[nodiscard]] std::shared_ptr<worker_dispatcher> find_current() noexcept {
        if (!has_runners_.load(std::memory_order_acquire)) {
            return nullptr;
        }
        std::shared_ptr<worker_dispatcher> candidate;
        do {
            advance_candidate(candidate);
        } while (candidate && !candidate->is_current());
        return candidate;
    }

private:
    void advance_candidate(std::shared_ptr<worker_dispatcher>& candidate) noexcept {
        // Keep the previous pin until the registry mutex is released.
        std::shared_ptr<worker_dispatcher> previous;
        const std::scoped_lock lock(mutex_);
        const auto* link = head_;
        if (candidate) {
            const auto& cursor = candidate->external_runner_link_;
            if (candidate->external_runner_.load(std::memory_order_relaxed)) {
                link = cursor.next_;
            } else {
                // The pin keeps the detached cursor's sequence alive, not its links.
                while (link != nullptr && link->sequence_ <= cursor.sequence_) {
                    link = link->next_;
                }
            }
        }
        candidate.swap(previous);
        for (; link != nullptr; link = link->next_) {
            if (auto next = link->owner_.lock()) {
                candidate.swap(next);
                return;
            }
        }
    }

    // Guards the links, sequence assignment and membership changes.
    std::mutex mutex_;
    worker_dispatcher::external_runner_link* head_{nullptr};
    worker_dispatcher::external_runner_link* tail_{nullptr};
    std::uint64_t last_sequence_{0};
    std::atomic_bool has_runners_{false};
};

namespace {

std::atomic<worker_id_type> g_next_worker_id{1};
thread_local const worker_dispatcher* g_current_worker = nullptr;

// A native Asio run does not install g_current_worker. Current-worker
// discovery there needs the registry of attached contexts.
external_runner_registry& external_runners() noexcept {
    static constinit external_runner_registry runners;
    return runners;
}

class current_worker_guard final {
public:
    explicit current_worker_guard(const worker_dispatcher& worker_value) :
        previous_(std::exchange(g_current_worker, &worker_value)) {
        if (previous_ != nullptr && previous_ != &worker_value) {
            g_current_worker = previous_;
            throw std::logic_error("one thread cannot run multiple Ruvia workers concurrently");
        }
    }

    ~current_worker_guard() {
        // Detachment can clear the identity even inside a nested run of the
        // same worker. Unwinding that run must not restore the retired worker.
        if (g_current_worker != nullptr) {
            g_current_worker = previous_;
        }
    }

    current_worker_guard(const current_worker_guard&) = delete;
    current_worker_guard& operator=(const current_worker_guard&) = delete;

private:
    const worker_dispatcher* previous_;
};

}  // namespace

const worker_dispatcher* current_worker_dispatcher() noexcept {
    return g_current_worker;
}

worker_dispatcher::worker_dispatcher(asio::io_context& io_context, std::size_t capacity, ruvia::blocking_pool* pool) :
    io_context_(io_context),
    timer_(std::in_place, io_context),
    capacity_(checked_queue_capacity(capacity)),
    blocking_pool_(pool),
    worker_id_(g_next_worker_id.fetch_add(1, std::memory_order_relaxed)) {
    // At most `capacity_` nodes are pending (reserved or ready) and at most
    // `capacity_` belong to the batch drain() is running, since a batch is
    // the ready list it spliced. Twice the capacity therefore keeps the
    // free list non-empty whenever admission has room.
    nodes_.resize(capacity_ * 2);
    for (std::size_t index = 0; index + 1 < nodes_.size(); ++index) {
        nodes_[index].next_ = index + 1;
    }
    free_head_ = 0;
    timers_.reserve(capacity);
    // Timer slots are address-stable (deque); they grow on demand.
}

worker_dispatcher::~worker_dispatcher() {
    disable_external_runner();
    notify_waiters(idle_waiters_.take_all(), false);
    notify_waiters(shutdown_notification_waiters_.take_all(), false);
}

void worker_dispatcher::post_drain_unlocked(bool track_defer, std::size_t rollback_index) {
    try {
        asio::post(io_context_, [self = shared_from_this()] {
            self->drain();
        });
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
post_status worker_dispatcher::post_factory(move_only_function<move_only_function<void()>()> factory) {
    std::size_t index = no_node;
    if (const auto status = reserve(index); status != post_status::accepted) {
        return status;
    }
    const join_dependency reservation(*this);
    try {
        auto task_value = factory();
        if (!task_value) {
            throw std::invalid_argument("worker post factory produced an empty task");
        }
        nodes_[index].task_ = std::move(task_value);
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

void worker_dispatcher::release_abandoned_node(std::size_t index) noexcept {
    // The caller exclusively claimed this pending node. Move its payload out
    // before returning the slot; user destruction can reenter admission or
    // reconcile higher-level work, and must run unlocked before idle callbacks.
    const join_dependency reservation(*this);
    auto abandoned = std::move(nodes_[index].task_);
    waiter_node_type* callbacks = nullptr;
    bool all_pending_released = false;
    {
        std::lock_guard lock(mutex_);
        prepend_free_nodes_locked({.head_ = index, .tail_ = index});
        all_pending_released = (--pending_count_ == 0);
        callbacks = take_idle_callbacks_locked();
    }
    abandoned = nullptr;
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

bool worker_dispatcher::defer_if_attached(move_only_function<void()> task_value, bool report_attached_failure) {
    if (!task_value) {
        throw std::invalid_argument("worker defer requires a callable task");
    }
    const auto post_task = [this, &task_value, report_attached_failure] {
        if (!report_attached_failure || !attached_failure_handler_) {
            // Owned contexts observe escaping failures through run_context().
            asio::post(io_context_, std::move(task_value));
            return;
        }
        // An external owner can drive Asio directly. Settle a failing worker
        // completion here so the host can keep running unrelated handlers.
        asio::post(io_context_, [self = shared_from_this(), task = std::move(task_value)]() mutable noexcept {
            try {
                task();
            } catch (...) {
                const bool batch_active = self->begin_stopping(true);
                task = nullptr;
                self->notify_stopping(batch_active);
                self->abandon_queued();
                self->attached_failure_handler_(std::current_exception());
            }
        });
    };
    if (running_on_worker()) {
        post_task();
        return true;
    }
    // Off the worker, admission under the mutex orders this defer before
    // detach_context(), which waits for admitted defers before the context
    // may be destroyed. The task's move into the context runs unlocked, since
    // its move constructor may reenter this worker (see post_factory()).
    {
        std::lock_guard lock(mutex_);
        if (!context_attached_) {
            return false;
        }
        ++defer_count_;
    }
    const join_dependency reservation(*this);
    try {
        post_task();
    } catch (...) {
        finish_defer();
        throw;
    }
    finish_defer();
    return true;
}

void worker_dispatcher::finish_defer() noexcept {
    std::lock_guard lock(mutex_);
    if (--defer_count_ == 0 && !context_attached_) {
        pending_changed_.notify_all();
    }
}

bool worker_dispatcher::register_shutdown(worker_shutdown_registration& hook, std::weak_ptr<void> owner, const worker_shutdown_operations_type& operations) {
    // begin_stopping() clears accepting under the admission mutex before
    // notify_stopping() first takes this mutex on the same thread, so a
    // registration that still observes accepting here is linked before the
    // stopping batch walks the list.
    std::lock_guard lock(hooks_mutex_);
    if (hook.registry_) {
        throw std::logic_error("worker shutdown registration is already linked");
    }
    if (!accepting_) {
        return false;
    }
    hook.operations_ = &operations;
    hook.registry_ = shared_from_this();
    hook.owner_ = std::move(owner);
    hook.previous_ = hooks_tail_;
    hook.next_ = nullptr;
    hook.linked_ = true;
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
    if (!hook.linked_) {
        return;
    }
    if (hook.previous_ != nullptr) {
        hook.previous_->next_ = hook.next_;
    } else {
        hooks_head_ = hook.next_;
    }
    if (hook.next_ != nullptr) {
        hook.next_->previous_ = hook.previous_;
    } else {
        hooks_tail_ = hook.previous_;
    }
    hook.previous_ = nullptr;
    hook.next_ = nullptr;
    hook.linked_ = false;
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
        return pending_count_ == 0 && active_count_ == 0 ? waiter_readiness::ready : waiter_readiness::pending;
    });
}

worker_dispatcher::waiter_node_type* worker_dispatcher::take_idle_callbacks_locked() noexcept {
    if (pending_count_ == 0 && active_count_ == 0) {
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

void worker_dispatcher::run_context(move_only_function<void()> startup_handler, move_only_function<void(std::exception_ptr)> failure_handler, move_only_function<void()> shutdown_handler) {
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
            try {
                if (failure_handler) {
                    failure_handler(failure);
                } else {
                    deferred_failure = std::move(failure);
                }
            } catch (...) {
                deferred_failure = std::current_exception();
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
    for (;;) {
        try {
            io_context_.run();
            break;
        } catch (...) {
            deliver_failure(std::current_exception());
        }
    }
    if (shutdown_handler) {
        try {
            shutdown_handler();
        } catch (...) {
            std::terminate();
        }
    }
    if (deferred_failure != nullptr) {
        std::rethrow_exception(deferred_failure);
    }
}

void worker_dispatcher::close() noexcept {
    notify_stopping(begin_stopping(false));
}

void worker_dispatcher::detach_context() noexcept {
    bool detaching = false;
    {
        std::unique_lock lock(mutex_);
        if (context_attached_) {
            accepting_ = false;
            context_attached_ = false;
            abandon_drain_ = true;
            detaching = true;
        }
        // Even a repeated detach waits for admitted defers to finish queuing
        // into the context.
        pending_changed_.wait(lock, [this] {
            return defer_count_ == 0;
        });
    }
    if (!detaching) {
        return;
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
            hook->linked_ = false;
            hook = next;
        }
    }

    // Worker timer activity is serialized with detachment. Destroy any
    // remaining closures outside the mutex without invoking them.
    stop_timers(timer_cancel_delivery::discard);
    disable_external_runner();
    abandon_queued();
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
    external_runner_link_.owner_ = weak_from_this();
    if (!external_runners().link(*this)) {
        throw std::length_error("external worker registration sequence exhausted");
    }
}

void worker_dispatcher::disable_external_runner() noexcept {
    // The first detach, or destruction as its fallback, owns the unlink.
    if (external_runner_.load(std::memory_order_acquire)) {
        external_runners().unlink(*this);
    }
}

bool worker_dispatcher::accepting() const noexcept {
    return accepting_.load(std::memory_order_acquire);
}

worker_id_type worker_dispatcher::id() const noexcept {
    return context_attached_.load(std::memory_order_acquire) ? worker_id_ : 0;
}

void worker_dispatcher::drain() {
    // Each handler runs at most `max_drain_batch` spliced tasks and then yields
    // back to the io_context. Any remaining or newly published work is left to
    // a freshly posted handler, so I/O completions, timers, and deferred
    // continuations interleave with a busy queue instead of starving behind it.
    constexpr std::size_t max_drain_batch = 128;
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
            node.task_ = nullptr;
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
        node.task_ = nullptr;
        ++completed;
        index = next;
    }

    bool post_next_drain = false;
    bool track_defer = false;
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
        }
        callbacks = take_idle_callbacks_locked();
    }
    if (post_next_drain) {
        post_drain_unlocked(track_defer);
    }
    notify_waiters(callbacks);
    if (abandon) {
        abandon_queued();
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

worker_id_type worker_ref::id() const noexcept {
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
    if (auto external = detail::external_runners().find_current()) {
        return detail::worker_dispatcher::make_ref(std::move(external));
    }
    return {};
}

post_status worker_ref::post_factory(move_only_function<move_only_function<void()>()> factory) const {
    if (!factory) {
        throw std::invalid_argument("worker post factory requires a callable");
    }
    // The factory may release the last owner of this worker_ref.
    const auto dispatcher = dispatcher_;
    return dispatcher ? dispatcher->post_factory(std::move(factory)) : post_status::stopping;
}

post_result<> worker_ref::post_task(move_only_function<void()> task_value) const {
    if (!task_value) {
        throw std::invalid_argument("worker post requires a callable task");
    }
    // No endpoint snapshot here: post() already pinned it whenever moving the
    // callable can run user code. The factory only hands the built callable
    // over, so a refusal leaves it untouched for the result.
    const auto status = dispatcher_ ? dispatcher_->post_factory([&task_value]() noexcept -> move_only_function<void()> {
        return std::move(task_value);
    })
                                    : post_status::stopping;
    if (status != post_status::accepted) {
        return detail::delivery_access::reject<post_result<>>(status, std::move(task_value));
    }
    return detail::delivery_access::accept<post_result<>>();
}

void worker_ref::defer_resume(std::coroutine_handle<> continuation) const noexcept {
    if (!dispatcher_) {
        std::terminate();
    }
    dispatcher_->defer_or_terminate([continuation] {
        continuation.resume();
    });
}

bool worker_ref::defer_completion(move_only_function<void()> completion) const {
    if (!completion) {
        throw std::invalid_argument("worker completion requires a callable task");
    }
    // The completion's move may release the last owner of this worker_ref.
    const auto dispatcher = dispatcher_;
    return dispatcher && dispatcher->defer_if_attached(std::move(completion), /* report_attached_failure */ true);
}

void detail::worker_ref_access::defer_or_terminate(const worker_ref& worker_value, move_only_function<void()> task_value) noexcept {
    auto* const dispatcher = detail::worker_dispatcher::of(worker_value);
    if (dispatcher == nullptr) {
        std::terminate();
    }
    dispatcher->defer_or_terminate(std::move(task_value));
}

void detail::worker_ref_access::resume_later_or_inline(const worker_ref& worker_value, std::coroutine_handle<> continuation) noexcept {
    try {
        if (worker_value.defer_completion([continuation] {
            continuation.resume();
        })) {
            return;
        }
    } catch (const std::bad_alloc&) {
        // Fall through to the inline resume a detached worker gets.
    }
    continuation.resume();
}

bool worker_ref::link_shutdown(worker_shutdown_registration& registration, std::weak_ptr<void> owner, const detail::worker_shutdown_operations_type& operations) const {
    if (!dispatcher_) {
        return false;
    }
    return dispatcher_->register_shutdown(registration, std::move(owner), operations);
}

bool worker_timer_registration::schedule(const worker_ref& worker_value, std::chrono::steady_clock::time_point deadline_value, move_only_function<void(worker_timer_status)> completion) & {
    auto* const dispatcher = detail::worker_dispatcher::of(worker_value);
    if (dispatcher == nullptr) {
        throw std::invalid_argument("worker timer requires a valid worker");
    }
    return dispatcher->schedule_timer(*this, deadline_value, std::move(completion));
}

}  // namespace ruvia
