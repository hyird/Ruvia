#pragma once

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/capability_scope.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"

namespace ruvia {

enum class client_phase : std::uint8_t {
    fresh,
    connecting,
    connected,
    closing,
    closed,
};

namespace detail {

struct client_lifecycle_access final {
    template <typename owner_type>
    [[nodiscard]] static consteval bool satisfies_owner_contract() noexcept;
};

struct client_lifecycle_ops final {
    std::string_view client_name_;
    void (*throw_not_ready_)();
    std::shared_ptr<void> (*shared_from_this_)(void* owner);
    task<void> (*connect_)(void* owner, operation_options options);
    void (*close_now_)(void* owner) noexcept;
    task<void> (*join_)(void* owner);
    task<void> (*join_after_operations_)(void* owner);
};

class client_lifecycle_core final {
public:
    client_lifecycle_core(void* owner, const client_lifecycle_ops& ops, const event_loop_ref& loop RUVIA_LIFETIMEBOUND, client_phase initial);
    ~client_lifecycle_core();

    client_lifecycle_core(const client_lifecycle_core&) = delete;
    client_lifecycle_core& operator=(const client_lifecycle_core&) = delete;
    client_lifecycle_core(client_lifecycle_core&&) = delete;
    client_lifecycle_core& operator=(client_lifecycle_core&&) = delete;

    [[nodiscard]] static event_loop_ref require_loop(event_loop_ref loop, std::string_view client_name);

    [[nodiscard]] task<void> connect(operation_options options);
    void require_ready() const;
    [[nodiscard]] ::ruvia::capability_scope& capability_scope() & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] stop_token token() const&;
    void request_stop() noexcept;
    [[nodiscard]] task<void> shutdown();

private:
    // Exposing a fresh scope competes atomically with claiming an empty,
    // off-worker close. Only the winner can touch the scope until publication.
    enum class lifecycle_state : std::uint8_t {
        fresh,
        fresh_scope_exposed,
        connecting,
        connected,
        closing,
        closing_unpublished,
        closed,
    };

    enum class shutdown_mode : std::uint8_t {
        caller,
        retirement,
    };

    class caller_wait_guard;

    [[nodiscard]] static const worker_ref& require_valid_worker(const event_loop_ref& loop, std::string_view client_name);
    [[nodiscard]] static lifecycle_state validate_initial_phase(client_phase initial, std::string_view client_name);

    void bind_stop();
    void require_current(std::string_view suffix) const;
    void rollback_unpublished(std::shared_ptr<void> state) noexcept;
    void finish_unpublished_close() noexcept;
    [[nodiscard]] task<void> connect_on_worker(std::shared_ptr<void> owner_lifetime, operation_options options);
    [[nodiscard]] lifecycle_state begin_close(lifecycle_state fresh_close, bool& claimed) noexcept;
    [[nodiscard]] static task<void> noop_shutdown();
    [[nodiscard]] task<void> shutdown_owned(std::shared_ptr<void> state_value, shutdown_mode mode);
    void start_close() noexcept;
    [[nodiscard]] task<void> close_on_worker();
    void finish_close(std::exception_ptr failure) noexcept;

    void* owner_;
    const client_lifecycle_ops* ops_;
    const event_loop_ref& loop_;
    const worker_ref& worker_;
    stop_source stop_;
    worker_signal close_signal_;
    std::exception_ptr close_failure_;
    std::size_t caller_close_waiters_{0};
    std::atomic<lifecycle_state> phase_;
    bool close_started_{};
    bool close_failure_observed_{};
    bool connecting_{};
    // Destroy stop registration first to unlink callbacks before invalidating
    // cold operations in operations_.
    ::ruvia::capability_scope operations_;
    event_loop_stop_registration stop_registration_;
};

}  // namespace detail

// Composed by an address-stable protocol owner, after its backend and memory.
// Owns the sole standalone-client startup/cancel/retirement chain. Backend
// connect/close/join and the not-ready error are explicit compile-time policies.
// No extra allocation, sharing, or locking is added to operation admission.
template <typename owner_type>
class client_lifecycle final {
public:
    client_lifecycle(owner_type& owner_value RUVIA_LIFETIMEBOUND, const event_loop_ref& loop RUVIA_LIFETIMEBOUND, client_phase initial = client_phase::fresh) :
        core_(std::addressof(owner_value), ops(), loop, initial) {}
    client_lifecycle(owner_type&, event_loop_ref&&, client_phase = client_phase::fresh) = delete;
    client_lifecycle(owner_type&, const event_loop_ref&&, client_phase = client_phase::fresh) = delete;

    ~client_lifecycle() = default;

