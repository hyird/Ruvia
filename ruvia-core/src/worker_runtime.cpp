#include "ruvia/worker_runtime.h"

#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include <asio/config.hpp>
#include <asio/io_context.hpp>

#include "event_loop_state.h"
#include "join_dependency.h"
#include "runtime_thread.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "worker_capacity.h"
#include "worker_dispatcher.h"
#include "worker_stop_chain.h"

namespace ruvia {

namespace {

[[nodiscard]] int concurrency_hint(worker_io_policy policy) {
    switch (policy) {
        case worker_io_policy::single_owner:
            return ASIO_CONCURRENCY_HINT_UNSAFE_IO;
        case worker_io_policy::synchronized:
            return ASIO_CONCURRENCY_HINT_DEFAULT;
    }
    throw std::invalid_argument("invalid worker I/O policy");
}

}  // namespace

class worker_runtime::impl_type final : public std::enable_shared_from_this<worker_runtime::impl_type> {
public:
    // Monotonic startup progress. Leaving running aborts only unreached phases.
    enum class phase_type : std::uint8_t {
        pending,
        ready,
        serve_requested,
        serving,
    };

    enum class failure_delivery : std::uint8_t {
        unobserved,
        rethrown,
        notify_hook,
    };

    struct async_join_awaiter;

    // Configuration, single-launch guard, and monotonic startup/serve phase
    // barrier. Guarded by `mutex_`.
    struct startup_state final {
        std::condition_variable phase_changed_;
        phase_type phase_{phase_type::pending};
        bool configured_{false};
        bool start_called_{false};
    };

    // First-failure capture, observation tracking, and in-flight failure-hook
    // barrier. Guarded by `mutex_`.
    struct failure_state final {
        std::exception_ptr error_;
        bool observed_{false};
        bool hook_claimed_{false};
        bool hook_running_{false};
        std::thread::id hook_thread_{};
        bool owner_retired_{false};

        [[nodiscard]] bool hook_settled_on_current_thread() const noexcept {
            return !hook_running_ || hook_thread_ == std::this_thread::get_id();
        }
    };

    // Stop-dispatch reentry guard and loop stop-admission handoff.
    // Guarded by `mutex_`.
    struct stop_coordination final {
        bool dispatching_{false};
        std::thread::id dispatch_thread_{};
        std::shared_ptr<detail::event_loop_state> loop_;
        bool admission_delegated_{false};

        [[nodiscard]] bool dispatching_on_current_thread() const noexcept {
            return dispatching_ && dispatch_thread_ == std::this_thread::get_id();
        }
    };

    // Worker thread handle, synchronous join barrier, and single-joiner
    // asynchronous join waiter list. Guarded by `mutex_`.
    struct join_coordination final {
        detail::runtime_thread thread_;
        bool joining_{false};
        bool joined_{false};
        async_join_awaiter* async_waiters_{nullptr};
        bool async_running_{false};
        std::exception_ptr async_failure_;
    };

    // Optional membership in one worker_group plus in-flight notification count.
    // Guarded by `mutex_`.
    struct group_binding final {
        worker_group* group_{nullptr};
        worker_runtime* member_{nullptr};
        std::size_t active_notifications_{0};
    };

