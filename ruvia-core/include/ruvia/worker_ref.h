#pragma once

#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/delivery_result.h"
#include "ruvia/detail/cold_wait.h"
#include "ruvia/function_ref.h"
#include "ruvia/intrusive_list.h"
#include "ruvia/move_only_function.h"
#include "ruvia/root_task.h"
#include "ruvia/worker_completion_node.h"

namespace ruvia {

using worker_id = std::uint64_t;

// Stable worker-selection hash of `key` (64-bit FNV-1a; identical on every platform).
[[nodiscard]] std::uint64_t worker_selection_hash(std::string_view key) noexcept;

class blocking_pool;

// An owner observes its worker's shutdown through `void worker_stopping()
// noexcept`, run in the first notification pass, and/or `void
// worker_stopping_complete() noexcept`, run in the second pass after every
// registered owner has seen the first.
template <typename owner_type>
concept worker_shutdown_observer = requires(owner_type& owner) {
    { owner.worker_stopping() } noexcept;
} || requires(owner_type& owner) {
    { owner.worker_stopping_complete() } noexcept;
};

namespace detail {
class worker_dispatcher;
class worker_loop_gate;
class worker_shutdown_registry;

// Owner identity includes the terminal shutdown hook, when the detached
// endpoint can no longer be returned by worker_ref::current().
[[nodiscard]] const worker_dispatcher* current_worker_dispatcher() noexcept;

// Non-owning singly-linked FIFO over address-stable nodes linked through
// `next_member` (a `node_type*` data member). The caller serializes access
// and keeps nodes alive until it removes them.
template <typename node_type, auto next_member>
    requires std::is_member_object_pointer_v<decltype(next_member)> &&
    std::same_as<std::remove_reference_t<decltype(std::declval<node_type&>().*next_member)>, node_type*>
class intrusive_fifo final {
public:
    intrusive_fifo() noexcept = default;
    intrusive_fifo(const intrusive_fifo&) = delete;
    intrusive_fifo& operator=(const intrusive_fifo&) = delete;
    intrusive_fifo(intrusive_fifo&& other) noexcept :
        head_(std::exchange(other.head_, nullptr)),
        tail_(std::exchange(other.tail_, nullptr)) {}
    intrusive_fifo& operator=(intrusive_fifo&& other) noexcept {
        if (this != &other) {
            head_ = std::exchange(other.head_, nullptr);
            tail_ = std::exchange(other.tail_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] bool empty() const noexcept {
        return head_ == nullptr;
    }

    [[nodiscard]] node_type* front() const noexcept {
        return head_;
    }

    void push_back(node_type& node) noexcept {
        node.*next_member = nullptr;
        auto* const appended = std::addressof(node);
        if (tail_ == nullptr) {
            head_ = appended;
        } else {
            tail_->*next_member = appended;
        }
        tail_ = appended;
    }

    // Requires a nonempty queue.
    [[nodiscard]] node_type& pop_front() noexcept {
        auto& node = *head_;
        head_ = std::exchange(node.*next_member, nullptr);
        if (head_ == nullptr) {
            tail_ = nullptr;
        }
        return node;
    }

    [[nodiscard]] node_type* try_pop_front() noexcept {
        return empty() ? nullptr : std::addressof(pop_front());
    }

    [[nodiscard]] node_type* take_all() noexcept {
        tail_ = nullptr;
        return std::exchange(head_, nullptr);
    }

    // Detaches the first `count` nodes (`count <= total_count`, where
    // `total_count` is the queue's exact length). O(1) when taking all nodes.
    [[nodiscard]] intrusive_fifo take_prefix(std::size_t count, std::size_t total_count) noexcept {
        intrusive_fifo taken;
        if (count == 0) {
            return taken;
        }
        if (count == total_count) {
            taken.head_ = std::exchange(head_, nullptr);
            taken.tail_ = std::exchange(tail_, nullptr);
            return taken;
        }
        taken.head_ = head_;
        taken.tail_ = head_;
        for (std::size_t i = 1; i < count; ++i) {
            taken.tail_ = taken.tail_->*next_member;
        }
        head_ = std::exchange(taken.tail_->*next_member, nullptr);
        return taken;
    }

    void splice_back(intrusive_fifo& other) noexcept {
        if (this == &other || other.head_ == nullptr) {
            return;
        }
        if (tail_ == nullptr) {
            head_ = other.head_;
        } else {
            tail_->*next_member = other.head_;
        }
        tail_ = other.tail_;
        other.head_ = nullptr;
        other.tail_ = nullptr;
    }

    void splice_front(intrusive_fifo& other) noexcept {
        if (this == &other || other.head_ == nullptr) {
            return;
        }
        if (head_ == nullptr) {
            head_ = other.head_;
            tail_ = other.tail_;
        } else {
            other.tail_->*next_member = head_;
            head_ = other.head_;
        }
        other.head_ = nullptr;
        other.tail_ = nullptr;
    }

private:
    node_type* head_{nullptr};
    node_type* tail_{nullptr};
};

// Per-owner-type phase table; a null entry skips that phase.
struct worker_shutdown_operations_type final {
    using phase_type = void (*)(void* owner) noexcept;

    phase_type stopping_;
    phase_type stopping_complete_;
};

template <typename owner_type>
[[nodiscard]] consteval worker_shutdown_operations_type make_worker_shutdown_operations() noexcept {
    worker_shutdown_operations_type operations{nullptr, nullptr};
    if constexpr (requires(owner_type& owner) {
                      { owner.worker_stopping() } noexcept;
                  }) {
        operations.stopping_ = [](void* owner) noexcept {
            static_cast<owner_type*>(owner)->worker_stopping();
        };
    }
    if constexpr (requires(owner_type& owner) {
                      { owner.worker_stopping_complete() } noexcept;
                  }) {
        operations.stopping_complete_ = [](void* owner) noexcept {
            static_cast<owner_type*>(owner)->worker_stopping_complete();
        };
    }
    return operations;
}

template <typename owner_type>
inline constexpr worker_shutdown_operations_type worker_shutdown_operations = make_worker_shutdown_operations<owner_type>();

}  // namespace detail

// Intrusive link of one shared owner into its worker's shutdown registry,
// held as a member of that owner (see worker_ref::register_shutdown).
// Declare it as the owner's first member so it unlinks only after every other
// member has been destroyed and no phase can observe a half-destroyed owner.
class worker_shutdown_registration final {
public:
    worker_shutdown_registration() noexcept = default;
    worker_shutdown_registration(const worker_shutdown_registration&) = delete;
    worker_shutdown_registration& operator=(const worker_shutdown_registration&) = delete;
    worker_shutdown_registration(worker_shutdown_registration&&) = delete;
    worker_shutdown_registration& operator=(worker_shutdown_registration&&) = delete;
    ~worker_shutdown_registration();

private:
    friend class detail::worker_dispatcher;
    friend class detail::worker_shutdown_registry;

