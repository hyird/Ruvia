#include <algorithm>
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/post.hpp>

#include "event_loop/worker_loop_gate.h"
#include "ruvia/detail/process_id.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_wait.h"
#include "worker/worker_dispatcher.h"

namespace ruvia::detail {

std::uint64_t reserve_process_ids(std::uint64_t count) noexcept {
    // Only uniqueness is shared; reserving IDs publishes no owner state.
    static std::atomic<std::uint64_t> next{1};
    auto first = next.load(std::memory_order_relaxed);
    do {
        if (first > (std::numeric_limits<std::uint64_t>::max)() - count) {
            std::terminate();
        }
    } while (!next.compare_exchange_weak(first, first + count, std::memory_order_relaxed));
    return first;
}

namespace {

thread_local const worker_dispatcher* g_current_worker = nullptr;

class io_context_run_guard final {
public:
    explicit io_context_run_guard(asio::io_context& context) noexcept :
        context_(context),
        previous_(current_) {
        // A nested run on the same context shares the outer identity.
        if (!previous_ || &previous_->context_ != &context) {
            current_ = this;
        }
    }

    ~io_context_run_guard() {
        // The original worker may already have retired. A replacement
        // installed by this run must not outlive it if the host stops Asio.
        if (replacement_ && g_current_worker == replacement_) {
            g_current_worker = nullptr;
        }
        current_ = previous_;
    }

    static void adopt_replacement(asio::io_context& context, const worker_dispatcher& worker) noexcept {
        if (!g_current_worker && current_ && &current_->context_ == &context) {
            current_->replacement_ = &worker;
            g_current_worker = &worker;
        }
    }

