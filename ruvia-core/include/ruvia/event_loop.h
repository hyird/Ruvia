#pragma once

#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/blocking_pool_options.h"
#include "ruvia/failure_report.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/one_shot.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"

namespace ruvia {

class event_loop;
class event_loop_runner_guard;

namespace detail {

struct event_loop_state;
struct event_loop_access;
struct root_task_access;

// One pending root keeps the physical loop alive from admission to retirement.
class root_task_retirement final {
public:
    root_task_retirement() noexcept = default;
    explicit root_task_retirement(std::shared_ptr<event_loop_state> state) noexcept;
    root_task_retirement(root_task_retirement&&) noexcept = default;
    ~root_task_retirement();

    [[nodiscard]] explicit operator bool() const noexcept {
        return state_ != nullptr;
    }

private:
    std::shared_ptr<event_loop_state> state_;
};

// Routes an unobserved root-task failure through the loop's own failure sink,
// borrowed from the live loop state instead of copied into every task. A
// retired loop falls back to the unhandled-failure diagnostic.
void report_root_task_failure(const std::weak_ptr<event_loop_state>& loop, std::exception_ptr failure) noexcept;

class root_task_completion final {
public:
    root_task_completion(worker_ref worker_value, std::weak_ptr<event_loop_state> loop_value) noexcept :
        worker_(std::move(worker_value)),
        loop_(std::move(loop_value)) {}

    root_task_completion(const root_task_completion&) = delete;
    root_task_completion& operator=(const root_task_completion&) = delete;

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    [[nodiscard]] bool valid() const noexcept {
        const std::lock_guard lock(mutex_);
        return owner_alive_;
    }

    [[nodiscard]] bool ready() const noexcept {
        const std::lock_guard lock(mutex_);
        return complete_;
    }

    [[nodiscard]] bool valid_and_ready() const noexcept {
        const std::lock_guard lock(mutex_);
        return owner_alive_ && complete_;
    }

    void wait() const {
        require_foreign_thread();
        std::unique_lock lock(mutex_);
        completed_.wait(lock, [this] {
            return complete_;
        });
    }

    [[nodiscard]] bool wait_until(std::chrono::steady_clock::time_point deadline) const {
        require_foreign_thread();
        std::unique_lock lock(mutex_);
        return completed_.wait_until(lock, deadline, [this] {
            return complete_;
        });
    }

    void abandon() noexcept {
        std::exception_ptr unobserved;
        one_shot_completion<void> dropped_waiter;
        {
            const std::lock_guard lock(mutex_);
            if (!owner_alive_) {
                return;
            }
            owner_alive_ = false;
            dropped_waiter = std::exchange(async_waiter_, {});
            if (complete_ && report_failure_) {
                unobserved = failure_;
            }
        }
        report(std::move(unobserved));
    }

    [[nodiscard]] bool attach_async_waiter(one_shot_completion<void> waiter) noexcept {
        const std::lock_guard lock(mutex_);
        if (complete_ || !owner_alive_) {
            return false;
        }
        async_waiter_ = std::move(waiter);
        return true;
    }

    void stage_failure(std::exception_ptr failure, bool report_failure = true) noexcept {
        const std::lock_guard lock(mutex_);
        if (complete_) {
            std::terminate();
        }
        failure_ = std::move(failure);
        report_failure_ = report_failure;
    }

    // Publish only after the delivery owner has destroyed all intermediate
    // result objects and reclaimed their moved-from storage.
    // Returns whether the root owner was still present at publication.
    [[nodiscard]] bool publish_completion() noexcept {
        std::exception_ptr unobserved;
        bool owner_alive;
        one_shot_completion<void> waiter;
        {
            const std::lock_guard lock(mutex_);
            if (complete_) {
                std::terminate();
            }
            complete_ = true;
            owner_alive = owner_alive_;
            waiter = std::exchange(async_waiter_, {});
            if (!owner_alive && report_failure_) {
                unobserved = failure_;
            }
        }
        completed_.notify_all();
        if (waiter.valid()) {
            (void)waiter.complete();
        }
        report(std::move(unobserved));
        return owner_alive;
    }

