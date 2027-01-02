#pragma once

#include <coroutine>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <utility>

#include "ruvia/detail/cold_wait.h"
#include "ruvia/detail/scope_join.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

class capability_link;
class capability_scope;

namespace detail {

class scoped_task_node;

template <typename member_type>
struct capability_owner_traits;

template <typename owner_type>
struct capability_owner_traits<void (owner_type::*)() noexcept> final {
    using type = owner_type;
};

}  // namespace detail

template <typename member_type>
concept capability_expire_member = requires {
    typename detail::capability_owner_traits<member_type>::type;
};

template <capability_expire_member member_type>
using capability_member_owner = typename detail::capability_owner_traits<member_type>::type;

// Worker-affine lifetime arena for the cold task frames and borrowed
// capabilities of one owner (a request, a client, a session). Not a
// structured-concurrency scope: running children belong to task_group.
//
// Lifecycle (each step seals the scope; a sealed scope admits nothing new):
// - close(): discards cold frames; terminates if any attached operation has
//   started and not finished. The destructor and synchronous teardown path.
// - seal(): discards cold frames and leaves started operations running;
//   capabilities stay live until those operations finish.
// - close_and_join(): seal(), then waits for started operations, their leases
//   and capability cleanup to retire, including when invoked reentrantly by a
//   cleanup callback. Only one join may be in flight; later joins are idempotent.
// The scope retains its worker_ref: starting, joining,
// registering a capability, or attaching on another thread throws
// std::logic_error; unrecoverable non-empty teardown or completion violations
// on another thread terminate.
class capability_scope final {
public:
    explicit capability_scope(worker_ref worker);
    ~capability_scope();

    capability_scope(const capability_scope&) = delete;
    capability_scope& operator=(const capability_scope&) = delete;
    capability_scope(capability_scope&&) = delete;
    capability_scope& operator=(capability_scope&&) = delete;

    class join_operation final {
    public:
        join_operation(const join_operation&) = delete;
        join_operation& operator=(const join_operation&) = delete;
        join_operation(join_operation&&) noexcept = default;
        join_operation& operator=(join_operation&&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready();
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept;
        void await_resume() noexcept;

    private:
        friend class capability_scope;

        explicit join_operation(capability_scope& scope) noexcept :
            scope_(scope) {}

        detail::cold_wait wait_;
        capability_scope& scope_;
    };

    void close() noexcept;
    void seal() noexcept;
    [[nodiscard]] join_operation close_and_join() & noexcept RUVIA_LIFETIMEBOUND;
    join_operation close_and_join() && = delete;
    [[nodiscard]] bool active() const noexcept {
        return active_;
    }
    [[nodiscard]] bool has_pending_operations() const noexcept {
        return cold_head_ != nullptr || running_count_ != 0 || retiring_count_ != 0;
    }

    // Ties a cold 8-byte task to this scope: close()/seal() discard its cold
    // frame before capability teardown while keeping the handle pointer-sized.
    template <typename t_type>
    [[nodiscard]] task<t_type> attach(task<t_type>&& source) & RUVIA_LIFETIMEBOUND {
        // A rejected scoped task may only be retired on its original worker.
        check_worker();
        if (source.raw_ == 0) [[unlikely]] {
            throw std::logic_error("cannot attach an empty ruvia::task");
        }
        if (source.is_scoped() || source.control().started()) [[unlikely]] {
            throw std::logic_error("scoped operation registration is already bound");
        }
        auto task_value = std::move(source);
        if (auto* node = attach_cold_frame(task_value.unscoped_coroutine_address())) {
            task_value.set_scoped_node(node);
        } else {
            task_value.set_expired();
        }
        return task_value;
    }
    template <typename t_type>
    task<t_type> attach(task<t_type>&&) && = delete;

private:
    friend class detail::scoped_task_node;
    friend class capability_link;
    void check_worker() const;
    [[nodiscard]] bool on_bound_worker() const noexcept;
    [[nodiscard]] detail::scoped_task_header* attach_cold_frame(void* coroutine_address);
    void expire_capabilities() noexcept;
    void finish_retirement_if_idle() noexcept;
    void link_cold(detail::scoped_task_node& operation) noexcept;
    void unlink_cold(detail::scoped_task_node& operation) noexcept;
    void promote_cold_to_running(detail::scoped_task_node& operation) noexcept;
    void complete_running_operation() noexcept;
    void complete_retiring_operation() noexcept;

