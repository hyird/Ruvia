#pragma once

#include <coroutine>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"

namespace ruvia {

class worker_ref;
class capability_link;
class operation_scope;

namespace detail {

template <typename member_type>
struct capability_owner;

template <typename owner_type>
struct capability_owner<void (owner_type::*)() noexcept> {
    using type = owner_type;
};

// Internal registration composed by ruvia::scoped_task and operation_scope::drain_guard.
// Scoped tasks relink in O(1) on move while cold.
class scoped_operation_registration final {
public:
    scoped_operation_registration() noexcept = default;
    scoped_operation_registration(scoped_operation_registration&& other, void* new_frame_target) noexcept {
        if (other.phase_ != phase::unscoped) [[unlikely]] {
            move_scoped_from(std::move(other), new_frame_target);
        }
    }
    ~scoped_operation_registration() {
        if (scope_ != nullptr || phase_ == phase::running || phase_ == phase::retiring) [[unlikely]] {
            std::terminate();
        }
    }

    scoped_operation_registration(const scoped_operation_registration&) = delete;
    scoped_operation_registration& operator=(const scoped_operation_registration&) = delete;
    scoped_operation_registration(scoped_operation_registration&&) = delete;
    scoped_operation_registration& operator=(scoped_operation_registration&&) = delete;

    [[nodiscard]] bool scoped() const noexcept {
        return phase_ != phase::unscoped;
    }

    void bind(operation_scope& scope, void* target, void (*retire_cold)(void*) noexcept);
    void prepare_start() const;
    void start() noexcept;
    void prepare_completion() noexcept;
    void complete() noexcept;
    void retire_frame() noexcept;

private:
    friend class ::ruvia::operation_scope;
    enum class phase : std::uint8_t {
        unscoped,
        cold,
        running,
        completing,
        retiring,
        complete,
        expired,
    };
    void move_scoped_from(scoped_operation_registration&& other, void* new_frame_target) noexcept;
    void clear_frame_binding() noexcept;

    operation_scope* scope_{nullptr};
    scoped_operation_registration* previous_{nullptr};
    scoped_operation_registration* next_{nullptr};
    phase phase_{phase::unscoped};
    void* frame_target_{nullptr};
    void (*retire_cold_)(void*) noexcept {nullptr};
};

}  // namespace detail

template <typename t_type, typename completion_token_type>
    requires detail::asio_task_result<t_type>
auto async_start(scoped_task<t_type> task_value, completion_token_type&& token);

// A lazy task bound to an operation_scope: cold moves transfer scope
// registration in O(1); closing or sealing the scope retires unstarted cold
// frames before expiring capabilities; starting enters the running phase and
// requires awaiting to completion.
template <typename t_type>
class [[nodiscard]] scoped_task final {
public:
    using value_type = t_type;
    using task_type = task<t_type>;
    using promise_type = typename task<t_type>::promise_type;
    using coroutine_type = typename task<t_type>::coroutine_type;

    scoped_task() = delete;
    scoped_task(const scoped_task&) = delete;
    scoped_task& operator=(const scoped_task&) = delete;

    scoped_task(scoped_task&& other) noexcept :
        task_(std::move(other.task_)),
        registration_(std::move(other.registration_), std::addressof(task_)) {}
    scoped_task& operator=(scoped_task&&) = delete;

    ~scoped_task() {
        if (registration_.scoped()) {
            registration_.retire_frame();
        } else {
            task_.reset();
        }
    }

    [[nodiscard]] bool valid() const noexcept {
        return task_.valid();
    }

    [[nodiscard]] scoped_task_awaiter<t_type> operator co_await() &&;
    [[nodiscard]] scoped_task_awaiter<t_type> operator co_await() & = delete;
    [[nodiscard]] scoped_task_awaiter<t_type> operator co_await() const& = delete;
    [[nodiscard]] scoped_task_awaiter<t_type> operator co_await() const&& = delete;

private:
    friend class operation_scope;
    template <typename>
    friend class scoped_task_awaiter;
    template <typename, typename>
    friend class detail::task_completion_state;
    template <typename u_type, typename completion_token_type>
        requires detail::asio_task_result<u_type>
    friend auto async_start(scoped_task<u_type>, completion_token_type&&);
    friend class task_scope;

    scoped_task(operation_scope& scope, task<t_type>&& task_value) :
        task_(std::move(task_value)) {
        registration_.bind(scope, std::addressof(task_), &scoped_task::retire_cold_task);
    }

    void prepare_direct_start() const {
        if (registration_.scoped()) {
            registration_.prepare_start();
        }
        task_.prepare_direct_start();
    }

