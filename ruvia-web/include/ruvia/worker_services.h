#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/blocking_pool.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

// Which host cancellation signal a blocking-pool task inherits in addition to
// any caller-supplied options.stop_token_.
enum class blocking_cancellation : std::uint8_t {
    // Inherits the host's stop_token() (worker shutdown plus single-request
    // disconnect or subrequest cancellation).
    inherit,
    // Inherits only worker shutdown cancellation, ignoring single-request
    // disconnect or subrequest cancellation (for example, shared cache refresh).
    worker_only,
};

class context;
class env;
class http_client;
class http_client_ref;
class request_io_metrics;
class request_stream;
class upgraded_context;
class web_worker_context;
class worker_services;

namespace detail {

class borrowed_clients;
class context_services;
struct context_worker_services;
class http_client_registry;
class worker_capabilities;
class worker_state_registry;
struct worker_capability_slot;

template <typename t_type>
struct type_key_tag final {
    inline static constexpr std::byte value{};
};

}  // namespace detail

// One stable address per type, used as a capability or state binding identity.
// Requires neither RTTI nor cross-boundary type-name comparisons.
template <typename t_type>
[[nodiscard]] const void* type_key() noexcept {
    return &detail::type_key_tag<std::remove_cvref_t<t_type>>::value;
}

namespace detail {

[[nodiscard]] inline const void* http_client_capability_key() noexcept {
    return type_key<http_client_registry>();
}

[[nodiscard]] inline const void* borrowed_http_client_kind_key() noexcept {
    return type_key<http_client>();
}

// Startup-registered recipe for one per-worker state type: the erased user
// factory plus the instance create/destroy pair. The factory runs once inside
// each worker's active identity window before that worker begins dispatching
// callbacks or requests.
class worker_state_definition final {
public:
    worker_state_definition(const worker_state_definition&) = delete;
    worker_state_definition& operator=(const worker_state_definition&) = delete;

    worker_state_definition(worker_state_definition&& other) noexcept :
        type_key_(std::exchange(other.type_key_, nullptr)),
        factory_(std::exchange(other.factory_, nullptr)),
        destroy_factory_(std::exchange(other.destroy_factory_, nullptr)),
        create_instance_(std::exchange(other.create_instance_, nullptr)),
        destroy_instance_(std::exchange(other.destroy_instance_, nullptr)) {}
    worker_state_definition& operator=(worker_state_definition&&) = delete;

    ~worker_state_definition() {
        auto* const factory = std::exchange(factory_, nullptr);
        auto* const destroy = std::exchange(destroy_factory_, nullptr);
        if (factory != nullptr && destroy != nullptr) {
            destroy(factory);
        }
    }

    template <typename t_type, typename factory_type>
    [[nodiscard]] static worker_state_definition make(factory_type&& factory) {
        using stored_type = std::decay_t<factory_type>;
        static_assert(std::is_invocable_v<stored_type&>, "worker state factory must be invocable with no arguments");
        static_assert(std::is_constructible_v<t_type, std::invoke_result_t<stored_type&>>, "worker state factory must return a value that constructs T");
        worker_state_definition definition;
        definition.type_key_ = ruvia::type_key<t_type>();
        auto stored_factory = std::make_unique<stored_type>(std::forward<factory_type>(factory));
        definition.factory_ = stored_factory.release();
        definition.destroy_factory_ = [](void* factory_value) noexcept {
            std::default_delete<stored_type>{}(static_cast<stored_type*>(factory_value));
        };
        definition.create_instance_ = [](void* factory_value) -> void* {
            return std::make_unique<t_type>((*static_cast<stored_type*>(factory_value))()).release();
        };
        definition.destroy_instance_ = [](void* instance) noexcept {
            std::default_delete<t_type>{}(static_cast<t_type*>(instance));
        };
        return definition;
    }

    template <typename t_type>
    [[nodiscard]] static worker_state_definition borrow(t_type& instance) noexcept {
        static_assert(!std::is_const_v<t_type>, "a borrowed worker state must be mutable");
        worker_state_definition definition;
        definition.type_key_ = ruvia::type_key<t_type>();
        definition.factory_ = std::addressof(instance);
        definition.destroy_factory_ = [](void*) noexcept {};
        definition.create_instance_ = [](void* borrowed) -> void* {
            return borrowed;
        };
        definition.destroy_instance_ = [](void*) noexcept {};
        return definition;
    }

