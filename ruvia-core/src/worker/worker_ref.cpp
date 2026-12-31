#include "ruvia/worker_ref.h"

#include <coroutine>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

#include <asio/io_context.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/delivery_result.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_completion_node.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

worker_ref::worker_ref(std::shared_ptr<detail::worker_dispatcher> dispatcher) noexcept :
    dispatcher_(std::move(dispatcher)) {}

bool worker_ref::valid() const noexcept {
    return dispatcher_ && dispatcher_->attached();
}

bool worker_ref::accepting() const noexcept {
    return dispatcher_ && dispatcher_->accepting();
}

bool worker_ref::is_current() const noexcept {
    return dispatcher_ && dispatcher_->is_current();
}

worker_id worker_ref::id() const noexcept {
    return dispatcher_ ? dispatcher_->id() : 0;
}

blocking_pool* worker_ref::blocking_pool() const noexcept {
    return dispatcher_ ? dispatcher_->blocking_pool() : nullptr;
}

asio::io_context::executor_type asio_executor(const worker_ref& worker_value) {
    auto* dispatcher = detail::worker_dispatcher::of(worker_value);
    if (dispatcher == nullptr) {
        throw std::logic_error("worker has no execution context");
    }
    return dispatcher->executor();
}

bool yield_operation::await_ready() {
    wait_.start();
    if (!worker_.is_current()) {
        throw std::logic_error("yield operation must run on its bound worker");
    }
    return false;
}

worker_ref worker_ref::current() noexcept {
    if (const auto* dispatcher = detail::current_worker_dispatcher(); dispatcher != nullptr) {
        if (!dispatcher->attached()) {
            return {};
        }
        return detail::worker_dispatcher::make_ref(std::const_pointer_cast<detail::worker_dispatcher>(dispatcher->shared_from_this()));
    }
    return {};
}

post_status worker_ref::post_factory(function_ref<move_only_function<void()>()> factory) const {
    if (!factory) {
        throw std::invalid_argument("worker post factory requires a callable");
    }
    // Pin the endpoint across the factory's synchronous invocation.
    const auto dispatcher = dispatcher_;
    const auto prepare = [factory](move_only_function<void()>& slot) {
        slot = factory();
        if (!slot) {
            throw std::invalid_argument("worker post factory produced an empty task");
        }
    };
    return dispatcher ? dispatcher->post(prepare) : post_status::stopping;
}

post_result<> worker_ref::post_task(move_only_function<void()> task_value) const {
    if (!task_value) {
        throw std::invalid_argument("worker post requires a callable task");
    }
    // post() already pinned the endpoint if moving the callable can run user code.
    const auto prepare = [&task_value](move_only_function<void()>& slot) noexcept {
        slot = std::move(task_value);
    };
    const auto status = dispatcher_ ? dispatcher_->post(prepare) : post_status::stopping;
    if (status != post_status::accepted) {
        return detail::delivery_access::reject<post_result<>>(status, std::move(task_value));
    }
    return detail::delivery_access::accept<post_result<>>();
}

void worker_ref::defer_resume(std::coroutine_handle<> continuation) const noexcept {
    if (!dispatcher_ || !dispatcher_->enqueue_resume(continuation)) {
        std::terminate();
    }
}

bool worker_ref::enqueue_completion(worker_completion_node& node) const noexcept {
    return dispatcher_ && dispatcher_->enqueue_completion(node);
}

void worker_ref::enqueue_completion_or_terminate(worker_completion_node& node) const noexcept {
    if (!dispatcher_ || !dispatcher_->enqueue_completion(node)) {
        std::terminate();
    }
}

bool worker_ref::defer_completion(move_only_function<void()> completion) const {
    if (!completion) {
        throw std::invalid_argument("worker completion requires a callable task");
    }
    // The completion's move may release the last owner of this worker_ref.
    const auto dispatcher = dispatcher_;
    return dispatcher && dispatcher->defer_if_attached(std::move(completion), detail::worker_dispatcher::defer_kind::completion);
}

bool worker_ref::link_shutdown(worker_shutdown_registration& registration, std::weak_ptr<void> owner, const detail::worker_shutdown_operations_type& operations) const {
    if (!dispatcher_) {
        return false;
    }
    return dispatcher_->register_shutdown(registration, std::move(owner), operations);
}

void detail::worker_ref_access::retain_task_worker(const worker_ref& worker) noexcept {
    detail::worker_dispatcher::of(worker)->retain_task_worker();
}

void detail::worker_ref_access::release_task_worker(const worker_ref& worker) noexcept {
    detail::worker_dispatcher::of(worker)->release_task_worker();
}

void detail::worker_ref_access::defer_or_terminate(const worker_ref& worker_value, move_only_function<void()> task_value) noexcept {
    auto* const dispatcher = detail::worker_dispatcher::of(worker_value);
    if (dispatcher == nullptr) {
        std::terminate();
    }
    dispatcher->defer_or_terminate(std::move(task_value));
}

void detail::worker_ref_access::resume_later_or_inline(const worker_ref& worker_value, std::coroutine_handle<> continuation) noexcept {
    auto* const dispatcher = detail::worker_dispatcher::of(worker_value);
    if (dispatcher == nullptr || !dispatcher->enqueue_resume(continuation)) {
        continuation.resume();
    }
}

bool detail::worker_ref_access::timers_stopping(const worker_ref& worker_value) noexcept {
    const auto* const dispatcher = detail::worker_dispatcher::of(worker_value);
    return dispatcher == nullptr || dispatcher->timers().stopping();
}

detail::retained_io_lease::retained_io_lease(const worker_ref& worker) {
    auto* const dispatcher = detail::worker_dispatcher::of(worker);
    if (dispatcher == nullptr) {
        throw std::invalid_argument("retained I/O lease requires a valid worker");
    }
    if (dispatcher->timers().acquire_retained_io(*dispatcher)) {
        dispatcher_ = dispatcher->shared_from_this();
    }
}

void detail::retained_io_lease::reset() noexcept {
    if (auto dispatcher = std::exchange(dispatcher_, nullptr)) {
        dispatcher->timers().release_retained_io(*dispatcher);
    }
}

bool detail::retained_io_token::available() const noexcept {
    return dispatcher_ != nullptr && dispatcher_->timers().retained_io_available();
}

worker_ref detail::retained_io_token::worker() const noexcept {
    if (dispatcher_ == nullptr) {
        return {};
    }
    return detail::worker_dispatcher::make_ref(dispatcher_->shared_from_this());
}

bool detail::retained_io_available(retained_io_token token) noexcept {
    return token.available();
}

worker_ref detail::retained_io_worker(retained_io_token token) noexcept {
    return token.worker();
}

bool detail::retained_io_available(const worker_ref& worker) noexcept {
    auto* const dispatcher = detail::worker_dispatcher::of(worker);
    return dispatcher != nullptr && dispatcher->timers().retained_io_available();
}

}  // namespace ruvia
