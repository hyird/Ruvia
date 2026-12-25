#pragma once

#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>

#include <asio/io_context.hpp>

#include "cancellation/worker_stop_chain.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "worker/worker_dispatcher.h"

namespace ruvia::detail {

class external_context_attachment_service;
class event_loop_stop_listener;
struct event_loop_state;

// The single Ruvia attachment claim on a caller-owned io_context.
class external_context_claim final {
public:
    explicit external_context_claim(asio::io_context& io_context);
    ~external_context_claim();

    external_context_claim(const external_context_claim&) = delete;
    external_context_claim& operator=(const external_context_claim&) = delete;

    // Hands the state to the context service, which retires it at the latest
    // when the context shuts down.
    void retain(std::shared_ptr<event_loop_state> state_value) noexcept;
    // Releases the retained state and the claim once the state has retired.
    void release(event_loop_state* state_value) noexcept;

private:
    external_context_attachment_service* service_;
    bool retained_{false};
};

// A caller-owned io_context bound to one loop: its claim, the worker endpoint,
// and the same worker stop chain that a pool loop's worker_runtime owns.
struct attached_context final {
    attached_context(asio::io_context& io_context, worker_queue_capacity queue_capacity, blocking_pool* pool, move_only_function<void(std::exception_ptr) noexcept> failure);
    ~attached_context();

    attached_context(const attached_context&) = delete;
    attached_context& operator=(const attached_context&) = delete;

    external_context_claim claim_;
    std::shared_ptr<worker_dispatcher> dispatcher_;
    worker_ref worker_;
    worker_stop_chain stop_;
    move_only_function<void(std::exception_ptr) noexcept> failure_;
    std::mutex stop_listeners_mutex_;
    std::vector<std::weak_ptr<event_loop_stop_listener>> stop_listeners_;
};

// A standalone worker_runtime that exposes its loop through
// worker_runtime::loop(); the runtime outlives every handle to the loop.
struct borrowed_runtime final {
    std::shared_ptr<worker_runtime::impl_type> impl_;
};

using event_loop_blocking_pool = std::variant<blocking_pool*, std::shared_ptr<blocking_pool>>;

[[nodiscard]] event_loop_blocking_pool resolve_blocking_pool(const std::variant<blocking_pool_options, blocking_pool*>& choice);
[[nodiscard]] blocking_pool* observe_blocking_pool(const event_loop_blocking_pool& pool) noexcept;

enum class loop_work : unsigned char {
    root,
    stop_callback,
    cleanup,
};

// Pool, attached and borrowed loops share one retirement gate. Stop closes
// root admission; the owner's idle notification seals stop callbacks. Cleanup
// can still join until the sealed gate drains and claims finalization.
struct event_loop_state final : std::enable_shared_from_this<event_loop_state> {
    using context_ownership_type = std::variant<worker_runtime, attached_context, borrowed_runtime>;

    event_loop_state(std::size_t queue_capacity, worker_io_policy io_policy, event_loop_blocking_pool pool);
    explicit event_loop_state(worker_runtime& runtime);
    event_loop_state(asio::io_context& external_context, worker_queue_capacity queue_capacity, event_loop_blocking_pool pool, move_only_function<void(std::exception_ptr) noexcept> failure);

    [[nodiscard]] worker_runtime& owned_runtime() noexcept {
        return *std::get_if<worker_runtime>(&context_ownership_);
    }
    // Pool loops only: the runtime's first failure, without observing it.
    [[nodiscard]] std::exception_ptr recorded_failure() noexcept {
        return owned_runtime().recorded_failure();
    }

    // Attached loops only: hooks the stop chain and hands the state to the
    // context service, which retires it at the latest when the context shuts
    // down.
    void attach(const std::shared_ptr<event_loop_state>& self);
    void install_shutdown_registration();

    void worker_stopping_complete() noexcept;

    // Delivers to the bound failure sink; only a state whose sink is not yet
    // bound (pool construction rollback) reports under `unbound_context`.
    void route_failure(std::exception_ptr failure, const char* unbound_context) noexcept;
    void report_attached_failure(std::exception_ptr failure) noexcept;
    [[noreturn]] void fail_teardown_start(std::exception_ptr failure) noexcept;

    void stop() noexcept;
    void complete_stop_admission() noexcept;
    [[nodiscard]] bool try_begin_work(loop_work kind) noexcept;
    void finish_work() noexcept;
    // Asio service shutdown of an attached context: retires the worker before
    // the context destroys its scheduler.
    void shutdown_external_context() noexcept;
    void track_stop_listener(const std::shared_ptr<event_loop_stop_listener>& listener);

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    // Declared before the runtime so an owned pool outlives its worker.
    event_loop_blocking_pool blocking_pool_{};
    context_ownership_type context_ownership_;
    asio::io_context& io_context_;
    asio::io_context::executor_type executor_;
    worker_dispatcher& dispatcher_;
    const worker_ref& worker_;
    // Bound once before publication to the stable pool owner or weak attachment
    // owner. Root tasks and stop callbacks borrow it through the loop state
    // instead of copying it.
    move_only_function<void(std::exception_ptr) noexcept> failure_sink_;

private:
    enum class retirement_phase : unsigned char {
        open,
        stopping,
        sealed,
        closed,
    };
    void seal_retirement() noexcept;
    void defer_finalize_stop() noexcept;
    void finalize_stop() noexcept;
    static void cancel_unstarted_stop_listeners(attached_context& attached) noexcept;

    // The stop transition and all three kinds of admission serialize here.
    std::mutex retirement_mutex_;
    retirement_phase phase_{retirement_phase::open};
    std::size_t pending_work_{};
};

}  // namespace ruvia::detail