    detail::scoped_task_node* cold_head_{nullptr};
    std::size_t running_count_{0};
    std::size_t retiring_count_{0};
    capability_link* capability_head_{nullptr};
    worker_ref worker_;
    detail::scope_join join_;
    bool active_{true};
};

// Untyped intrusive link behind capability_registration.
class capability_link final {
public:
    capability_link() noexcept = default;
    capability_link(capability_scope& scope RUVIA_LIFETIMEBOUND, void* target RUVIA_LIFETIMEBOUND, void (*cleanup)(void*) noexcept);
    capability_link(const capability_link& other, void* target RUVIA_LIFETIMEBOUND) noexcept;
    capability_link(capability_link&& other, void* target RUVIA_LIFETIMEBOUND) noexcept;
    ~capability_link();

    capability_link(const capability_link&) = delete;
    capability_link& operator=(const capability_link&) = delete;
    capability_link(capability_link&&) = delete;
    capability_link& operator=(capability_link&&) = delete;

    void require_active() const;
    [[nodiscard]] capability_scope& scope() const& RUVIA_LIFETIMEBOUND;
    capability_scope& scope() const&& = delete;
    void bind(capability_scope& scope RUVIA_LIFETIME_CAPTURE_BY_THIS, void* target RUVIA_LIFETIME_CAPTURE_BY_THIS, void (*cleanup)(void*) noexcept) &;
    void bind(capability_scope&, void*, void (*)(void*) noexcept) && = delete;

private:
    friend class capability_scope;
    void link(capability_scope& scope) noexcept;
    // A replacement already holds this node's links; nullptr just removes it.
    void replace_in_list(capability_link* replacement) noexcept;
    void expire() noexcept;

    // Scope expiry and neighbouring links can update a const registration.
    mutable capability_scope* scope_{nullptr};
    mutable capability_link* previous_{nullptr};
    mutable capability_link* next_{nullptr};
    void* target_{nullptr};
    void (*cleanup_)(void*) noexcept {nullptr};
    mutable bool active_{false};
};

// Allocation-free link of one owner into an capability_scope: the scope's
// expiry calls `(owner.*expire_member)()` once, on the scope's worker. An
// owner must explicitly rebind itself when copying or moving; ordinary
// copy/move is forbidden. Declare it after the payload so destruction unlinks
// before payload teardown.
template <auto expire_member>
    requires capability_expire_member<decltype(expire_member)>
class capability_registration final {
public:
    using owner_type = capability_member_owner<decltype(expire_member)>;

    capability_registration() noexcept = default;
    capability_registration(capability_scope& scope RUVIA_LIFETIMEBOUND, owner_type& owner RUVIA_LIFETIMEBOUND) :
        link_(scope, std::addressof(owner), &expire_owner) {}
    capability_registration(const capability_registration& other, owner_type& rebound RUVIA_LIFETIMEBOUND) noexcept :
        link_(other.link_, std::addressof(rebound)) {}
    capability_registration(capability_registration&& other, owner_type& rebound RUVIA_LIFETIMEBOUND) noexcept :
        link_(std::move(other.link_), std::addressof(rebound)) {}

    void bind(capability_scope& scope RUVIA_LIFETIME_CAPTURE_BY_THIS, owner_type& owner RUVIA_LIFETIME_CAPTURE_BY_THIS) & {
        link_.bind(scope, std::addressof(owner), &expire_owner);
    }
    void bind(capability_scope&, owner_type&) && = delete;
    // Throws std::logic_error once the scope has expired this capability.
    void require_active() const {
        link_.require_active();
    }
    [[nodiscard]] capability_scope& scope() const& RUVIA_LIFETIMEBOUND {
        return link_.scope();
    }
    capability_scope& scope() const&& = delete;
    // require_active(), then attaches the cold task to the scope.
    template <typename t_type>
    [[nodiscard]] task<t_type> attach(task<t_type>&& task_value) const& RUVIA_LIFETIMEBOUND {
        return link_.scope().attach(std::move(task_value));
    }
    template <typename t_type>
    task<t_type> attach(task<t_type>&&) const&& = delete;

private:
    static void expire_owner(void* owner) noexcept {
        (static_cast<owner_type*>(owner)->*expire_member)();
    }

    capability_link link_;
};

}  // namespace ruvia