    void complete_failure(std::exception_ptr failure, bool report_failure = true) noexcept {
        stage_failure(std::move(failure), report_failure);
        (void)publish_completion();
    }

    [[nodiscard]] std::exception_ptr take_failure() {
        std::unique_lock lock(mutex_);
        if (!complete_) {
            require_foreign_thread();
            completed_.wait(lock, [this] {
                return complete_;
            });
        }
        if (!owner_alive_) {
            throw std::logic_error("root task result was already consumed");
        }
        owner_alive_ = false;
        return failure_;
    }

private:
    void require_foreign_thread() const {
        if (worker_.is_current() || worker_ref::current().valid()) {
            throw std::logic_error("cannot wait for a root task on a worker thread");
        }
    }

    void report(std::exception_ptr failure) const noexcept {
        if (!failure) {
            return;
        }
        report_root_task_failure(loop_, std::move(failure));
    }

    worker_ref worker_;
    std::weak_ptr<event_loop_state> loop_;
    mutable std::mutex mutex_;
    mutable std::condition_variable completed_;
    std::exception_ptr failure_;
    one_shot_completion<void> async_waiter_;
    bool complete_{false};
    bool owner_alive_{true};
    bool report_failure_{true};
};

struct root_task_void_result final {};

template <typename t_type>
class root_result_state {
public:
    root_result_state(worker_ref worker_value, std::weak_ptr<event_loop_state> loop_value = {}) noexcept :
        completion_(std::move(worker_value), std::move(loop_value)) {}

    root_result_state(const root_result_state&) = delete;
    root_result_state& operator=(const root_result_state&) = delete;
    root_result_state(root_result_state&&) = delete;
    root_result_state& operator=(root_result_state&&) = delete;
    ~root_result_state() = default;

    // The type-independent completion protocol; only the result is typed here.
    [[nodiscard]] root_task_completion& completion() noexcept {
        return completion_;
    }
    [[nodiscard]] const root_task_completion& completion() const noexcept {
        return completion_;
    }

    template <typename value_type>
        requires(!std::is_void_v<t_type> && std::same_as<std::remove_cvref_t<value_type>, std::remove_cv_t<t_type>>)
    void stage_value(value_type&& value) {
        value_.emplace(std::forward<value_type>(value));
    }

    void complete_success() noexcept
        requires std::is_void_v<t_type>
    {
        (void)completion_.publish_completion();
    }

    void complete_failure(std::exception_ptr failure, bool report_failure = true) noexcept {
        completion_.complete_failure(std::move(failure), report_failure);
    }

    t_type take_value() {
        auto failure = completion_.take_failure();
        if (failure) {
            std::rethrow_exception(failure);
        }
        if constexpr (!std::is_void_v<t_type>) {
            struct retire_value final {
                explicit retire_value(std::optional<t_type>& value) noexcept :
                    value_(value) {}
                retire_value(const retire_value&) = delete;
                retire_value& operator=(const retire_value&) = delete;
                ~retire_value() {
                    value_.reset();
                }
                std::optional<t_type>& value_;
            } retire{value_};
            return std::move(*value_);
        }
    }

protected:
    void discard_staged_value() noexcept {
        if constexpr (!std::is_void_v<t_type>) {
            value_.reset();
        }
    }

private:
    root_task_completion completion_;
    [[no_unique_address]] std::conditional_t<std::is_void_v<t_type>, root_task_void_result, std::optional<t_type>> value_;
};

[[nodiscard]] inline std::shared_ptr<root_result_state<void>> make_root_void_result(worker_ref worker_value, std::weak_ptr<event_loop_state> loop_value = {}) {
    return std::make_shared<root_result_state<void>>(std::move(worker_value), std::move(loop_value));
}

template <typename t_type>
class root_task_state final : public root_result_state<t_type>, private worker_completion_node {
public:
    root_task_state(worker_ref worker_value, std::weak_ptr<event_loop_state> loop_value = {}) noexcept :
        root_result_state<t_type>(std::move(worker_value), std::move(loop_value)) {}

