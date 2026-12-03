#include "ruvia/operation_scope.h"

#include <coroutine>
#include <exception>
#include <stdexcept>
#include <utility>

#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

// Keeps a reentrant join from publishing retirement during frame/capability
// cleanup. Its registration is a value, not a frame-owner base class.
struct operation_scope::drain_guard final {
    explicit drain_guard(operation_scope& scope) noexcept {
        scope.link(registration_);
        registration_.phase_ = detail::scoped_operation_registration::phase::retiring;
    }

    ~drain_guard() {
        auto* scope = registration_.scope_;
        // Keep the drain registered while capability callbacks run: a join
        // started by one of them must not publish retirement prematurely.
        if (scope->head_ == &registration_ && registration_.next_ == nullptr && scope->join_continuation_ == nullptr) {
            scope->expire_capabilities();
        }
        registration_.phase_ = detail::scoped_operation_registration::phase::expired;
        scope->unlink(registration_);
        // The joiner may retire this scope's owner once resumed. No further scope access.
        scope->resume_joiner();
    }

    detail::scoped_operation_registration registration_;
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
        scope_->expire_capabilities();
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
    if (expiring_capabilities_) {
        return;
    }
    if (head_ == nullptr && capability_head_ == nullptr && join_continuation_ == nullptr) {
        active_ = false;
        return;
    }
    for (auto* operation = head_; operation != nullptr; operation = operation->next_) {
        if (operation->phase_ == detail::scoped_operation_registration::phase::running || operation->phase_ == detail::scoped_operation_registration::phase::completing || (active_ && operation->phase_ == detail::scoped_operation_registration::phase::retiring)) {
            std::terminate();
        }
    }
    // An inactive scope already has a drain owner. Reentrant cold-frame
    // cleanup may observe its retiring entries, but never unfinished work.
    if (!active_) {
        return;
    }
    expire_for_join();
}

void operation_scope::seal() noexcept {
    if (expiring_capabilities_ || !active_) {
        return;
    }
    expire_for_join();
}

operation_scope::join_operation operation_scope::close_and_join() & noexcept {
    return join_operation(*this);
}

void operation_scope::retire_cold_operations() noexcept {
    for (;;) {
        auto* operation = head_;
        while (operation != nullptr && operation->phase_ != detail::scoped_operation_registration::phase::cold) {
            operation = operation->next_;
        }
        if (operation == nullptr) {
            return;
        }
        operation->retire_frame();
        // Cleanup may remove sibling cold frames; search the live chain again.
    }
}

void operation_scope::expire_for_join() noexcept {
    drain_guard drain(*this);
    active_ = false;
    retire_cold_operations();
}

void operation_scope::expire_capabilities() noexcept {
    expiring_capabilities_ = true;
    while (capability_head_ != nullptr) {
        capability_head_->expire();
    }
    expiring_capabilities_ = false;
}

void operation_scope::resume_joiner() noexcept {
    if (head_ != nullptr || join_continuation_ == nullptr) {
        return;
    }
    auto continuation = std::exchange(join_continuation_, {});
    // The bound worker_ref outlives the scope, so the borrowed pointer stays a
    // valid stack snapshot even after the joiner retires the scope.
    const auto* bound_worker = worker_;
    expire_capabilities();
    join_complete_ = true;
    // The last operation completes from its frame's final suspend; waking the
    // joiner in a later loop turn keeps that frame off the joiner's stack. The
    // deferred callable holds only the handle, never this scope.
    const auto resume = [continuation] {
        continuation.resume();
    };
    if ((bound_worker != nullptr ? *bound_worker : worker_ref::current()).defer_completion(resume)) {
        return;
    }
    // No attached event loop owns this thread (or its context has detached):
    // no later turn exists, so resuming inline is the only way to finish the join.
    continuation.resume();
}

bool operation_scope::on_bound_worker() const noexcept {
    return worker_ == nullptr || worker_->is_current();
}