    void start() noexcept {
        if (registration_.scoped()) {
            registration_.start();
        }
        task_.start();
    }

    void prepare_direct_completion() noexcept {
        if (registration_.scoped()) {
            registration_.prepare_completion();
        }
    }

    void finish_direct_completion() noexcept {
        if (registration_.scoped()) {
            task_.reset();
            registration_.complete();
        } else {
            task_.reset();
        }
    }

    void reset() noexcept {
        task_.reset();
    }

    static void retire_cold_task(void* target) noexcept {
        static_cast<task<t_type>*>(target)->reset();
    }

    task<t_type> task_;
    detail::scoped_operation_registration registration_{};
};

template <typename t_type>
class scoped_task_awaiter final {
public:
    scoped_task_awaiter(const scoped_task_awaiter&) = delete;
    scoped_task_awaiter& operator=(const scoped_task_awaiter&) = delete;
    scoped_task_awaiter(scoped_task_awaiter&&) = delete;
    scoped_task_awaiter& operator=(scoped_task_awaiter&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready() const noexcept {
        return task_.task_.coroutine_.done();
    }

    [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> continuation) noexcept {
        task_.task_.coroutine_.promise().control_.set_continuation(continuation);
        task_.task_.coroutine_.promise().control_.mark_started();
        return task_.task_.coroutine_;
    }

    t_type await_resume() {
        task_.prepare_direct_completion();
        struct complete_guard final {
            scoped_task_awaiter& awaiter_;
            ~complete_guard() {
                awaiter_.task_.finish_direct_completion();
            }
        } complete_value{*this};
        return task_.task_.coroutine_.promise().result();
    }

private:
    friend class scoped_task<t_type>;

    explicit scoped_task_awaiter(scoped_task<t_type>&& task_value) :
        task_(take_ready_to_start(std::move(task_value))) {
        // Enter running only after the final owner has received the cold task;
        // optional return-value elision must not decide whether a move is legal.
        if (task_.registration_.scoped()) {
            task_.registration_.start();
        }
    }

    [[nodiscard]] static scoped_task<t_type>&& take_ready_to_start(scoped_task<t_type>&& task_value) {
        task_value.prepare_direct_start();
        return std::move(task_value);
    }

    scoped_task<t_type> task_;
};

template <typename t_type>
[[nodiscard]] scoped_task_awaiter<t_type> scoped_task<t_type>::operator co_await() && {
    return scoped_task_awaiter<t_type>{std::move(*this)};
}

// Worker-affine lifetime arena for the cold task frames and borrowed
// capabilities of one owner (a request, a client, a session). Not a
// structured-concurrency scope: running children belong to task_scope.
//
// Lifecycle (each step seals the scope; a sealed scope admits nothing new):
// - close(): discards cold frames; terminates if any attached operation has
//   started and not finished. The destructor and synchronous teardown path.
// - seal(): discards cold frames and leaves started operations running;
//   capabilities stay live until those operations finish.
// - close_and_join(): seal(), then waits for started operations, their leases
//   and capability cleanup to retire, including when invoked reentrantly by a
//   cleanup callback. Single-use.
// bind_worker pins the scope to one worker: starting, joining, or attaching to
// a closed scope on another thread throws std::logic_error; unrecoverable
// destructor or completion violations on another thread terminate.
class operation_scope final {
public:
    operation_scope() noexcept = default;
    ~operation_scope() {
        close();
    }

    operation_scope(const operation_scope&) = delete;
    operation_scope& operator=(const operation_scope&) = delete;
    operation_scope(operation_scope&&) = delete;
    operation_scope& operator=(operation_scope&&) = delete;

    class join_operation final {
    public:
        join_operation(const join_operation&) = delete;
        join_operation& operator=(const join_operation&) = delete;
        join_operation(join_operation&& other) noexcept;
        join_operation& operator=(join_operation&&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready();
        bool await_suspend(std::coroutine_handle<> continuation) noexcept;
        void await_resume() const noexcept {}

    private:
        friend class operation_scope;

        explicit join_operation(operation_scope& scope) noexcept :
            scope_(&scope) {}

        operation_scope* scope_;
        bool started_{false};
    };