    const detail::worker_shutdown_operations_type* operations_{nullptr};
    std::shared_ptr<detail::worker_dispatcher> registry_;
    std::weak_ptr<void> owner_;
    intrusive_list_link<worker_shutdown_registration> link_;
    // Registries on different workers do not share a mutex.
    std::atomic_flag claimed_{};
};

// The single handle to one Ruvia worker / event loop. Does not own a thread:
// worker_runtime, worker_pool, or worker_attachment owns and drives the
// runtime that produced it. For native Asio interop (asio_context,
// asio_executor, worker_attachment), include "ruvia/asio_bridge.h".
class worker_ref final {
public:
    worker_ref() noexcept = default;

    // The worker whose event loop runs on the calling thread; empty elsewhere.
    [[nodiscard]] static worker_ref current() noexcept;

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] bool accepting() const noexcept;
    [[nodiscard]] bool is_current() const noexcept;
    [[nodiscard]] worker_id id() const noexcept;

    // Borrows the active worker's blocking pool, or null if none is bound or
    // the endpoint is empty or detached.
    [[nodiscard]] ruvia::blocking_pool* blocking_pool() const noexcept;

    // Links `owner->*registration` into the worker's shutdown registry (weak
    // ref). Returns false once not accepting; throws logic_error if already
    // registered, invalid_argument on null owner/member.
    template <worker_shutdown_observer owner_type>
    [[nodiscard]] bool register_shutdown(const std::shared_ptr<owner_type>& owner, worker_shutdown_registration std::type_identity_t<owner_type>::* registration) const {
        if (owner == nullptr || registration == nullptr) {
            throw std::invalid_argument("worker shutdown registration requires an owner member");
        }
        return link_shutdown((*owner).*registration, std::weak_ptr<void>(owner), detail::worker_shutdown_operations<owner_type>);
    }