void operation_scope::bind_worker(const worker_ref& worker) & {
    if (!worker.valid()) {
        throw std::logic_error("operation scope worker must be valid");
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
    // Cleanup may destroy this registration or remove sibling capabilities.
    // Never access the registration after calling its typed owner.
    if (cleanup != nullptr) {
        cleanup(target);
    }
}

void operation_scope::link(detail::scoped_operation_registration& operation) noexcept {
    operation.scope_ = this;
    operation.next_ = head_;
    if (head_ != nullptr) {
        head_->previous_ = &operation;
    }
    head_ = &operation;
}

void operation_scope::unlink(detail::scoped_operation_registration& operation) noexcept {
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

void scoped_operation_registration::move_scoped_from(scoped_operation_registration&& other, void* new_frame_target) noexcept {
    if (other.phase_ == phase::running || other.phase_ == phase::retiring) {
        std::terminate();
    }
    if (other.phase_ == phase::unscoped) {
        return;
    }
    scope_ = other.scope_;
    previous_ = other.previous_;
    next_ = other.next_;
    phase_ = other.phase_;
    frame_target_ = other.frame_target_ != nullptr ? new_frame_target : nullptr;
    retire_cold_ = other.retire_cold_;
    if (scope_ != nullptr) {
        if (previous_ != nullptr) {
            previous_->next_ = this;
        } else {
            scope_->head_ = this;
        }
        if (next_ != nullptr) {
            next_->previous_ = this;
        }
    }
    other.scope_ = nullptr;
    other.previous_ = nullptr;
    other.next_ = nullptr;
    other.phase_ = phase::unscoped;
    other.clear_frame_binding();
}

void scoped_operation_registration::bind(operation_scope& scope, void* target, void (*retire_cold)(void*) noexcept) {
    if (phase_ != phase::unscoped || retire_cold == nullptr || retire_cold_ != nullptr) {
        throw std::logic_error("scoped operation registration is already bound");
    }
    if (!scope.active()) {
        scope.check_worker();
        phase_ = phase::retiring;
        retire_cold(target);
        phase_ = phase::expired;
        return;
    }
    phase_ = phase::cold;
    frame_target_ = target;
    retire_cold_ = retire_cold;
    scope.link(*this);
}

void scoped_operation_registration::clear_frame_binding() noexcept {
    frame_target_ = nullptr;
    retire_cold_ = nullptr;
}

void scoped_operation_registration::prepare_start() const {
    if (phase_ == phase::expired) {
        throw std::logic_error("capability operation scope has expired");
    }
    if (phase_ != phase::cold) {
        throw std::logic_error("capability operation can only be awaited once");
    }
    scope_->check_worker();
}

void scoped_operation_registration::start() noexcept {
    if (phase_ != phase::cold) {
        std::terminate();
    }
    phase_ = phase::running;
}

void scoped_operation_registration::prepare_completion() noexcept {
    if (phase_ != phase::running || !scope_->on_bound_worker()) {
        std::terminate();
    }
    // The final suspend point permits owner relocation, not early retirement:
    // the registration stays linked until the frame has been destroyed.
    phase_ = phase::completing;
}

void scoped_operation_registration::complete() noexcept {
    if (phase_ != phase::completing) {
        std::terminate();
    }
    phase_ = phase::complete;
    clear_frame_binding();
    if (scope_ != nullptr) {
        auto* scope = scope_;
        scope->unlink(*this);
        // The joiner may retire the owner once resumed; no further registration access.
        scope->resume_joiner();
    }
}

void scoped_operation_registration::retire_frame() noexcept {
    if (phase_ == phase::running || phase_ == phase::completing || phase_ == phase::retiring) {
        std::terminate();
    }
    if (phase_ == phase::cold) {
        if (!scope_->on_bound_worker()) {
            std::terminate();
        }
        phase_ = phase::retiring;
        const auto retire_cold = retire_cold_;
        auto* target = frame_target_;
        clear_frame_binding();
        retire_cold(target);
    }
    phase_ = phase::expired;
    if (scope_ != nullptr) {
        auto* scope = scope_;
        scope->unlink(*this);
        // The joiner may retire the owner once resumed; no further registration access.
        scope->resume_joiner();
    }
}

}  // namespace detail

}  // namespace ruvia
