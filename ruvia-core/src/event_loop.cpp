#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

#include <asio/io_context.hpp>

#include "event_loop_state.h"
#include "join_dependency.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_completion_node.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_wait.h"
#include "worker_capacity.h"
#include "worker_dispatcher.h"

namespace ruvia {

namespace detail {

event_loop_blocking_pool resolve_blocking_pool(const std::variant<blocking_pool_options, blocking_pool*>& choice) {
    if (const auto* const borrowed = std::get_if<blocking_pool*>(&choice)) {
        return *borrowed;
    }
    return std::make_shared<blocking_pool>(std::get<blocking_pool_options>(choice));
}

blocking_pool* observe_blocking_pool(const event_loop_blocking_pool& pool) noexcept {
    if (const auto* const owner = std::get_if<std::shared_ptr<blocking_pool>>(&pool)) {
        return owner->get();
    }
    return std::get<blocking_pool*>(pool);
}

// The callback owner is kept alive by the embedded completion node until both
// the returned task frame and its completion chain have retired.
class event_loop_stop_listener final : public std::enable_shared_from_this<event_loop_stop_listener>, private worker_completion_node {
public:
    event_loop_stop_listener(worker_ref worker_value, move_only_function<task<void>()> callback_value, std::weak_ptr<event_loop_state> loop) :
        worker_(std::move(worker_value)),
        callback_(std::move(callback_value)),
        loop_(std::move(loop)) {}

    void install_shutdown_registration() {
        if (!worker_.register_shutdown(shared_from_this(), &event_loop_stop_listener::shutdown_registration_)) {
            throw std::runtime_error("cannot register a stop callback on a stopping event loop");
        }
    }

    void cancel() noexcept {
        std::shared_ptr<event_loop_state> active_loop;
        {
            const std::lock_guard lock(mutex_);
            if (phase_ == phase::started || phase_ == phase::completed || phase_ == phase::cancelled) {
                return;
            }
            phase_ = phase::cancelled;
            active_loop.swap(active_loop_);
        }
        // Once cancelled, neither the stop notification nor a deferred
        // start can touch the callback while its target moves or retires.
        auto abandoned = std::move(callback_);
        abandoned = nullptr;
        if (active_loop) {
            active_loop->finish_work();
        }
    }

    [[nodiscard]] bool registered() const noexcept {
        if (!worker_.valid()) {
            return false;
        }
        const std::lock_guard lock(mutex_);
        return phase_ != phase::completed && phase_ != phase::cancelled;
    }

    void worker_stopping() noexcept {
        auto loop = loop_.lock();
        if (!loop) {
            return;
        }
        {
            const std::lock_guard lock(mutex_);
            if (phase_ != phase::registered) {
                return;
            }
            if (!loop->try_begin_work(loop_work::stop_callback)) {
                std::terminate();
            }
            active_loop_.swap(loop);
            phase_ = phase::queued;
        }
        worker_ref_access::defer_or_terminate(worker_, [self = shared_from_this()]() mutable noexcept {
            self->start_callback(std::move(self));
        });
    }

private:
    enum class phase : std::uint8_t {
        registered,
        queued,
        started,
        completed,
        cancelled,
    };

    static void on_task_complete(void* raw) noexcept {
        auto* const self = static_cast<event_loop_stop_listener*>(raw);
        const worker_ref bound_worker = self->worker_;
        self->run_ = &event_loop_stop_listener::deliver_task_completion;
        bound_worker.enqueue_completion_or_terminate(*self);
    }

    static void deliver_task_completion(worker_completion_node* node) noexcept {
        auto* const self_raw = static_cast<event_loop_stop_listener*>(node);
        auto self = std::move(self_raw->self_pin_);
        self->task_->prepare_direct_completion();
        auto failure = self->task_->coroutine().promise().take_failure();
        self->task_->finish_direct_completion();
        self->task_.reset();
        self->finish_callback(std::move(failure));
    }