    [[nodiscard]] const void* type_key() const noexcept {
        return type_key_;
    }

    [[nodiscard]] bool valid() const noexcept {
        return type_key_ != nullptr && factory_ != nullptr && destroy_factory_ != nullptr && create_instance_ != nullptr && destroy_instance_ != nullptr;
    }

private:
    friend class worker_state_registry;

    using destroy_factory_type = void (*)(void*) noexcept;
    using create_instance_type = void* (*)(void*);
    using destroy_instance_type = void (*)(void*) noexcept;

    worker_state_definition() noexcept = default;

    const void* type_key_{nullptr};
    void* factory_{nullptr};
    destroy_factory_type destroy_factory_{nullptr};
    create_instance_type create_instance_{nullptr};
    destroy_instance_type destroy_instance_{nullptr};
};

}  // namespace detail

// A copyable view of the complete client registry set owned by one worker, or
// of the clients a router borrows for its dispatches. The only other state is
// detached: partial registry graphs are not representable. Detached views are
// only placeholders for contexts built without worker capabilities; an
// attached view never outlives its worker, which joins all posted work before
// destroying its registries, nor a router's dispatch.
class worker_client_registry_view final {
public:
    [[nodiscard]] static constexpr worker_client_registry_view detached() noexcept {
        return worker_client_registry_view(nullptr);
    }

    [[nodiscard]] constexpr bool attached() const noexcept {
        return borrowed_ != nullptr || (extensions_ != nullptr && extension_count_ != 0);
    }

    [[nodiscard]] constexpr bool has_borrowed() const noexcept {
        return borrowed_ != nullptr;
    }

    [[nodiscard]] const void* borrowed_extension(const void* kind_key, std::string_view alias) const noexcept;
    [[nodiscard]] void* capability_registry(const void* key) const noexcept;

    [[nodiscard]] http_client_ref http_client(operation_scope& operation_scope, const stop_token& stop_token) const;
    [[nodiscard]] http_client_ref http_client(std::string_view alias, operation_scope& operation_scope, const stop_token& stop_token) const;

private:
    friend class const_worker_services;
    friend class worker_services;
    friend class detail::context_services;
    friend struct detail::context_worker_services;
    friend class detail::worker_capabilities;

    // Returns a view that queries `borrowed` first and falls back to this
    // view's capability slots when an alias or capability kind is absent.
    [[nodiscard]] constexpr worker_client_registry_view overlay(const detail::borrowed_clients& borrowed) const noexcept {
        auto copy = *this;
        copy.borrowed_ = &borrowed;
        return copy;
    }

    [[nodiscard]] constexpr worker_client_registry_view with_overlay(const detail::borrowed_clients* borrowed) const noexcept {
        return borrowed != nullptr ? overlay(*borrowed) : *this;
    }

    constexpr worker_client_registry_view(const detail::worker_capability_slot* extensions = nullptr, std::size_t extension_count = 0) noexcept :
        extensions_(extensions),
        extension_count_(extension_count) {}

    explicit constexpr worker_client_registry_view(const detail::borrowed_clients& borrowed) noexcept :
        borrowed_(&borrowed) {}

    explicit constexpr worker_client_registry_view(std::nullptr_t) noexcept {}

    [[nodiscard]] const ::ruvia::http_client* try_borrowed_http_client(std::string_view alias) const noexcept;

    const detail::borrowed_clients* borrowed_{nullptr};
    const detail::worker_capability_slot* extensions_{nullptr};
    std::size_t extension_count_{0};
};

