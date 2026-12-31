#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

#include "event_loop/worker_loop_gate.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/root_task.h"
#include "ruvia/task.h"
#include "ruvia/worker_completion_node.h"
#include "ruvia/worker_ref.h"
#include "task/join_dependency.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

namespace detail {

worker_blocking_pool_holder resolve_blocking_pool(const std::variant<blocking_pool_options, blocking_pool*>& choice) {
    if (const auto* const borrowed = std::get_if<blocking_pool*>(&choice)) {
        return *borrowed;
    }
    return std::make_shared<blocking_pool>(std::get<blocking_pool_options>(choice));
}

blocking_pool* observe_blocking_pool(const worker_blocking_pool_holder& pool) noexcept {
    if (const auto* const owner = std::get_if<std::shared_ptr<blocking_pool>>(&pool)) {
        return owner->get();
    }
    return std::get<blocking_pool*>(pool);
}

void enqueue_root_completion(const std::shared_ptr<worker_dispatcher>& dispatcher, worker_completion_node& node) noexcept {
    if (!dispatcher || !dispatcher->enqueue_completion(node)) {
        std::terminate();
    }
}

std::shared_ptr<root_result_state<void>> make_root_void_result(const worker_ref& worker_value) {
    auto* const raw = worker_dispatcher::of(worker_value);
    auto dispatcher = raw ? raw->shared_from_this() : std::shared_ptr<worker_dispatcher>{};
    auto gate = dispatcher ? dispatcher->loop_gate() : std::shared_ptr<worker_loop_gate>{};
    return std::make_shared<root_result_state<void>>(std::move(dispatcher), std::move(gate));
}

class worker_stop_listener final : public std::enable_shared_from_this<worker_stop_listener> {
public:
    worker_stop_listener(worker_ref worker_value, move_only_function<task<void>()> callback_value, std::weak_ptr<worker_loop_gate> gate) :
        worker_(std::move(worker_value)),
        callback_(std::move(callback_value)),
        gate_(std::move(gate)) {}

    void install_shutdown_registration() {
        if (!worker_.register_shutdown(shared_from_this(), &worker_stop_listener::shutdown_registration_)) {
            throw std::runtime_error("cannot register a stop callback on a stopping worker");
        }
    }