    void finish_callback(std::exception_ptr failure) noexcept {
        auto active_loop = std::move(active_loop_);
        {
            const std::lock_guard lock(mutex_);
            phase_ = phase::completed;
        }
        if (failure != nullptr) {
            active_loop->route_failure(std::move(failure), "event loop stop callback");
        }
        callback_ = nullptr;
        active_loop->finish_work();
    }

    void start_callback(std::shared_ptr<event_loop_stop_listener> self) noexcept {
        {
            const std::lock_guard lock(mutex_);
            if (phase_ != phase::queued) {
                return;
            }
            phase_ = phase::started;
        }
        try {
            auto task_value = callback_();
            task_start_access::check_worker(task_value, &worker_);
            task_value.prepare_direct_start();
            task_.emplace(std::move(task_value));
            self_pin_ = std::move(self);
            task_->set_completion(this, &event_loop_stop_listener::on_task_complete);
            task_->start();
        } catch (...) {
            task_.reset();
            finish_callback(std::current_exception());
        }
    }

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    // Protects phase_ and the retirement pin until cancellation or start claims it.
    mutable std::mutex mutex_;
    phase phase_{phase::registered};
    move_only_function<task<void>()> callback_;
    std::weak_ptr<event_loop_state> loop_;
    std::shared_ptr<event_loop_state> active_loop_;
    std::optional<task<void>> task_;
    std::shared_ptr<event_loop_stop_listener> self_pin_;
};

event_loop_state::event_loop_state(std::size_t queue_capacity, worker_io_policy io_policy, event_loop_blocking_pool pool) :
    blocking_pool_(std::move(pool)),
    context_ownership_(std::in_place_type<worker_runtime>, worker_runtime_options{.queue_capacity_ = queue_capacity, .io_policy_ = io_policy, .blocking_pool_ = observe_blocking_pool(blocking_pool_)}),
    io_context_(owned_runtime().dispatcher().io_context()),
    executor_(io_context_.get_executor()),
    dispatcher_(owned_runtime().dispatcher()),
    worker_(owned_runtime().worker()) {}

event_loop_state::event_loop_state(worker_runtime& runtime) :
    context_ownership_(std::in_place_type<borrowed_runtime>, runtime.impl_),
    io_context_(runtime.dispatcher().io_context()),
    executor_(io_context_.get_executor()),
    dispatcher_(runtime.dispatcher()),
    worker_(runtime.worker()) {}

event_loop_state::event_loop_state(asio::io_context& external_context, worker_queue_capacity queue_capacity, event_loop_blocking_pool pool, move_only_function<void(std::exception_ptr) noexcept> failure) :
    blocking_pool_(std::move(pool)),
    context_ownership_(std::in_place_type<attached_context>, external_context, queue_capacity, observe_blocking_pool(blocking_pool_), std::move(failure)),
    io_context_(external_context),
    executor_(external_context.get_executor()),
    dispatcher_(*std::get_if<attached_context>(&context_ownership_)->dispatcher_),
    worker_(std::get_if<attached_context>(&context_ownership_)->worker_) {}

void event_loop_state::attach(const std::shared_ptr<event_loop_state>& self) {
    auto& attached = *std::get_if<attached_context>(&context_ownership_);
    const auto report_failure = [weak = weak_from_this()](std::exception_ptr failure) noexcept {
        if (const auto state = weak.lock()) {
            state->report_attached_failure(std::move(failure));
        } else {
            report_unhandled_failure("attached event loop failure after retirement", std::move(failure));
        }
    };
    failure_sink_ = report_failure;
    attached.stop_.configure({
        // Only stop() requests this chain, so its gate is already sealing.
        // Joining it keeps the chain from finalizing before the gate drains.
        .stop_admission_ =
            [this]() noexcept {
        complete_stop_admission();
    },
        // Releasing the claim can destroy this state together with its chain;
        // the chain then releases its work guard on the still-running context.
        .finalize_ = [this, &attached]() noexcept {
        dispatcher_.retire_context([this, &attached] {
            attached.claim_.release(this);
        });
    },
    });
    attached.claim_.retain(self);
    try {
        dispatcher_.enable_external_runner(report_failure);
    } catch (...) {
        attached.claim_.release(this);
        throw;
    }
}

void event_loop_state::track_stop_listener(const std::shared_ptr<event_loop_stop_listener>& listener) {
    auto* const attached = std::get_if<attached_context>(&context_ownership_);
    if (attached == nullptr) {
        return;
    }
    const std::lock_guard lock(attached->stop_listeners_mutex_);
    if (attached->stop_listeners_.size() == attached->stop_listeners_.capacity()) {
        std::erase_if(attached->stop_listeners_, [](const std::weak_ptr<event_loop_stop_listener>& entry) noexcept {
            return entry.expired();
        });
    }
    attached->stop_listeners_.emplace_back(listener);
}

void event_loop_state::cancel_unstarted_stop_listeners(attached_context& attached) noexcept {
    std::vector<std::weak_ptr<event_loop_stop_listener>> tracked;
    {
        const std::lock_guard lock(attached.stop_listeners_mutex_);
        tracked.swap(attached.stop_listeners_);
    }
    for (const auto& weak_listener : tracked) {
        if (const auto listener = weak_listener.lock()) {
            listener->cancel();
        }
    }
}

void event_loop_state::shutdown_external_context() noexcept {
    // Only attach() retains a state with this service, so it is an attached loop.
    auto& attached = *std::get_if<attached_context>(&context_ownership_);
    {
        const std::lock_guard lock(retirement_mutex_);
        phase_ = retirement_phase::closed;
    }
    attached.stop_.abandon();
    // Drain/abandon queued cold root tasks and unstarted stop listeners
    // before validating remaining retirement work.
    dispatcher_.detach_context();
    dispatcher_.wait_for_reservations();
    cancel_unstarted_stop_listeners(attached);
    {
        const std::lock_guard lock(retirement_mutex_);
        if (pending_work_ == 0) {
            return;
        }
    }
    // Their frames and leases are owned by started tasks, started stop
    // callbacks, or cleanup handlers that this shutdown destroys without
    // running; nothing can retire them safely.
    std::exception_ptr failure;
    try {
        failure = std::make_exception_ptr(std::logic_error("io_context destroyed while its attached event loop still had root tasks, stop callbacks, or cleanup pending; keep running the context until the attachment retires"));
    } catch (...) {
        failure = std::current_exception();
    }
    report_unhandled_failure("attached event loop", std::move(failure));
    std::terminate();
}

void event_loop_state::install_shutdown_registration() {
    if (!worker_.register_shutdown(shared_from_this(), &event_loop_state::shutdown_registration_)) {
        throw std::runtime_error("cannot register an event loop on a stopping worker");
    }
}

void event_loop_state::worker_stopping_complete() noexcept {
    stop();
}

void event_loop_state::route_failure(std::exception_ptr failure, const char* unbound_context) noexcept {
    if (failure_sink_) {
        failure_sink_(std::move(failure));
        return;
    }
    report_unhandled_failure(unbound_context, std::move(failure));
}

void event_loop_state::report_attached_failure(std::exception_ptr failure) noexcept {
    stop();
    auto& receiver = std::get_if<attached_context>(&context_ownership_)->failure_;
    if (!receiver) {
        report_unhandled_failure("attached event loop failure", std::move(failure));
        return;
    }
    receiver(std::move(failure));
}

void event_loop_state::fail_teardown_start(std::exception_ptr failure) noexcept {
    route_failure(std::move(failure), "event loop teardown startup");
    std::terminate();
}

bool event_loop_state::try_begin_work(loop_work kind) noexcept {
    const std::lock_guard lock(retirement_mutex_);
    if (phase_ == retirement_phase::closed ||
        (kind == loop_work::root && phase_ != retirement_phase::open) ||
        (kind == loop_work::stop_callback && phase_ == retirement_phase::sealed)) {
        return false;
    }
    ++pending_work_;
    return true;
}

void event_loop_state::finish_work() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        if (pending_work_ == 0) {
            std::terminate();
        }
        if (--pending_work_ != 0 || phase_ != retirement_phase::sealed) {
            return;
        }
        phase_ = retirement_phase::closed;
    }
    defer_finalize_stop();
}

