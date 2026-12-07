#include "ruvia/operation_scope.h"

#include <coroutine>
#include <exception>
#include <stdexcept>
#include <utility>

#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

// The stack header blocks reentrant retirement and is a stable cursor while
// cold-frame cleanup can unlink any of its neighbors.
struct operation_scope::drain_guard final {
    explicit drain_guard(operation_scope& scope) noexcept {
        scope.link(sentinel_);
        sentinel_.phase_ = detail::task_frame_header::scope_phase::retiring;
    }

    ~drain_guard() {
        auto* scope = sentinel_.scope_;
        // Keep the drain registered while capability callbacks run: a join
        // started by one of them must not publish retirement prematurely.
        if (scope->head_ == &sentinel_ && sentinel_.next_ == nullptr) {
            scope->expire_capabilities();
        }
        sentinel_.phase_ = detail::task_frame_header::scope_phase::expired;
        scope->unlink(sentinel_);
        // The joiner may retire this scope's owner once resumed. No further scope access.
        scope->finish_retirement_if_idle();
    }

    detail::task_frame_header sentinel_{nullptr};
};

operation_scope::join_operation::join_operation(join_operation&& other) noexcept :
    scope_(std::exchange(other.scope_, nullptr)) {
    if (other.started_) {
        std::terminate();
    }
}

bool operation_scope::join_operation::await_ready() {
    if (scope_ == nullptr || started_) {
        throw std::logic_error("scoped operation scope join cannot be awaited");
    }
    scope_->check_worker();
    if (scope_->join_started_) {
        if (!scope_->join_complete_) {
            throw std::logic_error("scoped operation scope can only be joined once");
        }
        started_ = true;
        return true;
    }
    started_ = true;
    scope_->join_started_ = true;
    scope_->expire_for_join();
    if (scope_->head_ == nullptr) {
        scope_->join_complete_ = true;
        return true;
    }
    return false;
}

bool operation_scope::join_operation::await_suspend(std::coroutine_handle<> continuation) noexcept {
    if (scope_->head_ == nullptr || scope_->join_continuation_ != nullptr) {
        std::terminate();
    }
    scope_->join_continuation_ = continuation;
    return true;
}

void operation_scope::close() noexcept {
    close_scope(false);
}

void operation_scope::close_scope(bool destroying) noexcept {
    if (head_ == nullptr && capability_head_ == nullptr && join_continuation_ == nullptr) {
        active_ = false;
        return;
    }
    for (auto* operation = head_; operation != nullptr; operation = operation->next_) {
        if (operation->phase_ == detail::task_frame_header::scope_phase::running || operation->phase_ == detail::task_frame_header::scope_phase::completing || (destroying && operation->phase_ == detail::task_frame_header::scope_phase::retiring)) {
            std::terminate();
        }
    }
    // Cold-frame cleanup may close the scope, but must keep it alive through retirement.
    seal();
}

void operation_scope::seal() noexcept {
    if (!active_) {
        return;
    }
    expire_for_join();
}

operation_scope::join_operation operation_scope::close_and_join() & noexcept {
    return join_operation(*this);
}

void operation_scope::expire_for_join() noexcept {
    drain_guard drain(*this);
    active_ = false;
    auto& cursor = drain.sentinel_;
    for (;;) {
        auto* operation = cursor.next_;
        while (operation != nullptr && operation->phase_ != detail::task_frame_header::scope_phase::cold) {
            operation = operation->next_;
        }
        if (operation == nullptr) {
            return;
        }
        if (auto* previous = operation->previous_; previous != &cursor) {
            // A sealed scope cannot insert new cold frames ahead of the cursor.
            unlink(cursor);
            link(cursor, previous);
        }
        operation->retire_from_scope();
    }
}

void operation_scope::expire_capabilities() noexcept {
    while (capability_head_ != nullptr) {
        capability_head_->expire();
    }
}

void operation_scope::finish_retirement_if_idle() noexcept {
    if (head_ != nullptr || active_) {
        return;
    }
    if (capability_head_ != nullptr) {
        // Keep retirement visible until the last capability callback returns,
        // including when one of them starts the first join.
        drain_guard drain(*this);
        return;
    }
    if (join_continuation_ == nullptr) {
        return;
    }
    const auto continuation = std::exchange(join_continuation_, {});
    const auto* bound_worker = worker_;
    join_complete_ = true;
    detail::worker_ref_access::resume_later_or_inline(bound_worker != nullptr ? *bound_worker : worker_ref::current(), continuation);
}

bool operation_scope::on_bound_worker() const noexcept {
    return worker_ == nullptr || worker_->is_current();
}

void operation_scope::bind_worker(const worker_ref& worker) & {
    if (!worker.valid()) {
        throw std::invalid_argument("operation scope worker must be valid");
    }
    if (worker_ != nullptr || head_ != nullptr || capability_head_ != nullptr || !active_) {
        throw std::logic_error("operation scope worker can only be bound once before use");
    }
    worker_ = &worker;
}

void operation_scope::check_worker() const {
    if (!on_bound_worker()) {
        throw std::logic_error("operation scope operation must run on its bound worker");
    }
}

capability_link::capability_link(operation_scope& scope, void* target, void (*cleanup)(void*) noexcept) noexcept :
    target_(target),
    cleanup_(cleanup),
    active_(scope.active()) {
    if (active_) {
        link(scope);
    }
}

capability_link::capability_link(const capability_link& other, void* target) noexcept :
    target_(target),
    cleanup_(other.cleanup_),
    active_(other.active_) {
    if (active_ && other.scope_ != nullptr) {
        link(*other.scope_);
    }
}