// Read-only view of worker-level resources built from a `const` host. Exposes
// only `const T&` per-worker state while preserving read-only env, blocking
// pool offloading, and downstream client registries.
class const_worker_services final {
public:
    template <typename state_type>
    [[nodiscard]] const std::remove_const_t<state_type>& worker_state() const {
        return *static_cast<const std::remove_const_t<state_type>*>(worker_state_instance(ruvia::type_key<std::remove_const_t<state_type>>()));
    }

    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type callable, operation_options options = {}) const {
        return dispatch_blocking(std::move(callable), blocking_cancellation::inherit, std::move(options), false);
    }

    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type callable, blocking_cancellation cancellation, operation_options options = {}) const {
        return dispatch_blocking(std::move(callable), cancellation, std::move(options), false);
    }

    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type callable, operation_options options = {}) const {
        return dispatch_blocking(std::move(callable), blocking_cancellation::inherit, std::move(options), true);
    }

    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type callable, blocking_cancellation cancellation, operation_options options = {}) const {
        return dispatch_blocking(std::move(callable), cancellation, std::move(options), true);
    }

    [[nodiscard]] const ruvia::env& env() const noexcept;

    [[nodiscard]] http_client_ref http_client() const;
    [[nodiscard]] http_client_ref http_client(std::string_view alias) const;

    [[nodiscard]] constexpr worker_client_registry_view client_registries() const noexcept {
        return clients_;
    }
    [[nodiscard]] ::ruvia::operation_scope& operation_scope() const noexcept {
        return *operation_scope_;
    }
    [[nodiscard]] ::ruvia::request_io_metrics* io_metrics() const noexcept {
        return io_metrics_;
    }
    [[nodiscard]] const ::ruvia::stop_token& stop_token() const noexcept {
        return *stop_token_;
    }
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return *worker_;
    }

private:
    friend class worker_services;

    // `io_metrics` is the request's counter block, null for a posted job.
    constexpr const_worker_services(const worker_ref& worker, const ::ruvia::stop_token& stop_token_value, const ::ruvia::stop_token& worker_stop_token, const detail::worker_state_registry* worker_states, worker_client_registry_view clients, ::ruvia::operation_scope& operation_scope_value, ::ruvia::request_io_metrics* io_metrics, const ruvia::env* env) noexcept :
        worker_(&worker),
        stop_token_(&stop_token_value),
        worker_stop_token_(&worker_stop_token),
        worker_states_(worker_states),
        clients_(clients),
        operation_scope_(&operation_scope_value),
        io_metrics_(io_metrics),
        env_(env) {}

    [[nodiscard]] constexpr const_worker_services overlay(const detail::borrowed_clients* clients, const detail::worker_state_registry* states) const noexcept {
        auto copy = *this;
        if (clients != nullptr) {
            copy.clients_ = clients_.overlay(*clients);
        }
        if (states != nullptr) {
            copy.parent_worker_states_ = worker_states_;
            copy.worker_states_ = states;
        }
        return copy;
    }

    [[nodiscard]] constexpr const_worker_services with_operation_scope(::ruvia::operation_scope& scope) const noexcept {
        auto copy = *this;
        copy.operation_scope_ = &scope;
        return copy;
    }

    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> dispatch_blocking(callable_type callable, blocking_cancellation cancellation, operation_options options, bool join_started) const {
        const ::ruvia::stop_token* base_token = nullptr;
        switch (cancellation) {
            case blocking_cancellation::inherit:
                base_token = stop_token_;
                break;
            case blocking_cancellation::worker_only:
                base_token = worker_stop_token_;
                break;
            default:
                throw std::invalid_argument("invalid blocking cancellation policy");
        }
        if (!options.stop_token_.stoppable()) {
            options.stop_token_ = *base_token;
        }
        if (!base_token->stoppable() || options.stop_token_ == *base_token) {
            return operation_scope_->attach(join_started ? ruvia::run_blocking_joined(*worker_, std::move(callable), std::move(options)) : ruvia::run_blocking(*worker_, std::move(callable), std::move(options)));
        }
        return operation_scope_->attach(run_blocking_combined(*worker_, *base_token, std::move(callable), std::move(options), join_started));
    }

    template <blocking_callable callable_type>
    [[nodiscard]] static task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_combined(worker_ref worker_value, ::ruvia::stop_token worker_token, callable_type callable, operation_options options, bool join_started) {
        const linked_operation_options linked(options, worker_token);
        if (join_started) {
            co_return co_await ruvia::run_blocking_joined(std::move(worker_value), std::move(callable), linked.options());
        }
        co_return co_await ruvia::run_blocking(std::move(worker_value), std::move(callable), linked.options());
    }

    [[nodiscard]] void* worker_state_instance(const void* type_key) const;

    const worker_ref* worker_;
    const ::ruvia::stop_token* stop_token_;
    const ::ruvia::stop_token* worker_stop_token_;
    const detail::worker_state_registry* worker_states_;
    const detail::worker_state_registry* parent_worker_states_{nullptr};
    worker_client_registry_view clients_;
    ::ruvia::operation_scope* operation_scope_;
    ::ruvia::request_io_metrics* io_metrics_;
    const ruvia::env* env_;
};