void event_loop_state::stop() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        if (phase_ != retirement_phase::open) {
            return;
        }
        phase_ = retirement_phase::stopping;
    }
    if (auto* attached = std::get_if<attached_context>(&context_ownership_)) {
        attached->stop_.request_stop(weak_from_this());
    } else if (auto* borrowed = std::get_if<borrowed_runtime>(&context_ownership_)) {
        worker_runtime::request_stop(borrowed->impl_);
    } else {
        owned_runtime().request_stop();
    }
}

void event_loop_state::complete_stop_admission() noexcept {
    stop();
    if (!worker_.valid()) {
        return;
    }
    const std::weak_ptr<event_loop_state> weak = weak_from_this();
    try {
        // A detached context ran shutdown_external_context(), which already
        // retired the stop chain this would seal.
        (void)dispatcher_.when_idle([weak] {
            if (const auto idle_state = weak.lock()) {
                idle_state->seal_retirement();
            }
        });
    } catch (...) {
        if (!worker_.valid()) {
            return;
        }
        fail_teardown_start(std::current_exception());
    }
}

void event_loop_state::seal_retirement() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        if (phase_ != retirement_phase::stopping) {
            return;
        }
        if (pending_work_ != 0) {
            phase_ = retirement_phase::sealed;
            return;
        }
        phase_ = retirement_phase::closed;
    }
    defer_finalize_stop();
}

