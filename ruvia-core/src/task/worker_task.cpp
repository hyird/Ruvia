#include "ruvia/detail/worker_task.h"

#include <exception>
#include <memory>
#include <utility>

#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/worker_completion_node.h"
#include "ruvia/worker_ref.h"
#include "worker/worker_dispatcher.h"

namespace ruvia::detail {

void task_worker_lease::bind(worker_ref worker) noexcept {
    worker_ = std::move(worker);
    worker_dispatcher::of(worker_)->retain_task_worker();
}

task_worker_lease::~task_worker_lease() {
    if (auto* dispatcher = worker_dispatcher::of(worker_)) {
        dispatcher->release_task_worker();
    }
}

struct worker_task::state final : worker_completion_node {
    state(task<void>&& task_value, move_only_function<void(std::exception_ptr) noexcept>&& on_complete) noexcept :
        worker_completion_node{nullptr, &deliver},
        on_complete_(std::move(on_complete)),
        task_(std::move(task_value)) {}

    static void complete(void* raw) noexcept {
        auto* const self = static_cast<state*>(raw);
        const auto worker = self->lease_.worker();
        worker.enqueue_completion_or_terminate(*self);
    }

    static void deliver(worker_completion_node* node) noexcept {
        const std::unique_ptr<state> self(static_cast<state*>(node));
        self->task_.prepare_direct_completion();
        auto failure = self->task_.coroutine().promise().take_failure();
        self->task_.finish_direct_completion();
        self->on_complete_(std::move(failure));
    }

    // The callback can own the task's borrowed inputs. Retire the frame
    // first, then the callback and finally the worker lease.
    task_worker_lease lease_;
    move_only_function<void(std::exception_ptr) noexcept> on_complete_;
    task<void> task_;
};

worker_task::worker_task(task<void>&& task_value, move_only_function<void(std::exception_ptr) noexcept> on_complete) {
    task_start_access::check_worker(task_value);
    state_ = std::make_unique<state>(std::move(task_value), std::move(on_complete));
}

worker_task::worker_task(worker_task&&) noexcept = default;
worker_task::~worker_task() = default;

void worker_task::start(worker_ref worker) && {
    state_->task_.prepare_direct_start();
    state_->lease_.bind(std::move(worker));
    state_->task_.set_completion(state_.get(), &state::complete);
    state_.release()->task_.start();
}

}  // namespace ruvia::detail