// The worker-level resources a mutable request or posted job reaches, built on
// demand by its host (see worker_services_access). It borrows that host, so it
// must not outlive it.
class worker_services final {
public:
    template <typename state_type>
    [[nodiscard]] state_type& worker_state() const {
        return *static_cast<std::remove_const_t<state_type>*>(base_.worker_state_instance(ruvia::type_key<std::remove_const_t<state_type>>()));
    }

    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type callable, operation_options options = {}) const {
        return base_.run_blocking(std::move(callable), std::move(options));
    }

    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type callable, blocking_cancellation cancellation, operation_options options = {}) const {
        return base_.run_blocking(std::move(callable), cancellation, std::move(options));
    }

    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type callable, operation_options options = {}) const {
        return base_.run_blocking_joined(std::move(callable), std::move(options));
    }

    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type callable, blocking_cancellation cancellation, operation_options options = {}) const {
        return base_.run_blocking_joined(std::move(callable), cancellation, std::move(options));
    }

    [[nodiscard]] const ruvia::env& env() const noexcept {
        return base_.env();
    }

    [[nodiscard]] http_client_ref http_client() const;
    [[nodiscard]] http_client_ref http_client(std::string_view alias) const;

    [[nodiscard]] constexpr worker_client_registry_view client_registries() const noexcept {
        return base_.client_registries();
    }
    [[nodiscard]] ::ruvia::operation_scope& operation_scope() const noexcept {
        return base_.operation_scope();
    }
    [[nodiscard]] ::ruvia::request_io_metrics* io_metrics() const noexcept {
        return base_.io_metrics();
    }
    [[nodiscard]] const ::ruvia::stop_token& stop_token() const noexcept {
        return base_.stop_token();
    }
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return base_.worker();
    }

    [[nodiscard]] constexpr operator const_worker_services() const noexcept {
        return base_;
    }

private:
    friend class ::ruvia::context;
    friend class ::ruvia::request_stream;
    friend class ::ruvia::upgraded_context;
    friend class ::ruvia::web_worker_context;

    constexpr explicit worker_services(const_worker_services base) noexcept :
        base_(base) {}

    constexpr worker_services(const worker_ref& worker, const ::ruvia::stop_token& stop_token_value, const ::ruvia::stop_token& worker_stop_token, const detail::worker_state_registry* worker_states, worker_client_registry_view clients, ::ruvia::operation_scope& operation_scope_value, ::ruvia::request_io_metrics* io_metrics, const ruvia::env* env) noexcept :
        base_(worker, stop_token_value, worker_stop_token, worker_states, clients, operation_scope_value, io_metrics, env) {}

    // Returns a derived view layering router/scope clients and worker states
    // over this view while preserving fallback to parent/host resources.
    [[nodiscard]] constexpr worker_services overlay(const detail::borrowed_clients* clients, const detail::worker_state_registry* states) const noexcept {
        return worker_services(base_.overlay(clients, states));
    }

    [[nodiscard]] constexpr worker_services with_operation_scope(::ruvia::operation_scope& scope) const noexcept {
        return worker_services(base_.with_operation_scope(scope));
    }

    const_worker_services base_;
};