    root_task_state(worker_ref worker_value, std::weak_ptr<event_loop_state> loop_value, task<t_type>&& task_value, root_task_retirement&& lease_value) noexcept :
        root_result_state<t_type>(std::move(worker_value), std::move(loop_value)),
        retirement_lease_(std::move(lease_value)),
        task_(std::move(task_value)) {}

    void start(std::shared_ptr<root_task_state> self) noexcept {
        try {
            task_->prepare_direct_start();
            task_->set_completion(this, &root_task_state::on_complete);
            self_pin_ = std::move(self);
            task_->start();
        } catch (...) {
            const auto lease = std::move(retirement_lease_);
            self_pin_.reset();
            task_.reset();
            this->completion().complete_failure(std::current_exception());
        }
    }

    void abandon_unstarted() noexcept;

    template <typename callback_type>
        requires std::is_void_v<t_type>
    static void launch_worker_task(worker_ref worker_value, task<void>&& task_value, callback_type on_complete) {
        task_start_access::check_worker(task_value, &worker_value);
        struct runner final : worker_completion_node {
            runner(worker_ref worker_in, task<void> task_in, callback_type on_complete_in) :
                worker_(std::move(worker_in)),
                task_(std::move(task_in)),
                on_complete_(std::move(on_complete_in)) {}

            static void on_complete(void* raw) noexcept {
                auto* const self = static_cast<runner*>(raw);
                self->run_ = &deliver;
                const worker_ref worker = self->worker_;
                if (!worker.enqueue_completion(*self)) {
                    report_unhandled_failure("worker cleanup task", std::make_exception_ptr(std::logic_error("worker context detached during cleanup task")));
                    std::terminate();
                }
            }

            static void deliver(worker_completion_node* node) noexcept {
                std::unique_ptr<runner> self(static_cast<runner*>(node));
                self->task_.prepare_direct_completion();
                auto failure = self->task_.coroutine().promise().take_failure();
                self->task_.finish_direct_completion();
                auto callback = std::move(self->on_complete_);
                self.reset();
                callback(std::move(failure));
            }

            worker_ref worker_;
            task<void> task_;
            callback_type on_complete_;
        };
        auto owned = std::make_unique<runner>(std::move(worker_value), std::move(task_value), std::move(on_complete));
        auto* const raw = owned.get();
        raw->task_.prepare_direct_start();
        raw->task_.set_completion(raw, &runner::on_complete);
        owned.release();
        raw->task_.start();
    }

private:
    static void on_complete(void* raw) noexcept {
        auto* state = static_cast<root_task_state*>(raw);
        const worker_ref bound_worker = state->completion().worker();
        state->run_ = &root_task_state::run_completion;
        bound_worker.enqueue_completion_or_terminate(*state);
    }

    static void run_completion(worker_completion_node* node) noexcept {
        auto* const state = static_cast<root_task_state*>(node);
        auto self = std::move(state->self_pin_);
        // Hold the retirement lease past state->self_pin_ release and deliver
        // in a subsequent event-loop turn so frame teardown never runs inside
        // final_suspend and an abandoned result destructor on the worker can
        // still schedule cleanup.
        auto lease = std::move(self->retirement_lease_);
        self->deliver_and_retire();
        self.reset();
    }

    void deliver_and_retire() noexcept {
        task_->prepare_direct_completion();
        auto& promise = task_->coroutine().promise();
        if (auto failure = promise.take_failure()) {
            this->completion().stage_failure(std::move(failure));
        } else if constexpr (!std::is_void_v<t_type>) {
            try {
                this->stage_value(promise.take_value());
            } catch (...) {
                this->completion().stage_failure(std::current_exception());
            }
        }
        task_->finish_direct_completion();
        task_.reset();
        if (!this->completion().publish_completion()) {
            // An abandoned result is still ours to destroy. Its destructor
            // may schedule cleanup, so keep the retirement lease until it returns.
            this->discard_staged_value();
        }
    }