    io_context_run_guard(const io_context_run_guard&) = delete;
    io_context_run_guard& operator=(const io_context_run_guard&) = delete;

private:
    static inline thread_local io_context_run_guard* current_{nullptr};
    asio::io_context& context_;
    io_context_run_guard* previous_;
    const worker_dispatcher* replacement_{nullptr};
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
    blocking_pool_(pool),
    worker_id_(reserve_process_ids(1)),
    task_queue_(capacity),
    completions_((std::clamp)(capacity.value(), std::size_t{16}, initial_resume_capacity_cap)),
    timers_(io_context, (std::min)(capacity.value(), initial_timer_capacity_cap)) {}

void worker_dispatcher::bind_loop(std::weak_ptr<worker_loop_gate> gate, bool external) noexcept {
    loop_gate_ = std::move(gate);
    if (external) {
        external_runner_.store(true, std::memory_order_release);
        io_context_run_guard::adopt_replacement(io_context_, *this);
    }
}

stop_token wait_shutdown_token(const worker_ref& worker) {
    return worker_dispatcher::of(worker)->wait_stop_.token();
}

bool worker_dispatcher::register_shutdown(worker_shutdown_registration& hook, std::weak_ptr<void> owner, const worker_shutdown_operations_type& operations) {
    return shutdown_hooks_.register_hook(*this, accepting_, hook, std::move(owner), operations);
}

void worker_dispatcher::unlink_shutdown(worker_shutdown_registration& hook) noexcept {
    shutdown_hooks_.unlink(hook);
}

void worker_dispatcher::seal_when_idle() noexcept {
    std::shared_ptr<worker_loop_gate> idle;
    {
        const std::lock_guard lock(mutex_);
        seal_pending_ = true;
        idle = take_idle_loop_locked();
    }
    if (idle) {
        idle->seal_retirement();
    }
}

std::shared_ptr<worker_loop_gate> worker_dispatcher::take_idle_loop_locked() noexcept {
    // The completion wake remains claimed across spliced batches, including
    // local nodes that may not be inspected by a foreign producer.
    if (!seal_pending_ || !task_queue_.idle_locked() || !completions_.idle_locked()) {
        return {};
    }
    seal_pending_ = false;
    return loop_gate_.lock();
}

void worker_dispatcher::run_context(move_only_function<void()> startup_handler, move_only_function<void(std::exception_ptr) noexcept> failure_handler, move_only_function<void() noexcept> shutdown_handler) {
    io_context_run_guard running_context(io_context_);
    current_worker_guard current(*this);
    std::exception_ptr first_failure;
    const auto deliver_failure = [this, &first_failure, &failure_handler](std::exception_ptr failure) {
        // An external context can adopt a replacement before this run returns.
        // Stop the worker whose work guard now keeps the failing context alive.
        const auto worker = worker_ref::current();
        auto* const active = of(worker);
        auto& failed = active && &active->io_context_ == &io_context_ ? *active : *this;
        failed.notify_stopping(failed.begin_stopping(true));
        failed.abandon_queued();
        if (!first_failure) {
            first_failure = std::move(failure);
            if (failure_handler) {
                failure_handler(first_failure);
            }
        } else if (!equivalent_failures(failure, first_failure)) {
            // Only the first failure is delivered; later ones would vanish.
            report_unhandled_failure("additional worker failure", failure);
        }
        failed.timers_.stop();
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
            asio::post(io_context_, [self = shared_from_this()] {
                if (--self->started_tasks_ == 0) {
                    self->task_work_.reset();
                    self->try_finish_retirement(retirement_check::after_completion);
                }
            });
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
            accepting_.store(false, std::memory_order_release);
            context_attached_.store(false, std::memory_order_release);
            task_queue_.begin_abandon_locked();
        }
    }
    auto work = std::move(*retirement_work_);
    retirement_work_.reset();
    if (!detach) {
        return false;
    }
    auto retired = std::move(retired_);
    finish_detaching_context(timer_cancel_delivery::discard);
    if (retired) {
        retired();
    }
    return true;
}

void worker_dispatcher::detach_context() noexcept {
    bool unfinished = false;
    {
        const std::lock_guard lock(mutex_);
        if (!attached_locked()) {
            return;
        }
        // If the host destroys an external context with an outstanding
        // intrusive wake, no handler can return ownership to its caller.
        unfinished = completions_.wakeup_scheduled_locked() || started_tasks_ != 0;
        accepting_.store(false, std::memory_order_release);
        context_attached_.store(false, std::memory_order_release);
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
    finish_detaching_context(timer_cancel_delivery::notify_cancelled);
}

void worker_dispatcher::finish_detaching_context(timer_cancel_delivery timer_delivery) noexcept {
    {
        std::unique_lock lock(mutex_);
        pending_changed_.wait(lock, [this] {
            return defer_count_ == 0;
        });
    }
    shutdown_hooks_.detach_all();

    // Forced shutdown still delivers timer cancellation, but only after
    // closing the endpoint: callbacks cannot restart work on a dying context.
    timers_.stop(timer_delivery);
    external_runner_.store(false, std::memory_order_release);
    abandon_queued();
    std::vector<dispatcher_node> retired_nodes;
    std::vector<std::coroutine_handle<>> retired_resumes;
    {
        const std::lock_guard lock(mutex_);
        retired_nodes = task_queue_.try_reclaim_detached_locked(!attached_locked() && !accepting_locked());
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
    std::unique_lock lock(mutex_);
    if (!attached_locked()) {
        lock.unlock();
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
    if (!accepting_locked()) {
        return false;
    }
    accepting_.store(false, std::memory_order_release);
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
    const auto gate = loop_gate_.lock();
    // Frame-bound waits only enqueue completions. Revoke them outside the
    // dispatcher lock before any shared owner can release its resources.
    wait_stop_.request_stop();
    shutdown_hooks_.notify_all();
    {
        const std::lock_guard lock(mutex_);
        shutdown_notification_thread_ = {};
    }
    // Only the caller that closed admission gets here. Reentrant stops
    // cannot start retirement between the two shutdown notification passes.
    if (gate) {
        gate->begin_retirement();
    }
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
    std::shared_ptr<worker_loop_gate> idle;
    {
        const std::lock_guard lock(mutex_);
        idle = take_idle_loop_locked();
    }
    if (idle) {
        idle->seal_retirement();
    }
}

bool worker_dispatcher::fail_work_item(const std::exception_ptr& failure, bool batch_active, std::size_t abandoned_batch_head) noexcept {
    abandon_after_failure(batch_active, abandoned_batch_head);
    if (!external_runner_.load(std::memory_order_acquire)) {
        return false;
    }
    if (const auto gate = loop_gate_.lock()) {
        gate->route_failure(failure);
    } else {
        report_unhandled_failure("attached worker failure after retirement", failure);
    }
    return true;
}

bool worker_dispatcher::is_current() const noexcept {
    if (g_current_worker != nullptr || !external_runner_.load(std::memory_order_acquire)) {
        return g_current_worker == this;
    }
    const std::lock_guard lock(mutex_);
    return attached_locked() && io_context_.get_executor().running_in_this_thread();
}

bool worker_dispatcher::accepting() const noexcept {
    return accepting_.load(std::memory_order_acquire);
}

worker_id worker_dispatcher::id() const noexcept {
    return context_attached_.load(std::memory_order_acquire) ? worker_id_ : 0;
}

}  // namespace ruvia::detail
