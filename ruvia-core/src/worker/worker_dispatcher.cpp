#include "worker/worker_dispatcher.h"

#include <coroutine>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include <asio/post.hpp>

#include "event_loop/worker_loop_gate.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "task/join_dependency.h"

namespace ruvia::detail {

bool worker_dispatcher::join_depends_on_current_thread() const noexcept {
    return join_dependency<worker_dispatcher>::contains(*this) || join_dependency<pending_wakes>::any([this](pending_wakes pending) noexcept {
        return pending(*this);
    });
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
        asio::post(io_context_, [self = shared_from_this()] {
            self->drain();
        });
    } catch (...) {
        bool notify_pending = false;
        bool removed = false;
        bool stop_orphaned = false;
        bool batch_active = false;
        {
            const std::lock_guard lock(mutex_);
            const bool attached_now = attached_locked();
            if (track_defer && --defer_count_ == 0 && !attached_now) {
                notify_pending = true;
            }
            bool has_orphaned_ready = false;
            task_queue_.rollback_drain_post_locked(rollback_index, removed, has_orphaned_ready);
            // Another producer may have been accepted while this drain was
            // pending; with no drain queued its node would never run. Fail
            // closed, as a failed repost inside drain() does.
            if (has_orphaned_ready && attached_now) {
                stop_orphaned = true;
                batch_active = begin_stopping_locked(true);
            }
        }
        if (removed) {
            release_abandoned_node(rollback_index);
        }
        if (stop_orphaned) {
            abandon_after_failure(batch_active);
            // A foreign producer has no run_context() frame to propagate
            // this terminal failure to the runtime and its group.
            if (const auto gate = loop_gate_.lock()) {
                gate->route_failure(std::current_exception());
            }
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
    if (!attached_locked() || !accepting_locked()) {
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
        if (attached_locked() && task_queue_.publish_locked(index, post_drain)) {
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
    // The pending reservation pins this exclusive slot until destruction
    // returns, including reentrant admission or shutdown from the target.
    const join_dependency reservation(*this);
    function_access::retire_task(task_queue_.node_at(index).task_);
    std::shared_ptr<worker_loop_gate> idle;
    std::vector<dispatcher_node> retired_nodes;
    bool all_pending_released = false;
    {
        const std::lock_guard lock(mutex_);
        all_pending_released = task_queue_.release_abandoned_node_locked(index, !attached_locked() && !accepting_locked(), retired_nodes);
        idle = take_idle_loop_locked();
    }
    if (idle) {
        idle->seal_retirement();
    }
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
    const bool counted = kind != defer_kind::control;
    const bool local = counted && running_on_worker();
    // Off the worker, admission under the mutex orders this defer before
    // detach_context(), which waits for admitted defers before the context
    // may be destroyed. The task's move into the context runs unlocked, since
    // its move constructor may reenter this worker (see post()).
    {
        const std::lock_guard lock(mutex_);
        if (!attached_locked() || (kind == defer_kind::admitted_control && !accepting_locked())) {
            return false;
        }
        if (counted) {
            completions_.begin_callable_completion_locked();
        }
        if (!local) {
            ++defer_count_;
        }
    }
    const join_dependency reservation(*this);
    if (kind == defer_kind::admitted_control && !task_value) {
        std::terminate();
    }
    try {
        post_task();
    } catch (...) {
        if (counted) {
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
    if (--defer_count_ == 0 && !attached_locked()) {
        pending_changed_.notify_all();
    }
}

void worker_dispatcher::finish_callable_completion(bool on_context) noexcept {
    std::shared_ptr<worker_loop_gate> idle;
    bool wake_runner = false;
    {
        const std::lock_guard lock(mutex_);
        if (completions_.finish_callable_completion_locked(on_context, attached_locked(), retirement_requested_)) {
            ++defer_count_;
            wake_runner = true;
        }
        idle = take_idle_loop_locked();
    }
    if (wake_runner) {
        post_completion_wakeup_unlocked(true);
    }
    if (idle) {
        idle->seal_retirement();
    }
    if (on_context && retirement_work_) {
        try_finish_retirement(retirement_check::after_completion);
    }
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
    std::shared_ptr<worker_loop_gate> idle;
    {
        const std::lock_guard lock(mutex_);
        task_queue_.take_drain_batch_locked(max_drain_batch, batch, batch_count, abandon);
        if (batch_count == 0) {
            idle = take_idle_loop_locked();
        }
    }
    if (batch_count == 0) {
        if (idle) {
            idle->seal_retirement();
        }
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
            // A nested context turn can fail while an earlier target runs
            // or retires. Its shutdown cannot reach this spliced suffix.
            if (!task_queue_.abandoning()) {
                node.task_();
            }
        } catch (...) {
            // Close admission before the failed target's destructor can
            // post more work. Keep its slot active through that reentry.
            const bool batch_active = begin_stopping(true);
            function_access::retire_task(node.task_);
            {
                const std::lock_guard lock(mutex_);
                task_queue_.fail_drain_batch_locked(batch, index, batch_count, completed);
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
        task_queue_.finish_drain_batch_locked(batch, batch_count, attached_locked(), accepting_locked(), post_next_drain, abandon, retired_nodes);
        if (post_next_drain) {
            track_defer = track_defer_for_wakeup_locked();
        }
        idle = take_idle_loop_locked();
    }
    if (post_next_drain) {
        post_drain_unlocked(track_defer);
    }
    if (idle) {
        idle->seal_retirement();
    }
    if (abandon) {
        abandon_queued();
        const std::lock_guard lock(mutex_);
        retired_nodes = task_queue_.try_reclaim_detached_locked(!attached_locked() && !accepting_locked());
    }
}

void worker_dispatcher::post_completion_wakeup_unlocked(bool track_defer) noexcept {
    post_wakeup_unlocked(track_defer, [self = shared_from_this()] {
        self->drain_completions();
    }, "worker_dispatcher::post_completion_wakeup");
}

bool worker_dispatcher::enqueue_completion(worker_completion_node& node) noexcept {
    if (node.run_ == nullptr) {
        std::terminate();
    }
    std::unique_lock lock(mutex_);
    if (!attached_locked()) {
        return false;
    }
    publish_completion_locked(node, lock);
    return true;
}

void worker_dispatcher::publish_completion_locked(worker_completion_node& node, std::unique_lock<std::mutex>& lock) noexcept {
    if (completions_.enqueue_node_locked(node)) {
        const bool track_defer = track_defer_for_wakeup_locked();
        lock.unlock();
        post_completion_wakeup_unlocked(track_defer);
    }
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
    // The worker can be waiting for this very continuation. A foreign
    // allocator must not join it while growing or retiring the resume ring.
    std::optional<join_dependency<worker_dispatcher>> growth;
    std::vector<std::coroutine_handle<>> candidate;
    {
        std::unique_lock lock(mutex_);
        for (;;) {
            if (!attached_locked()) {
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
            if (!growth && !running_on_worker()) {
                growth.emplace(*this);
            }
            try {
                candidate.resize(next_capacity);
            } catch (const std::bad_alloc&) {
                return false;
            } catch (const std::length_error&) {
                return false;
            }
            lock.lock();
            if (!attached_locked()) {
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
    bool batch_active = false;
    std::shared_ptr<worker_loop_gate> idle;
    std::vector<std::coroutine_handle<>> retired_resumes;
    {
        const std::lock_guard lock(mutex_);
        batch_active = failure && begin_stopping_locked(true);
        post_next = completions_.return_unconsumed_locked(batch, resume_index, next_prefer_resume, attached_locked(), retired_resumes);
        if (post_next) {
            track_defer = track_defer_for_wakeup_locked();
        } else {
            idle = take_idle_loop_locked();
        }
    }
    if (post_next) {
        post_completion_wakeup_unlocked(track_defer);
    }
    if (idle) {
        idle->seal_retirement();
    }
    const bool rethrow = failure && !fail_work_item(failure, batch_active);
    if (retirement_work_) {
        try_finish_retirement(retirement_check::after_completion);
    }
    if (rethrow) {
        std::rethrow_exception(failure);
    }
}

}  // namespace ruvia::detail
