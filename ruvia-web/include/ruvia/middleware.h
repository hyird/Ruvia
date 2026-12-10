#pragma once

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/function_ref.h"
#include "ruvia/task.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class context;
class http_response;
class next;

using route_handler = function_ref<task<http_response>(context&)>;
using route_stream_handler = function_ref<task<void>(context&)>;
using route_middleware = function_ref<task<void>(context&, next&)>;

namespace detail {

// Two kinds share one intrusive list but never answer each other's lookups.
// Only validators supply model arguments to route handlers. Hand-bound state
// of the same type must not satisfy a validated argument.
enum class request_binding_kind : std::uint8_t {
    validated_model,
    request_state,
};

class request_bindings;

struct request_binding_node final {
    const void* type_key_;
    const void* value_;
    request_binding_node* previous_;
    request_binding_kind kind_;
};

}  // namespace detail

// The RAII guard a binder holds for as long as the value must stay visible.
// Neither copyable nor movable: the node it owns is linked into an intrusive
// stack by address, so it must not be relocated, and its scope IS the binding's
// lifetime. Held in the binding coroutine's frame across co_await next().
template <typename t_type>
class request_state_binding final {
public:
    request_state_binding(const request_state_binding&) = delete;
    request_state_binding& operator=(const request_state_binding&) = delete;
    request_state_binding(request_state_binding&&) = delete;
    request_state_binding& operator=(request_state_binding&&) = delete;
    ~request_state_binding() noexcept;

private:
    friend class detail::request_bindings;

    request_state_binding(detail::request_bindings& bindings, const t_type& value, detail::request_binding_kind kind) noexcept;

    detail::request_bindings* bindings_;
    detail::request_binding_node node_;
};

namespace detail {

// context owns only the intrusive head. Every binder owns its value and its
// binding node, so nested next() calls form a naturally scoped, allocation-free
// stack that unwinds in strict LIFO order on success or failure. A binding is a
// capability visible only to its binder's downstream dynamic next() scope;
// upstream middleware cannot retain or observe it later.
class request_bindings final {
public:
    request_bindings() noexcept = default;
    ~request_bindings() noexcept {
        if (head_ != nullptr) {
            std::terminate();
        }
    }
    request_bindings(const request_bindings&) = delete;
    request_bindings& operator=(const request_bindings&) = delete;

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>* try_find(request_binding_kind kind) const noexcept {
        const auto* node_value = find_node<t_type>(kind);
        return node_value == nullptr ? nullptr : static_cast<const std::remove_cvref_t<t_type>*>(node_value->value_);
    }

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>& get_validated() const {
        return find_required<t_type>(request_binding_kind::validated_model, "validated request model is not available");
    }
    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>* try_get_state() const noexcept {
        return try_find<t_type>(request_binding_kind::request_state);
    }

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>& get_state() const {
        return find_required<t_type>(request_binding_kind::request_state, "request state is not bound for this type");
    }

    template <typename t_type>
    [[nodiscard]] request_state_binding<t_type> bind_validated(const t_type& value) {
        return request_state_binding<t_type>(*this, value, request_binding_kind::validated_model);
    }
    template <typename t_type>
        requires(!std::is_lvalue_reference_v<t_type>)
    request_state_binding<std::remove_cvref_t<t_type>> bind_validated(t_type&&) = delete;

    template <typename t_type>
    [[nodiscard]] request_state_binding<t_type> bind_state(const t_type& value) {
        return request_state_binding<t_type>(*this, value, request_binding_kind::request_state);
    }
    template <typename t_type>
        requires(!std::is_lvalue_reference_v<t_type>)
    request_state_binding<std::remove_cvref_t<t_type>> bind_state(t_type&&) = delete;

private:
    template <typename t_type>
    friend class ::ruvia::request_state_binding;
    void push(request_binding_node& node_value) noexcept {
        node_value.previous_ = head_;
        head_ = &node_value;
    }

    void pop(request_binding_node& node_value) noexcept {
        if (head_ != &node_value) {
            std::terminate();
        }
        head_ = node_value.previous_;
    }