    // Reports a terminal runtime failure without throwing on the caller thread.
    void report_failure(std::exception_ptr failure) const noexcept;

    // Cold-path cleanup bypassing bounded admission under retirement protection;
    // returns false once retirement begins without moving fn.
    template <typename fn_type>
        requires std::constructible_from<std::decay_t<fn_type>, fn_type&&> && move_only_function_target<void(), fn_type>
    [[nodiscard]] bool defer_cleanup(fn_type&& fn) const {
        if (detail::is_null_callable(fn)) {
            throw std::invalid_argument("worker cleanup must be callable");
        }
        const worker_ref snapshot = *this;
        auto prepare = [&fn] {
            return move_only_function<void()>(std::forward<fn_type>(fn));
        };
        return snapshot.defer_cleanup_task(prepare);
    }

    // Submits one lazy task on this worker. Accepted returns a root_task owner
    // (abandoned failures route to the worker sink); rejection (queue_full or
    // stopping) returns the unconsumed cold task without allocating.
    template <typename t_type>
    [[nodiscard]] worker_submit_result<t_type> submit(task<t_type>&& task_value) const {
        if (detail::task_start_access::is_empty(task_value)) {
            throw std::logic_error("cannot submit an empty ruvia::task");
        }
        using result_type = worker_submit_result<t_type>;
        auto gate = acquire_loop_gate();
        detail::root_task_retirement retirement_lease(gate);
        if (!retirement_lease) {
            detail::task_start_access::check_worker(task_value);
            return detail::delivery_access::reject<result_type>(post_status::stopping, std::move(task_value));
        }
        const worker_ref bound_worker = *this;
        const std::weak_ptr<detail::worker_loop_gate> weak_gate = gate;
        std::shared_ptr<detail::root_task_state<t_type>> completion;
        auto launch_root = [&]() -> move_only_function<void()> {
            detail::task_start_access::check_worker(task_value, &bound_worker);
            // Allocation can reenter the caller and replace the checked task.
            auto admitted = std::move(task_value);
            completion = std::make_shared<detail::root_task_state<t_type>>(bound_worker.dispatcher_, weak_gate, std::move(admitted), std::move(retirement_lease));
            return [launch = detail::root_task_launch_guard<t_type>(completion)]() mutable {
                auto state_value = launch.take();
                auto* raw_state = state_value.get();
                raw_state->start(std::move(state_value));
            };
        };
        const auto status = bound_worker.post_factory(launch_root);
        if (status != post_status::accepted) {
            detail::task_start_access::check_worker(task_value);
            return detail::delivery_access::reject<result_type>(status, std::move(task_value));
        }
        return detail::delivery_access::accept<result_type>(detail::root_task_access::make(std::move(completion)));
    }

    // Asynchronous stop cleanup joined before worker retirement.
    template <typename fn_type>
        requires std::constructible_from<std::decay_t<fn_type>, fn_type&&> && std::move_constructible<std::decay_t<fn_type>> && std::invocable<std::decay_t<fn_type>&> && std::same_as<std::invoke_result_t<std::decay_t<fn_type>&>, task<void>>
    [[nodiscard]] worker_stop_registration on_stop(fn_type&& fn) const {
        const worker_ref snapshot = *this;
        return snapshot.register_stop_callback(move_only_function<task<void>()>(std::forward<fn_type>(fn)));
    }

    // Bounded post: reserves admission before calling `factory` synchronously;
    // refusal (queue_full/stopping) never calls it.
    [[nodiscard]] post_status post_factory(function_ref<move_only_function<void()>()> factory) const;

    template <typename fn_type>
        requires(!detail::is_function_ref_v<std::remove_cvref_t<fn_type>>) &&
        (!std::same_as<std::remove_cvref_t<fn_type>, std::nullptr_t>) &&
        (!detail::is_function_pointer_v<std::remove_cvref_t<fn_type>>) &&
        (!std::is_function_v<std::remove_reference_t<fn_type>>) &&
        std::constructible_from<function_ref<move_only_function<void()>()>, fn_type&>
    [[nodiscard]] post_status post_factory(fn_type&& factory) const {
        if (detail::is_null_callable(factory)) {
            throw std::invalid_argument("worker post factory requires a callable");
        }
        return post_factory(function_ref<move_only_function<void()>()>(factory));
    }