    root_task_retirement retirement_lease_;
    std::optional<task<t_type>> task_;
    std::shared_ptr<root_task_state> self_pin_;
};

}  // namespace detail

template <typename t_type>
class [[nodiscard]] root_task final {
public:
    root_task(const root_task&) = delete;
    root_task& operator=(const root_task&) = delete;

    root_task(root_task&&) noexcept = default;

    root_task& operator=(root_task&& other) noexcept {
        if (this != &other) {
            // The old result may own or replace the source during retirement.
            root_task incoming(std::move(other));
            state_.swap(incoming.state_);
        }
        return *this;
    }

    ~root_task() {
        reset();
    }

    [[nodiscard]] bool valid() const noexcept {
        return state_ && state_->completion().valid();
    }

    // True once the task has completed and its result has not been consumed.
    [[nodiscard]] bool ready() const noexcept {
        return state_ && state_->completion().valid_and_ready();
    }

    // Blocks a thread other than the loop's own until completion.
    void wait() const {
        require_state().completion().wait();
    }

    // Bounded wait(): returns whether the task completed in time. A relative
    // bound starts now; an absolute deadline that has passed only reports the
    // current state.
    [[nodiscard]] bool wait_for(operation_timeout timeout) const {
        return require_state().completion().wait_until(timeout.deadline_from(std::chrono::steady_clock::now()));
    }

    // Consumes the result, so only an rvalue extracts it:
    // std::move(root).take_value(). User result moves run without the state
    // mutex and may re-enter this root_task. The object must remain alive for
    // the entire synchronous call; replacing its owned state during a move is
    // supported.
    [[nodiscard]] task<t_type> await(const worker_ref& caller, operation_options options = {}) && {
        return await_impl(std::move(*this), caller, std::move(options));
    }
    void await(const worker_ref&, operation_options = {}) & = delete;
    void await(const worker_ref&, operation_options = {}) const& = delete;
    void await(const worker_ref&, operation_options = {}) const&& = delete;

    [[nodiscard]] t_type take_value() &&
        requires(!std::is_void_v<t_type>)
    {
        return take_result();
    }
    void take_value() &&
        requires std::is_void_v<t_type>
    {
        take_result();
    }
    void take_value() & = delete;
    void take_value() const& = delete;
    void take_value() const&& = delete;

private:
    explicit root_task(std::shared_ptr<detail::root_result_state<t_type>> state_value) noexcept :
        state_(std::move(state_value)) {}

    [[nodiscard]] static task<t_type> await_impl(root_task owner, worker_ref caller, operation_options options) {
        if (!caller.is_current()) {
            throw std::logic_error("root task await must run on its caller worker");
        }
        if (!owner.valid()) {
            throw std::logic_error("root task has no state");
        }
        if (!owner.ready()) {
            auto [done_completion, done_receiver] = make_one_shot<void>(caller);
            if (owner.state_->completion().attach_async_waiter(std::move(done_completion))) {
                const auto waited = co_await done_receiver.wait(std::move(options));
                if (!waited.has_value()) {
                    if (waited.status() == wait_status::timed_out) {
                        throw std::runtime_error("root task await timed out");
                    }
                    if (waited.status() == wait_status::cancelled) {
                        throw std::runtime_error("root task await was cancelled");
                    }
                    throw std::runtime_error("caller worker is stopping while awaiting root task");
                }
            }
        }
        if constexpr (std::is_void_v<t_type>) {
            std::move(owner).take_value();
            co_return;
        } else {
            co_return std::move(owner).take_value();
        }
    }