    template <typename t_type>
    [[nodiscard]] const request_binding_node* find_node(request_binding_kind kind) const noexcept {
        const auto* key = type_key<std::remove_cvref_t<t_type>>();
        for (auto* node_value = head_; node_value != nullptr; node_value = node_value->previous_) {
            if (node_value->type_key_ == key && node_value->kind_ == kind) {
                return node_value;
            }
        }
        return nullptr;
    }

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>& find_required(request_binding_kind kind, const char* missing_message) const {
        const auto* found = try_find<t_type>(kind);
        if (found == nullptr) {
            throw std::logic_error(missing_message);
        }
        return *found;
    }

    request_binding_node* head_{nullptr};
};

}  // namespace detail

template <typename t_type>
request_state_binding<t_type>::request_state_binding(detail::request_bindings& bindings, const t_type& value, detail::request_binding_kind kind) noexcept :
    bindings_(&bindings),
    node_{type_key<t_type>(), &value, nullptr, kind} {
    bindings_->push(node_);
}

template <typename t_type>
request_state_binding<t_type>::~request_state_binding() noexcept {
    bindings_->pop(node_);
}

// Declared before body admission, not executed as middleware. Route and
// controller ceilings can only tighten the server limit; the strictest wins.
// Global use()/use_at() reject this route-only policy.
template <std::size_t max_bytes>
class body_limit final {
public:
    static_assert(max_bytes > 0, "body limit must be greater than 0");
    static constexpr std::size_t ruvia_request_body_limit_bytes = max_bytes;
};

struct middleware_scope_options final {
    borrowed_text prefix_{};
};

namespace detail {
struct next_access;
struct pipeline_coordinator_state;

struct next_state final {
    enum class invocation_type : std::uint8_t {
        ready,
        repeated,
        expired,
    };

    struct control_type final {
        enum class phase_type : std::uint8_t {
            fresh,
            invoked,
            expired,
        };

        [[nodiscard]] invocation_type begin_invocation() noexcept {
            if (phase_ == phase_type::fresh) {
                phase_ = phase_type::invoked;
                return invocation_type::ready;
            }
            return phase_ == phase_type::invoked ? invocation_type::repeated : invocation_type::expired;
        }

        void expire() noexcept {
            phase_ = phase_type::expired;
        }

    private:
        phase_type phase_{phase_type::fresh};
    };

    pipeline_coordinator_state* coordinator_{nullptr};
    context* context_{nullptr};
    control_type* control_{nullptr};
    std::size_t slot_index_{0};
    invocation_type invocation_{invocation_type::ready};
};

[[nodiscard]] bool prepare_next_await(next_state& state);
[[nodiscard]] std::coroutine_handle<> suspend_next_await(const next_state& state, std::coroutine_handle<> continuation) noexcept;
void resume_next_await(const next_state& state);
}  // namespace detail

class next final {
public:
    class awaitable final {
        class awaiter final {
        public:
            awaiter(const awaiter&) = delete;
            awaiter& operator=(const awaiter&) = delete;
            awaiter(awaiter&&) = delete;
            awaiter& operator=(awaiter&&) = delete;

            [[nodiscard]] bool await_ready() const noexcept {
                return ready_;
            }

            [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> continuation) noexcept {
                return detail::suspend_next_await(state_, continuation);
            }

            void await_resume() {
                detail::resume_next_await(state_);
            }

            const awaiter* operator&() const = delete;
            awaiter* operator&() = delete;

        private:
            friend class awaitable;

            explicit awaiter(detail::next_state state_value, bool ready) noexcept :
                state_(state_value),
                ready_(ready) {}

            detail::next_state state_;
            bool ready_;
        };

    public:
        awaitable(const awaitable&) = delete;
        awaitable& operator=(const awaitable&) = delete;
        awaitable(awaitable&&) = delete;
        awaitable& operator=(awaitable&&) = delete;

        [[nodiscard]] awaiter operator co_await() &&;
        [[nodiscard]] auto operator co_await() & = delete;
        [[nodiscard]] auto operator co_await() const& = delete;
        [[nodiscard]] auto operator co_await() const&& = delete;
        const awaitable* operator&() const = delete;
        awaitable* operator&() = delete;

    private:
        friend class next;

        constexpr explicit awaitable(detail::next_state state_value) noexcept :
            state_(state_value) {}