    impl_type(detail::worker_queue_capacity capacity, worker_io_policy policy, blocking_pool* pool) :
        io_context_(asio::config_from_concurrency_hint(concurrency_hint(policy))),
        dispatcher_(std::make_shared<detail::worker_dispatcher>(io_context_, capacity, pool)),
        worker_(detail::worker_dispatcher::make_ref(dispatcher_)),
        stop_(*dispatcher_) {
        stop_.configure({
            .stop_admission_ =
                [this]() noexcept {
            begin_stop_admission();
        },
            // The hook's target may reenter finalize() while it moves or dies.
            .finalize_ = [this]() noexcept {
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
    [[nodiscard]] bool record_failure(std::exception_ptr failure, failure_delivery delivery, bool* owner_retired = nullptr) noexcept {
        {
            const std::lock_guard lock(mutex_);
            if (failure_.owner_retired_) {
                if (owner_retired != nullptr) {
                    *owner_retired = true;
                }
                return false;
            }
            if (failure_.error_ || (group_.group_ != nullptr && group_.group_->failure_admission_closed())) {
                return false;
            }
            // Only the winner reads the hook; it can then move the target unlocked.
            failure_.hook_claimed_ = delivery == failure_delivery::notify_hook;
            failure_.observed_ = delivery == failure_delivery::rethrown || (failure_.hook_claimed_ && hooks_.failure_);
            failure_.error_ = failure;
            if (failure_.hook_claimed_) {
                failure_.hook_running_ = true;
                failure_.hook_thread_ = std::this_thread::get_id();
            }
        }
        // Publish the cause before stopping another member wakes a group phase
        // waiter. The user's failure hook remains a separate notification.
        notify_group(std::move(failure));
        startup_.phase_changed_.notify_all();
        return true;
    }

    void bind_group(worker_group& group, worker_runtime& member) {
        const std::lock_guard lock(mutex_);
        if (group_.group_ != nullptr || group_.active_notifications_ != 0 || failure_.error_ || state_locked() != worker_runtime_state::ready) {
            throw std::logic_error("worker group member must be cold and belong to one group");
        }
        group_.group_ = &group;
        group_.member_ = &member;
    }

    void unbind_group(worker_group& group) noexcept {
        std::unique_lock lock(mutex_);
        if (group_.group_ != &group) {
            std::terminate();
        }
        group_.group_ = nullptr;
        group_.member_ = nullptr;
        condition_.wait(lock, [this] {
            return group_.active_notifications_ == 0;
        });
    }

    void notify_group(std::exception_ptr failure = {}) noexcept {
        worker_group* group = nullptr;
        worker_runtime* member = nullptr;
        {
            const std::lock_guard lock(mutex_);
            group = group_.group_;
            if (group == nullptr) {
                return;
            }
            member = group_.member_;
            ++group_.active_notifications_;
        }
        // Group stop may reenter this runtime or notify other members. Keep no
        // runtime lock across it, and retire the observation before user hooks.
        if (failure) {
            group->member_failed(*member, std::move(failure));
        } else {
            group->member_stopping();
        }
        const std::lock_guard lock(mutex_);
        --group_.active_notifications_;
        condition_.notify_all();
    }

    bool fail(std::exception_ptr failure) noexcept {
        if (!failure) {
            return false;
        }
        const auto self = shared_from_this();
        bool retired = false;
        const bool first = record_failure(failure, failure_delivery::notify_hook, &retired);
        if (retired) {
            report_unhandled_failure("worker runtime", std::move(failure));
            return false;
        }
        struct failure_hook_guard final {
            explicit failure_hook_guard(impl_type& owner, bool active) noexcept :
                owner_(owner),
                active_(active) {}
            failure_hook_guard(const failure_hook_guard&) = delete;
            failure_hook_guard& operator=(const failure_hook_guard&) = delete;
            ~failure_hook_guard() {
                if (!active_) {
                    return;
                }
                {
                    const std::lock_guard lock(owner_.mutex_);
                    owner_.failure_.hook_running_ = false;
                    owner_.failure_.hook_thread_ = {};
                }
                owner_.condition_.notify_all();
            }
            impl_type& owner_;
            bool active_;
        } hook_guard(*this, first);
        request_stop();
        if (first) {
            // The reporting thread can destroy the runtime from inside the hook.
            if (auto hook = std::move(hooks_.failure_)) {
                hook(std::move(failure));
            }
        }
        return first;
    }

    [[nodiscard]] std::exception_ptr retire_owner() noexcept {
        std::shared_ptr<detail::event_loop_state> retired_loop;
        std::exception_ptr unobserved_failure;
        bool retire_failure_hook = false;
        {
            std::unique_lock lock(mutex_);
            failure_.owner_retired_ = true;
            condition_.wait(lock, [this] {
                return failure_.hook_settled_on_current_thread();
            });
            retired_loop = std::move(stop_coord_.loop_);
            retire_failure_hook = !failure_.hook_claimed_;
            unobserved_failure = failure_.observed_ ? nullptr : std::exchange(failure_.error_, nullptr);
        }
        hooks_.startup_ = nullptr;
        hooks_.serve_ = nullptr;
        hooks_.stop_admission_ = nullptr;
        hooks_.finalize_ = nullptr;
        hooks_.shutdown_ = nullptr;
        if (retire_failure_hook) {
            hooks_.failure_ = nullptr;
        }
        retired_loop.reset();
        return unobserved_failure;
    }

    [[nodiscard]] worker_runtime_state state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }

    [[nodiscard]] worker_runtime_state state_locked() const noexcept {
        return state_.load(std::memory_order_relaxed);
    }

    void configure(worker_runtime_hooks hooks) {
        {
            const std::lock_guard lock(mutex_);
            if (startup_.configured_ || state_locked() != worker_runtime_state::ready) {
                throw std::logic_error("worker runtime hooks must be configured once before launch");
            }
            startup_.configured_ = true;
        }
        // Configuration precedes publication and launch. The reservation
        // rejects reentry; callable moves run without the runtime mutex.
        hooks_ = std::move(hooks);
    }

    // Owner thread, once, from the stop chain. A runtime with a loop first
    // drains the loop's retirement gate, which then resumes here through
    // finish_loop_stop_admission().
    void begin_stop_admission() noexcept {
        std::shared_ptr<detail::event_loop_state> loop;
        {
            const std::lock_guard lock(mutex_);
            loop = stop_coord_.loop_;
            stop_coord_.admission_delegated_ = loop != nullptr;
        }
        if (loop) {
            loop->complete_stop_admission();
            return;
        }
        run_stop_admission();
    }

    void finish_loop_stop_admission() noexcept {
        const auto self = shared_from_this();
        {
            const std::lock_guard lock(mutex_);
            if (!std::exchange(stop_coord_.admission_delegated_, false)) {
                return;
            }
        }
        run_stop_admission();
    }

    void run_stop_admission() noexcept {
        if (auto hook = std::move(hooks_.stop_admission_)) {
            hook();
        } else {
            finalize();
        }
    }

    [[nodiscard]] std::shared_ptr<detail::event_loop_state> loop(worker_runtime& owner) {
        {
            const std::lock_guard lock(mutex_);
            if (stop_coord_.loop_) {
                return stop_coord_.loop_;
            }
        }
        auto created = std::make_shared<detail::event_loop_state>(owner);
        created->failure_sink_ = [weak = weak_from_this()](std::exception_ptr failure) noexcept {
            if (const auto self = weak.lock()) {
                (void)self->fail(std::move(failure));
            }
        };
        {
            const std::lock_guard lock(mutex_);
            if (stop_coord_.loop_) {
                return stop_coord_.loop_;
            }
            stop_coord_.loop_ = created;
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
        if (startup_.start_called_) {
            throw std::logic_error("worker runtime can only be started once");
        }
        startup_.start_called_ = true;
        if (state_locked() != worker_runtime_state::ready) {
            return false;
        }
        state_.store(worker_runtime_state::running, std::memory_order_release);
        try {
            join_.thread_ = detail::runtime_thread(run_on_thread<true>, this);
        } catch (...) {
            const auto failure = std::current_exception();
            lock.unlock();
            (void)record_failure(failure, failure_delivery::rethrown);
            request_stop();
            throw;
        }
        return true;
    }

    void publish_phase(phase_type phase) noexcept {
        {
            const std::lock_guard lock(mutex_);
            if (startup_.phase_ >= phase || state_locked() != worker_runtime_state::running) {
                return;
            }
            startup_.phase_ = phase;
        }
        startup_.phase_changed_.notify_all();
    }

    [[nodiscard]] bool wait_for(phase_type phase) {
        std::unique_lock lock(mutex_);
        if (state_locked() == worker_runtime_state::ready) {
            throw std::logic_error("worker runtime has not been launched");
        }
        const auto resolved = [&] {
            return startup_.phase_ >= phase || state_locked() != worker_runtime_state::running || failure_.error_ != nullptr;
        };
        if (!resolved()) {
            if (worker_.is_current()) {
                lock.unlock();
                throw std::logic_error("cannot wait for a pending worker runtime phase from its owner");
            }
            startup_.phase_changed_.wait(lock, resolved);
        }
        if (const auto failure = failure_.error_) {
            failure_.observed_ = true;
            lock.unlock();
            std::rethrow_exception(failure);
        }
        return startup_.phase_ >= phase;
    }

    void request_serve() {
        {
            const std::lock_guard lock(mutex_);
            const auto current = state_locked();
            if (current == worker_runtime_state::stopping || current == worker_runtime_state::stopped) {
                return;
            }
            if (startup_.phase_ == phase_type::pending) {
                throw std::logic_error("worker runtime must be ready before it serves");
            }
            if (startup_.phase_ != phase_type::ready) {
                return;
            }
            startup_.phase_ = phase_type::serve_requested;
        }
        // A refused control means stopping already aborted the serving phase.
        (void)post_control([this] {
            apply_serve();
        });
    }

    void apply_serve() noexcept {
        if (state() != worker_runtime_state::running) {
            return;
        }
        try {
            if (auto hook = std::move(hooks_.serve_)) {
                hook();
            }
        } catch (...) {
            (void)fail(std::current_exception());
            return;
        }
        publish_phase(phase_type::serving);
    }

    void request_stop() noexcept {
        if (const auto current = state();
            (current == worker_runtime_state::stopping || current == worker_runtime_state::stopped) && !dispatcher_->accepting()) {
            return;
        }
        const auto self = shared_from_this();
        bool dispatch = false;
        {
            const std::lock_guard lock(mutex_);
            const auto current = state_locked();
            dispatch = current == worker_runtime_state::ready || current == worker_runtime_state::running;
            if (dispatch) {
                // Stop notifications can query the barriers synchronously,
                // even when another caller closes the dispatcher first.
                state_.store(worker_runtime_state::stopping, std::memory_order_release);
                stop_coord_.dispatching_ = true;
                stop_coord_.dispatch_thread_ = std::this_thread::get_id();
            }
        }
        if (dispatch) {
            startup_.phase_changed_.notify_all();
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
        stop_.request_stop(weak_from_this());
        {
            const std::lock_guard lock(mutex_);
            stop_coord_.dispatching_ = false;
            stop_coord_.dispatch_thread_ = {};
        }
        condition_.notify_all();
    }

    [[nodiscard]] bool post_control(move_only_function<void()>&& control) noexcept {
        if (state() != worker_runtime_state::running) {
            return false;
        }
        return stop_.post_control(std::move(control));
    }

    void finalize() noexcept {
        request_stop();
        stop_.finalize(weak_from_this());
    }

    void run(bool launch_startup) noexcept {
        const auto report_failure = [this](std::exception_ptr failure) noexcept {
            (void)fail(std::move(failure));
        };
        try {
            dispatcher_->run_context([this, launch_startup] {
                if (launch_startup) {
                    if (auto hook = std::move(hooks_.startup_)) {
                        hook();
                    }
                }
            }, report_failure, [this]() noexcept {
                if (auto hook = std::move(hooks_.shutdown_)) {
                    hook();
                }
            });
        } catch (...) {
            (void)record_failure(std::current_exception(), failure_delivery::unobserved);
            dispatcher_->detach_context();
        }
        {
            const std::lock_guard lock(mutex_);
            state_.store(worker_runtime_state::stopped, std::memory_order_release);
        }
        startup_.phase_changed_.notify_all();
    }

    template <bool launch_startup>
    static void* run_on_thread(void* state) noexcept {
        static_cast<impl_type*>(state)->run(launch_startup);
        return nullptr;
    }

    [[nodiscard]] bool async_join_settled_locked() const noexcept {
        return join_.joined_ && failure_.hook_settled_on_current_thread();
    }

    // The native join includes thread-local destructors, which can still need
    // the waiting event loop after run() has returned. One independent joiner
    // serves all asynchronous waiters, including when the target is cold.
    struct async_join_awaiter final {
        async_join_awaiter(std::shared_ptr<impl_type> owner, worker_ref caller) noexcept :
            owner_(std::move(owner)),
            caller_(std::move(caller)) {}
        ~async_join_awaiter() {
            if (suspended_) {
                std::terminate();
            }
        }
        async_join_awaiter(const async_join_awaiter&) = delete;
        async_join_awaiter& operator=(const async_join_awaiter&) = delete;
        async_join_awaiter(async_join_awaiter&&) = delete;
        async_join_awaiter& operator=(async_join_awaiter&&) = delete;
        void operator&() const = delete;

        std::shared_ptr<impl_type> owner_;
        worker_ref caller_;
        std::coroutine_handle<> continuation_{};
        async_join_awaiter* next_{nullptr};
        std::exception_ptr failure_{};
        bool suspended_{false};

        [[nodiscard]] bool await_ready() const noexcept {
            return false;
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            // Pin impl_type across mutex unlock and unlocked thread launch so
            // a fast joiner cannot destroy owner_->mutex_ while unlock() runs.
            const auto owner = owner_;
            std::unique_lock lock(owner->mutex_);
            bool launched = false;
            for (;;) {
                if (owner->async_join_settled_locked()) {
                    return false;
                }
                if (owner->join_.async_running_) {
                    suspended_ = true;
                    continuation_ = continuation;
                    next_ = std::exchange(owner->join_.async_waiters_, this);
                    return true;
                }
                if (launched) {
                    if (auto failure = owner->join_.async_failure_) {
                        lock.unlock();
                        std::rethrow_exception(std::move(failure));
                    }
                }
                // Claim launch ownership before releasing mutex_ so concurrent
                // callers queue on the single joiner thread rather than spawning
                // duplicates, and never hold mutex_ across thread creation.
                owner->join_.async_running_ = true;
                owner->join_.async_failure_ = nullptr;
                lock.unlock();

                try {
                    detail::runtime_thread([pinned = owner]() mutable noexcept {
                        join_on_thread(std::move(pinned));
                    }).detach();
                } catch (...) {
                    const auto failure = std::current_exception();
                    lock.lock();
                    auto* const orphaned = std::exchange(owner->join_.async_waiters_, nullptr);
                    owner->join_.async_running_ = false;
                    lock.unlock();
                    resume_async_join_waiters(orphaned, failure);
                    throw;
                }

                launched = true;
                lock.lock();
            }
        }

        void await_resume() {
            suspended_ = false;
            if (failure_) {
                std::rethrow_exception(failure_);
            }
        }
    };

    static void resume_async_join_waiters(async_join_awaiter* waiters, const std::exception_ptr& failure) noexcept {
        while (waiters != nullptr) {
            auto* const waiter = waiters;
            waiters = waiter->next_;
            waiter->failure_ = failure;
            const auto caller = std::move(waiter->caller_);
            const auto continuation = waiter->continuation_;
            waiter->owner_.reset();
            caller.defer_resume(continuation);
        }
    }

    static void join_on_thread(std::shared_ptr<impl_type> owner) noexcept {
        std::exception_ptr failure;
        try {
            owner->join();
        } catch (...) {
            failure = std::current_exception();
        }
        async_join_awaiter* waiters = nullptr;
        {
            const std::lock_guard lock(owner->mutex_);
            waiters = std::exchange(owner->join_.async_waiters_, nullptr);
            owner->join_.async_running_ = false;
            owner->join_.async_failure_ = failure;
        }
        // Release the joiner's ownership before publishing any continuation,
        // which may immediately destroy its frame and the runtime.
        owner.reset();
        resume_async_join_waiters(waiters, failure);
    }

    [[nodiscard]] static task<void> async_join(std::weak_ptr<impl_type> target, worker_ref caller) {
        if (!caller.is_current()) {
            throw std::logic_error("worker async join must run on its caller worker");
        }
        // Destruction joins before releasing the runtime's reference. A cold
        // task must neither keep its hooks alive nor follow a reused address.
        if (auto impl = target.lock()) {
            impl->check_join_dependencies();
            co_await async_join_awaiter{std::move(impl), std::move(caller)};
        }
    }

    void check_join_dependencies() const {
        if (worker_.is_current()) {
            throw std::logic_error("cannot join a worker runtime from its owner");
        }
        if (dispatcher_->notifying_shutdown_on_current_thread()) {
            throw std::logic_error("cannot join a worker runtime while notifying its shutdown observers");
        }
        if (detail::join_dependency<detail::worker_dispatcher>::contains(*dispatcher_)) {
            throw std::logic_error("cannot join a worker runtime while posting to it");
        }
        const std::lock_guard lock(mutex_);
        if (stop_coord_.dispatching_on_current_thread()) {
            throw std::logic_error("cannot join a worker runtime while dispatching its stop hooks");
        }
    }

    void join() {
        check_join_dependencies();
        request_stop();
        detail::runtime_thread joining_thread;
        bool drain_unstarted = false;
        {
            std::unique_lock lock(mutex_);
            // Wait for an external stop dispatch or failure hook before establishing
            // an owner and draining its work, even when our stop lost its transition.
            condition_.wait(lock, [this] {
                return !join_.joining_ && !stop_coord_.dispatching_ && failure_.hook_settled_on_current_thread();
            });
            if (join_.joined_) {
                return;
            }
            join_.joining_ = true;
            if (join_.thread_.joinable()) {
                joining_thread = std::move(join_.thread_);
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
                    if (thread_.joinable() && !owner_.join_.thread_.joinable()) {
                        owner_.join_.thread_ = std::move(thread_);
                    }
                    owner_.join_.joining_ = false;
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
                (void)record_failure(std::current_exception(), failure_delivery::unobserved);
                run(false);
            }
        }
        if (joining_thread.joinable()) {
            joining_thread.join();
        }
        {
            std::unique_lock lock(mutex_);
            join_.joining_ = false;
            join_.joined_ = true;
            guard.active_ = false;
            condition_.notify_all();
            condition_.wait(lock, [this] {
                return failure_.hook_settled_on_current_thread();
            });
        }
    }

    asio::io_context io_context_;
    std::shared_ptr<detail::worker_dispatcher> dispatcher_;
    worker_ref worker_;
    detail::worker_stop_chain stop_;
    // All transitions hold mutex_; state() also serves lock-free observers.
    mutable std::mutex mutex_;
    std::atomic<worker_runtime_state> state_{worker_runtime_state::ready};
    std::condition_variable condition_;
    startup_state startup_;
    failure_state failure_;
    stop_coordination stop_coord_;
    join_coordination join_;
    group_binding group_;
    worker_runtime_hooks hooks_;
};

worker_runtime::worker_runtime(worker_runtime_options options) :
    impl_(std::make_shared<impl_type>(detail::worker_queue_capacity(options.queue_capacity_), options.io_policy_, options.blocking_pool_)) {}

worker_runtime::~worker_runtime() {
    const auto impl = impl_;
    impl->request_stop();
    try {
        impl->join();
    } catch (...) {
        // An owner cannot safely detach a running thread to recover self-join.
        std::terminate();
    }
    if (const auto failure = impl->retire_owner()) {
        report_unhandled_failure("worker runtime", failure);
    }
}

void worker_runtime::configure(worker_runtime_hooks hooks) {
    const auto impl = impl_;
    impl->configure(std::move(hooks));
}

void worker_runtime::bind_group(worker_group& group) {
    const auto impl = impl_;
    impl->bind_group(group, *this);
}

void worker_runtime::unbind_group(worker_group& group) noexcept {
    const auto impl = impl_;
    impl->unbind_group(group);
}

bool worker_runtime::start() {
    const auto impl = impl_;
    return impl->start();
}

void worker_runtime::mark_ready() noexcept {
    const auto impl = impl_;
    impl->publish_phase(impl_type::phase_type::ready);
}

bool worker_runtime::wait_until_ready() {
    const auto impl = impl_;
    return impl->wait_for(impl_type::phase_type::ready);
}

void worker_runtime::request_serve() {
    const auto impl = impl_;
    impl->request_serve();
}

bool worker_runtime::wait_until_serving() {
    const auto impl = impl_;
    return impl->wait_for(impl_type::phase_type::serving);
}

void worker_runtime::request_stop() noexcept {
    const auto impl = impl_;
    impl->request_stop();
}

bool worker_runtime::fail(std::exception_ptr failure) noexcept {
    const auto impl = impl_;
    return impl->fail(std::move(failure));
}

bool worker_runtime::post_control(move_only_function<void()> control) noexcept {
    const auto impl = impl_;
    return impl->post_control(std::move(control));
}

void worker_runtime::finalize() noexcept {
    const auto impl = impl_;
    impl->finalize();
}

void worker_runtime::join() {
    const auto impl = impl_;
    impl->join();
}

task<void> worker_runtime::async_join(const worker_ref& caller) & {
    return impl_type::async_join(impl_, caller);
}

std::exception_ptr worker_runtime::observe_failure() noexcept {
    const auto impl = impl_;
    const std::lock_guard lock(impl->mutex_);
    impl->failure_.observed_ = true;
    return impl->failure_.error_;
}

std::exception_ptr worker_runtime::recorded_failure() const noexcept {
    const auto impl = impl_;
    const std::lock_guard lock(impl->mutex_);
    return impl->failure_.error_;
}

worker_runtime_state worker_runtime::state() const noexcept {
    const auto impl = impl_;
    return impl->state();
}

namespace detail {

struct worker_runtime_access final {
    [[nodiscard]] static asio::io_context& io_context(worker_runtime& runtime) noexcept {
        return runtime.impl_->io_context_;
    }
};

}  // namespace detail

asio::io_context& asio_context(worker_runtime& runtime) noexcept {
    return detail::worker_runtime_access::io_context(runtime);
}

const worker_ref& worker_runtime::worker() const& noexcept {
    return impl_->worker_;
}

event_loop_ref worker_runtime::loop() & {
    const auto impl = impl_;
    return event_loop_ref(impl->loop(*this));
}

void worker_runtime::finish_loop_stop_admission() noexcept {
    const auto impl = impl_;
    impl->finish_loop_stop_admission();
}

void worker_runtime::request_stop(const std::shared_ptr<impl_type>& impl) noexcept {
    impl->request_stop();
}

void worker_runtime::finish_loop_stop_admission(const std::shared_ptr<impl_type>& impl) noexcept {
    impl->finish_loop_stop_admission();
}

detail::worker_dispatcher& worker_runtime::dispatcher() & noexcept {
    return *impl_->dispatcher_;
}

}  // namespace ruvia
