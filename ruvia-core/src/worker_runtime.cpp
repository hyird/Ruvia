#include "ruvia/worker_runtime.h"

#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <asio/config.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>

#include "event_loop_state.h"
#include "join_dependency.h"
#include "runtime_thread.h"
#include "ruvia/event_loop.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "worker_dispatcher.h"

namespace ruvia {

namespace {

class runtime_lifecycle final {
public:
    [[nodiscard]] bool start() noexcept {
        auto expected = worker_runtime_state::ready;
        return state_.compare_exchange_strong(expected, worker_runtime_state::running, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    [[nodiscard]] bool request_stop() noexcept {
        auto observed_value = state_.load(std::memory_order_acquire);
        while (observed_value == worker_runtime_state::ready || observed_value == worker_runtime_state::running) {
            if (state_.compare_exchange_weak(observed_value, worker_runtime_state::stopping, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    void complete_stop() noexcept {
        auto expected = worker_runtime_state::stopping;
        (void)state_.compare_exchange_strong(expected, worker_runtime_state::stopped, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    [[nodiscard]] worker_runtime_state state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }

private:
    std::atomic<worker_runtime_state> state_{worker_runtime_state::ready};
};

// The first failure of a runtime owner, kept until the owner rethrows it or
// hands it to the unhandled-failure diagnostic. Later failures lose. The owner
// guards it with its own lifecycle lock so recording and waking its waiters
// stay one critical section.
class first_failure final {
public:
    // Returns true for the winning failure. `observed` records that a consumer
    // (such as a failure hook) already owns it.
    [[nodiscard]] bool record(std::exception_ptr failure, bool observed) noexcept {
        if (failure == nullptr || first_ != nullptr) {
            return false;
        }
        first_ = std::move(failure);
        observed_ = observed;
        return true;
    }

    [[nodiscard]] const std::exception_ptr& first() const noexcept {
        return first_;
    }

    [[nodiscard]] bool failed() const noexcept {
        return first_ != nullptr;
    }

    // Returns the first failure, if any, for the caller to rethrow.
    [[nodiscard]] std::exception_ptr observe() noexcept {
        observed_ = true;
        return first_;
    }

    // Releases a first failure nobody observed; the caller must rethrow or
    // report it. A later failure may then become the next first one.
    [[nodiscard]] std::exception_ptr take_unobserved() noexcept {
        if (observed_) {
            return {};
        }
        return std::exchange(first_, nullptr);
    }

private:
    std::exception_ptr first_;
    bool observed_{false};
};
}  // namespace
class worker_runtime::impl_type final {
public:
    enum class phase_type : std::uint8_t { pending,
        reached,
        aborted };

    explicit impl_type(worker_runtime_options options) :
        io_context_(asio::config_from_concurrency_hint(options.io_policy_ == worker_io_policy::single_owner ? ASIO_CONCURRENCY_HINT_UNSAFE_IO : ASIO_CONCURRENCY_HINT_DEFAULT)),
        dispatcher_(std::make_shared<detail::worker_dispatcher>(io_context_, options.queue_capacity_, options.blocking_pool_)),
        worker_(detail::worker_dispatcher::make_ref(dispatcher_)),
        stop_(*dispatcher_) {
        stop_.configure({
            .stop_admission_ =
                [this] {
            begin_stop_admission();
        },
            // The hook's target may reenter finalize() while it moves or dies.
            .finalize_ = [this] {
            auto hook = std::move(hooks_.finalize_);
            if (hook) {
                hook();
            }
        },
        });
    }

    ~impl_type() {
        dispatcher_->detach_context();
    }

    // Returns true for the winning failure.
    [[nodiscard]] bool record_failure(std::exception_ptr failure, bool observed) noexcept {
        {
            const std::lock_guard lock(mutex_);
            if (group_ != nullptr && group_->failure_admission_closed_.load(std::memory_order_acquire)) {
                return false;
            }
            if (!failure_.record(failure, observed)) {
                return false;
            }
        }
        // Publish the cause before stopping another member wakes a group phase
        // waiter. The user's failure hook remains a separate notification.
        notify_group(std::move(failure));
        phase_changed_.notify_all();
        return true;
    }

    void bind_group(worker_group& group, worker_runtime& member) {
        const std::lock_guard lock(mutex_);
        if (group_ != nullptr || group_notifications_ != 0 || failure_.failed() || lifecycle_.state() != worker_runtime_state::ready) {
            throw std::logic_error("worker group member must be cold and belong to one group");
        }
        group_ = &group;
        group_member_ = &member;
    }

    void unbind_group(worker_group& group) noexcept {
        std::unique_lock lock(mutex_);
        if (group_ != &group) {
            std::terminate();
        }
        group_ = nullptr;
        group_member_ = nullptr;
        condition_.wait(lock, [this] {
            return group_notifications_ == 0;
        });
    }

    void notify_group(std::exception_ptr failure = {}) noexcept {
        worker_group* group = nullptr;
        worker_runtime* member = nullptr;
        {
            const std::lock_guard lock(mutex_);
            group = group_;
            if (group == nullptr) {
                return;
            }
            member = group_member_;
            ++group_notifications_;
        }
        // Group stop may reenter this runtime or notify other members. Keep no
        // runtime lock across it, and retire the observation before user hooks.
        if (failure) {
            group->member_failed(*member, std::move(failure));
        } else {
            group->member_stopping();
        }
        const std::lock_guard lock(mutex_);
        --group_notifications_;
        condition_.notify_all();
    }

    bool fail(std::exception_ptr failure) noexcept {
        const bool first = record_failure(failure, static_cast<bool>(hooks_.failure_));
        if (failure != nullptr) {
            request_stop();
        }
        if (first && hooks_.failure_) {
            try {
                hooks_.failure_(std::move(failure));
            } catch (...) {
                std::terminate();
            }
        }
        return first;
    }

    [[nodiscard]] std::exception_ptr unobserved_failure() noexcept {
        const std::lock_guard lock(mutex_);
        return failure_.take_unobserved();
    }

    void configure(worker_runtime_hooks hooks) {
        {
            const std::lock_guard lock(mutex_);
            if (configured_ || lifecycle_.state() != worker_runtime_state::ready) {
                throw std::logic_error("worker runtime hooks must be configured once before launch");
            }
            configured_ = true;
        }
        // Configuration precedes publication and launch. The reservation
        // rejects reentry; callable moves run without the runtime mutex.
        hooks_ = std::move(hooks);
    }

    // Owner thread, once, from the stop chain. A runtime with a loop first
    // drains the loop's retirement gate, which then resumes here through
    // finish_loop_stop_admission().
    void begin_stop_admission() {
        std::shared_ptr<detail::event_loop_state> loop;
        {
            const std::lock_guard lock(mutex_);
            loop = loop_;
            stop_admission_delegated_ = loop != nullptr;
        }
        if (loop) {
            loop->complete_stop_admission();
            return;
        }
        run_stop_admission();
    }

    void finish_loop_stop_admission() noexcept {
        {
            const std::lock_guard lock(mutex_);
            if (!std::exchange(stop_admission_delegated_, false)) {
                return;
            }
        }
        run_stop_admission();
    }

    void run_stop_admission() noexcept {
        try {
            if (hooks_.stop_admission_) {
                hooks_.stop_admission_();
            } else {
                finalize();
            }
        } catch (...) {
            std::terminate();
        }
    }

    [[nodiscard]] std::shared_ptr<detail::event_loop_state> loop(worker_runtime& owner) {
        {
            const std::lock_guard lock(mutex_);
            if (loop_) {
                return loop_;
            }
        }
        auto created = std::make_shared<detail::event_loop_state>(owner);
        created->failure_sink_ = [&owner](std::exception_ptr failure) noexcept {
            (void)owner.fail(std::move(failure));
        };
        {
            const std::lock_guard lock(mutex_);
            if (loop_) {
                return loop_;
            }
            loop_ = created;
        }
        // A worker that already stops never notifies the loop; retire its
        // admission directly.
        if (!worker_.register_shutdown(created, &detail::event_loop_state::shutdown_registration_)) {
            created->stop();
        }
        return created;
    }

    [[nodiscard]] bool start() {
        std::unique_lock lock(mutex_);
        if (start_called_) {
            throw std::logic_error("worker runtime can only be started once");
        }
        start_called_ = true;
        if (!lifecycle_.start()) {
            return false;
        }
        try {
            thread_ = detail::runtime_thread(run_on_thread<true>, this);
        } catch (...) {
            const auto failure = std::current_exception();
            lock.unlock();
            (void)record_failure(failure, true);
            request_stop();
            std::rethrow_exception(failure);
        }
        return true;
    }

    void mark_ready() noexcept {
        {
            const std::lock_guard lock(mutex_);
            if (ready_ != phase_type::pending || lifecycle_.state() != worker_runtime_state::running) {
                return;
            }
            ready_ = phase_type::reached;
        }
        phase_changed_.notify_all();
    }

    [[nodiscard]] bool wait_for(const phase_type& phase) {
        std::unique_lock lock(mutex_);
        if (lifecycle_.state() == worker_runtime_state::ready) {
            throw std::logic_error("worker runtime has not been launched");
        }
        const auto resolved = [&] {
            return phase != phase_type::pending || failure_.failed();
        };
        if (!resolved()) {
            if (worker_.is_current()) {
                lock.unlock();
                throw std::logic_error("cannot wait for a pending worker runtime phase from its owner");
            }
            phase_changed_.wait(lock, resolved);
        }
        if (const auto failure = failure_.observe()) {
            lock.unlock();
            std::rethrow_exception(failure);
        }
        return phase == phase_type::reached;
    }

    void request_serve() {
        {
            const std::lock_guard lock(mutex_);
            if (ready_ == phase_type::pending) {
                throw std::logic_error("worker runtime must be ready before it serves");
            }
            if (ready_ != phase_type::reached || serve_requested_) {
                return;
            }
            serve_requested_ = true;
        }
        // A refused control means stopping already aborted the serving phase.
        (void)post_control([this] {
            apply_serve();
        });
    }

    void apply_serve() noexcept {
        if (lifecycle_.state() != worker_runtime_state::running) {
            return;
        }
        try {
            if (hooks_.serve_) {
                hooks_.serve_();
            }
        } catch (...) {
            (void)fail(std::current_exception());
            return;
        }
        {
            const std::lock_guard lock(mutex_);
            if (serving_ != phase_type::pending || lifecycle_.state() != worker_runtime_state::running) {
                return;
            }
            serving_ = phase_type::reached;
        }
        phase_changed_.notify_all();
    }

    void abort_pending_phases_locked() noexcept {
        if (ready_ == phase_type::pending) {
            ready_ = phase_type::aborted;
        }
        if (serving_ == phase_type::pending) {
            serving_ = phase_type::aborted;
        }
    }

    void request_stop() noexcept {
        bool dispatch = false;
        {
            const std::lock_guard lock(mutex_);
            dispatch = lifecycle_.request_stop();
            if (dispatch) {
                // Stop notifications can query the barriers synchronously,
                // even when another caller closes the dispatcher first.
                abort_pending_phases_locked();
                stop_dispatching_ = true;
                stop_dispatch_thread_ = std::this_thread::get_id();
            }
        }
        if (dispatch) {
            phase_changed_.notify_all();
            // Publish independent stop before shutdown listeners can reenter
            // group stop. Its self-stop recursion closes admission through the
            // same nonwaiting path as every other repeat caller.
            notify_group();
        }
        // Losing the lifecycle transition does not imply its winner has
        // closed admission yet: it may still be notifying a group.
        // Every caller establishes the closed gate.
        dispatcher_->close();
        if (!dispatch) {
            return;
        }
        stop_.request_stop();
#if defined(_WIN32)
        thread_join_operation* waiters;
#endif
        {
            const std::lock_guard lock(mutex_);
            stop_dispatching_ = false;
            stop_dispatch_thread_ = {};
#if defined(_WIN32)
            waiters = std::exchange(thread_waiters_, nullptr);
#endif
        }
        condition_.notify_all();
#if defined(_WIN32)
        while (waiters) {
            auto* current = waiters;
            waiters = current->next_;
            current->next_ = nullptr;
            auto caller = current->caller_;
            const auto continuation = std::exchange(current->continuation_, {});
            caller.defer_resume(continuation);
        }
#endif
    }

    [[nodiscard]] bool post_control(move_only_function<void()> control) noexcept {
        if (lifecycle_.state() != worker_runtime_state::running) {
            return false;
        }
        return stop_.post_control(std::move(control));
    }

    void finalize() noexcept {
        request_stop();
        stop_.finalize();
    }

    void run(bool launch_startup) noexcept {
        try {
            dispatcher_->run_context([this, launch_startup] {
                if (launch_startup && hooks_.startup_) {
                    hooks_.startup_();
                }
            }, [this](std::exception_ptr failure) noexcept {
                (void)fail(std::move(failure));
            }, [this] {
                if (hooks_.shutdown_) {
                    hooks_.shutdown_();
                }
            });
        } catch (...) {
            (void)record_failure(std::current_exception(), false);
        }
        // Detach before the context or domain owners can disappear. Unfinished
        // post factories own their stable endpoint, not this execution context.
        dispatcher_->detach_context();
        {
            const std::lock_guard lock(mutex_);
            (void)lifecycle_.request_stop();
            abort_pending_phases_locked();
        }
        phase_changed_.notify_all();
        lifecycle_.complete_stop();
    }

    template <bool launch_startup>
    static void* run_on_thread(void* state) noexcept {
        static_cast<impl_type*>(state)->run(launch_startup);
        return nullptr;
    }

#if defined(_WIN32)
    std::uintptr_t prepare_thread_join() {
        if (worker_.is_current()) {
            throw std::logic_error("cannot join a worker runtime from its owner");
        }
        request_stop();
        const std::lock_guard lock(mutex_);
        if (joining_ || stop_dispatching_) {
            throw std::logic_error("cannot prepare a worker thread wait while joining or dispatching its stop hooks");
        }
        if (joined_) {
            return 0;
        }
        if (!thread_.joinable()) {
            thread_ = detail::runtime_thread(run_on_thread<false>, this);
        }
        HANDLE duplicate{};
        if (!::DuplicateHandle(::GetCurrentProcess(), thread_.native_handle(), ::GetCurrentProcess(), &duplicate, SYNCHRONIZE, FALSE, 0)) {
            const auto error = ::GetLastError();
            if (!std::in_range<int>(error)) {
                throw std::runtime_error("worker thread handle duplication returned an out-of-range system error");
            }
            throw std::system_error(static_cast<int>(error), std::system_category(), "failed to duplicate worker thread wait handle");
        }
        return reinterpret_cast<std::uintptr_t>(duplicate);
    }
#endif

    void join() {
        if (worker_.is_current()) {
            throw std::logic_error("cannot join a worker runtime from its owner");
        }
        if (dispatcher_->notifying_shutdown_on_current_thread()) {
            throw std::logic_error("cannot join a worker runtime while notifying its shutdown observers");
        }
        if (detail::join_dependency<detail::worker_dispatcher>::contains(*dispatcher_)) {
            throw std::logic_error("cannot join a worker runtime while posting to it");
        }
        request_stop();
        detail::runtime_thread joining_thread;
        bool drain_unstarted = false;
        {
            std::unique_lock lock(mutex_);
            if (stop_dispatching_ && stop_dispatch_thread_ == std::this_thread::get_id()) {
                throw std::logic_error("cannot join a worker runtime while dispatching its stop hooks");
            }
            // Wait for an external stop dispatch before establishing an owner
            // and draining its work, even when our stop lost its transition.
            condition_.wait(lock, [this] {
                return !joining_ && !stop_dispatching_;
            });
            if (joined_) {
                return;
            }
            joining_ = true;
            if (thread_.joinable()) {
                joining_thread = std::move(thread_);
            } else {
                drain_unstarted = true;
            }
        }
        struct joining_guard final {
            explicit joining_guard(impl_type& owner, detail::runtime_thread& thread) noexcept :
                owner_(owner),
                thread_(thread) {}
            joining_guard(const joining_guard&) = delete;
            joining_guard& operator=(const joining_guard&) = delete;
            ~joining_guard() {
                if (!active_) {
                    return;
                }
                {
                    const std::lock_guard lock(owner_.mutex_);
                    if (thread_.joinable() && !owner_.thread_.joinable()) {
                        owner_.thread_ = std::move(thread_);
                    }
                    owner_.joining_ = false;
                }
                owner_.condition_.notify_all();
            }
            impl_type& owner_;
            detail::runtime_thread& thread_;
            bool active_{true};
        } guard{*this, joining_thread};
        if (drain_unstarted) {
            try {
                joining_thread = detail::runtime_thread(run_on_thread<false>, this);
            } catch (...) {
                // Thread creation failure does not waive accepted work or
                // owner-affine cleanup. Establish owner identity synchronously.
                (void)record_failure(std::current_exception(), false);
                run(false);
            }
        }
        if (joining_thread.joinable()) {
            joining_thread.join();
        }
        {
            const std::lock_guard lock(mutex_);
            joining_ = false;
            joined_ = true;
            guard.active_ = false;
        }
        condition_.notify_all();
    }

    asio::io_context io_context_;
    std::shared_ptr<detail::worker_dispatcher> dispatcher_;
    worker_ref worker_;
    detail::worker_stop_chain stop_;
    runtime_lifecycle lifecycle_;
    worker_runtime_hooks hooks_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::condition_variable phase_changed_;
    detail::runtime_thread thread_;
    first_failure failure_;
    phase_type ready_{phase_type::pending};
    phase_type serving_{phase_type::pending};
    bool serve_requested_{};
    bool configured_{};
    bool start_called_{};
    bool stop_dispatching_{};
    std::thread::id stop_dispatch_thread_{};
#if defined(_WIN32)
    thread_join_operation* thread_waiters_{};
#endif
    bool joining_{};
    bool joined_{};
    worker_group* group_{nullptr};
    worker_runtime* group_member_{nullptr};
    std::size_t group_notifications_{0};
    std::shared_ptr<detail::event_loop_state> loop_;
    bool stop_admission_delegated_{false};
};

worker_runtime::worker_runtime(worker_runtime_options options) :
    impl_(std::make_unique<impl_type>(options)) {}

worker_runtime::~worker_runtime() {
    impl_->request_stop();
    try {
        impl_->join();
    } catch (...) {
        // An owner cannot safely detach a running thread to recover self-join.
        std::terminate();
    }
    if (const auto failure = impl_->unobserved_failure()) {
        report_unhandled_failure("worker runtime", failure);
    }
}

void worker_runtime::configure(worker_runtime_hooks hooks) {
    impl_->configure(std::move(hooks));
}

void worker_runtime::bind_group(worker_group& group) {
    impl_->bind_group(group, *this);
}

void worker_runtime::unbind_group(worker_group& group) noexcept {
    impl_->unbind_group(group);
}

bool worker_runtime::start() {
    return impl_->start();
}

void worker_runtime::mark_ready() noexcept {
    impl_->mark_ready();
}

bool worker_runtime::wait_until_ready() {
    return impl_->wait_for(impl_->ready_);
}

void worker_runtime::request_serve() {
    impl_->request_serve();
}

bool worker_runtime::wait_until_serving() {
    return impl_->wait_for(impl_->serving_);
}

void worker_runtime::request_stop() noexcept {
    impl_->request_stop();
}

bool worker_runtime::fail(std::exception_ptr failure) noexcept {
    return impl_->fail(std::move(failure));
}

bool worker_runtime::post_control(move_only_function<void()> control) noexcept {
    return impl_->post_control(std::move(control));
}

void worker_runtime::finalize() noexcept {
    impl_->finalize();
}

void worker_runtime::join() {
    impl_->join();
}
#if defined(_WIN32)
worker_runtime::thread_join_operation::thread_join_operation(worker_runtime& owner, worker_ref caller) noexcept :
    owner_(&owner),
    caller_(std::move(caller)) {}

worker_runtime::thread_join_operation::~thread_join_operation() {
    if (suspended_) {
        std::terminate();
    }
}

bool worker_runtime::thread_join_operation::await_ready() {
    if (started_) {
        throw std::logic_error("worker thread join preparation cannot be awaited twice");
    }
    if (!caller_.is_current()) {
        throw std::logic_error("worker thread join preparation must run on its caller worker");
    }
    if (owner_->worker().is_current()) {
        throw std::logic_error("cannot join a worker runtime from its owner");
    }
    owner_->request_stop();
    const std::lock_guard lock(owner_->impl_->mutex_);
    if (owner_->impl_->joining_ || (owner_->impl_->stop_dispatching_ && owner_->impl_->stop_dispatch_thread_ == std::this_thread::get_id())) {
        throw std::logic_error("cannot prepare a worker thread wait during join or its own stop dispatch");
    }
    started_ = true;
    return !owner_->impl_->stop_dispatching_;
}

bool worker_runtime::thread_join_operation::await_suspend(std::coroutine_handle<> continuation) noexcept {
    const std::lock_guard lock(owner_->impl_->mutex_);
    if (!owner_->impl_->stop_dispatching_) {
        return false;
    }
    suspended_ = true;
    continuation_ = continuation;
    next_ = owner_->impl_->thread_waiters_;
    owner_->impl_->thread_waiters_ = this;
    return true;
}

std::uintptr_t worker_runtime::thread_join_operation::await_resume() {
    suspended_ = false;
    return owner_->impl_->prepare_thread_join();
}

worker_runtime::thread_join_operation worker_runtime::prepare_thread_join(worker_ref caller) & noexcept {
    return thread_join_operation(*this, std::move(caller));
}
#endif

std::exception_ptr worker_runtime::observe_failure() noexcept {
    const std::lock_guard lock(impl_->mutex_);
    return impl_->failure_.observe();
}

std::exception_ptr worker_runtime::recorded_failure() const noexcept {
    const std::lock_guard lock(impl_->mutex_);
    return impl_->failure_.first();
}

worker_runtime_state worker_runtime::state() const noexcept {
    return impl_->lifecycle_.state();
}

asio::io_context& asio_context(worker_runtime& runtime) noexcept {
    return runtime.impl_->io_context_;
}

const worker_ref& worker_runtime::worker() const& noexcept {
    return impl_->worker_;
}

event_loop worker_runtime::loop() & {
    return event_loop(impl_->loop(*this));
}

void worker_runtime::finish_loop_stop_admission() noexcept {
    impl_->finish_loop_stop_admission();
}

detail::worker_dispatcher& worker_runtime::dispatcher() & noexcept {
    return *impl_->dispatcher_;
}

}  // namespace ruvia

namespace ruvia::detail {

worker_stop_chain::worker_stop_chain(worker_dispatcher& dispatcher) :
    dispatcher_(dispatcher),
    work_(asio::make_work_guard(dispatcher.io_context())) {}

void worker_stop_chain::configure(hooks_type hooks) noexcept {
    hooks_ = std::move(hooks);
}

void worker_stop_chain::request_stop() noexcept {
    {
        const std::lock_guard lock(mutex_);
        if (stop_requested_) {
            return;
        }
        stop_requested_ = true;
    }
    dispatcher_.close();
    try {
        // close() can lose the race to a dispatcher failure that is still
        // notifying listeners. Keep the work guard until all of them have
        // published their cleanup.
        dispatcher_.when_shutdown_notifications_complete([this] {
            {
                const std::lock_guard lock(mutex_);
                ++control_posts_;
            }
            post_stop_control();
        });
    } catch (...) {
        std::terminate();
    }
}

void worker_stop_chain::finalize() noexcept {
    request_stop();
    {
        const std::lock_guard lock(mutex_);
        if (finalization_requested_) {
            return;
        }
        finalization_requested_ = true;
        // A stop control that has not yet run consumes this request itself.
        if (!stop_control_ran_ || work_released_) {
            return;
        }
        ++control_posts_;
    }
    post_stop_control();
}

bool worker_stop_chain::post_control(move_only_function<void()> control) noexcept {
    {
        const std::lock_guard lock(mutex_);
        if (work_released_) {
            return false;
        }
        ++control_posts_;
    }
    post_counted_control(std::move(control));
    return true;
}

void worker_stop_chain::post_counted_control(move_only_function<void()>&& control) noexcept {
    // Both guard releases wait for the count, so the context keeps running
    // until the control is queued.
    const join_dependency reservation(dispatcher_);
    dispatcher_.defer_or_terminate(std::move(control));
    // Notified under the mutex: a released guard lets finalize_ destroy the
    // chain as soon as the waiter reacquires it.
    const std::lock_guard lock(mutex_);
    if (--control_posts_ == 0 && work_released_) {
        control_posts_drained_.notify_all();
    }
}

void worker_stop_chain::abandon() noexcept {
    std::optional<work_guard_type> work;
    {
        std::unique_lock lock(mutex_);
        stop_requested_ = true;
        if (!work_released_) {
            release_work_locked(lock, work);
        }
    }
    dispatcher_.stop_timers();
}

void worker_stop_chain::release_work_locked(std::unique_lock<std::mutex>& lock, std::optional<work_guard_type>& work) noexcept {
    work_released_ = true;
    control_posts_drained_.wait(lock, [this] {
        return control_posts_ == 0;
    });
    work.emplace(std::move(work_));
}

void worker_stop_chain::post_stop_control() noexcept {
    post_counted_control([this] {
        apply_stop();
    });
}

void worker_stop_chain::apply_stop() noexcept {
    if (!stop_applied_) {
        stop_applied_ = true;
        try {
            if (hooks_.stop_admission_) {
                hooks_.stop_admission_();
            } else {
                finalize();
            }
        } catch (...) {
            std::terminate();
        }
        dispatcher_.stop_timers();
    }
    // Declared before the hook so the work guard is released after it.
    std::optional<work_guard_type> work;
    move_only_function<void()> finalize_hook;
    {
        std::unique_lock lock(mutex_);
        stop_control_ran_ = true;
        if (!finalization_requested_ || work_released_) {
            return;
        }
        release_work_locked(lock, work);
    }
    // Only this finalizer owns the hook after work_released_ is published.
    // Its target's move/destructor may reenter finalize(), so move it unlocked.
    finalize_hook = std::move(hooks_.finalize_);
    try {
        if (finalize_hook) {
            finalize_hook();
        }
    } catch (...) {
        std::terminate();
    }
}

}  // namespace ruvia::detail
