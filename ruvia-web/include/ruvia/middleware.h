#pragma once

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class context;
class buffered_context;
class stream_context;
class http_response;
class next;

using route_handler = function_ref<task<http_response>(buffered_context&)>;
using route_stream_handler = function_ref<task<void>(stream_context&)>;
using route_middleware = function_ref<task<void>(context&, next&)>;

// Declared before body admission, not executed as middleware. Route and
// group ceilings can only tighten the server limit; the strictest wins.
// Global use()/use_at() reject this route-only policy at compile time.
class body_limit final {
public:
    constexpr explicit body_limit(std::size_t max_bytes) :
        max_bytes_(max_bytes) {
        if (max_bytes_ == 0) {
            throw std::invalid_argument("body limit must be greater than 0");
        }
    }

    [[nodiscard]] constexpr std::size_t max_bytes() const noexcept {
        return max_bytes_;
    }

private:
    std::size_t max_bytes_;
};

namespace detail {

class controller_middleware_descriptor;
struct route_param_predicate;

[[nodiscard]] std::shared_ptr<const route_param_predicate> make_route_param_predicate(std::string_view name, move_only_function<bool(std::string_view) const> test);

}  // namespace detail

// Declares a parameter constraint on a dynamic route or group. The plan shares
// the immutable predicate across workers. Its argument is the decoded capture,
// borrowed for the call.
class where final {
public:
    where(std::string_view parameter, move_only_function<bool(std::string_view) const> test) :
        rule_(detail::make_route_param_predicate(parameter, std::move(test))) {}

    where(const where&) = default;
    where(where&&) noexcept = default;
    where& operator=(const where&) = default;
    where& operator=(where&&) noexcept = default;

private:
    friend class detail::controller_middleware_descriptor;
    std::shared_ptr<const detail::route_param_predicate> rule_;
};

struct middleware_scope_options final {
    borrowed_text prefix_{};
};

namespace detail {
struct next_access;
struct pipeline_coordinator_state;

template <typename policy_type>
inline constexpr bool is_route_matcher = std::same_as<std::remove_cvref_t<policy_type>, where>;

template <typename policy_type>
inline constexpr bool is_body_limit_policy = std::same_as<std::remove_cvref_t<policy_type>, body_limit>;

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
// middleware that produces the response sets it via context::response().set()
// before it returns, so the chain has exactly one response path.
//
// application::use<T>() instantiates the descriptor at the call site. Built-in
// middleware headers already include that machinery. A custom middleware's
// use<T>() call site needs routes.h or app.h (test_app).
// This header only forward-declares context: context.h includes it.
template <typename middleware_type>
concept middleware = std::is_class_v<middleware_type> && std::is_final_v<middleware_type> && (requires { static_cast<task<void> (middleware_type::*)(context&, next&)>(&middleware_type::invoke); } || requires { static_cast<task<void> (middleware_type::*)(context&, next&) const>(&middleware_type::invoke); });
template <typename policy_type>
concept route_policy = std::is_class_v<policy_type> && std::is_final_v<policy_type> && !middleware<policy_type> && (detail::is_route_matcher<policy_type> || detail::is_body_limit_policy<policy_type> || requires {
    { policy_type::ruvia_request_body_limit_bytes } -> std::convertible_to<std::size_t>;
});

template <typename modifier_type>
concept route_modifier = middleware<std::remove_cvref_t<modifier_type>> || route_policy<std::remove_cvref_t<modifier_type>>;

// Internal startup-time middleware descriptor.
namespace detail {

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

    explicit controller_middleware_descriptor(where policy) :
        matcher_(std::move(policy.rule_)) {
        if (!matcher_) {
            throw std::invalid_argument("empty route parameter predicate");
        }
    }

    explicit constexpr controller_middleware_descriptor(body_limit policy) noexcept :
        request_body_limit_(policy.max_bytes()) {}

    [[nodiscard]] const std::shared_ptr<const route_param_predicate>& matcher() const noexcept {
        return matcher_;
    }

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

