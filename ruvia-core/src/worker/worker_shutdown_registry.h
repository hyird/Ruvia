#pragma once

#include <atomic>
#include <memory>
#include <mutex>

#include "ruvia/intrusive_list.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

class worker_dispatcher;

// Registered shutdown hooks in registration order. Owns its own leaf mutex
// (`hooks_mutex_`), never nested with worker_dispatcher::mutex_ or timer_mutex_.
class worker_shutdown_registry final {
public:
    worker_shutdown_registry() noexcept = default;
    worker_shutdown_registry(const worker_shutdown_registry&) = delete;
    worker_shutdown_registry& operator=(const worker_shutdown_registry&) = delete;

    [[nodiscard]] bool register_hook(worker_dispatcher& dispatcher, const std::atomic_bool& accepting, worker_shutdown_registration& hook, std::weak_ptr<void> owner, const worker_shutdown_operations_type& operations);
    void unlink(worker_shutdown_registration& hook) noexcept;
    void notify_all() noexcept;
    void detach_all() noexcept;

private:
    std::mutex hooks_mutex_;
    intrusive_list<worker_shutdown_registration, &worker_shutdown_registration::link_> hooks_;
};

}  // namespace ruvia::detail
