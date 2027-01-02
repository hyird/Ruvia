#include "ruvia/task_group.h"

#include <coroutine>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <utility>

#include "ruvia/failure_report.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

struct task_group::retiring_guard final {
    explicit retiring_guard(task_group& scope) noexcept :
        scope_(&scope),
        previous_(scope.retiring_) {
        scope.retiring_ = this;
    }

    retiring_guard(const retiring_guard&) = delete;
    retiring_guard& operator=(const retiring_guard&) = delete;

    ~retiring_guard() {
        if (!destroyed_) {
            scope_->retiring_ = previous_;
        }
    }

    task_group* scope_;
    retiring_guard* previous_;
    bool destroyed_{false};
};

task_group::task_group(worker_ref worker_value) :
    worker_(worker_value.valid() ? std::move(worker_value) : throw std::invalid_argument("task_group requires a valid worker")) {}

task_group::~task_group() {
    if (active_ != 0 || join_.joining()) {
        std::terminate();
    }
    for (auto* retiring = std::exchange(retiring_, nullptr); retiring != nullptr; retiring = retiring->previous_) {
        retiring->destroyed_ = true;
    }
    // Every child finished but no join observed the outcome: the failure has
    // no other owner.
    if (failure_ != nullptr) {
        report_unhandled_failure("task_group child", failure_);
    }
}

void task_group::spawn(task<void>&& task_value) & {
    if (!detail::worker_ref_access::can_resume_here(worker_)) {
        throw std::logic_error("task_group spawn must run on its bound worker");
    }
    if (!join_.open()) {
        throw std::logic_error("cannot spawn a task after task_group join started");
    }
    task_value.prepare_direct_start();

    ++active_;
    const auto handle = task_value.coroutine();
    auto& control = handle.promise().control_;
    task_value.mark_started();
    control.arm_scope_completion(this, task_value.release_raw(), &task_group::run_child_completion);
    handle.resume();
}

void task_group::request_stop() & noexcept {
    stop_source_.request_stop();
}

stop_token task_group::token() const& {
    return stop_source_.token();
}

bool task_group::stop_requested() const& noexcept {
    return stop_source_.stop_requested();
}

std::size_t task_group::size() const& noexcept {
    return active_;
}

task_group::join_operation task_group::join() & {
    if (!worker_.is_current()) {
        throw std::logic_error("task_group join must run on its bound worker");
    }
    return join_operation(*this);
}

bool task_group::join_operation::await_ready() {
    wait_.start();
    if (!scope_.worker_.is_current()) {
        throw std::logic_error("task_group join must run on its bound worker");
    }
    scope_.join_.claim("task_group can only be joined once");
    return !scope_.has_pending_children();
}

bool task_group::join_operation::await_suspend(std::coroutine_handle<> continuation) noexcept {
    return scope_.join_.suspend(wait_, scope_.has_pending_children(), continuation);
}

void task_group::join_operation::await_resume() {
    scope_.join_.finish(wait_);
    if (scope_.failure_ != nullptr) {
        std::rethrow_exception(std::exchange(scope_.failure_, {}));
    }
}

namespace detail {

void complete_task_group_child(task_group_completion_node& node) noexcept {
    const worker_ref worker_value = node.scope_->worker_;
    worker_value.enqueue_completion_or_terminate(node);
}

}  // namespace detail

void task_group::run_child_completion(worker_completion_node* raw) noexcept {
    auto* node = static_cast<detail::task_group_completion_node*>(raw);
    auto* scope = node->scope_;
    task<void> completed(node->task_raw_);
    node->task_raw_ = 0;
    node->scope_ = nullptr;
    completed.prepare_direct_completion();
    scope->finish(std::move(completed));
}

void task_group::finish(task<void> completed_task) noexcept {
    bool notify_stop = false;
    if (auto failure = completed_task.coroutine().promise().take_failure()) {
        if (failure_ == nullptr) {
            failure_ = std::move(failure);
            notify_stop = true;
        } else if (!equivalent_failures(failure, failure_)) {
            report_unhandled_failure("additional task scope child", std::move(failure));
        }
    }
    if (notify_stop) {
        request_stop();
    }

    --active_;
    {
        retiring_guard retiring(*this);
        completed_task.finish_direct_completion();
        if (retiring.destroyed_) {
            return;
        }
    }
    if (!has_pending_children()) {
        join_.notify(worker_);
    }
}

}  // namespace ruvia
