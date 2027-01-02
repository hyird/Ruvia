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
    std::unique_lock lock(hooks_mutex_);
    // Prepare the owning registry before claiming so that the commit cannot
    // throw. A stopped registry checks for a duplicate without taking the claim.
    const bool accepting = accepting_flag.load(std::memory_order_acquire);
    auto registry = accepting ? dispatcher.shared_from_this() : std::shared_ptr<worker_dispatcher>{};
    const bool claimed = accepting ? hook.claimed_.test_and_set(std::memory_order_acq_rel) : hook.claimed_.test(std::memory_order_acquire);
    if (claimed) {
        lock.unlock();
        throw std::logic_error("worker shutdown registration is already linked");
    }
    if (!accepting) {
        return false;
    }
    hook.operations_ = &operations;
    hook.registry_ = std::move(registry);
    hook.owner_ = std::move(owner);
    hooks_.push_back(hook);
    return true;
}

void worker_shutdown_registry::unlink(worker_shutdown_registration& hook) noexcept {
    const std::lock_guard lock(hooks_mutex_);
    (void)hooks_.remove(hook);  // Detachment may already have unlinked it.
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
            hook = hook->link_.next();
        }
        pinned.hook_ = hook;
        return pinned;
    };
    using operations_type = worker_shutdown_operations_type;
    const auto notify_each = [this, &first_live](operations_type::phase_type operations_type::* phase) noexcept {
        pinned_hook current;
        {
            const std::lock_guard lock(hooks_mutex_);
            current = first_live(hooks_.front());
        }
        while (current.owner_) {
            if (const auto callback = current.hook_->operations_->*phase) {
                callback(current.owner_.get());
            }
            pinned_hook next;
            {
                const std::lock_guard lock(hooks_mutex_);
                next = first_live(current.hook_->link_.next());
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
    hooks_.clear();
}

}  // namespace ruvia::detail