    t_type take_result() {
        if (!state_) {
            throw std::logic_error("root task has no result");
        }
        auto state_value = state_;
        struct retire_state final {
            explicit retire_state(std::shared_ptr<detail::root_result_state<t_type>>& state, const std::shared_ptr<detail::root_result_state<t_type>>& expected) noexcept :
                state_(state),
                expected_(expected) {}
            retire_state(const retire_state&) = delete;
            retire_state& operator=(const retire_state&) = delete;
            ~retire_state() {
                if (state_ == expected_ && !expected_->completion().valid()) {
                    state_.reset();
                }
            }
            std::shared_ptr<detail::root_result_state<t_type>>& state_;
            const std::shared_ptr<detail::root_result_state<t_type>>& expected_;
        } retire{state_, state_value};
        return state_value->take_value();
    }

    [[nodiscard]] const detail::root_result_state<t_type>& require_state() const {
        if (!state_) {
            throw std::logic_error("root task has no state");
        }
        return *state_;
    }

    void reset() noexcept {
        if (auto state_value = std::exchange(state_, nullptr)) {
            state_value->completion().abandon();
        }
    }

    std::shared_ptr<detail::root_result_state<t_type>> state_;
    friend struct detail::root_task_access;
};

namespace detail {
// event_loop::submit and the web worker runtime both adopt a completed
// launch's state into its public handle.
struct root_task_access final {
    template <typename t_type>
    [[nodiscard]] static root_task<t_type> make(std::shared_ptr<root_result_state<t_type>> state) noexcept {
        return root_task<t_type>(std::move(state));
    }

    template <typename t_type>
    [[nodiscard]] static root_task<t_type> make(std::shared_ptr<root_task_state<t_type>> state) noexcept {
        return root_task<t_type>(std::shared_ptr<root_result_state<t_type>>(std::move(state)));
    }
};

class event_loop_stop_listener;
template <typename t_type>
struct root_task_launch_guard;
}  // namespace detail

// Failure of an admitted root task whose launch was discarded because the
// loop stopped before running it; status() carries its post_status.
class event_loop_submit_rejected final : public std::runtime_error {
public:
    [[nodiscard]] post_status status() const noexcept {
        return status_;
    }

private:
    friend class event_loop;
    template <typename>
    friend class detail::root_task_state;

    explicit event_loop_submit_rejected(post_status status);

    post_status status_;
};

// The outcome of event_loop::submit(): accepted owns the started
// root_task (value()/take_value()); a rejection owns the unconsumed cold task
// (rejected()/take_rejected()) with its post_status.
template <typename t_type>
using event_loop_submit_result = delivery_result<task<t_type>, post_status, post_status::accepted, root_task<t_type>>;

namespace detail {

template <typename t_type>
inline void root_task_state<t_type>::abandon_unstarted() noexcept {
    // Retire the cold frame and publish completion before letting the loop retire.
    const auto lease = std::move(retirement_lease_);
    task_.reset();
    std::exception_ptr failure;
    try {
        failure = std::make_exception_ptr(event_loop_submit_rejected(post_status::stopping));
    } catch (...) {
        failure = std::current_exception();
    }
    this->completion().complete_failure(std::move(failure));
}

// drain() destroys remaining queue closures without invoking them when
// a posted task throws. Own that destructor path so wait()/take_value() cannot
// hang and an unobserved failure still reaches the loop sink.
template <typename t_type>
struct root_task_launch_guard final {
    std::shared_ptr<detail::root_task_state<t_type>> completion_;

    explicit root_task_launch_guard(std::shared_ptr<detail::root_task_state<t_type>> state_value) noexcept :
        completion_(std::move(state_value)) {}
    root_task_launch_guard(const root_task_launch_guard&) = delete;
    root_task_launch_guard& operator=(const root_task_launch_guard&) = delete;
    root_task_launch_guard(root_task_launch_guard&&) noexcept = default;
    root_task_launch_guard& operator=(root_task_launch_guard&&) = delete;
    ~root_task_launch_guard() {
        if (completion_ != nullptr) {
            completion_->abandon_unstarted();
        }
    }
    [[nodiscard]] std::shared_ptr<detail::root_task_state<t_type>> take() noexcept {
        return std::exchange(completion_, nullptr);
    }
};

}  // namespace detail

class event_loop_stop_registration final {
public:
    event_loop_stop_registration() noexcept = default;
    ~event_loop_stop_registration();