        detail::next_state state_;
        enum class phase_type : std::uint8_t {
            fresh,
            awaited,
        };
        phase_type phase_{phase_type::fresh};
    };

    next(const next&) = delete;
    next& operator=(const next&) = delete;
    next(next&&) = delete;
    next& operator=(next&&) = delete;

    [[nodiscard]] awaitable operator()() &;
    [[nodiscard]] awaitable operator()() const& = delete;
    [[nodiscard]] awaitable operator()() && = delete;
    [[nodiscard]] awaitable operator()() const&& = delete;
    const next* operator&() const = delete;
    next* operator&() = delete;

private:
    friend struct detail::next_access;

    explicit constexpr next(detail::next_state state_value) noexcept :
        state_(state_value) {}

    detail::next_state state_;
};

// A middleware is any final class with a public
//     task<void> invoke(context&, next&) [const]
// member. It derives from nothing: the framework composes it through per-type
// entry points and reads its route properties from static members. A
// middleware that produces the response calls context::respond() before it
// returns, so the chain has exactly one response path.
//
// application::use<T>() instantiates the descriptor at the call site. Built-in
// middleware headers already include that machinery. A custom middleware's
// use<T>() call site needs controller.h or app.h (test_app).
// This header only forward-declares context: context.h includes it.
template <typename middleware_type>
concept middleware = std::is_class_v<middleware_type> && std::is_final_v<middleware_type> && (requires { static_cast<task<void> (middleware_type::*)(context&, next&)>(&middleware_type::invoke); } || requires { static_cast<task<void> (middleware_type::*)(context&, next&) const>(&middleware_type::invoke); });
template <typename policy_type>
concept route_policy = std::is_class_v<policy_type> && std::is_final_v<policy_type> && !middleware<policy_type> && requires {
    { policy_type::ruvia_request_body_limit_bytes } -> std::convertible_to<std::size_t>;
};

template <typename modifier_type>
concept route_modifier = middleware<std::remove_cvref_t<modifier_type>> || route_policy<std::remove_cvref_t<modifier_type>>;

// Internal startup-time middleware descriptor.
namespace detail {

class controller_middleware_descriptor;

template <middleware middleware_type, typename args_type>
[[nodiscard]] controller_middleware_descriptor describe_middleware(const void* args) noexcept;

template <typename modifier_type>
[[nodiscard]] controller_middleware_descriptor make_route_modifier_descriptor_value(modifier_type&& value);

template <route_policy policy_type>
[[nodiscard]] controller_middleware_descriptor describe_route_policy() noexcept;

class controller_middleware_descriptor final {
public:
    using invoke_type = route_middleware::invoke_type;
    // `args` points at the argument tuple captured by use<T>(args...), a
    // retained middleware snapshot, or is null when default-constructed.
    using create_type = void* (*)(const void* args);
    using destroy_type = void (*)(void*) noexcept;
    using restore_type = void (*)(const void* args, void* target) noexcept;

    [[nodiscard]] invoke_type invoke() const noexcept {
        return invoke_;
    }

    [[nodiscard]] create_type create() const noexcept {
        return create_;
    }

    [[nodiscard]] const void* args() const noexcept {
        return args_;
    }

    [[nodiscard]] destroy_type destroy() const noexcept {
        return destroy_;
    }

    [[nodiscard]] restore_type restore() const noexcept {
        return restore_;
    }

    [[nodiscard]] const void* validated_model_type_key() const noexcept {
        return validated_model_type_key_;
    }

    // Empty means app-wide. Otherwise the middleware runs exactly on requests
    // whose path is under this prefix.
    [[nodiscard]] std::string_view prefix() const noexcept {
        return prefix_;
    }

    [[nodiscard]] controller_middleware_descriptor scoped_to(std::string_view prefix) const {
        auto scoped = *this;
        scoped.prefix_ = prefix;
        return scoped;
    }

    // See middleware_runs_on_unmatched_requests(): true means this middleware also
    // wraps the 404/405/501 terminal, not just matched routes.
    [[nodiscard]] bool runs_on_unmatched_requests() const noexcept {
        return runs_on_unmatched_requests_;
    }