void event_loop_state::defer_finalize_stop() noexcept {
    try {
        // A detached context ran shutdown_external_context(), which
        // already abandoned the stop chain this would finalize.
        (void)worker_.defer_completion([state_value = shared_from_this()] {
            state_value->finalize_stop();
        });
    } catch (...) {
        fail_teardown_start(std::current_exception());
    }
}

void event_loop_state::finalize_stop() noexcept {
    if (auto* attached = std::get_if<attached_context>(&context_ownership_)) {
        attached->stop_.finalize(weak_from_this());
    } else if (auto* borrowed = std::get_if<borrowed_runtime>(&context_ownership_)) {
        worker_runtime::finish_loop_stop_admission(borrowed->impl_);
    } else {
        owned_runtime().finalize();
    }
}

void report_root_task_failure(const std::weak_ptr<event_loop_state>& loop, std::exception_ptr failure) noexcept {
    if (const auto state_value = loop.lock()) {
        state_value->route_failure(std::move(failure), "unobserved event-loop root task");
        return;
    }
    report_unhandled_failure("unobserved event-loop root task", std::move(failure));
}

root_task_completion::root_task_completion(worker_ref worker_value, std::weak_ptr<event_loop_state> loop_value) noexcept :
    worker_(std::move(worker_value)),
    loop_(std::move(loop_value)) {}

root_task_completion::~root_task_completion() = default;

void root_task_completion::require_foreign_thread() const {
    if (worker_.is_current() || worker_ref::current().valid()) {
        throw std::logic_error("cannot wait for a root task on a worker thread");
    }
}

void root_task_completion::report(std::exception_ptr failure) const noexcept {
    if (!failure) {
        return;
    }
    report_root_task_failure(loop_, std::move(failure));
}

bool root_task_completion::valid() const noexcept {
    const std::lock_guard lock(mutex_);
    return owner_alive_;
}

