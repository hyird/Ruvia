#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "blocking_pool.h"
#include "operation_options.h"
#include "operation_scope.h"
#include "stop_token.h"
#include "task.h"
#include "worker_ref.h"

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
class web_worker_context;
#ifdef RUVIA_ENABLE_DATABASE
class db_executor;
#endif
#ifdef RUVIA_ENABLE_REDIS
class redis_executor;
#endif

namespace detail {

class borrowed_clients;
class db_registry;
class http_client_registry;
class redis_registry;
class worker_state_registry;
struct request_io_metrics;

template <typename t_type>
struct type_key_tag final {
    inline static constexpr std::byte value{};
};

// One stable address per type, used as the binding's identity. Cheaper and more
// robust than typeid: no RTTI requirement and no cross-boundary name equality.
template <typename t_type>
[[nodiscard]] const void* type_key() noexcept {
    return &type_key_tag<std::remove_cvref_t<t_type>>::value;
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
        definition.type_key_ = detail::type_key<t_type>();
        definition.factory_ = new stored_type(std::forward<factory_type>(factory));
        definition.destroy_factory_ = [](void* stored_factory) noexcept {
            delete static_cast<stored_type*>(stored_factory);
        };
        definition.create_instance_ = [](void* stored_factory) -> void* {
            return new t_type((*static_cast<stored_type*>(stored_factory))());
        };
        definition.destroy_instance_ = [](void* instance) noexcept {
            delete static_cast<t_type*>(instance);
        };
        return definition;
    }

    template <typename t_type>
    [[nodiscard]] static worker_state_definition borrow(t_type& instance) noexcept {
        static_assert(!std::is_const_v<t_type>, "a borrowed worker state must be mutable");
        worker_state_definition definition;
        definition.type_key_ = detail::type_key<t_type>();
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

    constexpr worker_client_registry_view(http_client_registry& http_clients
#ifdef RUVIA_ENABLE_DATABASE
        ,
        db_registry& databases
#endif
#ifdef RUVIA_ENABLE_REDIS
        ,
        redis_registry& redis
#endif
        ) noexcept :
        http_clients_(&http_clients)
#ifdef RUVIA_ENABLE_DATABASE
        ,
        databases_(&databases)
#endif
#ifdef RUVIA_ENABLE_REDIS
        ,
        redis_(&redis)
#endif
    {
    }

#if defined(RUVIA_ENABLE_DATABASE) || defined(RUVIA_ENABLE_REDIS)
    constexpr worker_client_registry_view(http_client_registry& http_clients
#ifdef RUVIA_ENABLE_DATABASE
        ,
        db_registry* databases
#endif
#ifdef RUVIA_ENABLE_REDIS
        ,
        redis_registry* redis
#endif
        ) noexcept :
        http_clients_(&http_clients)
#ifdef RUVIA_ENABLE_DATABASE
        ,
        databases_(databases)
#endif
#ifdef RUVIA_ENABLE_REDIS
        ,
        redis_(redis)
#endif
    {
    }
#endif

    explicit constexpr worker_client_registry_view(const borrowed_clients& borrowed) noexcept :
        borrowed_(&borrowed) {}

    [[nodiscard]] constexpr bool attached() const noexcept {
        return http_clients_ != nullptr || borrowed_ != nullptr;
    }

    // `io_metrics` is the request's counter block, or null outside a request.
#ifdef RUVIA_ENABLE_DATABASE
    [[nodiscard]] db_executor db(operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token) const;
    [[nodiscard]] db_executor db(std::string_view alias, operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token) const;
#endif

#ifdef RUVIA_ENABLE_REDIS
    [[nodiscard]] redis_executor redis(operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token) const;
    [[nodiscard]] redis_executor redis(std::string_view alias, operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token) const;
#endif

    [[nodiscard]] http_client_ref http_client(operation_scope& operation_scope, const stop_token& stop_token) const;
    [[nodiscard]] http_client_ref http_client(std::string_view alias, operation_scope& operation_scope, const stop_token& stop_token) const;

private:
    explicit constexpr worker_client_registry_view(std::nullptr_t) noexcept {}

    [[nodiscard]] const ::ruvia::http_client& borrowed_http_clients(std::string_view alias) const;

    const borrowed_clients* borrowed_{nullptr};
    http_client_registry* http_clients_{nullptr};
#ifdef RUVIA_ENABLE_DATABASE
    db_registry* databases_{nullptr};
#endif
#ifdef RUVIA_ENABLE_REDIS
    redis_registry* redis_{nullptr};
#endif
};

// The worker-level resources a request or a posted job reaches, built on demand
// by its host (see worker_services_access). It borrows that host, so it must
// not outlive it.
class worker_services final {
public:
    template <typename state_type>
    [[nodiscard]] state_type& worker_state() const {
        return *static_cast<std::remove_const_t<state_type>*>(worker_state_instance(detail::type_key<std::remove_const_t<state_type>>()));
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
#ifdef RUVIA_ENABLE_DATABASE
    [[nodiscard]] db_executor db() const;
    [[nodiscard]] db_executor db(std::string_view alias) const;
#endif
#ifdef RUVIA_ENABLE_REDIS
    [[nodiscard]] redis_executor redis() const;
    [[nodiscard]] redis_executor redis(std::string_view alias) const;
#endif

private:
    friend class ::ruvia::context;
    friend class ::ruvia::web_worker_context;

    // `io_metrics` is the request's counter block, null for a posted job.
    constexpr worker_services(const worker_ref& worker, const ::ruvia::stop_token& stop_token, const ::ruvia::stop_token& worker_stop_token, const detail::worker_state_registry* worker_states, detail::worker_client_registry_view clients, ::ruvia::operation_scope& operation_scope, detail::request_io_metrics* io_metrics, const ruvia::env* env) noexcept :
        worker_(&worker),
        stop_token_(&stop_token),
        worker_stop_token_(&worker_stop_token),
        worker_states_(worker_states),
        clients_(clients),
        operation_scope_(&operation_scope),
        io_metrics_(io_metrics),
        env_(env) {}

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
            return join_started ? ruvia::run_blocking_joined(*worker_, std::move(callable), std::move(options)) : ruvia::run_blocking(*worker_, std::move(callable), std::move(options));
        }
        return run_blocking_combined(*worker_, *base_token, std::move(callable), std::move(options), join_started);
    }