    template <typename payload_type, typename wrap_type>
        requires std::invocable<wrap_type&, payload_type&&> && std::convertible_to<std::invoke_result_t<wrap_type&, payload_type&&>, move_only_function<void()>>
    [[nodiscard]] delivery_result<payload_type, post_status, post_status::accepted> post_payload(payload_type payload, wrap_type wrap) const {
        if (detail::is_null_callable(wrap)) {
            throw std::invalid_argument("worker post requires a callable payload wrapper");
        }
        using result_type = delivery_result<payload_type, post_status, post_status::accepted>;
        auto build = [&wrap, &payload]() -> move_only_function<void()> {
            return std::invoke(wrap, std::move(payload));
        };
        const auto status = post_factory(function_ref<move_only_function<void()>()>(build));
        if (status != post_status::accepted) {
            return detail::delivery_access::reject<result_type>(status, std::move(payload));
        }
        return detail::delivery_access::accept<result_type>();
    }

    template <typename fn_type>
        requires move_only_function_target<void(), fn_type>
    [[nodiscard]] post_result<> post(fn_type&& fn) const {
        if constexpr (detail::move_only_function_borrow_safe_input<void(), fn_type>) {
            return post_task(move_only_function<void()>(std::forward<fn_type>(fn)));
        } else {
            const worker_ref snapshot = *this;
            return snapshot.post_task(move_only_function<void()>(std::forward<fn_type>(fn)));
        }
    }

    void defer_resume(std::coroutine_handle<> continuation) const noexcept;
    [[nodiscard]] bool enqueue_completion(worker_completion_node& node) const noexcept;
    void enqueue_completion_or_terminate(worker_completion_node& node) const noexcept;
    [[nodiscard]] bool defer_completion(move_only_function<void()> completion) const;

private:
    explicit worker_ref(std::shared_ptr<detail::worker_dispatcher> dispatcher) noexcept;
    [[nodiscard]] post_result<> post_task(move_only_function<void()> task) const;
    [[nodiscard]] bool link_shutdown(worker_shutdown_registration& registration, std::weak_ptr<void> owner, const detail::worker_shutdown_operations_type& operations) const;
    [[nodiscard]] std::shared_ptr<detail::worker_loop_gate> acquire_loop_gate() const noexcept;
    [[nodiscard]] bool defer_cleanup_task(function_ref<move_only_function<void()>()> prepare) const;
    [[nodiscard]] worker_stop_registration register_stop_callback(move_only_function<task<void>()> callback) const;

    std::shared_ptr<detail::worker_dispatcher> dispatcher_;
    friend class detail::worker_dispatcher;
    friend class worker_runner_guard;
};

// A cold, single-use turn on the bound worker's resume queue.
class yield_operation final {
public:
    yield_operation(const yield_operation&) = delete;
    yield_operation& operator=(const yield_operation&) = delete;
    yield_operation(yield_operation&&) noexcept = default;
    yield_operation& operator=(yield_operation&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready();
    void await_suspend(std::coroutine_handle<> continuation) noexcept {
        wait_.suspend();
        worker_.defer_resume(continuation);
    }
    void await_resume() noexcept {
        wait_.resume();
    }

private:
    friend yield_operation yield(worker_ref worker_value) noexcept;

    explicit yield_operation(worker_ref worker_value) noexcept :
        worker_(std::move(worker_value)) {}

    detail::cold_wait wait_;
    worker_ref worker_;
};

[[nodiscard]] inline yield_operation yield(worker_ref worker_value) noexcept {
    return yield_operation(std::move(worker_value));
}

namespace detail {

// What core's own inline headers need beyond the public worker_ref surface.
struct worker_ref_access final {
    // Terminal shutdown retains owner identity but has no resume queue.
    [[nodiscard]] static bool can_resume_here(const worker_ref& worker) noexcept;
    static void defer_or_terminate(const worker_ref& worker, move_only_function<void()> task) noexcept;
    [[nodiscard]] static bool timers_stopping(const worker_ref& worker) noexcept;
};

}  // namespace detail

}  // namespace ruvia