bool root_task_completion::ready() const noexcept {
    const std::lock_guard lock(mutex_);
    return complete_;
}

bool root_task_completion::valid_and_ready() const noexcept {
    const std::lock_guard lock(mutex_);
    return owner_alive_ && complete_;
}

void root_task_completion::wait() const {
    require_foreign_thread();
    std::unique_lock lock(mutex_);
    completed_.wait(lock, [this] {
        return complete_;
    });
}

bool root_task_completion::wait_until(std::chrono::steady_clock::time_point deadline) const {
    require_foreign_thread();
    std::unique_lock lock(mutex_);
    return completed_.wait_until(lock, deadline, [this] {
        return complete_;
    });
}

void root_task_completion::abandon() noexcept {
    std::exception_ptr unobserved;
    root_task_waiter* wake_target = nullptr;
    {
        const std::lock_guard lock(mutex_);
        if (!owner_alive_) {
            return;
        }
        owner_alive_ = false;
        if (auto* const waiter = std::exchange(async_waiter_, nullptr)) {
            wake_target = waiter->complete_result(wait_result<void>::from_status(wait_status::closed)) ? waiter : nullptr;
        }
        if (complete_ && report_failure_) {
            unobserved = failure_;
        }
    }
    if (wake_target != nullptr) {
        wake_target->wake();
    }
    report(std::move(unobserved));
}

void root_task_completion::stage_failure(std::exception_ptr failure, bool report_failure) noexcept {
    const std::lock_guard lock(mutex_);
    if (complete_) {
        std::terminate();
    }
    failure_ = std::move(failure);
    report_failure_ = report_failure;
}

bool root_task_completion::publish_completion() noexcept {
    std::exception_ptr unobserved;
    bool owner_alive;
    root_task_waiter* wake_target = nullptr;
    {
        const std::lock_guard lock(mutex_);
        if (complete_) {
            std::terminate();
        }
        complete_ = true;
        owner_alive = owner_alive_;
        if (auto* const waiter = std::exchange(async_waiter_, nullptr)) {
            wake_target = waiter->complete_result(wait_result<void>::from_value()) ? waiter : nullptr;
        }
        if (!owner_alive && report_failure_) {
            unobserved = failure_;
        }
    }
    completed_.notify_all();
    if (wake_target != nullptr) {
        wake_target->wake();
    }
    report(std::move(unobserved));
    return owner_alive;
}

void root_task_completion::complete_failure(std::exception_ptr failure, bool report_failure) noexcept {
    stage_failure(std::move(failure), report_failure);
    (void)publish_completion();
}