    // 0 when this middleware declares no ceiling.
    [[nodiscard]] std::size_t request_body_limit() const noexcept {
        return request_body_limit_;
    }

    [[nodiscard]] bool uses_route_rate_limit() const noexcept {
        return uses_route_rate_limit_;
    }

private:
    template <middleware middleware_type, typename args_type>
    friend controller_middleware_descriptor describe_middleware(const void* args) noexcept;
    template <typename modifier_type>
    friend controller_middleware_descriptor make_route_modifier_descriptor_value(modifier_type&& value);
    template <route_policy policy_type>
    friend controller_middleware_descriptor describe_route_policy() noexcept;

    constexpr controller_middleware_descriptor(invoke_type invoke, create_type create, destroy_type destroy, const void* args, const void* validated_model_type_key, bool uses_route_rate_limit, bool runs_on_unmatched_requests, std::size_t request_body_limit) noexcept :
        invoke_(invoke),
        create_(create),
        destroy_(destroy),
        args_(args),
        validated_model_type_key_(validated_model_type_key),
        uses_route_rate_limit_(uses_route_rate_limit),
        request_body_limit_(request_body_limit),
        runs_on_unmatched_requests_(runs_on_unmatched_requests) {}

    controller_middleware_descriptor(invoke_type invoke, create_type create, destroy_type destroy, restore_type restore, const void* args, const void* validated_model_type_key, bool uses_route_rate_limit, bool runs_on_unmatched_requests, std::size_t request_body_limit, std::shared_ptr<const void> retained_state) noexcept :
        invoke_(invoke),
        create_(create),
        destroy_(destroy),
        restore_(restore),
        args_(args),
        validated_model_type_key_(validated_model_type_key),
        uses_route_rate_limit_(uses_route_rate_limit),
        request_body_limit_(request_body_limit),
        runs_on_unmatched_requests_(runs_on_unmatched_requests),
        retained_state_(std::move(retained_state)) {}

    invoke_type invoke_{nullptr};
    create_type create_{nullptr};
    destroy_type destroy_{nullptr};
    restore_type restore_{nullptr};
    const void* args_{nullptr};
    const void* validated_model_type_key_{nullptr};
    std::string_view prefix_{};
    bool uses_route_rate_limit_{false};
    std::size_t request_body_limit_{0};
    bool runs_on_unmatched_requests_{false};
    std::shared_ptr<const void> retained_state_{};
};

// An app-level use<T>(args...) registration: the descriptor plus ownership of
// the argument tuple it points at. The app configuration holds it for its own
// lifetime, which spans every route plan compiled from it; descriptors copied
// into plans and route tables only borrow the tuple. A registration without
// arguments owns nothing.
class owned_middleware_descriptor final {
public:
    using release_args_type = void (*)(const void* args) noexcept;

    owned_middleware_descriptor(controller_middleware_descriptor descriptor, release_args_type release_args) noexcept :
        descriptor_(descriptor),
        release_args_(release_args) {}

    owned_middleware_descriptor(const owned_middleware_descriptor&) = delete;
    owned_middleware_descriptor& operator=(const owned_middleware_descriptor&) = delete;

    owned_middleware_descriptor(owned_middleware_descriptor&& other) noexcept :
        prefix_(std::move(other.prefix_)),
        descriptor_(other.descriptor_.scoped_to(prefix_)),
        release_args_(std::exchange(other.release_args_, nullptr)) {}
    owned_middleware_descriptor& operator=(owned_middleware_descriptor&&) = delete;

    ~owned_middleware_descriptor() {
        if (auto* const release = std::exchange(release_args_, nullptr)) {
            release(descriptor_.args());
        }
    }

    [[nodiscard]] const controller_middleware_descriptor& descriptor() const& noexcept RUVIA_LIFETIMEBOUND {
        return descriptor_;
    }
    const controller_middleware_descriptor& descriptor() const&& = delete;

    [[nodiscard]] owned_middleware_descriptor scoped_to(std::string_view prefix) && {
        prefix_.assign(prefix);
        descriptor_ = descriptor_.scoped_to(prefix_);
        return std::move(*this);
    }

private:
    std::string prefix_{};
    controller_middleware_descriptor descriptor_;
    release_args_type release_args_{nullptr};
};

}  // namespace detail

}  // namespace ruvia

