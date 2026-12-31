#pragma once

#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/delivery_result.h"
#include "ruvia/detail/cold_wait.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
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
class worker_shutdown_registry;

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
// Linking and unlinking are O(1) under the registry mutex and never allocate.
// The link keeps the registry alive, so destruction unlinks even after the
// owner released its own worker_ref, on any thread. Declare it as the
// owner's first member so it unlinks only after every other member has
// been destroyed and no phase can observe a half-destroyed owner.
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
    // Aliases the owner object; locking it pins the owner, and therefore this
    // registration, for the duration of one phase callback.
    std::weak_ptr<void> owner_;
    worker_shutdown_registration* previous_{nullptr};
    worker_shutdown_registration* next_{nullptr};
    // Only the claim spans dispatchers. The winning registry's mutex
    // publishes the link; a losing dispatcher never inspects its fields.
    std::atomic_flag claimed_{};
};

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
    // the endpoint is empty or detached. The pointer does not extend the pool's
    // lifetime; a caller on another thread must synchronize with retirement.
    [[nodiscard]] ruvia::blocking_pool* blocking_pool() const noexcept;

    // Links `owner->*registration` into the worker's shutdown registry (weak
    // ref). Returns false once not accepting; throws logic_error if already
    // registered, invalid_argument on null owner/member.
    template <worker_shutdown_observer owner_type>
    [[nodiscard]] bool register_shutdown(const std::shared_ptr<owner_type>& owner, worker_shutdown_registration std::type_identity_t<owner_type>::* registration) const {
        if (owner == nullptr || registration == nullptr) {
            throw std::invalid_argument("worker shutdown registration requires an owner member");
        }
        // The caller's shared reference keeps the member alive through linking.
        return link_shutdown((*owner).*registration, std::weak_ptr<void>(owner), detail::worker_shutdown_operations<owner_type>);
    }

    // Bounded post: reserves admission before calling `factory` synchronously;
    // refusal (queue_full/stopping) never calls it. Empty factory or factory
    // result throws std::invalid_argument.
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

    // post_factory() for a typed payload: `wrap` turns the payload into the
    // posted callable only after admission, and a refusal returns the
    // untouched payload in the result.
    template <typename payload_type, typename wrap_type>
        requires std::invocable<wrap_type&, payload_type&&> && std::convertible_to<std::invoke_result_t<wrap_type&, payload_type&&>, move_only_function<void()>>
    [[nodiscard]] delivery_result<payload_type, post_status, post_status::accepted> post_payload(payload_type payload, wrap_type wrap) const {
        using result_type = delivery_result<payload_type, post_status, post_status::accepted>;
        auto build = [&]() -> move_only_function<void()> {
            return wrap(std::move(payload));
        };
        const auto status = post_factory(function_ref<move_only_function<void()>()>(build));
        if (status != post_status::accepted) {
            return detail::delivery_access::reject<result_type>(status, std::move(payload));
        }
        return detail::delivery_access::accept<result_type>();
    }

    // post_factory() for a callable that is already built: a refusal returns
    // it untouched in the result. An empty callable throws
    // std::invalid_argument before admission, whatever the worker's state.
    template <typename fn_type>
        requires move_only_function_target<void(), fn_type>
    [[nodiscard]] post_result<> post(fn_type&& fn) const {
        if constexpr (detail::move_only_function_borrow_safe_input<void(), fn_type>) {
            return post_task(move_only_function<void()>(std::forward<fn_type>(fn)));
        } else {
            // Snapshot the endpoint before invoking any user-controlled construction/move.
            const worker_ref snapshot = *this;
            return snapshot.post_task(move_only_function<void()>(std::forward<fn_type>(fn)));
        }
    }

    // Resumes `continuation` on the worker in a later turn, never inline --
    // for a coroutine suspended in an operation this worker already runs.
    // An empty handle, a detached worker, or failure to grow the resume queue
    // terminates; the caller has already transferred the continuation.
    void defer_resume(std::coroutine_handle<> continuation) const noexcept;

    // Enqueues an intrusive caller-owned completion node on the worker without
    // allocation; returns false once the execution context has detached.
    [[nodiscard]] bool enqueue_completion(worker_completion_node& node) const noexcept;

    // Like enqueue_completion(), terminating if the worker has already detached.
    void enqueue_completion_or_terminate(worker_completion_node& node) const noexcept;

    // The completion lane of an operation the worker already admitted:
    // cancellation, cleanup, or result delivery.
    [[nodiscard]] bool defer_completion(move_only_function<void()> completion) const;

private:
    explicit worker_ref(std::shared_ptr<detail::worker_dispatcher> dispatcher) noexcept;
    [[nodiscard]] post_result<> post_task(move_only_function<void()> task) const;
    [[nodiscard]] bool link_shutdown(worker_shutdown_registration& registration, std::weak_ptr<void> owner, const detail::worker_shutdown_operations_type& operations) const;

    std::shared_ptr<detail::worker_dispatcher> dispatcher_;
    friend class detail::worker_dispatcher;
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
    // On the start worker: keep it runnable and attached through publication
    // of an Asio-initiated task's completion, even without a root_task owner.
    static void retain_task_worker(const worker_ref& worker) noexcept;
    static void release_task_worker(const worker_ref& worker) noexcept;
    static void defer_or_terminate(const worker_ref& worker, move_only_function<void()> task) noexcept;
    // On the bound worker, as the last action of a scope wake: resume later
    // or inline if no queue owns the continuation (detachment or failed growth).
    static void resume_later_or_inline(const worker_ref& worker, std::coroutine_handle<> continuation) noexcept;
    [[nodiscard]] static bool timers_stopping(const worker_ref& worker) noexcept;
};

}  // namespace detail

}  // namespace ruvia