    [[nodiscard]] const void* validated_model_type_key() const noexcept {
        return validated_model_type_key_;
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
        request_body_limit_(request_body_limit),
        uses_route_rate_limit_(uses_route_rate_limit),
        runs_on_unmatched_requests_(runs_on_unmatched_requests) {}

    invoke_type invoke_{nullptr};
    create_type create_{nullptr};
    destroy_type destroy_{nullptr};
    const void* args_{nullptr};
    const void* validated_model_type_key_{nullptr};
    std::size_t request_body_limit_{0};
    bool uses_route_rate_limit_{false};
    bool runs_on_unmatched_requests_{false};
    std::shared_ptr<const void> retained_state_{};
    std::shared_ptr<const route_param_predicate> matcher_{};
};

// Only host registrations have a path scope. The configuration outlives all
// plans borrowing its prefix and constructor arguments.
struct owned_middleware_descriptor final {
    std::string prefix_;
    controller_middleware_descriptor descriptor_;
    std::unique_ptr<const void, void (*)(const void*) noexcept> args_{nullptr, nullptr};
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

// Each worker reads the same immutable argument tuple, including on restart.
// Value registrations supply one argument: the middleware prototype.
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

template <typename middleware_type>
void destroy_middleware(void* target) noexcept {
    std::default_delete<middleware_type>{}(static_cast<middleware_type*>(target));
}

template <typename modifier_type>
inline constexpr bool is_model_validator_modifier = requires {
    typename std::remove_cvref_t<modifier_type>::ruvia_validation_body_type;
};

template <typename middleware_type>
[[nodiscard]] const void* middleware_validated_model_type_key() noexcept {
    if constexpr (is_model_validator_modifier<middleware_type>) {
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

template <typename middleware_type>
inline constexpr bool has_request_body_limit_member = requires {
    std::remove_cvref_t<middleware_type>::ruvia_request_body_limit_bytes;
};

template <typename middleware_type>
concept host_middleware = middleware<std::remove_cvref_t<middleware_type>> && !is_model_validator_modifier<middleware_type> && !has_request_body_limit_member<middleware_type>;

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
[[nodiscard]] controller_middleware_descriptor make_route_modifier_descriptor() {
    using raw_type = std::remove_cvref_t<modifier_type>;
    static_assert(!is_route_matcher<raw_type> && !is_body_limit_policy<raw_type>, "where and body_limit must be passed as value arguments");
    if constexpr (route_policy<raw_type>) {
        return describe_route_policy<raw_type>();
    } else {
        return make_middleware_descriptor<raw_type>();
    }
}

// Only elide a snapshot when neither registration nor worker construction is observable.
template <typename modifier_type>
consteval bool elide_middleware_snapshot() noexcept {
    using raw_type = std::remove_cvref_t<modifier_type>;
    return std::is_empty_v<raw_type> &&
        std::is_trivially_default_constructible_v<raw_type> &&
        std::is_trivially_constructible_v<raw_type, modifier_type&&> &&
        std::is_trivially_copy_constructible_v<raw_type> &&
        std::is_trivially_destructible_v<raw_type>;
}

template <typename modifier_type>
[[nodiscard]] controller_middleware_descriptor make_route_modifier_descriptor_value(modifier_type&& value) {
    using raw_type = std::remove_cvref_t<modifier_type>;
    static_assert(route_modifier<raw_type>, "route modifier value must satisfy middleware or route_policy");
    if constexpr (is_route_matcher<raw_type> || is_body_limit_policy<raw_type>) {
        return controller_middleware_descriptor(std::forward<modifier_type>(value));
    } else if constexpr (route_policy<raw_type>) {
        return describe_route_policy<raw_type>();
    } else if constexpr (elide_middleware_snapshot<modifier_type>()) {
        return make_middleware_descriptor<raw_type>();
    } else {
        using args_type = std::tuple<raw_type>;
        auto snapshot = std::make_shared<const args_type>(std::forward<modifier_type>(value));
        auto descriptor = describe_middleware<raw_type, args_type>(snapshot.get());
        descriptor.retained_state_ = std::move(snapshot);
        return descriptor;
    }
}

// The prefix must already own its bytes: moving an argument into the tuple
// can change the storage from which the caller borrowed the scope.
template <middleware middleware_type, typename... args_types>
[[nodiscard]] owned_middleware_descriptor make_owned_middleware_descriptor(std::string prefix, args_types&&... args) {
    static_assert(std::is_constructible_v<middleware_type, const std::decay_t<args_types>&...>,
        "middleware is not constructible from the arguments passed to use<T>(); a middleware "
        "registered without arguments must be default constructible");

    if constexpr (sizeof...(args_types) == 0) {
        return {std::move(prefix), make_middleware_descriptor<middleware_type>()};
    } else {
        using args_type = std::tuple<std::decay_t<args_types>...>;
        auto stored = std::make_unique<const args_type>(std::forward<args_types>(args)...);
        const auto destroy = [](const void* tuple) noexcept {
            std::default_delete<const args_type>{}(static_cast<const args_type*>(tuple));
        };
        return {std::move(prefix), describe_middleware<middleware_type, args_type>(stored.get()), {stored.release(), destroy}};
    }
}

template <typename modifier_type>
[[nodiscard]] owned_middleware_descriptor make_owned_value_middleware_descriptor(std::string prefix, modifier_type&& value) {
    using raw_type = std::remove_cvref_t<modifier_type>;
    if constexpr (elide_middleware_snapshot<modifier_type>()) {
        return make_owned_middleware_descriptor<raw_type>(std::move(prefix));
    } else {
        return make_owned_middleware_descriptor<raw_type>(std::move(prefix), std::forward<modifier_type>(value));
    }
}

}  // namespace ruvia::detail