namespace ruvia::detail {

template <middleware middleware_type>
[[nodiscard]] task<void> invoke_middleware(void* target, context& context_value, next& next_value) {
    if constexpr (requires { static_cast<task<void> (middleware_type::*)(context&, next&)>(&middleware_type::invoke); }) {
        constexpr auto method = static_cast<task<void> (middleware_type::*)(context&, next&)>(&middleware_type::invoke);
        return (static_cast<middleware_type*>(target)->*method)(context_value, next_value);
    } else {
        constexpr auto method = static_cast<task<void> (middleware_type::*)(context&, next&) const>(&middleware_type::invoke);
        return (static_cast<const middleware_type*>(target)->*method)(context_value, next_value);
    }
}

// Constructs the middleware from the arguments use<T>(args...) captured. The
// tuple is owned by the app configuration's owned_middleware_descriptor, so it
// is still readable every time a worker's route table materializes an instance
// -- including across a stop()/run() cycle, which rebuilds instances from the
// same descriptors. Registering without arguments stores no tuple at all: the
// descriptor's args are null and the default constructor runs.
template <typename middleware_type, typename args_type>
[[nodiscard]] void* create_middleware(const void* args) {
    if constexpr (std::tuple_size_v<args_type> == 0) {
        return static_cast<void*>(std::make_unique<middleware_type>().release());
    } else {
        return std::apply([](const auto&... values) {
            return static_cast<void*>(std::make_unique<middleware_type>(values...).release());
        }, *static_cast<const args_type*>(args));
    }
}

template <middleware middleware_type>
[[nodiscard]] void* create_middleware_from_copy(const void* source) {
    return static_cast<void*>(std::make_unique<middleware_type>(*static_cast<const middleware_type*>(source)).release());
}

template <typename middleware_type>
void destroy_middleware(void* target) noexcept {
    std::default_delete<middleware_type>{}(static_cast<middleware_type*>(target));
}

template <typename args_type>
void release_middleware_args(const void* args) noexcept {
    std::default_delete<const args_type>{}(static_cast<const args_type*>(args));
}

template <typename middleware_type>
[[nodiscard]] const void* middleware_validated_model_type_key() noexcept {
    if constexpr (requires { typename middleware_type::ruvia_validation_body_type; }) {
        return type_key<typename middleware_type::ruvia_validation_body_type>();
    } else {
        return nullptr;
    }
}

template <typename middleware_type>
[[nodiscard]] constexpr bool middleware_uses_route_rate_limit() noexcept {
    if constexpr (requires { middleware_type::ruvia_uses_route_rate_limit; }) {
        return middleware_type::ruvia_uses_route_rate_limit;
    } else {
        return false;
    }
}

// Whether this middleware is meaningful on a request that matched no route.
// A property of the middleware, not of where it is registered: security headers
// and request ids belong on a 404 response just as much as on a 200, while a
// validator or an authorization check has nothing to act on. Declared as
//     static constexpr bool ruvia_runs_on_unmatched_requests = true;
template <typename middleware_type>
[[nodiscard]] constexpr bool middleware_runs_on_unmatched_requests() noexcept {
    if constexpr (requires { middleware_type::ruvia_runs_on_unmatched_requests; }) {
        return middleware_type::ruvia_runs_on_unmatched_requests;
    } else {
        return false;
    }
}

// A request-body ceiling this middleware declares for the routes it is on, or 0
// for none. Read by the server BEFORE the body is accepted, which is why it
// cannot simply be code inside invoke(): by the time a middleware runs, the
// bytes it would have rejected are already buffered.
template <typename middleware_type>
[[nodiscard]] constexpr std::size_t middleware_request_body_limit() noexcept {
    if constexpr (requires { middleware_type::ruvia_request_body_limit_bytes; }) {
        return middleware_type::ruvia_request_body_limit_bytes;
    } else {
        return 0;
    }
}

// The one description of a middleware type: its entry points and declared
// route properties, bound to the argument tuple (null when there is none).
template <middleware middleware_type, typename args_type>
[[nodiscard]] controller_middleware_descriptor describe_middleware(const void* args) noexcept {
    return controller_middleware_descriptor(&invoke_middleware<middleware_type>, &create_middleware<middleware_type, args_type>, &destroy_middleware<middleware_type>, args, middleware_validated_model_type_key<middleware_type>(), middleware_uses_route_rate_limit<middleware_type>(), middleware_runs_on_unmatched_requests<middleware_type>(), middleware_request_body_limit<middleware_type>());
}

// A default-constructed middleware, as controller and route middleware lists
// declare it. It captures nothing, so it allocates nothing and owns nothing:
// route registration reruns on every route plan compile.
template <middleware middleware_type>
[[nodiscard]] controller_middleware_descriptor make_middleware_descriptor() noexcept {
    static_assert(std::is_default_constructible_v<middleware_type>, "middleware registered without arguments must be default constructible");
    return describe_middleware<middleware_type, std::tuple<>>(nullptr);
}

template <route_policy policy_type>
[[nodiscard]] controller_middleware_descriptor describe_route_policy() noexcept {
    return controller_middleware_descriptor(nullptr, nullptr, nullptr, nullptr, nullptr, false, false, middleware_request_body_limit<policy_type>());
}

template <route_modifier modifier_type>
[[nodiscard]] controller_middleware_descriptor make_route_modifier_descriptor() noexcept {
    using raw_type = std::remove_cvref_t<modifier_type>;
    if constexpr (route_policy<raw_type>) {
        return describe_route_policy<raw_type>();
    } else {
        return make_middleware_descriptor<raw_type>();
    }
}

template <typename modifier_type>
[[nodiscard]] controller_middleware_descriptor make_route_modifier_descriptor_value(modifier_type&& value) {
    using raw_type = std::remove_cvref_t<modifier_type>;
    static_assert(route_modifier<raw_type>, "route modifier value must satisfy middleware or route_policy");
    if constexpr (route_policy<raw_type>) {
        return describe_route_policy<raw_type>();
    } else if constexpr (std::is_empty_v<raw_type> && std::is_default_constructible_v<raw_type>) {
        return make_middleware_descriptor<raw_type>();
    } else {
        static_assert(std::copy_constructible<raw_type>, "stateful middleware value must be copy constructible for per-worker instantiation");
        auto snapshot = std::make_shared<const raw_type>(std::forward<modifier_type>(value));
        const void* raw = snapshot.get();
        return controller_middleware_descriptor(&invoke_middleware<raw_type>, &create_middleware_from_copy<raw_type>, &destroy_middleware<raw_type>, nullptr, raw, middleware_validated_model_type_key<raw_type>(), middleware_uses_route_rate_limit<raw_type>(), middleware_runs_on_unmatched_requests<raw_type>(), middleware_request_body_limit<raw_type>(), std::move(snapshot));
    }
}

template <typename modifier_type>
[[nodiscard]] owned_middleware_descriptor make_owned_value_middleware_descriptor(modifier_type&& value) {
    return owned_middleware_descriptor(make_route_modifier_descriptor_value(std::forward<modifier_type>(value)), nullptr);
}

// Registers one app-level middleware type together with the arguments every
// instance of it is constructed from. Arguments are decayed and copied once,
// at registration; a middleware is built per worker route table, so they must
// stay readable for the app configuration's lifetime rather than the caller's
// scope. The returned owner destroys them. Registering without arguments
// stores no tuple.
template <middleware middleware_type, typename... args_types>
[[nodiscard]] owned_middleware_descriptor make_owned_middleware_descriptor(args_types&&... args) {
    static_assert(std::is_constructible_v<middleware_type, const std::decay_t<args_types>&...>,
        "middleware is not constructible from the arguments passed to use<T>(); a middleware "
        "registered without arguments must be default constructible");

    if constexpr (sizeof...(args_types) == 0) {
        return owned_middleware_descriptor(make_middleware_descriptor<middleware_type>(), nullptr);
    } else {
        using args_tuple_type = std::tuple<std::decay_t<args_types>...>;
        auto stored = std::make_unique<args_tuple_type>(std::forward<args_types>(args)...);
        return owned_middleware_descriptor(describe_middleware<middleware_type, args_tuple_type>(stored.release()), &release_middleware_args<args_tuple_type>);
    }
}

}  // namespace ruvia::detail