    template <blocking_callable callable_type>
    [[nodiscard]] static task<blocking_result<std::invoke_result_t<callable_type&>>> run_blocking_combined(worker_ref worker_value, ::ruvia::stop_token worker_token, callable_type callable, operation_options options, bool join_started) {
        const linked_operation_options linked(options, worker_token);
        co_return co_await (join_started ? ruvia::run_blocking_joined(std::move(worker_value), std::move(callable), linked.options()) : ruvia::run_blocking(std::move(worker_value), std::move(callable), linked.options()));
    }

    [[nodiscard]] void* worker_state_instance(const void* type_key) const;

    const worker_ref* worker_;
    const ::ruvia::stop_token* stop_token_;
    const ::ruvia::stop_token* worker_stop_token_;
    const detail::worker_state_registry* worker_states_;
    detail::worker_client_registry_view clients_;
    ::ruvia::operation_scope* operation_scope_;
    detail::request_io_metrics* io_metrics_;
    const ruvia::env* env_;
};

}  // namespace detail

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
    [[nodiscard]] const state_type& worker_state() const& RUVIA_LIFETIMEBOUND {
        return services().template worker_state<std::remove_const_t<state_type>>();
    }
    template <typename state_type>
    state_type& worker_state() && = delete;
    template <typename state_type>
    const state_type& worker_state() const&& = delete;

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
    [[nodiscard]] http_client_ref http_client() const&;
    [[nodiscard]] http_client_ref http_client(std::string_view alias) const&;
    http_client_ref http_client() const&& = delete;
    http_client_ref http_client(std::string_view) const&& = delete;
#ifdef RUVIA_ENABLE_DATABASE
    [[nodiscard]] db_executor db() const&;
    [[nodiscard]] db_executor db(std::string_view alias) const&;
    db_executor db() const&& = delete;
    db_executor db(std::string_view) const&& = delete;
#endif
#ifdef RUVIA_ENABLE_REDIS
    [[nodiscard]] redis_executor redis() const&;
    [[nodiscard]] redis_executor redis(std::string_view alias) const&;
    redis_executor redis() const&& = delete;
    redis_executor redis(std::string_view) const&& = delete;
#endif

private:
    friend host_type;

    worker_services_access() = default;

    [[nodiscard]] detail::worker_services services() const noexcept {
        return static_cast<const host_type&>(*this).services();
    }
};

}  // namespace ruvia
