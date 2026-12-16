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

#include <asio/config.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>

#include "event_loop_state.h"
#include "join_dependency.h"
#include "runtime_thread.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "worker_capacity.h"
#include "worker_dispatcher.h"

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
            if (owner_retired_) {
                if (owner_retired != nullptr) {
                    *owner_retired = true;
                }
                return false;
            }
            if (failure_ || (group_ != nullptr && group_->failure_admission_closed_.load(std::memory_order_acquire))) {
                return false;
            }
            // Only the winner reads the hook; it can then move the target unlocked.
            failure_hook_claimed_ = delivery == failure_delivery::notify_hook;
            failure_observed_ = delivery == failure_delivery::rethrown || (failure_hook_claimed_ && hooks_.failure_);
            failure_ = failure;
            if (failure_hook_claimed_) {
                failure_hook_running_ = true;
                failure_hook_thread_ = std::this_thread::get_id();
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
        if (group_ != nullptr || group_notifications_ != 0 || failure_ || state() != worker_runtime_state::ready) {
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
                    owner_.failure_hook_running_ = false;
                    owner_.failure_hook_thread_ = {};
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
            owner_retired_ = true;
            condition_.wait(lock, [this] {
                return !failure_hook_running_ || failure_hook_thread_ == std::this_thread::get_id();
            });
            retired_loop = std::move(loop_);
            retire_failure_hook = !failure_hook_claimed_;
            unobserved_failure = failure_observed_ ? nullptr : std::exchange(failure_, nullptr);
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

    void configure(worker_runtime_hooks hooks) {
        {
            const std::lock_guard lock(mutex_);
            if (configured_ || state() != worker_runtime_state::ready) {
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
    void begin_stop_admission() noexcept {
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
        const auto self = shared_from_this();
        {
            const std::lock_guard lock(mutex_);
            if (!std::exchange(stop_admission_delegated_, false)) {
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
            if (loop_) {
                return loop_;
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
        if (state() != worker_runtime_state::ready) {
            return false;
        }
        state_.store(worker_runtime_state::running, std::memory_order_release);
        try {
            thread_ = detail::runtime_thread(run_on_thread<true>, this);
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
            if (phase_ >= phase || state() != worker_runtime_state::running) {
                return;
            }
            phase_ = phase;
        }
        phase_changed_.notify_all();
    }

    [[nodiscard]] bool wait_for(phase_type phase) {
        std::unique_lock lock(mutex_);
        if (state() == worker_runtime_state::ready) {
            throw std::logic_error("worker runtime has not been launched");
        }
        const auto resolved = [&] {
            return phase_ >= phase || state() != worker_runtime_state::running || failure_ != nullptr;
        };
        if (!resolved()) {
            if (worker_.is_current()) {
                lock.unlock();
                throw std::logic_error("cannot wait for a pending worker runtime phase from its owner");
            }
            phase_changed_.wait(lock, resolved);
        }
        if (const auto failure = failure_) {
            failure_observed_ = true;
            lock.unlock();
            std::rethrow_exception(failure);
        }
        return phase_ >= phase;
    }

    void request_serve() {
        {
            const std::lock_guard lock(mutex_);
            const auto current = state();
            if (current == worker_runtime_state::stopping || current == worker_runtime_state::stopped) {
                return;
            }
            if (phase_ == phase_type::pending) {
                throw std::logic_error("worker runtime must be ready before it serves");
            }
            if (phase_ != phase_type::ready) {
                return;
            }
            phase_ = phase_type::serve_requested;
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
            const auto current = state();
            dispatch = current == worker_runtime_state::ready || current == worker_runtime_state::running;
            if (dispatch) {
                // Stop notifications can query the barriers synchronously,
                // even when another caller closes the dispatcher first.
                state_.store(worker_runtime_state::stopping, std::memory_order_release);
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
        stop_.request_stop(weak_from_this());
        {
            const std::lock_guard lock(mutex_);
            stop_dispatching_ = false;
            stop_dispatch_thread_ = {};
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
        phase_changed_.notify_all();
    }

    template <bool launch_startup>
    static void* run_on_thread(void* state) noexcept {
        static_cast<impl_type*>(state)->run(launch_startup);
        return nullptr;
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
            const std::lock_guard lock(owner_->mutex_);
            if (owner_->joined_ && (!owner_->failure_hook_running_ || owner_->failure_hook_thread_ == std::this_thread::get_id())) {
                return false;
            }
            if (!owner_->async_join_running_) {
                // No waiter is published if creating the joiner throws. Its
                // post-join drain takes this same mutex before finishing, and
                // shared ownership keeps impl_type alive across concurrent
                // synchronous join() + ~worker_runtime().
                detail::runtime_thread([pinned = owner_]() mutable noexcept {
                    join_on_thread(std::move(pinned));
                }).detach();
                owner_->async_join_running_ = true;
            }
            suspended_ = true;
            continuation_ = continuation;
            next_ = std::exchange(owner_->async_join_waiters_, this);
            return true;
        }

        void await_resume() {
            suspended_ = false;
            if (failure_) {
                std::rethrow_exception(failure_);
            }
        }
    };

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
            waiters = std::exchange(owner->async_join_waiters_, nullptr);
            owner->async_join_running_ = false;
        }
        // Release the joiner's ownership before publishing any continuation,
        // which may immediately destroy its frame and the runtime.
        owner.reset();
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
        if (stop_dispatching_ && stop_dispatch_thread_ == std::this_thread::get_id()) {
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
                return !joining_ && !stop_dispatching_ && (!failure_hook_running_ || failure_hook_thread_ == std::this_thread::get_id());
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
                (void)record_failure(std::current_exception(), failure_delivery::unobserved);
                run(false);
            }
        }
        if (joining_thread.joinable()) {
            joining_thread.join();
        }
        {
            std::unique_lock lock(mutex_);
            joining_ = false;
            joined_ = true;
            guard.active_ = false;
            condition_.notify_all();
            condition_.wait(lock, [this] {
                return !failure_hook_running_ || failure_hook_thread_ == std::this_thread::get_id();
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
    std::condition_variable phase_changed_;
    detail::runtime_thread thread_;
    std::exception_ptr failure_;
    bool failure_observed_{};
    bool failure_hook_claimed_{};
    bool failure_hook_running_{};
    std::thread::id failure_hook_thread_{};
    bool owner_retired_{};
    phase_type phase_{phase_type::pending};
    bool configured_{};
    bool start_called_{};
    bool stop_dispatching_{};
    std::thread::id stop_dispatch_thread_{};
    async_join_awaiter* async_join_waiters_{};
    bool async_join_running_{};
    bool joining_{};
    bool joined_{};
    worker_group* group_{nullptr};
    worker_runtime* group_member_{nullptr};
    std::size_t group_notifications_{0};
    std::shared_ptr<detail::event_loop_state> loop_;
    bool stop_admission_delegated_{false};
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
    impl->failure_observed_ = true;
    return impl->failure_;
}

std::exception_ptr worker_runtime::recorded_failure() const noexcept {
    const auto impl = impl_;
    const std::lock_guard lock(impl->mutex_);
    return impl->failure_;
}

worker_runtime_state worker_runtime::state() const noexcept {
    const auto impl = impl_;
    return impl->state();
}

asio::io_context& asio_context(worker_runtime& runtime) noexcept {
    return runtime.impl_->io_context_;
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

namespace ruvia::detail {

worker_stop_chain::worker_stop_chain(worker_dispatcher& dispatcher) :
    dispatcher_(dispatcher),
    work_(asio::make_work_guard(dispatcher.io_context())) {}

void worker_stop_chain::configure(hooks_type hooks) noexcept {
    hooks_ = std::move(hooks);
}

void worker_stop_chain::request_stop(std::weak_ptr<const void> owner) noexcept {
    {
        const std::lock_guard lock(mutex_);
        if (stop_requested_ || work_released_) {
            return;
        }
        stop_requested_ = true;
    }
    dispatcher_.close();
    try {
        // close() can lose the race to a dispatcher failure that is still
        // notifying listeners. Keep the work guard until all of them have
        // published their cleanup.
        dispatcher_.when_shutdown_notifications_complete([this, owner = std::move(owner)] {
            const auto pinned = owner.lock();
            if (!pinned) {
                return;
            }
            {
                const std::lock_guard lock(mutex_);
                if (work_released_) {
                    return;
                }
                ++control_posts_;
            }
            post_stop_control();
        });
    } catch (...) {
        std::terminate();
    }
}

void worker_stop_chain::finalize(std::weak_ptr<const void> owner) noexcept {
    request_stop(std::move(owner));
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

bool worker_stop_chain::post_control(move_only_function<void()>&& control) noexcept {
    {
        const std::lock_guard lock(mutex_);
        if (work_released_) {
            return false;
        }
        ++control_posts_;
    }
    // The first internal move may itself request stop. Keep the guard
    // charged until the control has reached the context.
    if (!control) {
        std::terminate();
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
        if (auto hook = std::move(hooks_.stop_admission_)) {
            hook();
        } else {
            const std::lock_guard lock(mutex_);
            finalization_requested_ = true;
        }
        dispatcher_.stop_admission_timers();
    }
    // Declared before the hook so the work guard is released after it.
    std::optional<work_guard_type> work;
    move_only_function<void() noexcept> finalize_hook;
    {
        std::unique_lock lock(mutex_);
        stop_control_ran_ = true;
        if (!finalization_requested_ || work_released_) {
            return;
        }
        release_work_locked(lock, work);
    }
    dispatcher_.stop_timers();
    // Only this finalizer owns the hook after work_released_ is published.
    // Its target's move/destructor may reenter finalize(), so move it unlocked.
    finalize_hook = std::move(hooks_.finalize_);
    if (finalize_hook) {
        finalize_hook();
    }
}

}  // namespace ruvia::detail
