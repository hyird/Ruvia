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
#include "ruvia/detail/worker_task.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/root_task.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "task/join_dependency.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

namespace detail {

worker_blocking_pool_holder resolve_blocking_pool(const std::variant<blocking_pool_options, blocking_pool*>& choice) {
    if (const auto* const borrowed = std::get_if<blocking_pool*>(&choice)) {
        return *borrowed;
    }
    return worker_blocking_pool_holder(std::in_place_type<blocking_pool>, std::get<blocking_pool_options>(choice));
}

blocking_pool* observe_blocking_pool(worker_blocking_pool_holder& pool) noexcept {
    if (auto* owner = std::get_if<blocking_pool>(&pool)) {
        return owner;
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

// The callback owner stays address-stable until both its returned task and
// completion handler finish.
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
        // No deferred start can touch the cancelled target. A queued listener
        // still holds a retirement lease, so its captures must not join it.
        if (active_gate) {
            const join_dependency reservation(active_gate->dispatcher());
            function_access::retire(callback_);
            active_gate->finish_work();
        } else {
            function_access::retire(callback_);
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
            active_gate->route_failure(std::move(failure));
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
            worker_task(callback_(), [self](std::exception_ptr failure) noexcept {
                self->finish_callback(std::move(failure));
            }).start(worker_);
        } catch (...) {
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
    std::weak_ptr<worker_loop_gate> gate_;
    std::shared_ptr<worker_loop_gate> active_gate_;
};

worker_loop_gate::worker_loop_gate(worker_ref worker, borrowed_runtime runtime) :
    context_ownership_(std::move(runtime)),
    worker_(std::move(worker)),
    dispatcher_(*worker_dispatcher::of(worker_)),
    work_(dispatcher_.executor()) {}

void worker_loop_gate::attach() {
    auto* attached = std::get_if<attached_context>(&context_ownership_);
    if (attached) {
        attached->claim_.retain(shared_from_this());
    }
    dispatcher_.bind_loop(weak_from_this(), attached != nullptr);
}

void worker_loop_gate::track_stop_listener(const std::shared_ptr<worker_stop_listener>& listener) {
    auto* const attached = std::get_if<attached_context>(&context_ownership_);
    if (attached == nullptr) {
        return;
    }
    // Allocation can reenter on_stop() on the same attachment. Grow separate
    // storage unlocked and only install it if the registry still needs it.
    auto& listeners = attached->stop_listeners_;
    decltype(attached->stop_listeners_) grown;
    std::weak_ptr<worker_stop_listener> incoming(listener);
    std::unique_lock lock(attached->stop_listeners_mutex_);
    while (listeners.size() == listeners.capacity()) {
        // Dropping the last weak reference can also reenter on_stop() via
        // deallocation. Reuse its slot and retire it after unlocking.
        for (auto& entry : listeners) {
            if (entry.expired()) {
                entry.swap(incoming);
                return;
            }
        }
        if (grown.capacity() > listeners.size()) {
            for (auto& entry : listeners) {
                grown.push_back(std::move(entry));
            }
            listeners.swap(grown);
            break;
        }
        const auto capacity = listeners.size() * 2 + 1;
        lock.unlock();
        grown.reserve(capacity);
        lock.lock();
    }
    listeners.push_back(std::move(incoming));
}

void worker_loop_gate::cancel_unstarted_stop_listeners(attached_context& attached) noexcept {
    std::vector<std::weak_ptr<worker_stop_listener>> tracked;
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

void worker_loop_gate::shutdown_external_context() noexcept {
    // Only attach() retains a gate with this service, so it is an attached loop.
    auto& attached = *std::get_if<attached_context>(&context_ownership_);
    // Retire queued cold roots and unstarted stop listeners before
    // validating the outstanding retirement leases.
    abandon();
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
        failure = std::make_exception_ptr(std::logic_error("io_context destroyed while its attached worker still had root tasks, stop callbacks, or cleanup pending; keep running the context until the attachment retires"));
    } catch (...) {
        failure = std::current_exception();
    }
    report_unhandled_failure("attached worker", std::move(failure));
    std::terminate();
}

void worker_loop_gate::route_failure(std::exception_ptr failure) noexcept {
    if (const auto* runtime = std::get_if<borrowed_runtime>(&context_ownership_)) {
        runtime->report_failure(std::move(failure));
        return;
    }
    dispatcher_.close();
    auto& receiver = std::get<attached_context>(context_ownership_).failure_;
    if (!receiver) {
        report_unhandled_failure("attached worker failure", std::move(failure));
        return;
    }
    receiver(std::move(failure));
}

void report_root_task_failure(const std::weak_ptr<worker_loop_gate>& gate, std::exception_ptr failure) noexcept {
    if (const auto gate_value = gate.lock()) {
        gate_value->route_failure(std::move(failure));
        return;
    }
    report_unhandled_failure("unobserved worker root task", std::move(failure));
}

root_task_completion::root_task_completion(std::shared_ptr<worker_dispatcher> dispatcher, std::weak_ptr<worker_loop_gate> gate) noexcept :
    dispatcher_(std::move(dispatcher)),
    gate_(std::move(gate)) {}

root_task_completion::root_task_completion(const worker_ref& worker_value, std::weak_ptr<worker_loop_gate> gate) noexcept :
    dispatcher_([&worker_value]() noexcept -> std::shared_ptr<worker_dispatcher> {
        auto* const raw = worker_dispatcher::of(worker_value);
        return raw ? raw->shared_from_this() : nullptr;
    }()),
    gate_(!gate.expired() ? std::move(gate) : (dispatcher_ ? std::weak_ptr<worker_loop_gate>(dispatcher_->loop_gate()) : std::weak_ptr<worker_loop_gate>{})) {}

root_task_completion::~root_task_completion() = default;

void root_task_completion::require_foreign_thread() const {
    if (current_worker_dispatcher() || (dispatcher_ && dispatcher_->is_current())) {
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
    // An expired deadline is a poll. A timed wait could release the lock
    // and even overflow when converting time_point::min() to a relative wait.
    if (complete_ || deadline <= std::chrono::steady_clock::now()) {
        return complete_;
    }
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
        // Rejection can allocate and reenter this handle. Recheck the
        // predicate under the lock in case completion won the gap.
        lock.unlock();
        require_foreign_thread();
        lock.lock();
        completed_.wait(lock, [this] {
            return complete_;
        });
    }
    if (!owner_alive_) {
        lock.unlock();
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
        gate->route_failure(std::move(failure));
    } else if (dispatcher_) {
        report_unhandled_failure("worker failure after retirement", std::move(failure));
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
