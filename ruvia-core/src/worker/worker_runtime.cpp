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
#include <thread>
#include <utility>

#include <asio/config.hpp>
#include <asio/io_context.hpp>

#include "event_loop/runtime_thread.h"
#include "event_loop/worker_loop_gate.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "task/join_dependency.h"
#include "worker/worker_dispatcher.h"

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
        bool configuration_claimed_{false};
        bool start_called_{false};
    };

    // First-failure capture, observation tracking, and in-flight failure-hook
    // barrier. Guarded by `mutex_`.
    struct failure_state final {
        std::exception_ptr error_;
        bool observed_{false};
        bool hook_claimed_{false};
        std::thread::id hook_thread_{};

        [[nodiscard]] bool hook_settled_on_current_thread() const noexcept {
            return hook_thread_ == std::thread::id{} || hook_thread_ == std::this_thread::get_id();
        }
    };

    // Worker thread handle, synchronous join barrier, and single-joiner
    // asynchronous join waiter list. Guarded by `mutex_`.
    struct join_coordination final {
        detail::runtime_thread thread_;
        std::thread::id launching_thread_{};
        bool joining_{false};
        bool joined_{false};
        async_join_awaiter* async_waiters_{nullptr};
    };

    // Membership and in-flight notification count are guarded by `mutex_`.
    struct group_binding final {
        worker_group* group_{nullptr};
        worker_runtime* member_{nullptr};
        std::size_t active_notifications_{0};
        // Only the group's winning stop caller writes and consumes this claim.
        bool shutdown_claimed_{false};
    };

    impl_type(detail::worker_queue_capacity capacity, worker_io_policy policy, blocking_pool* pool) :
        io_context_(asio::config_from_concurrency_hint(concurrency_hint(policy))),
        dispatcher_(std::make_shared<detail::worker_dispatcher>(io_context_, capacity, pool)) {}

    ~impl_type() {
        dispatcher_->detach_context();
    }

    struct failure_result final {
        bool recorded_{false};
        // A rejection without a previous failure means admission has closed.
        std::exception_ptr previous_{};
    };

    [[nodiscard]] failure_result record_failure(std::exception_ptr failure, failure_delivery delivery) noexcept {
        {
            const std::lock_guard lock(mutex_);
            // A group freezes all member results together. Once unbound, a
            // joined worker must not reopen admission to a retained handle.
            if (group_.group_ ? group_.group_->failure_admission_closed() : join_.joined_) {
                return {};
            }
            if (failure_.error_) {
                return {.previous_ = failure_.error_};
            }
            // Only the winner reads the hook; it can then move the target unlocked.
            failure_.hook_claimed_ = delivery == failure_delivery::notify_hook;
            failure_.observed_ = delivery == failure_delivery::rethrown || (failure_.hook_claimed_ && hooks_ready_ && hooks_.failure_);
            failure_.error_ = failure;
            if (failure_.hook_claimed_) {
                failure_.hook_thread_ = std::this_thread::get_id();
            }
        }
        // Publish the cause before stopping another member wakes a group phase
        // waiter. The user's failure hook remains a separate notification.
        notify_group(std::move(failure));
        startup_.phase_changed_.notify_all();
        return {.recorded_ = true};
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

    [[nodiscard]] failure_result fail(std::exception_ptr failure) noexcept {
        const async_caller_guard pending(*this);
        const auto result = record_failure(failure, failure_delivery::notify_hook);
        if (!result.recorded_) {
            if (result.previous_) {
                request_stop();
            }
            return result;
        }
        struct failure_hook_guard final {
            explicit failure_hook_guard(impl_type& owner) noexcept :
                owner_(owner) {}
            failure_hook_guard(const failure_hook_guard&) = delete;
            failure_hook_guard& operator=(const failure_hook_guard&) = delete;
            ~failure_hook_guard() {
                {
                    const std::lock_guard lock(owner_.mutex_);
                    owner_.failure_.hook_thread_ = {};
                }
                owner_.condition_.notify_all();
            }
            impl_type& owner_;
        } hook_guard(*this);
        request_stop();
        // The caller pins the implementation through reentrant owner destruction.
        // A group join must drain this hook, including its move and destruction.
        const detail::join_dependency reporting(*this);
        if (auto hook = take_hook(&worker_runtime_hooks::failure_)) {
            hook(std::move(failure));
        }
        return result;
    }

    [[nodiscard]] std::exception_ptr retire_owner() noexcept {
        std::exception_ptr unobserved_failure;
        bool retire_failure_hook = false;
        {
            std::unique_lock lock(mutex_);
            condition_.wait(lock, [this] {
                return failure_.hook_settled_on_current_thread();
            });
            retire_failure_hook = !failure_.hook_claimed_;
            unobserved_failure = failure_.observed_ ? nullptr : std::exchange(failure_.error_, nullptr);
        }
        if (!hooks_ready_) {
            return unobserved_failure;
        }
        hooks_.startup_ = nullptr;
        hooks_.serve_ = nullptr;
        hooks_.stop_admission_ = nullptr;
        hooks_.finalize_ = nullptr;
        hooks_.shutdown_ = nullptr;
        if (retire_failure_hook) {
            hooks_.failure_ = nullptr;
        }
        return unobserved_failure;
    }

    [[nodiscard]] worker_runtime_state state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }

    [[nodiscard]] worker_runtime_state state_locked() const noexcept {
        return state_.load(std::memory_order_relaxed);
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
            lock.unlock();
            throw std::logic_error("worker runtime has not been launched");
        }
        const auto resolved = [&] {
            return startup_.phase_ >= phase || state_locked() != worker_runtime_state::running || failure_.error_ != nullptr;
        };
        if (!resolved()) {
            if (dispatcher_->is_current() || join_.launching_thread_ == std::this_thread::get_id()) {
                lock.unlock();
                throw std::logic_error("cannot wait for a pending worker runtime phase from its owner or launcher");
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

    void apply_serve() noexcept {
        if (state() != worker_runtime_state::running) {
            return;
        }
        try {
            if (auto hook = take_hook(&worker_runtime_hooks::serve_)) {
                hook();
            }
        } catch (...) {
            loop_->route_failure(std::current_exception());
            return;
        }
        publish_phase(phase_type::serving);
    }

    [[nodiscard]] bool begin_stop(std::thread::id dispatch_thread) noexcept {
        {
            const std::lock_guard lock(mutex_);
            const auto current = state_locked();
            if (current != worker_runtime_state::ready && current != worker_runtime_state::running) {
                return false;
            }
            // Stop observers can synchronously query the phase barriers.
            state_.store(worker_runtime_state::stopping, std::memory_order_release);
            stop_dispatch_thread_ = dispatch_thread;
        }
        startup_.phase_changed_.notify_all();
        return true;
    }

    void request_stop() noexcept {
        if (const auto current = state();
            (current == worker_runtime_state::stopping || current == worker_runtime_state::stopped) && !dispatcher_->accepting()) {
            return;
        }
        const auto self = shared_from_this();
        const async_caller_guard pending(*this);
        const bool dispatch = begin_stop(std::this_thread::get_id());
        if (dispatch) {
            // Publish independent stop before shutdown listeners can reenter
            // group stop. The group may claim this dispatcher's notification.
            notify_group();
        }
        // Losing the lifecycle transition does not imply its winner has
        // closed admission yet: it may still be notifying a group.
        // Every caller establishes the closed gate.
        dispatcher_->close();
        if (!dispatch) {
            return;
        }
        {
            const std::lock_guard lock(mutex_);
            stop_dispatch_thread_ = {};
        }
        condition_.notify_all();
    }

    void run(bool launch_startup) noexcept {
        const auto report_failure = [this](std::exception_ptr failure) noexcept {
            loop_->route_failure(std::move(failure));
        };
        try {
            dispatcher_->run_context([this, launch_startup] {
                if (launch_startup) {
                    if (auto hook = take_hook(&worker_runtime_hooks::startup_)) {
                        hook();
                    }
                }
            }, report_failure, [this]() noexcept {
                if (auto hook = take_hook(&worker_runtime_hooks::shutdown_)) {
                    hook();
                }
            });
        } catch (...) {
            (void)record_failure(std::current_exception(), failure_delivery::unobserved);
            loop_->abandon();
        }
        {
            const std::lock_guard lock(mutex_);
            state_.store(worker_runtime_state::stopped, std::memory_order_release);
        }
        startup_.phase_changed_.notify_all();
    }

    template <bool launch_startup>
    static void* run_on_thread(void* state) noexcept {
        auto& owner = *static_cast<impl_type*>(state);
        // Native join waits for user TLS destructors even after run_context()
        // drops the worker identity. Register first so this dependency retires
        // last, without extending worker affinity past detachment.
        thread_local const detail::join_dependency native_join(*owner.dispatcher_);
        // Shutdown hooks and TLS destructors must not join a caller whose
        // root is waiting for this native thread to exit.
        thread_local const async_caller_guard pending(owner);
        // The borrowed pool outlives the runtime. Keep its join exclusion
        // through shutdown and TLS teardown without restoring worker affinity.
        if (const auto* pool = owner.dispatcher_->blocking_pool()) {
            thread_local const detail::join_dependency bound_pool(*pool);
        }
        owner.run(launch_startup);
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
            // Publish even the first caller before launching: the joiner can
            // immediately run synchronous stop observers on its own stack.
            const auto owner = owner_;
            {
                const std::lock_guard lock(owner->mutex_);
                if (owner->async_join_settled_locked()) {
                    return false;
                }
                suspended_ = true;
                continuation_ = continuation;
                next_ = std::exchange(owner->join_.async_waiters_, this);
                if (next_) {
                    return true;
                }
            }
            // The first waiter owns launch. After publication only touch
            // pinned state, even if the joiner finishes before detach().
            try {
                detail::runtime_thread([pinned = owner]() mutable noexcept {
                    join_on_thread(std::move(pinned));
                }).detach();
            } catch (...) {
                complete_async_join(owner, std::current_exception());
            }
            return true;
        }

        void await_resume() {
            suspended_ = false;
            if (failure_) {
                std::rethrow_exception(failure_);
            }
        }
    };

    [[nodiscard]] static bool contains_caller(const async_join_awaiter* waiters, const detail::worker_dispatcher& worker) noexcept {
        for (auto* waiter = waiters; waiter; waiter = waiter->next_) {
            if (detail::worker_dispatcher::of(waiter->caller_) == &worker) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool has_async_caller(const detail::worker_dispatcher& worker) const noexcept {
        const std::lock_guard lock(mutex_);
        return contains_caller(join_.async_waiters_, worker);
    }

    // The native join also waits for launch, stop dispatch and failure hooks
    // on foreign threads. An async caller can arrive during any of them, so
    // check the live waiter list rather than snapshotting it at entry.
    struct async_caller_guard final {
        explicit async_caller_guard(const impl_type& owner) noexcept :
            callers_(detail::pending_wakes::from_member<&impl_type::has_async_caller>(owner)),
            pending_(callers_) {}

        detail::pending_wakes callers_;
        detail::join_dependency<detail::pending_wakes> pending_;
    };

    static void complete_async_join(std::shared_ptr<impl_type> owner, const std::exception_ptr& failure) noexcept {
        async_join_awaiter* waiters;
        {
            const std::lock_guard lock(owner->mutex_);
            waiters = std::exchange(owner->join_.async_waiters_, nullptr);
        }
        // After detaching, an allocation during publication can still
        // reenter join() on a later caller. Only this thread owns the tail.
        const auto contains = [&waiters](const detail::worker_dispatcher& worker) noexcept {
            return contains_caller(waiters, worker);
        };
        const detail::pending_wakes callers(contains);
        const detail::join_dependency pending(callers);
        owner.reset();
        while (waiters) {
            auto* const waiter = waiters;
            waiter->failure_ = failure;
            waiter->owner_.reset();
            const auto caller = std::move(waiter->caller_);
            const auto continuation = waiter->continuation_;
            waiters = waiter->next_;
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
        complete_async_join(std::move(owner), failure);
    }

    [[nodiscard]] static task<void> async_join(std::weak_ptr<impl_type> target, worker_ref caller) {
        if (!detail::worker_ref_access::can_resume_here(caller)) {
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
        if (dispatcher_->is_current()) {
            throw std::logic_error("cannot join a worker runtime from its owner");
        }
        if (dispatcher_->notifying_shutdown_on_current_thread()) {
            throw std::logic_error("cannot join a worker runtime while notifying its shutdown observers");
        }
        if (dispatcher_->join_depends_on_current_thread()) {
            throw std::logic_error("cannot join a worker runtime from a thread it must wait for");
        }
        std::unique_lock lock(mutex_);
        if (stop_dispatch_thread_ == std::this_thread::get_id()) {
            lock.unlock();
            throw std::logic_error("cannot join a worker runtime while dispatching its stop hooks");
        }
    }

    void join() {
        check_join_dependencies();
        const async_caller_guard pending(*this);
        request_stop();
        detail::runtime_thread joining_thread;
        bool drain_unstarted = false;
        {
            std::unique_lock lock(mutex_);
            // Wait for an external stop dispatch or failure hook before establishing
            // an owner and draining its work, even when our stop lost its transition.
            condition_.wait(lock, [this] {
                return join_.launching_thread_ == std::thread::id{} && !join_.joining_ && stop_dispatch_thread_ == std::thread::id{} && failure_.hook_settled_on_current_thread();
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
            const detail::join_dependency launch(*dispatcher_);
            try {
                joining_thread = detail::runtime_thread(run_on_thread<false>, this);
            } catch (...) {
                // Thread creation failure does not waive accepted work or
                // owner-affine cleanup. Establish owner identity synchronously.
                (void)record_failure(std::current_exception(), failure_delivery::unobserved);
                std::optional<detail::join_dependency<blocking_pool>> bound_pool;
                if (const auto* pool = dispatcher_->blocking_pool()) {
                    bound_pool.emplace(*pool);
                }
                run(false);
            }
        }
        if (joining_thread.joinable()) {
            joining_thread.join();
        }
        dispatcher_->wait_for_reservations();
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
    std::shared_ptr<detail::worker_loop_gate> loop_;
    // All transitions hold mutex_; state() also serves lock-free observers.
    mutable std::mutex mutex_;
    std::atomic<worker_runtime_state> state_{worker_runtime_state::ready};
    std::condition_variable condition_;
    startup_state startup_;
    failure_state failure_;
    std::thread::id stop_dispatch_thread_{};
    join_coordination join_;
    group_binding group_;
    // Publication is serialized with launch, stop and first failure. Once any
    // wins, hooks_ready_ is immutable and the owning thread can move its hook.
    bool hooks_ready_{false};
    worker_runtime_hooks hooks_;

    template <typename hook_type>
    [[nodiscard]] hook_type take_hook(hook_type worker_runtime_hooks::* member) noexcept {
        return hooks_ready_ ? std::move(hooks_.*member) : hook_type{};
    }
};

worker_runtime::worker_runtime(worker_runtime_options options) :
    impl_(std::make_shared<impl_type>(detail::worker_queue_capacity(options.queue_capacity_), options.io_policy_, options.blocking_pool_)) {
    impl_->loop_ = std::make_shared<detail::worker_loop_gate>(detail::worker_dispatcher::make_ref(impl_->dispatcher_), detail::borrowed_runtime{impl_});
    impl_->loop_->attach();
}

worker_runtime::~worker_runtime() {
    const auto impl = impl_;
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
    {
        std::unique_lock lock(impl->mutex_);
        if (impl->startup_.configuration_claimed_ || impl->state_locked() != worker_runtime_state::ready || impl->failure_.error_) {
            lock.unlock();
            throw std::logic_error("worker runtime hooks must be configured once before launch");
        }
        impl->startup_.configuration_claimed_ = true;
    }
    // A target move can reenter start(), fail() or even join(). Never expose
    // a prefix of the hook set to that lifecycle.
    impl->hooks_ = std::move(hooks);
    {
        const std::lock_guard lock(impl->mutex_);
        if (impl->state_locked() == worker_runtime_state::ready && !impl->failure_.error_) {
            impl->hooks_ready_ = true;
            return;
        }
    }
    impl->hooks_ = {};
    throw std::logic_error("worker runtime left the ready state during hook configuration");
}

bool worker_runtime::bind_group(worker_group& group) noexcept {
    const auto impl = impl_;
    const std::lock_guard lock(impl->mutex_);
    if (impl->group_.group_ != nullptr || impl->group_.active_notifications_ != 0 || impl->failure_.error_ || impl->state_locked() != worker_runtime_state::ready) {
        return false;
    }
    impl->group_.group_ = &group;
    impl->group_.member_ = this;
    return true;
}

void worker_runtime::unbind_group(worker_group& group) noexcept {
    const auto impl = impl_;
    std::unique_lock lock(impl->mutex_);
    if (impl->group_.group_ != &group) {
        std::terminate();
    }
    impl->group_.group_ = nullptr;
    impl->group_.member_ = nullptr;
    impl->condition_.wait(lock, [&impl] {
        return impl->group_.active_notifications_ == 0;
    });
}

bool worker_runtime::start() {
    const auto impl = impl_;
    std::unique_lock lock(impl->mutex_);
    if (impl->startup_.start_called_) {
        lock.unlock();
        throw std::logic_error("worker runtime can only be started once");
    }
    impl->startup_.start_called_ = true;
    if (impl->state_locked() != worker_runtime_state::ready) {
        return false;
    }
    // Thread construction (including std::thread's launch allocation) can
    // reenter this runtime. Reserve the launch so join cannot mistake the
    // unpublished handle for a cold worker and start a second runner.
    impl->join_.launching_thread_ = std::this_thread::get_id();
    impl->state_.store(worker_runtime_state::running, std::memory_order_release);
    lock.unlock();
    const detail::join_dependency launch(*impl->dispatcher_);
    const impl_type::async_caller_guard pending(*impl);
    detail::runtime_thread thread;
    std::exception_ptr failure;
    try {
        thread = detail::runtime_thread(impl_type::run_on_thread<true>, impl.get());
    } catch (...) {
        failure = std::current_exception();
        (void)impl->record_failure(failure, impl_type::failure_delivery::rethrown);
        impl->request_stop();
    }
    lock.lock();
    impl->join_.thread_ = std::move(thread);
    impl->join_.launching_thread_ = {};
    lock.unlock();
    impl->condition_.notify_all();
    if (failure) {
        std::rethrow_exception(failure);
    }
    return true;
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
    {
        std::unique_lock lock(impl->mutex_);
        const auto current = impl->state_locked();
        if (current == worker_runtime_state::stopping || current == worker_runtime_state::stopped) {
            return;
        }
        if (impl->startup_.phase_ == impl_type::phase_type::pending) {
            lock.unlock();
            throw std::logic_error("worker runtime must be ready before it serves");
        }
        if (impl->startup_.phase_ != impl_type::phase_type::ready) {
            return;
        }
        impl->startup_.phase_ = impl_type::phase_type::serve_requested;
    }
    // A refused control means stopping already aborted the serving phase.
    (void)post_control([raw = impl.get()] {
        raw->apply_serve();
    });
}

bool worker_runtime::wait_until_serving() {
    const auto impl = impl_;
    return impl->wait_for(impl_type::phase_type::serving);
}

void worker_runtime::prepare_group_stop() noexcept {
    // Group dispatch has its own join barrier. Never replace the thread of
    // an independent stop already notifying the group.
    (void)impl_->begin_stop({});
    impl_->group_.shutdown_claimed_ = impl_->dispatcher_->begin_stopping(false);
}

void worker_runtime::dispatch_group_stop() noexcept {
    if (impl_->group_.shutdown_claimed_) {
        // Retirement publication can itself reenter join after the observer
        // passes have finished but before the loop has a retirement wakeup.
        const detail::join_dependency notification(*impl_->dispatcher_);
        impl_->dispatcher_->notify_stopping(true);
        impl_->group_.shutdown_claimed_ = false;
    }
}

void worker_runtime::request_stop() noexcept {
    const auto impl = impl_;
    impl->request_stop();
}

bool worker_runtime::fail(std::exception_ptr failure) noexcept {
    const auto impl = impl_;
    return failure && impl->fail(std::move(failure)).recorded_;
}

bool worker_runtime::post_control(move_only_function<void()>&& control) noexcept {
    const auto impl = impl_;
    if (impl->state() != worker_runtime_state::running) {
        return false;
    }
    try {
        return impl->dispatcher_->defer_if_attached(std::move(control), detail::worker_dispatcher::defer_kind::admitted_control);
    } catch (...) {
        report_unhandled_failure("worker runtime control dispatch", std::current_exception());
        std::terminate();
    }
}

void worker_runtime::finalize() noexcept {
    const auto impl = impl_;
    impl->request_stop();
    impl->loop_->request_finalize();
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
    std::unique_lock lock(impl->mutex_);
    impl->condition_.wait(lock, [&impl] {
        return impl->failure_.hook_settled_on_current_thread();
    });
    return impl->failure_.error_;
}

worker_runtime_state worker_runtime::state() const noexcept {
    return impl_->state();
}

namespace detail {

asio::io_context& worker_runtime_access::io_context(worker_runtime& runtime) noexcept {
    return runtime.impl_->io_context_;
}

bool worker_runtime_access::pending_stop_depends_on(const worker_runtime& runtime, const worker_dispatcher& caller) noexcept {
    return runtime.impl_->group_.shutdown_claimed_ && runtime.impl_->has_async_caller(caller);
}

}  // namespace detail

asio::io_context& asio_context(worker_runtime& runtime) noexcept {
    return detail::worker_runtime_access::io_context(runtime);
}

const worker_ref& worker_runtime::worker() const& noexcept {
    return impl_->loop_->worker();
}

void detail::borrowed_runtime::report_failure(std::exception_ptr failure) const noexcept {
    if (const auto impl = impl_.lock()) {
        const auto result = impl->fail(failure);
        if (result.recorded_) {
            return;
        }
        if (result.previous_) {
            // Comparing exceptions can invoke user code. Admission and the
            // previous exception were snapshotted under one lock above.
            if (!equivalent_failures(failure, result.previous_)) {
                report_unhandled_failure("additional worker failure", std::move(failure));
            }
            return;
        }
    }
    report_unhandled_failure("worker failure after retirement", std::move(failure));
}

bool detail::borrowed_runtime::run_stop_admission() const noexcept {
    const auto impl = impl_.lock();
    if (auto hook = impl->take_hook(&worker_runtime_hooks::stop_admission_)) {
        hook();
        return true;
    }
    return false;
}

void detail::borrowed_runtime::run_finalize() const noexcept {
    const auto impl = impl_.lock();
    if (auto hook = impl->take_hook(&worker_runtime_hooks::finalize_)) {
        hook();
    }
}

}  // namespace ruvia
