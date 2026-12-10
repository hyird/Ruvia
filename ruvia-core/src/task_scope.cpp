#include "ruvia/task_scope.h"

#include <coroutine>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <utility>
#include <variant>

#include "ruvia/failure_report.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

struct task_scope::retiring_guard final {
    explicit retiring_guard(task_scope& scope) noexcept :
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

    task_scope* scope_;
    retiring_guard* previous_;
    bool destroyed_{false};
};

task_scope::task_scope(const worker_ref& worker_value) :
    worker_(worker_value.valid() ? worker_value : throw std::invalid_argument("task scope requires a valid worker")) {}

task_scope::~task_scope() {
    if (active_ != 0 || std::holds_alternative<task_scope_joining_type>(lifecycle_)) {
        std::terminate();
    }
    for (auto* retiring = retiring_; retiring != nullptr; retiring = retiring->previous_) {
        retiring->destroyed_ = true;
    }
    // Every child finished but no join observed the outcome: the failure has
    // no other owner.
    if (std::holds_alternative<task_scope_open_type>(lifecycle_) && failure_ != nullptr) {
        report_unhandled_failure("task scope child", failure_);
    }
}

void task_scope::spawn(task<void> task_value) & {
    if (!worker_.is_current()) {
        throw std::logic_error("task scope spawn must run on its bound worker");
    }
    if (!std::holds_alternative<task_scope_open_type>(lifecycle_)) {
        throw std::logic_error("cannot spawn a task after task scope join started");
    }
    task_value.prepare_direct_start();

    ++active_;
    const auto handle = task_value.coroutine();
    auto& control = handle.promise().control_;
    auto& completion_node = control.scope_completion();
    completion_node.next_ = nullptr;
    completion_node.run_ = &task_scope::run_child_completion;
    completion_node.scope_ = this;
    task_value.mark_started();
    completion_node.task_raw_ = task_value.release_raw();
    control.set_completion(&completion_node, &task_scope::child_complete);
    handle.resume();
}

void task_scope::request_stop() & noexcept {
    stop_source_.request_stop();
}

stop_token task_scope::token() const& {
    return stop_source_.token();
}

bool task_scope::stop_requested() const& noexcept {
    return stop_source_.stop_requested();
}

std::size_t task_scope::size() const& noexcept {
    return active_;
}

task_scope::join_operation task_scope::join() & {
    if (!worker_.is_current()) {
        throw std::logic_error("task scope join must run on its bound worker");
    }
    return join_operation(*this);
}

task_scope::join_operation::~join_operation() {
    if (suspended_) {
        std::terminate();
    }
}

task_scope::join_operation::join_operation(join_operation&& other) noexcept :
    scope_(std::exchange(other.scope_, nullptr)) {
    if (other.started_ || other.suspended_) {
        std::terminate();
    }
}

bool task_scope::join_operation::await_ready() {
    if (scope_ == nullptr || started_) {
        throw std::logic_error("task scope join cannot be awaited");
    }
    if (!scope_->worker_.is_current()) {
        throw std::logic_error("task scope join must run on its bound worker");
    }
    if (!std::holds_alternative<task_scope_open_type>(scope_->lifecycle_)) {
        throw std::logic_error("task scope can only be joined once");
    }
    started_ = true;
    if (scope_->active_ == 0 && scope_->retiring_ == nullptr) {
        scope_->lifecycle_.template emplace<task_scope_joining_type>();
        return true;
    }
    return false;
}

void task_scope::join_operation::await_suspend(std::coroutine_handle<> continuation) noexcept {
    suspended_ = true;
    scope_->lifecycle_.template emplace<task_scope_joining_type>(task_scope_joining_type{continuation});
}

void task_scope::join_operation::await_resume() {
    suspended_ = false;
    const auto* joining = std::get_if<task_scope_joining_type>(&scope_->lifecycle_);
    if (joining == nullptr || joining->continuation_) {
        std::terminate();
    }
    scope_->lifecycle_.template emplace<task_scope_joined_type>();
    if (scope_->failure_ != nullptr) {
        std::rethrow_exception(std::exchange(scope_->failure_, {}));
    }
}

void task_scope::resume_join_if_idle() noexcept {
    if (active_ != 0 || retiring_ != nullptr) {
        return;
    }
    auto* joining = std::get_if<task_scope_joining_type>(&lifecycle_);
    if (joining != nullptr && joining->continuation_) {
        detail::worker_ref_access::resume_later_or_inline(worker_, std::exchange(joining->continuation_, {}));
    }
}

void task_scope::child_complete(void* raw) noexcept {
    auto* node = static_cast<detail::task_frame_control::scope_completion_node*>(raw);
    const worker_ref worker_value = node->scope_->worker_;
    worker_value.enqueue_completion_or_terminate(*node);
}

void task_scope::run_child_completion(worker_completion_node* raw) noexcept {
    auto* node = static_cast<detail::task_frame_control::scope_completion_node*>(raw);
    auto* scope = node->scope_;
    task<void> completed(node->task_raw_);
    node->task_raw_ = 0;
    node->scope_ = nullptr;
    completed.prepare_direct_completion();
    scope->finish(std::move(completed));
}

void task_scope::finish(task<void> completed_task) noexcept {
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
        task<void> retired_task(std::move(completed_task));
        retired_task.finish_direct_completion();
        if (retiring.destroyed_) {
            return;
        }
    }
    resume_join_if_idle();
}

}  // namespace ruvia