    event_loop_stop_registration(const event_loop_stop_registration&) = delete;
    event_loop_stop_registration& operator=(const event_loop_stop_registration&) = delete;
    event_loop_stop_registration(event_loop_stop_registration&&) noexcept = default;
    event_loop_stop_registration& operator=(event_loop_stop_registration&& other) noexcept;

    [[nodiscard]] bool registered() const noexcept;
    void reset() noexcept;

private:
    explicit event_loop_stop_registration(std::shared_ptr<detail::event_loop_stop_listener> listener_value) noexcept;

    std::shared_ptr<detail::event_loop_stop_listener> listener_;
    friend class event_loop;
};

// A stable handle to one Ruvia runtime. event_loop does not own a thread:
// event_loop_pool or event_loop_attachment owns and drives the runtime that
// produced it. For native Asio interop (asio_context, asio_executor,
// event_loop_attachment), include "asio_bridge.h".
class event_loop final {
public:
    event_loop() noexcept = default;

    [[nodiscard]] bool valid() const noexcept;

    // The loop's worker endpoint: admission state, identity, posting, timers,
    // and the completion lane. The worker_ref must not outlive its loop owner.
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

    // Reports a terminal runtime failure without throwing on the caller's
    // thread. Pool owners retain the first failure for join(); attachments
    // route it to their configured failure callback or the unhandled-failure
    // diagnostic, then retire without throwing from the host's run().
    void report_failure(std::exception_ptr failure) const noexcept;

    // Loop-level cold-path cleanup of an already owned resource; it belongs
    // to no admitted operation and is not new business work. Bypasses bounded
    // admission but takes retirement protection, so it can still return false
    // after retirement has begun. Accepted callbacks and their owned inputs
    // retire before the loop can release its execution context. Contrast
    // worker_ref::defer_completion(), the completion, cancellation, and
    // resume lane of an operation the worker already admitted.
    // Does not move or copy fn if retirement protection cannot be acquired.
    template <typename fn_type>
        requires std::constructible_from<std::decay_t<fn_type>, fn_type&&> && move_only_function_target<void(), fn_type>
    [[nodiscard]] bool defer_cleanup(fn_type&& fn) const {
        if (detail::is_null_callable(fn)) {
            throw std::invalid_argument("event loop cleanup must be callable");
        }
        const event_loop snapshot = *this;
        return snapshot.defer_cleanup_task([&fn] {
            return move_only_function<void()>(std::forward<fn_type>(fn));
        });
    }

    // Submits one lazy task on this loop. Accepted: the loop owns the started
    // coroutine until completion and the result holds its structured
    // completion owner; abandoning that root_task never destroys a suspended
    // frame, and an abandoned failure is routed to the loop failure sink.
    // Rejected: a full admission queue (queue_full) or a stopping or retired
    // loop (stopping) returns the unconsumed cold task without allocating.
    // A live scoped task requires its bound worker at submission and as
    // the admitted destination; an affinity error throws without moving it.
    // Allocation for an admitted task may throw.
    template <typename t_type>
    [[nodiscard]] event_loop_submit_result<t_type> submit(task<t_type>&& task_value) const {
        using result_type = event_loop_submit_result<t_type>;
        detail::root_task_retirement retirement_lease(state_);
        if (!retirement_lease) {
            detail::task_start_access::check_worker(task_value);
            return detail::delivery_access::reject<result_type>(post_status::stopping, std::move(task_value));
        }
        const auto bound_worker = worker();
        const std::weak_ptr<detail::event_loop_state> loop = state_;
        std::shared_ptr<detail::root_task_state<t_type>> completion;
        auto launch_root = [&]() -> move_only_function<void()> {
            detail::task_start_access::check_worker(task_value, &bound_worker);
            completion = std::make_shared<detail::root_task_state<t_type>>(bound_worker, loop, std::move(task_value), std::move(retirement_lease));
            return [launch = detail::root_task_launch_guard<t_type>(completion)]() mutable {
                auto state_value = launch.take();
                auto* raw_state = state_value.get();
                raw_state->start(std::move(state_value));
            };
        };
        // post_factory calls this synchronously; borrow it to fit inline.
        const auto status = bound_worker.post_factory(std::ref(launch_root));
        if (status != post_status::accepted) {
            detail::task_start_access::check_worker(task_value);
            return detail::delivery_access::reject<result_type>(status, std::move(task_value));
        }
        return detail::delivery_access::accept<result_type>(detail::root_task_access::make(std::move(completion)));
    }