capability_link::capability_link(capability_link&& other, void* target) noexcept :
    scope_(other.scope_),
    previous_(other.previous_),
    next_(other.next_),
    target_(target),
    cleanup_(other.cleanup_),
    active_(other.active_) {
    if (scope_ != nullptr) {
        if (previous_ != nullptr) {
            previous_->next_ = this;
        } else {
            scope_->capability_head_ = this;
        }
        if (next_ != nullptr) {
            next_->previous_ = this;
        }
    }
    other.scope_ = nullptr;
    other.previous_ = nullptr;
    other.next_ = nullptr;
    other.target_ = nullptr;
    other.cleanup_ = nullptr;
    other.active_ = false;
}

capability_link::~capability_link() {
    unlink();
}

void capability_link::require_active() const {
    if (!active_) {
        throw std::logic_error("scoped capability lifetime has expired");
    }
}

operation_scope& capability_link::scope() const& {
    require_active();
    return *scope_;
}

void capability_link::bind(operation_scope& scope, void* target, void (*cleanup)(void*) noexcept) {
    if (scope_ != nullptr || active_) {
        throw std::logic_error("capability link is already bound");
    }
    target_ = target;
    cleanup_ = cleanup;
    active_ = scope.active();
    if (active_) {
        link(scope);
    }
}

void capability_link::link(operation_scope& scope) noexcept {
    scope_ = &scope;
    next_ = scope.capability_head_;
    if (next_ != nullptr) {
        next_->previous_ = this;
    }
    scope.capability_head_ = this;
}

void capability_link::unlink() noexcept {
    if (scope_ == nullptr) {
        return;
    }
    if (previous_ != nullptr) {
        previous_->next_ = next_;
    } else {
        scope_->capability_head_ = next_;
    }
    if (next_ != nullptr) {
        next_->previous_ = previous_;
    }
    scope_ = nullptr;
    previous_ = nullptr;
    next_ = nullptr;
}

void capability_link::expire() noexcept {
    const auto cleanup = cleanup_;
    auto* target = target_;
    active_ = false;
    unlink();
    if (cleanup != nullptr) {
        cleanup(target);
    }
}

void operation_scope::link(detail::task_frame_header& operation, detail::task_frame_header* previous) noexcept {
    auto& next = previous == nullptr ? head_ : previous->next_;
    operation.scope_ = this;
    operation.previous_ = previous;
    operation.next_ = next;
    if (next != nullptr) {
        next->previous_ = &operation;
    }
    next = &operation;
}

void operation_scope::unlink(detail::task_frame_header& operation) noexcept {
    if (operation.previous_ != nullptr) {
        operation.previous_->next_ = operation.next_;
    } else if (head_ == &operation) {
        head_ = operation.next_;
    }
    if (operation.next_ != nullptr) {
        operation.next_->previous_ = operation.previous_;
    }
    operation.scope_ = nullptr;
    operation.previous_ = nullptr;
    operation.next_ = nullptr;
}

namespace detail {

void task_frame_header::bind_scope(operation_scope& scope) {
    if (phase_ != scope_phase::unscoped || started_ || coroutine_address_ == nullptr) {
        throw std::logic_error("scoped operation registration is already bound");
    }
    if (!scope.active()) {
        scope.check_worker();
        phase_ = scope_phase::retiring;
        inc_ref();
        destroy_coroutine_frame();
        phase_ = scope_phase::expired;
        dec_ref();
        return;
    }
    phase_ = scope_phase::cold;
    scope.link(*this);
}

void task_frame_header::prepare_start_slow() const {
    if (phase_ == scope_phase::expired) {
        throw std::logic_error("capability operation scope has expired");
    }
    if (phase_ != scope_phase::unscoped && phase_ != scope_phase::cold) {
        throw std::logic_error("capability operation can only be awaited once");
    }
    if (phase_ == scope_phase::cold) {
        scope_->check_worker();
    }
    if (coroutine_address_ == nullptr || started_) {
        throw std::logic_error("cannot start an empty ruvia::task");
    }
}

void task_frame_header::prepare_completion() noexcept {
    if (phase_ != scope_phase::running || !scope_->on_bound_worker()) [[unlikely]] {
        std::terminate();
    }
    phase_ = scope_phase::completing;
}

void task_frame_header::finish_completion() noexcept {
    if (phase_ == scope_phase::unscoped) {
        destroy_coroutine_frame();
        dec_ref();
        return;
    }
    if (phase_ != scope_phase::completing) [[unlikely]] {
        std::terminate();
    }
    destroy_coroutine_frame();
    phase_ = scope_phase::complete;
    leave_scope();
    dec_ref();
}

void task_frame_header::retire_from_scope() noexcept {
    if (phase_ != scope_phase::cold || !scope_->on_bound_worker()) [[unlikely]] {
        std::terminate();
    }
    // Pin the header across frame destruction in case a cold coroutine local's
    // destructor reentrantly destroys the owning task<T> handle.
    inc_ref();
    phase_ = scope_phase::retiring;
    destroy_coroutine_frame();
    phase_ = scope_phase::expired;
    leave_scope();
    dec_ref();
}

void task_frame_header::leave_scope() noexcept {
    if (scope_ != nullptr) {
        auto* scope = scope_;
        scope->unlink(*this);
        // Resuming the joiner may retire the scope owner; the caller's dec_ref stays independent.
        scope->finish_retirement_if_idle();
    }
}

}  // namespace detail

}  // namespace ruvia