    client_lifecycle(const client_lifecycle&) = delete;
    client_lifecycle& operator=(const client_lifecycle&) = delete;
    client_lifecycle(client_lifecycle&&) = delete;
    client_lifecycle& operator=(client_lifecycle&&) = delete;

    [[nodiscard]] static event_loop_ref require_loop(event_loop_ref loop) {
        return detail::client_lifecycle_core::require_loop(std::move(loop), std::string_view(owner_type::client_name));
    }

    [[nodiscard]] task<void> connect(operation_options options = {})
        requires requires(owner_type& owner, operation_options opts) {
            { owner.backend().connect(std::move(opts)) } -> std::same_as<task<void>>;
        }
    {
        return core_.connect(std::move(options));
    }

    void require_ready() const {
        core_.require_ready();
    }

    [[nodiscard]] ::ruvia::capability_scope& capability_scope() & noexcept RUVIA_LIFETIMEBOUND {
        return core_.capability_scope();
    }
    ::ruvia::capability_scope& capability_scope() && = delete;

    [[nodiscard]] stop_token token() const& {
        return core_.token();
    }
    stop_token token() const&& = delete;

    void request_stop() noexcept {
        core_.request_stop();
    }

    [[nodiscard]] task<void> shutdown() {
        return core_.shutdown();
    }

private:
    friend struct detail::client_lifecycle_access;

    [[nodiscard]] static consteval bool satisfies_owner_contract() noexcept {
        return requires(owner_type& owner, operation_options options) {
            { std::string_view(owner_type::client_name) };
            owner_type::throw_not_ready();
            { owner.shared_from_this() } -> std::same_as<std::shared_ptr<owner_type>>;
            requires(!requires { owner.backend().connect(std::move(options)); } || requires { { owner.backend().connect(std::move(options)) } -> std::same_as<task<void>>; });
            { owner.backend().close_now() } noexcept;
            requires(!requires { owner.backend().join(); } || requires { { owner.backend().join() } -> std::same_as<task<void>>; });
            requires(!requires { owner.backend().join_after_operations(); } || requires { { owner.backend().join_after_operations() } -> std::same_as<task<void>>; });
        };
    }

    [[nodiscard]] static consteval detail::client_lifecycle_ops make_ops() noexcept {
        static_assert(satisfies_owner_contract(), "owner_type must satisfy client_lifecycle_owner requirements");
        detail::client_lifecycle_ops table{
            .client_name_ = std::string_view(owner_type::client_name),
            .throw_not_ready_ =
                []() {
            owner_type::throw_not_ready();
        },
            .shared_from_this_ =
                [](void* owner) -> std::shared_ptr<void> {
            return static_cast<owner_type*>(owner)->shared_from_this();
        },
            .connect_ = nullptr,
            .close_now_ =
                [](void* owner) noexcept {
            static_cast<owner_type*>(owner)->backend().close_now();
        },
            .join_ = nullptr,
            .join_after_operations_ = nullptr,
        };
        if constexpr (requires(owner_type& owner, operation_options options) {
                          { owner.backend().connect(std::move(options)) } -> std::same_as<task<void>>;
                      }) {
            table.connect_ = [](void* owner, operation_options options) -> task<void> {
                return static_cast<owner_type*>(owner)->backend().connect(std::move(options));
            };
        }
        if constexpr (requires(owner_type& owner) {
                          { owner.backend().join() } -> std::same_as<task<void>>;
                      }) {
            table.join_ = [](void* owner) -> task<void> {
                return static_cast<owner_type*>(owner)->backend().join();
            };
        }
        if constexpr (requires(owner_type& owner) {
                          { owner.backend().join_after_operations() } -> std::same_as<task<void>>;
                      }) {
            table.join_after_operations_ = [](void* owner) -> task<void> {
                return static_cast<owner_type*>(owner)->backend().join_after_operations();
            };
        }
        return table;
    }

    [[nodiscard]] static const detail::client_lifecycle_ops& ops() noexcept {
        static constexpr detail::client_lifecycle_ops table = make_ops();
        return table;
    }

    detail::client_lifecycle_core core_;
};

namespace detail {

template <typename owner_type>
[[nodiscard]] consteval bool client_lifecycle_access::satisfies_owner_contract() noexcept {
    return client_lifecycle<owner_type>::satisfies_owner_contract();
}

}  // namespace detail

template <typename owner_type>
concept client_lifecycle_owner =
    std::is_class_v<owner_type> &&
    !std::is_const_v<owner_type> &&
    !std::is_volatile_v<owner_type> &&
    detail::client_lifecycle_access::satisfies_owner_contract<owner_type>();

}  // namespace ruvia