    void cancel() noexcept {
        std::shared_ptr<worker_loop_gate> active_gate;
        {
            const std::lock_guard lock(mutex_);
            if (phase_ == phase::started || phase_ == phase::completed || phase_ == phase::cancelled) {
                return;
            }
            phase_ = phase::cancelled;
            active_gate.swap(active_gate_);
        }
        auto abandoned = std::move(callback_);
        abandoned = nullptr;
        if (active_gate) {
            active_gate->finish_work();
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
        auto gate = gate_.lock();
        if (!gate) {
            return;
        }
        {
            const std::lock_guard lock(mutex_);
            if (phase_ != phase::registered) {
                return;
            }
            if (!gate->try_begin_work(loop_work::stop_callback)) {
                std::terminate();
            }
            active_gate_.swap(gate);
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

    void finish_callback(std::exception_ptr failure) noexcept {
        auto active_gate = std::move(active_gate_);
        {
            const std::lock_guard lock(mutex_);
            phase_ = phase::completed;
        }
        if (failure != nullptr) {
            active_gate->route_failure(std::move(failure), "worker stop callback");
        }
        callback_ = nullptr;
        active_gate->finish_work();
    }

    void start_callback(std::shared_ptr<worker_stop_listener> self) noexcept {
        {
            const std::lock_guard lock(mutex_);
            if (phase_ != phase::queued) {
                return;
            }
            phase_ = phase::started;
        }
        try {
            auto task_value = callback_();
            root_task_state<void>::launch_worker_task(worker_, std::move(task_value), [self](std::exception_ptr failure) noexcept {
                self->finish_callback(std::move(failure));
            });
        } catch (...) {
            finish_callback(std::current_exception());
        }
    }

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    mutable std::mutex mutex_;
    phase phase_{phase::registered};
    move_only_function<task<void>()> callback_;
    std::weak_ptr<worker_loop_gate> gate_;
    std::shared_ptr<worker_loop_gate> active_gate_;
};

worker_loop_gate::worker_loop_gate(worker_dispatcher& dispatcher, worker_ref worker, worker_loop_gate_hooks hooks) :
    dispatcher_(dispatcher),
    worker_(std::move(worker)),
    hooks_(std::move(hooks)) {
    if (hooks_.failure_sink_) {
        failure_sink_ = std::make_shared<move_only_function<void(std::exception_ptr) noexcept>>(std::move(hooks_.failure_sink_));
    }
}

void worker_loop_gate::install_shutdown_registration() {
    if (!worker_.register_shutdown(shared_from_this(), &worker_loop_gate::shutdown_registration_)) {
        stop();
    }
}

void worker_loop_gate::set_failure_sink(move_only_function<void(std::exception_ptr) noexcept> sink) noexcept {
    auto next = sink ? std::make_shared<move_only_function<void(std::exception_ptr) noexcept>>(std::move(sink)) : nullptr;
    std::shared_ptr<move_only_function<void(std::exception_ptr) noexcept>> previous;
    {
        const std::lock_guard lock(failure_sink_mutex_);
        previous = std::move(failure_sink_);
        failure_sink_ = std::move(next);
    }
}

void worker_loop_gate::worker_stopping_complete() noexcept {
    stop();
}

void worker_loop_gate::route_failure(std::exception_ptr failure, const char* unbound_context) noexcept {
    std::shared_ptr<move_only_function<void(std::exception_ptr) noexcept>> sink;
    {
        const std::lock_guard lock(failure_sink_mutex_);
        sink = failure_sink_;
    }
    if (sink && *sink) {
        (*sink)(std::move(failure));
        return;
    }
    report_unhandled_failure(unbound_context, std::move(failure));
}

void worker_loop_gate::fail_teardown_start(std::exception_ptr failure) noexcept {
    route_failure(std::move(failure), "worker teardown startup");
    std::terminate();
}

bool worker_loop_gate::try_begin_work(loop_work kind) noexcept {
    if (!worker_.valid()) {
        return false;
    }
    const std::lock_guard lock(retirement_mutex_);
    if (phase_ == retirement_phase::closed ||
        (kind == loop_work::root && phase_ != retirement_phase::open) ||
        (kind == loop_work::stop_callback && phase_ == retirement_phase::sealed)) {
        return false;
    }
    ++pending_work_;
    return true;
}

void worker_loop_gate::finish_work() noexcept {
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

void worker_loop_gate::stop() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        if (phase_ != retirement_phase::open) {
            return;
        }
        phase_ = retirement_phase::stopping;
    }
    if (hooks_.request_stop_) {
        hooks_.request_stop_();
    }
}

void worker_loop_gate::complete_stop_admission() noexcept {
    stop();
    if (!worker_.valid()) {
        return;
    }
    const std::weak_ptr<worker_loop_gate> weak = weak_from_this();
    try {
        (void)dispatcher_.when_idle([weak] {
            if (const auto idle_gate = weak.lock()) {
                idle_gate->seal_retirement();
            }
        });
    } catch (...) {
        if (!worker_.valid()) {
            return;
        }
        fail_teardown_start(std::current_exception());
    }
}

void worker_loop_gate::seal_retirement() noexcept {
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

void worker_loop_gate::defer_finalize_stop() noexcept {
    try {
        (void)worker_.defer_completion([gate_value = shared_from_this()] {
            gate_value->finalize_stop();
        });
    } catch (...) {
        fail_teardown_start(std::current_exception());
    }
}

void worker_loop_gate::finalize_stop() noexcept {
    if (hooks_.finalize_) {
        hooks_.finalize_();
    }
}

void worker_loop_gate::track_stop_listener(const std::shared_ptr<worker_stop_listener>& listener) {
    if (!hooks_.track_stop_listeners_) {
        return;
    }
    const std::lock_guard lock(stop_listeners_mutex_);
    if (stop_listeners_.size() == stop_listeners_.capacity()) {
        std::erase_if(stop_listeners_, [](const std::weak_ptr<worker_stop_listener>& entry) noexcept {
            return entry.expired();
        });
    }
    stop_listeners_.emplace_back(listener);
}

void worker_loop_gate::cancel_unstarted_stop_listeners() noexcept {
    std::vector<std::weak_ptr<worker_stop_listener>> tracked;
    {
        const std::lock_guard lock(stop_listeners_mutex_);
        tracked.swap(stop_listeners_);
    }
    for (const auto& weak_listener : tracked) {
        if (const auto listener = weak_listener.lock()) {
            listener->cancel();
        }
    }
}

std::size_t worker_loop_gate::force_close_and_drain_unstarted() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        phase_ = retirement_phase::closed;
    }
    cancel_unstarted_stop_listeners();
    const std::lock_guard lock(retirement_mutex_);
    return pending_work_;
}

void report_root_task_failure(const std::weak_ptr<worker_loop_gate>& gate, std::exception_ptr failure) noexcept {
    if (const auto gate_value = gate.lock()) {
        gate_value->route_failure(std::move(failure), "unobserved worker root task");
        return;
    }
    report_unhandled_failure("unobserved worker root task", std::move(failure));
}

root_task_completion::root_task_completion(std::shared_ptr<worker_dispatcher> dispatcher, std::weak_ptr<worker_loop_gate> gate) noexcept :
    dispatcher_(std::move(dispatcher)),
    gate_(std::move(gate)) {}

root_task_completion::~root_task_completion() = default;

void root_task_completion::require_foreign_thread() const {
    if ((dispatcher_ && dispatcher_->is_current()) || worker_ref::current().valid()) {
        throw std::logic_error("cannot wait for a root task on a worker thread");
    }
}

void root_task_completion::report(std::exception_ptr failure) const noexcept {
    if (!failure) {
        return;
    }
    report_root_task_failure(gate_, std::move(failure));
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
    {
        const std::lock_guard lock(mutex_);
        if (!owner_alive_) {
            return;
        }
        owner_alive_ = false;
        if (complete_ && report_failure_) {
            unobserved = failure_;
        }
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
    {
        const std::lock_guard lock(mutex_);
        if (complete_) {
            std::terminate();
        }
        complete_ = true;
        owner_alive = owner_alive_;
        if (!owner_alive && report_failure_) {
            unobserved = failure_;
        }
    }
    completed_.notify_all();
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

root_task_retirement::root_task_retirement(std::shared_ptr<worker_loop_gate> gate) noexcept {
    if (gate && gate->try_begin_work(loop_work::root)) {
        gate_ = std::move(gate);
    }
}

root_task_retirement::~root_task_retirement() {
    if (gate_) {
        gate_->finish_work();
    }
}

template <>
void root_task_state<void>::launch_worker_task_impl(const worker_ref& worker_value, task<void>&& task_value, move_only_function<void(std::exception_ptr) noexcept> on_complete) {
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
    auto owned = std::make_unique<runner>(worker_value, std::move(task_value), std::move(on_complete));
    auto* const raw = owned.get();
    raw->task_.prepare_direct_start();
    raw->task_.set_completion(raw, &runner::on_complete);
    owned.release();
    raw->task_.start();
}

}  // namespace detail

worker_stop_registration::worker_stop_registration(std::shared_ptr<detail::worker_stop_listener> listener_value) noexcept :
    listener_(std::move(listener_value)) {}

worker_submit_rejected::worker_submit_rejected(post_status status) :
    std::runtime_error(status == post_status::queue_full ? "worker root task queue is full" : "worker is stopping"),
    status_(status) {}

worker_stop_registration::~worker_stop_registration() {
    reset();
}

worker_stop_registration& worker_stop_registration::operator=(worker_stop_registration&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    worker_stop_registration retired(std::move(other));
    listener_.swap(retired.listener_);
    return *this;
}

bool worker_stop_registration::registered() const noexcept {
    return listener_ != nullptr && listener_->registered();
}

void worker_stop_registration::reset() noexcept {
    if (auto listener = std::move(listener_)) {
        listener->cancel();
    }
}

std::shared_ptr<detail::worker_loop_gate> worker_ref::acquire_loop_gate() const noexcept {
    return dispatcher_ ? dispatcher_->loop_gate() : nullptr;
}

void worker_ref::report_failure(std::exception_ptr failure) const noexcept {
    if (!failure) {
        return;
    }
    if (const auto gate = acquire_loop_gate()) {
        gate->route_failure(std::move(failure), "worker failure");
    } else {
        report_unhandled_failure("invalid worker failure", std::move(failure));
    }
}

bool worker_ref::defer_cleanup_task(function_ref<move_only_function<void()>()> prepare) const {
    const auto gate = acquire_loop_gate();
    if (!gate || !gate->try_begin_work(detail::loop_work::cleanup)) {
        return false;
    }
    struct cleanup_control final {
        std::shared_ptr<detail::worker_loop_gate> gate_;
        move_only_function<void()> task_;

        explicit cleanup_control(std::shared_ptr<detail::worker_loop_gate> gate_value) noexcept :
            gate_(std::move(gate_value)) {}
        cleanup_control(cleanup_control&&) noexcept = default;
        ~cleanup_control() {
            if (gate_) {
                detail::function_access::retire_task(task_);
                gate_->finish_work();
            }
        }
        void operator()() {
            task_();
        }
    };
    const detail::join_dependency reservation(gate->dispatcher());
    cleanup_control control(gate);
    control.task_ = prepare();
    return gate->worker().defer_completion(std::move(control));
}

worker_stop_registration worker_ref::register_stop_callback(move_only_function<task<void>()> callback_value) const {
    if (!valid()) {
        throw std::logic_error("cannot register a stop callback on an invalid worker");
    }
    if (!callback_value) {
        throw std::invalid_argument("worker stop callback must be callable");
    }
    const auto gate = acquire_loop_gate();
    if (!gate || !accepting()) {
        throw std::runtime_error("cannot register a stop callback on a stopping worker");
    }
    auto listener_value = std::make_shared<detail::worker_stop_listener>(*this, std::move(callback_value), gate);
    gate->track_stop_listener(listener_value);
    listener_value->install_shutdown_registration();
    return worker_stop_registration(std::move(listener_value));
}

}  // namespace ruvia
