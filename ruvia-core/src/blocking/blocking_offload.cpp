#include <exception>
#include <stdexcept>
#include <string_view>
#include <variant>

#include "ruvia/blocking_pool.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "task/join_dependency.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

namespace {

[[nodiscard]] const char* blocking_status_message(blocking_status status) noexcept {
    switch (status) {
        case blocking_status::completed:
            return "completed";
        case blocking_status::failed:
            return "blocking operation failed";
        case blocking_status::queue_full:
            return "blocking pool queue is full";
        case blocking_status::pool_stopped:
            return "blocking pool is stopped";
        case blocking_status::worker_stopping:
            return "worker is stopping";
        case blocking_status::cancelled:
            return "blocking operation was cancelled";
        case blocking_status::timed_out:
            return "blocking operation timed out";
        case blocking_status::unavailable:
            return "worker has no blocking pool";
    }
    return "unknown";
}

}  // namespace

std::string_view describe_blocking_status(blocking_status status) noexcept {
    return blocking_status_message(status);
}

// Only blocking_result::value() constructs this, after ruling out completed.
blocking_operation_rejected::blocking_operation_rejected(blocking_status status) :
    std::runtime_error(blocking_status_message(status)),
    status_(status) {}

namespace detail {

void blocking_pool_access::with_join_dependency(const worker_ref& worker, function_ref<void() noexcept> action) noexcept {
    const join_dependency dependency(*worker_dispatcher::of(worker));
    action();
}

blocking_status blocking_rejection(wait_status status) noexcept {
    switch (status) {
        case wait_status::closed:
            return blocking_status::pool_stopped;
        case wait_status::worker_stopping:
            return blocking_status::worker_stopping;
        case wait_status::cancelled:
            return blocking_status::cancelled;
        case wait_status::timed_out:
            return blocking_status::timed_out;
        case wait_status::value:
            std::terminate();
    }
    std::terminate();
}

blocking_destination select_blocking_pool(const wait_bounds& bounds, const blocking_target& target) {
    const auto& worker = bounds.worker();
    const auto* ordinary = std::get_if<blocking_pool_target>(&target);
    const auto* explicit_pool = ordinary && ordinary->explicit_pool_ ? &*ordinary->explicit_pool_ : nullptr;
    // An expired explicit destination never falls back to the bound pool.
    auto* const bound_pool = explicit_pool ? nullptr : worker.blocking_pool();
    if (!explicit_pool && bound_pool == nullptr) {
        return blocking_status::unavailable;
    }
    if (const auto ended = bounds.ended()) {
        return blocking_rejection(*ended);
    }
    const bool admitted = ordinary ? worker.accepting() : wait_bounds_access::has_deadline(bounds) && std::get<retained_io_token>(target).available_for(worker);
    if (!admitted) {
        return blocking_status::worker_stopping;
    }
    auto pool = explicit_pool ? explicit_pool->lock() : blocking_pool_access::state(*bound_pool);
    if (!pool) {
        return blocking_status::pool_stopped;
    }
    return pool;
}

}  // namespace detail

}  // namespace ruvia
