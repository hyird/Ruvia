#include "ruvia/capability_scope.h"

#include <atomic>
#include <coroutine>
#include <exception>
#include <new>
#include <stdexcept>
#include <utility>

#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "task/scoped_task_node.h"
#include "task/task_allocator.h"

namespace ruvia {

capability_scope::capability_scope(worker_ref worker) :
    worker_(worker.valid() ? std::move(worker) : throw std::invalid_argument("capability_scope worker must be valid")) {}

bool capability_scope::join_operation::await_ready() {
    wait_.start();
    scope_.check_worker();
    if (scope_.join_.joined()) {
        return true;
    }
    scope_.join_.claim("capability_scope join already in progress");
    scope_.seal();
    return !scope_.has_pending_operations();
}

bool capability_scope::join_operation::await_suspend(std::coroutine_handle<> continuation) noexcept {
    return scope_.join_.suspend(wait_, scope_.has_pending_operations(), continuation);
}

void capability_scope::join_operation::await_resume() noexcept {
    scope_.join_.finish(wait_);
}

capability_scope::~capability_scope() {
    if (retiring_count_ != 0) {
        std::terminate();
    }
    close();
    // A frame destructor or capability cleanup may itself have started a join.
    if (join_.joining()) {
        std::terminate();
    }
}

void capability_scope::close() noexcept {
    if (running_count_ != 0) {
        std::terminate();
    }
    seal();
}

capability_scope::join_operation capability_scope::close_and_join() & noexcept {
    return join_operation(*this);
}

void capability_scope::seal() noexcept {
    if ((has_pending_operations() || capability_head_ != nullptr || join_.joining()) && !on_bound_worker()) {
        std::terminate();
    }
    if (!active_) {
        return;
    }
    // Seal admission before destroying any frame: its parameters may reenter.
    active_ = false;
    if (cold_head_ == nullptr) {
        finish_retirement_if_idle();
        return;
    }
    // Keep cleanup visible as a single retirement. A frame destructor may
    // release its own task handle or unlink the next frame in the list.
    ++retiring_count_;
    while (auto* node = cold_head_) {
        node->inc_ref();
        node->retire_cold_frame();
        node->dec_ref();
    }
    complete_retiring_operation();
}

void capability_scope::expire_capabilities() noexcept {
    while (capability_head_ != nullptr) {
        capability_head_->expire();
    }
}

void capability_scope::finish_retirement_if_idle() noexcept {
    if (active_ || has_pending_operations()) {
        return;
    }
    if (capability_head_ != nullptr) {
        // Keep retirement visible while capability callbacks run so a join
        // started by one of them waits for cleanup to return.
        ++retiring_count_;
        expire_capabilities();
        --retiring_count_;
        if (has_pending_operations()) {
            return;
        }
    }
    join_.notify(worker_);
}

bool capability_scope::on_bound_worker() const noexcept {
    return worker_.is_current();
}

void capability_scope::check_worker() const {
    if (!on_bound_worker()) {
        throw std::logic_error("capability_scope operation must run on its bound worker");
    }
}

detail::scoped_task_header* capability_scope::attach_cold_frame(void* coroutine_address) {
    if (!active_) {
        std::coroutine_handle<>::from_address(coroutine_address).destroy();
        return nullptr;
    }
    void* block = detail::allocate_task_storage(sizeof(detail::scoped_task_node), alignof(detail::scoped_task_node));
    auto* node = ::new (block) detail::scoped_task_node(coroutine_address, worker_);
    link_cold(*node);
    return node;
}

capability_link::capability_link(capability_scope& scope, void* target, void (*cleanup)(void*) noexcept) :
    target_(target),
    cleanup_(cleanup) {
    scope.check_worker();
    active_ = scope.active();
    if (active_) {
        link(scope);
    }
}

capability_link::capability_link(const capability_link& other, void* target) noexcept :
    target_(target),
    cleanup_(other.cleanup_),
    active_(other.active_) {
    if (other.scope_ != nullptr) {
        if (!other.scope_->on_bound_worker()) {
            std::terminate();
        }
        if (active_) {
            link(*other.scope_);
        }
    }
}

capability_link::capability_link(capability_link&& other, void* target) noexcept :
    scope_(other.scope_),
    previous_(other.previous_),
    next_(other.next_),
    target_(target),
    cleanup_(other.cleanup_),
    active_(other.active_) {
    if (scope_ != nullptr && !scope_->on_bound_worker()) {
        std::terminate();
    }
    other.replace_in_list(this);
    other.target_ = nullptr;
    other.cleanup_ = nullptr;
    other.active_ = false;
}

capability_link::~capability_link() {
    if (scope_ != nullptr && !scope_->on_bound_worker()) {
        std::terminate();
    }
    replace_in_list(nullptr);
}

void capability_link::require_active() const {
    if (!active_) {
        throw std::logic_error("scoped capability lifetime has expired");
    }
}

capability_scope& capability_link::scope() const& {
    require_active();
    return *scope_;
}

void capability_link::bind(capability_scope& scope, void* target, void (*cleanup)(void*) noexcept) & {
    if (scope_ != nullptr || active_) {
        throw std::logic_error("capability link is already bound");
    }
    scope.check_worker();
    target_ = target;
    cleanup_ = cleanup;
    active_ = scope.active();
    if (active_) {
        link(scope);
    }
}

void capability_link::link(capability_scope& scope) noexcept {
    scope_ = &scope;
    next_ = scope.capability_head_;
    if (next_ != nullptr) {
        next_->previous_ = this;
    }
    scope.capability_head_ = this;
}

void capability_link::replace_in_list(capability_link* replacement) noexcept {
    if (scope_ == nullptr) {
        return;
    }
    auto& incoming = previous_ != nullptr ? previous_->next_ : scope_->capability_head_;
    incoming = replacement != nullptr ? replacement : next_;
    if (next_ != nullptr) {
        next_->previous_ = replacement != nullptr ? replacement : previous_;
    }
    scope_ = nullptr;
    previous_ = nullptr;
    next_ = nullptr;
}

void capability_link::expire() noexcept {
    const auto cleanup = cleanup_;
    auto* target = target_;
    active_ = false;
    replace_in_list(nullptr);
    if (cleanup != nullptr) {
        cleanup(target);
    }
}

void capability_scope::link_cold(detail::scoped_task_node& operation) noexcept {
    operation.scope_ = this;
    operation.previous_ = nullptr;
    operation.next_ = cold_head_;
    if (cold_head_ != nullptr) {
        cold_head_->previous_ = &operation;
    }
    cold_head_ = &operation;
}

void capability_scope::unlink_cold(detail::scoped_task_node& operation) noexcept {
    if (operation.previous_ != nullptr) {
        operation.previous_->next_ = operation.next_;
    } else if (cold_head_ == &operation) {
        cold_head_ = operation.next_;
    }
    if (operation.next_ != nullptr) {
        operation.next_->previous_ = operation.previous_;
    }
    operation.previous_ = nullptr;
    operation.next_ = nullptr;
}

void capability_scope::promote_cold_to_running(detail::scoped_task_node& operation) noexcept {
    unlink_cold(operation);
    ++running_count_;
}

void capability_scope::complete_running_operation() noexcept {
    --running_count_;
    finish_retirement_if_idle();
}

void capability_scope::complete_retiring_operation() noexcept {
    --retiring_count_;
    finish_retirement_if_idle();
}

namespace detail {

void scoped_task_header::mark_started() noexcept {
    static_cast<scoped_task_node*>(this)->mark_started_impl();
}

void scoped_task_header::prepare_start() const {
    static_cast<const scoped_task_node*>(this)->prepare_start_impl();
}

const worker_ref& scoped_task_header::bound_worker() const noexcept {
    return static_cast<const scoped_task_node*>(this)->bound_worker_impl();
}

void scoped_task_header::prepare_completion() noexcept {
    static_cast<scoped_task_node*>(this)->prepare_completion_impl();
}

void scoped_task_header::finish_completion() noexcept {
    static_cast<scoped_task_node*>(this)->finish_completion_impl();
}

void scoped_task_node::mark_started_impl() noexcept {
    // No user code or suspension between prepare_start_impl() and this commit.
    scope_->promote_cold_to_running(*this);
    phase_.store(scope_phase::running, std::memory_order_release);
}

void scoped_task_node::prepare_start_impl() const {
    check_start_worker_impl();
    const auto phase = phase_.load(std::memory_order_relaxed);
    if (phase == scope_phase::expired || (phase == scope_phase::cold && !scope_->active_)) {
        throw std::logic_error("capability operation scope has expired");
    }
    if (phase != scope_phase::cold) {
        throw std::logic_error("capability operation can only be awaited once");
    }
}

const worker_ref& scoped_task_node::bound_worker_impl() const noexcept {
    return scope_->worker_;
}

void scoped_task_node::prepare_completion_impl() noexcept {
    if (phase_.load(std::memory_order_relaxed) != scope_phase::running || scope_ == nullptr || !scope_->on_bound_worker()) [[unlikely]] {
        std::terminate();
    }
    phase_.store(scope_phase::completing, std::memory_order_release);
}

void scoped_task_node::finish_completion_impl() noexcept {
    if (phase_.load(std::memory_order_relaxed) != scope_phase::completing || scope_ == nullptr || !scope_->on_bound_worker()) [[unlikely]] {
        std::terminate();
    }
    destroy_coroutine_frame();
    auto* scope = std::exchange(scope_, nullptr);
    phase_.store(scope_phase::complete, std::memory_order_release);
    scope->complete_running_operation();
    dec_ref();
}

void scoped_task_node::retire_cold_frame() noexcept {
    auto* scope = std::exchange(scope_, nullptr);
    scope->unlink_cold(*this);
    phase_.store(scope_phase::retiring, std::memory_order_release);
    destroy_coroutine_frame();
    // A foreign owner may release the expired handle after this publication.
    phase_.store(scope_phase::expired, std::memory_order_release);
}

}  // namespace detail

}  // namespace ruvia