    void close() noexcept;
    void seal() noexcept;
    [[nodiscard]] join_operation close_and_join() & noexcept;
    join_operation close_and_join() && = delete;
    [[nodiscard]] bool active() const noexcept {
        return active_;
    }
    [[nodiscard]] bool has_pending_operations() const noexcept {
        return head_ != nullptr;
    }
    // Borrows the worker_ref, which must outlive this scope (the same rule
    // as task_scope). Bind once, before any operation is registered.
    void bind_worker(const worker_ref& worker) &;
    void bind_worker(const worker_ref&) && = delete;
    void bind_worker(worker_ref&&) = delete;
    void bind_worker(const worker_ref&&) = delete;

    // Ties a cold task to this scope: close()/seal() discard it while cold.
    template <typename t_type>
    [[nodiscard]] scoped_task<t_type> attach(task<t_type> task_value) & {
        return scoped_task<t_type>(*this, std::move(task_value));
    }
    template <typename t_type>
    scoped_task<t_type> attach(task<t_type>) && = delete;

private:
    friend class detail::scoped_operation_registration;
    friend class capability_link;
    struct drain_guard;
    void check_worker() const;
    [[nodiscard]] bool on_bound_worker() const noexcept;
    void retire_cold_operations() noexcept;
    void expire_for_join() noexcept;
    void expire_capabilities() noexcept;
    void resume_joiner() noexcept;
    void link(detail::scoped_operation_registration& operation) noexcept;
    void unlink(detail::scoped_operation_registration& operation) noexcept;

    detail::scoped_operation_registration* head_{nullptr};
    capability_link* capability_head_{nullptr};
    const worker_ref* worker_{nullptr};
    std::coroutine_handle<> join_continuation_{};
    bool active_{true};
    bool expiring_capabilities_{false};
    bool join_started_{false};
    bool join_complete_{false};
};

// Untyped intrusive link behind capability_registration.
class capability_link final {
public:
    capability_link() noexcept = default;
    capability_link(operation_scope& scope, void* target, void (*cleanup)(void*) noexcept) noexcept;
    capability_link(const capability_link& other, void* target) noexcept;
    capability_link(capability_link&& other, void* target) noexcept;
    ~capability_link();

    capability_link(const capability_link&) = delete;
    capability_link& operator=(const capability_link&) = delete;
    capability_link(capability_link&&) = delete;
    capability_link& operator=(capability_link&&) = delete;

    void require_active() const;
    [[nodiscard]] operation_scope& scope() const& RUVIA_LIFETIMEBOUND;
    operation_scope& scope() const&& = delete;
    void bind(operation_scope& scope, void* target, void (*cleanup)(void*) noexcept);

private:
    friend class operation_scope;
    void link(operation_scope& scope) noexcept;
    void unlink() noexcept;
    void expire() noexcept;

    operation_scope* scope_{nullptr};
    capability_link* previous_{nullptr};
    capability_link* next_{nullptr};
    void* target_{nullptr};
    void (*cleanup_)(void*) noexcept {nullptr};
    bool active_{false};
};

// Allocation-free link of one owner into an operation_scope: the scope's
// expiry calls `(owner.*expire_member)()` once, on the scope's worker. An
// owner must explicitly rebind itself when copying or moving; ordinary
// copy/move is forbidden. Declare it after the payload so destruction unlinks
// before payload teardown.
template <auto expire_member>
class capability_registration final {
public:
    using owner_type = typename detail::capability_owner<decltype(expire_member)>::type;

    capability_registration() noexcept = default;
    capability_registration(operation_scope& scope, owner_type& owner) noexcept :
        link_(scope, std::addressof(owner), &expire_owner) {}
    capability_registration(const capability_registration& other, owner_type& rebound) noexcept :
        link_(other.link_, std::addressof(rebound)) {}
    capability_registration(capability_registration&& other, owner_type& rebound) noexcept :
        link_(std::move(other.link_), std::addressof(rebound)) {}

    void bind(operation_scope& scope, owner_type& owner) {
        link_.bind(scope, std::addressof(owner), &expire_owner);
    }
    // Throws std::logic_error once the scope has expired this capability.
    void require_active() const {
        link_.require_active();
    }
    [[nodiscard]] operation_scope& scope() const& RUVIA_LIFETIMEBOUND {
        return link_.scope();
    }
    operation_scope& scope() const&& = delete;
    // require_active(), then attaches the cold task to the scope.
    template <typename t_type>
    [[nodiscard]] scoped_task<t_type> attach(task<t_type> task_value) const& {
        return link_.scope().attach(std::move(task_value));
    }
    template <typename t_type>
    scoped_task<t_type> attach(task<t_type>) const&& = delete;

private:
    static void expire_owner(void* owner) noexcept {
        (static_cast<owner_type*>(owner)->*expire_member)();
    }

    capability_link link_;
};

}  // namespace ruvia
