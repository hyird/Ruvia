#include "worker/worker_shutdown_registry.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "ruvia/worker_ref.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

worker_shutdown_registration::~worker_shutdown_registration() {
    if (registry_) {
        registry_->unlink_shutdown(*this);
    }
}

}  // namespace ruvia

namespace ruvia::detail {

bool worker_shutdown_registry::register_hook(worker_dispatcher& dispatcher, const std::atomic_bool& accepting_flag, worker_shutdown_registration& hook, std::weak_ptr<void> owner, const worker_shutdown_operations_type& operations) {
    // begin_stopping() clears accepting under the admission mutex before
    // notify_stopping() first takes this mutex on the same thread, so a
    // registration that still observes accepting here is linked before the
    // stopping batch walks the list.
    const std::lock_guard lock(hooks_mutex_);
    // Prepare the owning registry before claiming so that the commit cannot
    // throw. A stopped registry checks for a duplicate without taking the claim.
    const bool accepting = accepting_flag.load(std::memory_order_acquire);
    auto registry = accepting ? dispatcher.shared_from_this() : std::shared_ptr<worker_dispatcher>{};
    const bool claimed = accepting ? hook.claimed_.test_and_set(std::memory_order_acq_rel) : hook.claimed_.test(std::memory_order_acquire);
    if (claimed) {
        throw std::logic_error("worker shutdown registration is already linked");
    }
    if (!accepting) {
        return false;
    }
    hook.operations_ = &operations;
    hook.registry_ = std::move(registry);
    hook.owner_ = std::move(owner);
    hook.previous_ = hooks_tail_;
    if (hooks_tail_ != nullptr) {
        hooks_tail_->next_ = &hook;
    } else {
        hooks_head_ = &hook;
    }
    hooks_tail_ = &hook;
    return true;
}

void worker_shutdown_registry::unlink(worker_shutdown_registration& hook) noexcept {
    const std::lock_guard lock(hooks_mutex_);
    if (hook.previous_ != nullptr) {
        hook.previous_->next_ = hook.next_;
    } else if (hooks_head_ == &hook) {
        hooks_head_ = hook.next_;
    } else {
        return;  // Detachment already unlinked it.
    }
    if (hook.next_ != nullptr) {
        hook.next_->previous_ = hook.previous_;
    } else {
        hooks_tail_ = hook.previous_;
    }
}

void worker_shutdown_registry::notify_all() noexcept {
    // No hook can join once accepting is false, so the batch is the registry
    // itself. Each step pins the owner of the hook it notifies, which keeps
    // that node linked while the mutex is released for the callback; an owner
    // already being destroyed is skipped. References are dropped outside the
    // mutex because the last one runs the hook's unlink.
    struct pinned_hook final {
        worker_shutdown_registration* hook_{nullptr};
        std::shared_ptr<void> owner_;
    };
    const auto first_live = [](worker_shutdown_registration* hook) noexcept {
        pinned_hook pinned;
        while (hook != nullptr && !(pinned.owner_ = hook->owner_.lock())) {
            hook = hook->next_;
        }
        pinned.hook_ = hook;
        return pinned;
    };
    using operations_type = worker_shutdown_operations_type;
    const auto notify_each = [this, &first_live](operations_type::phase_type operations_type::* phase) noexcept {
        pinned_hook current;
        {
            const std::lock_guard lock(hooks_mutex_);
            current = first_live(hooks_head_);
        }
        while (current.owner_) {
            if (const auto callback = current.hook_->operations_->*phase) {
                callback(current.owner_.get());
            }
            pinned_hook next;
            {
                const std::lock_guard lock(hooks_mutex_);
                next = first_live(current.hook_->next_);
            }
            current = std::move(next);
        }
    };
    notify_each(&operations_type::stopping_);
    notify_each(&operations_type::stopping_complete_);
}

void worker_shutdown_registry::detach_all() noexcept {
    // Detached hooks are never notified; their destructors find them unlinked.
    const std::lock_guard lock(hooks_mutex_);
    auto* hook = std::exchange(hooks_head_, nullptr);
    hooks_tail_ = nullptr;
    while (hook != nullptr) {
        auto* const next = hook->next_;
        hook->previous_ = nullptr;
        hook->next_ = nullptr;
        hook = next;
    }
}

}  // namespace ruvia::detail
