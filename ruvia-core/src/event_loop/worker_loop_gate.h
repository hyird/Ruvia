#pragma once

#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>

#include "ruvia/blocking_pool.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"

namespace ruvia {

struct worker_attachment_options;

namespace detail {

class external_context_attachment_service;
class worker_stop_listener;
class worker_loop_gate;

// Only the physical owner holds a blocking pool. Workers borrow it until
// detachment; retaining a worker handle never keeps a worker pool alive.
using worker_blocking_pool_holder = std::variant<blocking_pool*, blocking_pool>;
[[nodiscard]] worker_blocking_pool_holder resolve_blocking_pool(const std::variant<blocking_pool_options, blocking_pool*>& choice);
[[nodiscard]] blocking_pool* observe_blocking_pool(worker_blocking_pool_holder& pool) noexcept;

// The single Ruvia attachment claim on a caller-owned io_context.
class external_context_claim final {
public:
    explicit external_context_claim(asio::io_context& io_context);
    ~external_context_claim();

    external_context_claim(const external_context_claim&) = delete;
    external_context_claim& operator=(const external_context_claim&) = delete;

    void retain(std::shared_ptr<worker_loop_gate> gate_value) noexcept;
    void release(worker_loop_gate* gate_value) noexcept;

private:
    external_context_attachment_service* service_;
    bool retained_{false};
};

struct attached_context final {
    attached_context(asio::io_context& io_context, worker_queue_capacity queue_capacity, worker_attachment_options&& options);
    ~attached_context();

    attached_context(const attached_context&) = delete;
    attached_context& operator=(const attached_context&) = delete;

    external_context_claim claim_;
    worker_blocking_pool_holder blocking_pool_;
    std::shared_ptr<worker_dispatcher> dispatcher_;
    move_only_function<void(std::exception_ptr) noexcept> failure_;
    std::mutex stop_listeners_mutex_;
    std::vector<std::weak_ptr<worker_stop_listener>> stop_listeners_;
};

struct worker_runtime_access final {
    [[nodiscard]] static asio::io_context& io_context(worker_runtime& runtime) noexcept;
    // Only the winning group stop dispatcher may inspect its outstanding claims.
    [[nodiscard]] static bool pending_stop_depends_on(const worker_runtime& runtime, const worker_dispatcher& caller) noexcept;
};

// Both pool members and standalone runtimes own their gate, never the reverse.
// The owner joins before retiring its hooks; only failure reports can arrive later.
struct borrowed_runtime final {
    std::weak_ptr<worker_runtime::impl_type> impl_;

    void report_failure(std::exception_ptr failure) const noexcept;
    [[nodiscard]] bool run_stop_admission() const noexcept;
    void run_finalize() const noexcept;
};

enum class loop_work : unsigned char {
    root,
    stop_callback,
    cleanup,
};

// One gate per dispatcher. Shutdown closes roots, idle seals stop callbacks,
// and the last accepted operation hands finalization back to the owner thread.
class worker_loop_gate final : public std::enable_shared_from_this<worker_loop_gate> {
public:
    worker_loop_gate(worker_ref worker, borrowed_runtime runtime);
    worker_loop_gate(asio::io_context& external_context, worker_queue_capacity capacity, worker_attachment_options&& options);

    worker_loop_gate(const worker_loop_gate&) = delete;
    worker_loop_gate& operator=(const worker_loop_gate&) = delete;

    void attach();
    void track_stop_listener(const std::shared_ptr<worker_stop_listener>& listener);
    void route_failure(std::exception_ptr failure) noexcept;

    [[nodiscard]] bool try_begin_work(loop_work kind) noexcept;
    void finish_work() noexcept;
    void begin_retirement() noexcept;
    void seal_retirement() noexcept;
    void request_finalize() noexcept;
    void abandon() noexcept;
    void shutdown_external_context() noexcept;

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    [[nodiscard]] worker_dispatcher& dispatcher() noexcept {
        return dispatcher_;
    }

private:
    enum class retirement_phase : unsigned char {
        open,
        stopping,
        sealed,
        drained,
        awaiting_finalize,
        closed,
    };

    void defer_stop_admission() noexcept;
    void run_stop_admission() noexcept;
    void finalize_stop() noexcept;
    [[noreturn]] void fail_teardown_start(std::exception_ptr failure) noexcept;
    static void cancel_unstarted_stop_listeners(attached_context& attached) noexcept;

    std::variant<borrowed_runtime, attached_context> context_ownership_;
    // This value pins the detachable endpoint, not the owner's io_context.
    const worker_ref worker_;
    worker_dispatcher& dispatcher_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::mutex retirement_mutex_;
    retirement_phase phase_{retirement_phase::open};
    std::size_t pending_work_{};
    bool finalize_requested_{};
};

}  // namespace detail
}  // namespace ruvia