std::exception_ptr root_task_completion::take_failure() {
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

void root_task_completion::worker_stopping() noexcept {
    root_task_waiter* wake_target = nullptr;
    {
        const std::lock_guard lock(mutex_);
        caller_stopping_ = true;
        if (auto* const waiter = std::exchange(async_waiter_, nullptr)) {
            wake_target = waiter->complete_result(wait_result<void>::from_status(wait_status::worker_stopping)) ? waiter : nullptr;
        }
    }
    if (wake_target != nullptr) {
        wake_target->wake();
    }
}

root_task_waiter::root_task_waiter(std::shared_ptr<root_task_completion> completion_value, worker_ref caller_value, operation_options options) noexcept :
    completion_(std::move(completion_value)),
    caller_(std::move(caller_value)),
    wait_(std::move(options)) {}

root_task_waiter::~root_task_waiter() {
    wait_.reset_stop();
    if (!completion_) {
        return;
    }
    const std::lock_guard lock(completion_->mutex_);
    if (wait_.completion().unconsumed_after_suspend()) {
        std::terminate();
    }
    if (completion_->async_waiter_ == this) {
        completion_->async_waiter_ = nullptr;
    }
}

bool root_task_waiter::await_ready() {
    wait_.bounds().start(caller_, "root task await must run on its caller worker");
    {
        const std::lock_guard lock(completion_->mutex_);
        if (completion_->complete_ || !completion_->owner_alive_) {
            (void)complete_result(wait_result<void>::from_value());
            return true;
        }
        if (const auto ended = wait_.bounds().ended()) {
            (void)complete_result(wait_result<void>::from_status(*ended));
            return true;
        }
    }
    if (!caller_.register_shutdown(completion_, &root_task_completion::caller_shutdown_registration_)) {
        (void)complete_result(wait_result<void>::from_status(wait_status::worker_stopping));
        return true;
    }
    const std::lock_guard lock(completion_->mutex_);
    if (completion_->complete_ || !completion_->owner_alive_) {
        (void)complete_result(wait_result<void>::from_value());
        return true;
    }
    if (completion_->caller_stopping_) {
        (void)complete_result(wait_result<void>::from_status(wait_status::worker_stopping));
        return true;
    }
    if (const auto ended = wait_.bounds().ended()) {
        (void)complete_result(wait_result<void>::from_status(*ended));
        return true;
    }
    completion_->async_waiter_ = this;
    return false;
}

bool root_task_waiter::await_suspend(std::coroutine_handle<> continuation) {
    return suspend_bounded_wait<root_task_waiter, &root_task_waiter::on_end>(
        wait_,
        *this,
        continuation,
        bounded_wait_arm_mode::regular,
        [this](std::coroutine_handle<>) -> bool {
        const std::lock_guard lock(completion_->mutex_);
        if (completion_->async_waiter_ == this) {
            completion_->async_waiter_ = nullptr;
            throw;
        }
        // A completion or stop already detached this waiter and owns the outcome.
        return false;
    },
        [this](bool armed, auto&& suspend_here) noexcept -> bool {
        const std::lock_guard lock(completion_->mutex_);
        if (!armed && completion_->async_waiter_ == this) {
            completion_->async_waiter_ = nullptr;
            (void)complete_result(wait_result<void>::from_status(wait_status::worker_stopping));
        }
        const bool still_bounded = completion_->async_waiter_ == this;
        suspend_here();
        return still_bounded;
    });
}

void root_task_waiter::await_resume() {
    wait_.reset_stop();
    const auto waited = wait_.completion().take_value();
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

bool root_task_waiter::complete_result(wait_result<void>&& result_value) noexcept {
    return wait_.completion().complete(std::move(result_value));
}

void root_task_waiter::wake() noexcept {
    wait_.wake(caller_);
}

void root_task_waiter::on_end(wait_status status) noexcept {
    root_task_waiter* wake_target = nullptr;
    {
        const std::lock_guard lock(completion_->mutex_);
        if (completion_->async_waiter_ == this) {
            completion_->async_waiter_ = nullptr;
            wake_target = complete_result(wait_result<void>::from_status(status)) ? this : nullptr;
        }
    }
    if (wake_target != nullptr) {
        wake_target->wake();
    }
}

root_task_retirement::root_task_retirement(std::shared_ptr<event_loop_state> state) noexcept {
    if (state && state->try_begin_work(loop_work::root)) {
        state_ = std::move(state);
    }
}

root_task_retirement::~root_task_retirement() {
    if (state_) {
        state_->finish_work();
    }
}

template <>
void root_task_state<void>::launch_worker_task_impl(worker_ref worker_value, task<void>&& task_value, move_only_function<void(std::exception_ptr) noexcept> on_complete) {
    task_start_access::check_worker(task_value, &worker_value);
    struct runner final : worker_completion_node {
        runner(worker_ref worker_in, task<void> task_in, move_only_function<void(std::exception_ptr) noexcept> on_complete_in) :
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
        move_only_function<void(std::exception_ptr) noexcept> on_complete_;
    };
    auto owned = std::make_unique<runner>(std::move(worker_value), std::move(task_value), std::move(on_complete));
    auto* const raw = owned.get();
    raw->task_.prepare_direct_start();
    raw->task_.set_completion(raw, &runner::on_complete);
    owned.release();
    raw->task_.start();
}

}  // namespace detail

event_loop_stop_registration::event_loop_stop_registration(std::shared_ptr<detail::event_loop_stop_listener> listener_value) noexcept :
    listener_(std::move(listener_value)) {}

event_loop_submit_rejected::event_loop_submit_rejected(post_status status) :
    std::runtime_error(status == post_status::queue_full ? "event loop root task queue is full" : "event loop is stopping"),
    status_(status) {}

event_loop_stop_registration::~event_loop_stop_registration() {
    reset();
}

event_loop_stop_registration& event_loop_stop_registration::operator=(event_loop_stop_registration&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    // Commit the incoming listener before retiring a callback that may own
    // the source registration or reenter this destination.
    event_loop_stop_registration retired(std::move(other));
    listener_.swap(retired.listener_);
    return *this;
}

bool event_loop_stop_registration::registered() const noexcept {
    return listener_ != nullptr && listener_->registered();
}

void event_loop_stop_registration::reset() noexcept {
    if (auto listener = std::move(listener_)) {
        listener->cancel();
    }
}

event_loop_ref::event_loop_ref(std::shared_ptr<detail::event_loop_state> state_value) noexcept :
    state_(std::move(state_value)) {}

bool event_loop_ref::valid() const noexcept {
    return worker().valid();
}

const worker_ref& event_loop_ref::worker() const& noexcept {
    if (state_) {
        return state_->worker_;
    }
    static const worker_ref empty_worker;
    return empty_worker;
}

void event_loop_ref::report_failure(std::exception_ptr failure) const noexcept {
    if (!failure) {
        return;
    }
    if (const auto state_value = state_) {
        state_value->route_failure(std::move(failure), "event loop failure");
    } else {
        report_unhandled_failure("invalid event loop failure", std::move(failure));
    }
}

bool event_loop_ref::defer_cleanup_task(function_ref<move_only_function<void()>()> prepare) const {
    if (!state_ || !state_->try_begin_work(detail::loop_work::cleanup)) {
        return false;
    }
    struct cleanup_control final {
        // Destroy inputs and finish the retirement gate before releasing the
        // context owner. Do not rely on lambda capture member destruction order.
        std::shared_ptr<detail::event_loop_state> state_;
        move_only_function<void()> task_;

        explicit cleanup_control(std::shared_ptr<detail::event_loop_state> state_value) noexcept :
            state_(std::move(state_value)) {}
        cleanup_control(cleanup_control&&) noexcept = default;
        ~cleanup_control() {
            if (state_) {
                detail::function_access::retire_task(task_);
                state_->finish_work();
            }
        }
        void operator()() {
            task_();
        }
    };
    const detail::join_dependency reservation(state_->dispatcher_);
    cleanup_control control(state_);
    control.task_ = prepare();
    return state_->worker_.defer_completion(std::move(control));
}

event_loop_stop_registration event_loop_ref::register_stop_callback(move_only_function<task<void>()> callback_value) const {
    if (!valid()) {
        throw std::logic_error("cannot register a stop callback on an invalid event loop");
    }
    if (!callback_value) {
        throw std::invalid_argument("event loop stop callback must be callable");
    }
    if (!state_->worker_.accepting()) {
        throw std::runtime_error("cannot register a stop callback on a stopping event loop");
    }
    auto listener_value = std::make_shared<detail::event_loop_stop_listener>(state_->worker_, std::move(callback_value), state_);
    // Once linked, the worker may start this callback immediately. Complete
    // the fallible bookkeeping before publishing it to the shutdown registry.
    state_->track_stop_listener(listener_value);
    listener_value->install_shutdown_registration();
    return event_loop_stop_registration(std::move(listener_value));
}

}  // namespace ruvia