    // Stop cleanup is asynchronous and joined before runtime retirement. The
    // callable owner remains address-stable until its returned task and
    // completion handler have both finished. Resetting, replacing or destroying
    // the registration only unregisters cleanup that has not started.
    // Cancelling an unstarted callback moves and destroys its target outside
    // the listener lock; those operations may request loop stop.
    template <typename fn_type>
        requires std::constructible_from<std::decay_t<fn_type>, fn_type&&> && std::move_constructible<std::decay_t<fn_type>> && std::invocable<std::decay_t<fn_type>&> && std::same_as<std::invoke_result_t<std::decay_t<fn_type>&>, task<void>>
    [[nodiscard]] event_loop_stop_registration on_stop(fn_type&& fn) const {
        const event_loop snapshot = *this;
        return snapshot.register_stop_callback(move_only_function<task<void>()>(std::forward<fn_type>(fn)));
    }

private:
    explicit event_loop(std::shared_ptr<detail::event_loop_state> state_value) noexcept;
    [[nodiscard]] event_loop_stop_registration register_stop_callback(move_only_function<task<void>()> callback) const;
    [[nodiscard]] bool defer_cleanup_task(move_only_function<move_only_function<void()>()> prepare) const;

    std::shared_ptr<detail::event_loop_state> state_;
    friend struct detail::event_loop_access;
    friend class event_loop_pool;
    friend class event_loop_attachment;
    friend class event_loop_runner_guard;
    friend class worker_runtime;
};

struct event_loop_pool_options final {
    std::size_t loop_count_{0};
    std::size_t queue_capacity_{1024};
    worker_io_policy io_policy_{worker_io_policy::single_owner};
    // Pool shared by every loop for run_blocking() and client host lookups.
    // Options make this pool own one; a pointer borrows a caller-owned pool
    // that must outlive this pool; nullptr leaves the loops without one.
    std::variant<blocking_pool_options, blocking_pool*> blocking_pool_{blocking_pool_options{.thread_count_ = 1}};
};

class event_loop_pool final {
public:
    explicit event_loop_pool(event_loop_pool_options options = {});
    ~event_loop_pool();

    event_loop_pool(const event_loop_pool&) = delete;
    event_loop_pool& operator=(const event_loop_pool&) = delete;
    event_loop_pool(event_loop_pool&&) = delete;
    event_loop_pool& operator=(event_loop_pool&&) = delete;

    void start();
    // Closes admission on every loop without waiting; safe from any thread.
    void request_stop() noexcept;
    // Stops the pool and waits for every worker to finish its managed cleanup.
    // If join() happens before start(), it creates short-lived owner threads to
    // drain accepted work and run stop callbacks. Loop handles become invalid
    // once joined. A member worker, a shutdown observer, the joining thread's
    // diagnostics, or a caller whose own thread or reservation would have to
    // drain gets logic_error before join changes the pool's state.
    void join();

    [[nodiscard]] std::size_t loop_count() const noexcept;
    [[nodiscard]] event_loop loop(std::size_t index) const;
    [[nodiscard]] event_loop next_loop() noexcept;
    [[nodiscard]] event_loop loop_for(std::uint64_t key) const noexcept;
    [[nodiscard]] event_loop loop_for(std::string_view key) const noexcept;

private:
    struct impl_type;
    std::shared_ptr<impl_type> impl_;
};

}  // namespace ruvia