// The worker-level resources shared by context, request_stream and
// web_worker_context: worker state, the blocking pool, env and the client
// registries. Executors and client handles bind to the host's operation
// lifetime and stop_token(), so only lvalue hosts hand them out.
template <typename host_type>
class worker_services_access {
public:
    // Borrows this worker's registered instance; never hand it to another
    // worker. An unregistered type throws std::logic_error.
    template <typename state_type>
    [[nodiscard]] state_type& worker_state() & RUVIA_LIFETIMEBOUND {
        return services().template worker_state<state_type>();
    }
    template <typename state_type>
    [[nodiscard]] const std::remove_const_t<state_type>& worker_state() const& RUVIA_LIFETIMEBOUND {
        return const_services().template worker_state<state_type>();
    }
    template <typename state_type>
    state_type& worker_state() && = delete;
    template <typename state_type>
    const std::remove_const_t<state_type>& worker_state() const&& = delete;

    // The callable executes on the blocking pool and must own everything it
    // touches. Completion resumes on this worker; options.timeout_ or shutdown
    // stops the wait without joining a still-running foreign callable, and
    // options.stop_token_ is combined with the host's stop_token().
    // Rejection and callable exceptions are retained in blocking_result. Inspect
    // status() for load shedding or use std::move(result).take_value() to throw.
    // With application::blocking_pool(nullptr) the result reports
    // blocking_status::unavailable without submitting the callable.
    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type callable, operation_options options = {}) const& {
        return services().run_blocking(std::move(callable), std::move(options));
    }
    template <blocking_callable callable_type>
    task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type, operation_options = {}) const&& = delete;

    // Selects whether this task inherits the host's request cancellation or only
    // worker shutdown cancellation (combined with any explicit options.stop_token_).
    template <blocking_callable callable_type, std::same_as<blocking_cancellation> cancellation_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type callable, cancellation_type cancellation, operation_options options = {}) const& {
        return services().run_blocking(std::move(callable), cancellation, std::move(options));
    }
    template <blocking_callable callable_type, std::same_as<blocking_cancellation> cancellation_type>
    task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking(callable_type, cancellation_type, operation_options = {}) const&& = delete;

    // Cancels or times out only before a pool thread starts `callable`; once
    // execution has started, waits for `callable` to finish unless this worker
    // itself stops.
    template <blocking_callable callable_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type callable, operation_options options = {}) const& {
        return services().run_blocking_joined(std::move(callable), std::move(options));
    }
    template <blocking_callable callable_type>
    task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type, operation_options = {}) const&& = delete;

    template <blocking_callable callable_type, std::same_as<blocking_cancellation> cancellation_type>
    [[nodiscard]] task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type callable, cancellation_type cancellation, operation_options options = {}) const& {
        return services().run_blocking_joined(std::move(callable), cancellation, std::move(options));
    }
    template <blocking_callable callable_type, std::same_as<blocking_cancellation> cancellation_type>
    task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_joined(callable_type, cancellation_type, operation_options = {}) const&& = delete;

    // The application's env; an empty one when the host has none.
    [[nodiscard]] const ruvia::env& env() const& noexcept RUVIA_LIFETIMEBOUND {
        return services().env();
    }
    const ruvia::env& env() const&& = delete;

    // Defined in the library and instantiated there for every host.
    [[nodiscard]] http_client_ref http_client() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] http_client_ref http_client(std::string_view alias) const& RUVIA_LIFETIMEBOUND;
    http_client_ref http_client() const&& = delete;
    http_client_ref http_client(std::string_view) const&& = delete;

    // Exposes the host's worker_services view so capability extensions (such as
    // ruvia::db, ruvia::redis, or downstream worker clients) bind to this
    // host's operation lifetime, cancellation token, and request I/O metrics.
    [[nodiscard]] ruvia::worker_services worker_services() & noexcept RUVIA_LIFETIMEBOUND {
        return services();
    }
    [[nodiscard]] ruvia::const_worker_services worker_services() const& noexcept RUVIA_LIFETIMEBOUND {
        return const_services();
    }
    ruvia::worker_services worker_services() && = delete;
    ruvia::const_worker_services worker_services() const&& = delete;

private:
    friend host_type;

    worker_services_access() = default;

    [[nodiscard]] ruvia::worker_services services() const noexcept {
        return static_cast<const host_type&>(*this).services();
    }
    [[nodiscard]] ruvia::const_worker_services const_services() const noexcept {
        return services();
    }
};

}  // namespace ruvia
