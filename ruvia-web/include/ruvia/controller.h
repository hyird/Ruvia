#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/http_message.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
#include "ruvia/route_handler.h"
#include "ruvia/route_registration.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"

namespace ruvia::detail {

// Internal startup-time controller registration contracts.

class controller_route_builder final {
public:
    controller_route_builder(const controller_route_builder&) = delete;
    controller_route_builder& operator=(const controller_route_builder&) = delete;
    ~controller_route_builder();

private:
    template <typename controller_type>
    friend class controller_registration_access;

    controller_route_builder(router& router_value, std::size_t slot, std::string prefix, std::vector<controller_middleware_descriptor> middlewares);
    // Each builds the endpoint its route kind runs and registers it through
    // the router's single registration path.
    void register_route(http_known_method method, std::string_view method_token, std::string_view path, route_handler::invoke_type invoke, std::span<const controller_middleware_descriptor> middlewares) const;
    void register_route(http_known_method method, std::string_view method_token, std::string_view path, route_stream_handler::invoke_type invoke, std::span<const controller_middleware_descriptor> middlewares) const;
    void register_tunnel_route(std::string_view protocol, std::string_view target, route_stream_handler::invoke_type invoke, std::span<const controller_middleware_descriptor> middlewares, http_tunnel_route_config config) const;
    void register_websocket_route(http_known_method method, std::string_view path, route_stream_handler::invoke_type invoke, std::span<const controller_middleware_descriptor> middlewares, websocket_route_config websocket_config) const;
    [[nodiscard]] controller_route_builder create_scope(std::string_view prefix, std::span<const controller_middleware_descriptor> middlewares) const;

    router& router_;
    std::size_t slot_;
    std::string prefix_;
    std::vector<controller_middleware_descriptor> middlewares_;
};

[[nodiscard]] bool add_controller_registrar(controller_registrar registrar_value);

template <typename models_type>
struct route_group_context {
    const controller_route_builder* ruvia_scope_;

    static constexpr models_type ruvia_models() noexcept {
        return {};
    }
};

template <typename controller_type>
class controller_registration_access final {
    friend controller_type;

    friend controller_registrar controller_registrar_of<controller_type>() noexcept;

    using middleware_list_type = std::vector<controller_middleware_descriptor>;

    [[nodiscard]] static constexpr std::string_view group_prefix() noexcept {
        if constexpr (requires { controller_type::ruvia_controller_group_prefix(); }) {
            return controller_type::ruvia_controller_group_prefix();
        } else {
            return {};
        }
    }

    static constexpr auto group_models() noexcept {
        if constexpr (requires { controller_type::ruvia_controller_group_models(); }) {
            return controller_type::ruvia_controller_group_models();
        } else {
            return route_model_arguments<>{};
        }
    }

    [[nodiscard]] static middleware_list_type group_middlewares() {
        if constexpr (requires { controller_type::ruvia_controller_group_middlewares(); }) {
            const auto middlewares = controller_type::ruvia_controller_group_middlewares();
            return {middlewares.begin(), middlewares.end()};
        } else {
            return {};
        }
    }

    template <route_modifier... modifiers, typename declare_routes>
    static void with_route_group(const controller_route_builder& parent, borrowed_text prefix, declare_routes&& declare) {
        const auto group = parent.create_scope(prefix.view(), make_middlewares<modifiers...>());
        declare(group);
    }

    template <auto handler, route_modifier... modifiers, typename models>
    static void add_route(const controller_route_builder& scope, models inherited, http_known_method method, std::string_view method_token, std::string_view path) {
        scope.register_route(method, method_token, path, bind<handler>(inherited + route_models<modifiers...>()), make_middlewares<modifiers...>());
    }

    template <auto handler, route_modifier... modifiers, typename models>
    static void add_tunnel_route(const controller_route_builder& scope, models inherited, std::string_view protocol, std::string_view target, http_tunnel_route_config config) {
        scope.register_tunnel_route(protocol, target, bind_tunnel<handler>(inherited + route_models<modifiers...>()), make_middlewares<modifiers...>(), config);
    }

    template <auto handler, route_modifier... modifiers, typename models>
    static void add_websocket_route(const controller_route_builder& scope, models inherited, std::string_view path, websocket_route_config config) {
        scope.register_websocket_route(http_known_method::get, path, bind_websocket<handler>(inherited + route_models<modifiers...>()), make_middlewares<modifiers...>(), std::move(config));
    }

    template <auto handler, typename models>
    [[nodiscard]] static auto bind(models) noexcept {
        if constexpr (requires { models::signature(handler); }) {
            using result = decltype(models::signature(handler));
            static_assert(valid_http_handler_return<result>, "HTTP route handler must return task<void|http_response|Model> or sync void|http_response|Model");
            if constexpr (is_stream_http_return<result>) {
                return +[](void* target, stream_context& c) -> task<void> {
                    if constexpr (std::same_as<result, task<void>>) {
                        return models::invoke(handler, c, static_cast<controller_type*>(target));
                    } else {
                        return invoke_sync_void_member<handler>(target, c, models{});
                    }
                };
            } else {
                return +[](void* target, buffered_context& c) -> task<http_response> {
                    if constexpr (std::same_as<result, task<http_response>>) {
                        return models::invoke(handler, c, static_cast<controller_type*>(target));
                    } else {
                        return invoke_http_value_member<handler, result>(target, c, models{});
                    }
                };
            }
        } else if constexpr (!std::same_as<models, route_model_arguments<>> && requires { route_model_arguments<>::signature(handler); }) {
            // The route can enforce validation without consuming its result.
            return bind<handler>(route_model_arguments<>{});
        } else {
            static_assert(!std::same_as<models, models>, "HTTP route handler must take buffered_context& for a value or stream_context& for void, optionally followed by const references to its declared validated models in order");
        }
    }

    template <auto handler, typename models>
    [[nodiscard]] static route_stream_handler::invoke_type bind_websocket(models) noexcept {
        if constexpr (requires { models::template upgrade_signature<websocket>(handler); }) {
            return +[](void* target, stream_context& c) -> task<void> {
                auto& ws_ctx = detail::require_route_websocket_context(c);
                auto& ws = detail::require_route_websocket(c);
                return invoke_upgrade_member<handler>(target, c, ws_ctx, ws, models{});
            };
        } else if constexpr (!std::same_as<models, route_model_arguments<>> && requires { route_model_arguments<>::upgrade_signature<websocket>(handler); }) {
            return bind_websocket<handler>(route_model_arguments<>{});
        } else {
            static_assert(!std::same_as<models, models>, "WebSocket route handler must take (upgraded_context&, websocket&, const Models&...) -> task<void>");
            return nullptr;
        }
    }

    template <auto handler, typename models>
    [[nodiscard]] static route_stream_handler::invoke_type bind_tunnel(models) noexcept {
        if constexpr (requires { models::template upgrade_signature<http_tunnel>(handler); }) {
            return +[](void* target, stream_context& c) -> task<void> {
                auto& tun_ctx = detail::require_route_tunnel_context(c);
                auto& tunnel = detail::require_route_tunnel(c);
                return invoke_upgrade_member<handler>(target, c, tun_ctx, tunnel, models{});
            };
        } else if constexpr (!std::same_as<models, route_model_arguments<>> && requires { route_model_arguments<>::upgrade_signature<http_tunnel>(handler); }) {
            return bind_tunnel<handler>(route_model_arguments<>{});
        } else {
            static_assert(!std::same_as<models, models>, "tunnel route handler must take (upgraded_context&, http_tunnel&, const Models&...) -> task<void>");
            return nullptr;
        }
    }

private:
    template <auto handler, typename... model_types>
    static task<void> invoke_sync_void_member(void* target, stream_context& c, route_model_arguments<model_types...>) {
        std::invoke(handler, static_cast<controller_type*>(target), c, detail::validated_model<model_types>(c)...);
        co_return;
    }

    template <auto handler, typename result_type, typename... model_types>
    static task<http_response> invoke_http_value_member(void* target, buffered_context& c, route_model_arguments<model_types...>) {
        if constexpr (std::same_as<result_type, http_response>) {
            co_return std::invoke(handler, static_cast<controller_type*>(target), c, detail::validated_model<model_types>(c)...);
        } else if constexpr (unwrapped_task<result_type>::is_task) {
            auto model = co_await std::invoke(handler, static_cast<controller_type*>(target), c, detail::validated_model<model_types>(c)...);
            co_return c.json(model);
        } else {
            auto model = std::invoke(handler, static_cast<controller_type*>(target), c, detail::validated_model<model_types>(c)...);
            co_return c.json(model);
        }
    }

    template <auto handler, typename session_type, typename... model_types>
    static task<void> invoke_upgrade_member(void* target, context& c, upgraded_context& upgraded, session_type& session, route_model_arguments<model_types...>) {
        return std::invoke(handler, static_cast<controller_type*>(target), upgraded, session, detail::validated_model<model_types>(c)...);
    }

public:
    // The builder consumes these descriptors synchronously; only a controller
    // group's inherited list needs storage beyond the registration call.
    template <route_modifier... modifier_types>
    [[nodiscard]] static auto make_middlewares() {
        return std::array<controller_middleware_descriptor, sizeof...(modifier_types)>{make_route_modifier_descriptor<modifier_types>()...};
    }

    static void register_routes(router& router_value, std::size_t slot) {
        const controller_route_builder scope(router_value, slot, join_route_group_path({}, group_prefix()), group_middlewares());
        controller_type::ruvia_register_routes(scope);
    }
};

// Methods covered by RUVIA_ALL. HEAD is intentionally omitted: buffered and
// response-stream (including SSE) GET routes provide an implicit HEAD fallback
// without another route record (RFC 9110 9.3.2: same handler and head fields,
// body suppressed); websocket GET routes require an explicit HEAD route.
inline constexpr std::array ruvia_all_route_methods = {http_known_method::get, http_known_method::post, http_known_method::put, http_known_method::patch, http_known_method::delete_, http_known_method::options};

// Startup-only holder for the RUVIA_ON method list; the macro pastes the
// parenthesized list as a constructor call.
template <std::size_t n>
class ruvia_method_list final {
public:
    template <std::same_as<http_known_method>... methods_type>
    constexpr explicit ruvia_method_list(methods_type... methods) noexcept :
        methods_{methods...} {
        static_assert(sizeof...(methods_type) > 0, "RUVIA_ON requires at least one method");
        static_assert(sizeof...(methods_type) == n);
    }

    [[nodiscard]] constexpr const http_known_method* begin() const& noexcept {
        return methods_.data();
    }
    [[nodiscard]] constexpr const http_known_method* begin() const&& = delete;

    [[nodiscard]] constexpr const http_known_method* end() const& noexcept {
        return methods_.data() + n;
    }
    [[nodiscard]] constexpr const http_known_method* end() const&& = delete;

private:
    std::array<http_known_method, n> methods_{};
};

template <typename... methods_type>
ruvia_method_list(methods_type...) -> ruvia_method_list<sizeof...(methods_type)>;

// Startup-only holder for the RUVIA_ON path list; the macro pastes the
// parenthesized list as a constructor call.
template <std::size_t n>
class ruvia_path_list final {
public:
    template <typename... paths_type>
        requires(std::constructible_from<borrowed_text, paths_type&&> && ...)
    constexpr explicit ruvia_path_list(paths_type&&... paths) noexcept :
        paths_{borrowed_text(std::forward<paths_type>(paths)).view()...} {
        static_assert(sizeof...(paths_type) > 0, "RUVIA_ON requires at least one path");
        static_assert(sizeof...(paths_type) == n);
    }

    template <typename... paths_type>
        requires((std::convertible_to<paths_type&&, std::string_view> && ...) && (!std::constructible_from<borrowed_text, paths_type&&> || ...))
    explicit ruvia_path_list(paths_type&&...) = delete;

    [[nodiscard]] constexpr const std::string_view* begin() const& noexcept {
        return paths_.data();
    }
    [[nodiscard]] constexpr const std::string_view* begin() const&& = delete;

    [[nodiscard]] constexpr const std::string_view* end() const& noexcept {
        return paths_.data() + n;
    }
    [[nodiscard]] constexpr const std::string_view* end() const&& = delete;

private:
    std::array<std::string_view, n> paths_{};
};

template <typename... paths_type>
ruvia_path_list(paths_type&&...) -> ruvia_path_list<sizeof...(paths_type)>;

}  // namespace ruvia::detail

#define RUVIA_CONTROLLER_GROUP(prefix, ...)                                                                                                                \
private:                                                                                                                                                   \
    [[nodiscard]] static constexpr ::std::string_view ruvia_controller_group_prefix() noexcept {                                                           \
        static_assert(::std::constructible_from<::ruvia::borrowed_text, decltype((prefix))>, "controller group prefixes must outlive route registration"); \
        return ::ruvia::borrowed_text(prefix).view();                                                                                                      \
    }                                                                                                                                                      \
    static constexpr auto ruvia_controller_group_models() noexcept {                                                                                       \
        return ::ruvia::detail::route_models<__VA_ARGS__>();                                                                                               \
    }                                                                                                                                                      \
    [[nodiscard]] static auto ruvia_controller_group_middlewares() {                                                                                       \
        return ::ruvia::detail::controller_registration_access<ruvia_controller_type>::template make_middlewares<__VA_ARGS__>();                           \
    }

// A controller is a final, default-constructible class that derives from
// nothing. RUVIA_ROUTES_BEGIN names it because the registration flag
// RUVIA_ROUTES_END declares is a static data member initializer, which is not a
// complete-class context and so cannot deduce the enclosing type.
#define RUVIA_ROUTES_BEGIN(controller_type)                                                                                                              \
private:                                                                                                                                                 \
    using ruvia_controller_type = controller_type;                                                                                                       \
    using ruvia_controller_access_type = ::ruvia::detail::controller_registration_access<ruvia_controller_type>;                                         \
    friend class ::ruvia::detail::controller_registration_access<ruvia_controller_type>;                                                                 \
    static constexpr auto ruvia_models() noexcept {                                                                                                      \
        return ruvia_controller_access_type::group_models();                                                                                             \
    }                                                                                                                                                    \
    static void ruvia_register_routes([[maybe_unused]] const ::ruvia::detail::controller_route_builder& ruvia_controller_group) {                        \
        static_assert(&ruvia_controller_type::ruvia_register_routes == &ruvia_register_routes, "RUVIA_ROUTES_BEGIN must name its enclosing controller"); \
        [[maybe_unused]] const auto* const ruvia_scope_ = &ruvia_controller_group;

#if defined(_MSC_VER)
// selectany is invalid when a controller has internal linkage (for example in
// an anonymous namespace). MSVC already retains dynamic inline-variable
// initialization, so no additional declaration attribute is needed here.
#define RUVIA_DETAIL_CONTROLLER_RETAIN
#elif defined(__GNUC__) || defined(__clang__)
#define RUVIA_DETAIL_CONTROLLER_RETAIN __attribute__((used))
#else
#define RUVIA_DETAIL_CONTROLLER_RETAIN
#endif

#define RUVIA_ROUTES_END \
    }                    \
    RUVIA_DETAIL_CONTROLLER_RETAIN inline static const bool ruvia_controller_registered_ = ::ruvia::detail::add_controller_registrar(::ruvia::detail::controller_registrar_of<ruvia_controller_type>());

#define RUVIA_DETAIL_ADD_METHOD_ROUTE(method, path, handler, ...) ruvia_controller_access_type::template add_route<&ruvia_controller_type::handler __VA_OPT__(, ) __VA_ARGS__>(*ruvia_scope_, ruvia_models(), method, {}, path)

// Route paths and request paths compare in one canonical form
// (ruvia::uri_paths_equivalent): segments split on literal '/', each compared
// by its percent-decoded octets, so "/users/%61dmin" reaches the "/users/admin"
// route and its middleware, hex case never matters, and "%2F" stays inside its
// segment. Path-scoped middleware, scoped fallbacks and decoded route
// parameters use the same form; two patterns differing only in spelling are a
// duplicate registration. A GET route also answers HEAD unless it is a
// websocket route (see ruvia_all_route_methods).
#define RUVIA_GET(path, handler, ...) RUVIA_DETAIL_ADD_METHOD_ROUTE(::ruvia::http_known_method::get, path, handler __VA_OPT__(, ) __VA_ARGS__)

// Upgrade routes always take a config value ({} for defaults), followed
// only by modifier types. Group prefixes apply to paths, not authorities.
#define RUVIA_GET_WS(path, handler, config, ...) ruvia_controller_access_type::template add_websocket_route<&ruvia_controller_type::handler __VA_OPT__(, ) __VA_ARGS__>(*ruvia_scope_, ruvia_models(), path, config)

#define RUVIA_CONNECT(authority, handler, config, ...) ruvia_controller_access_type::template add_tunnel_route<&ruvia_controller_type::handler __VA_OPT__(, ) __VA_ARGS__>(*ruvia_scope_, ruvia_models(), {}, authority, config)

#define RUVIA_CONNECT_PROTOCOL(protocol, path, handler, config, ...) ruvia_controller_access_type::template add_tunnel_route<&ruvia_controller_type::handler __VA_OPT__(, ) __VA_ARGS__>(*ruvia_scope_, ruvia_models(), ::ruvia::detail::require_extended_connect_protocol(protocol), path, config)

#define RUVIA_POST(path, handler, ...) RUVIA_DETAIL_ADD_METHOD_ROUTE(::ruvia::http_known_method::post, path, handler __VA_OPT__(, ) __VA_ARGS__)

#define RUVIA_PUT(path, handler, ...) RUVIA_DETAIL_ADD_METHOD_ROUTE(::ruvia::http_known_method::put, path, handler __VA_OPT__(, ) __VA_ARGS__)

#define RUVIA_DELETE(path, handler, ...) RUVIA_DETAIL_ADD_METHOD_ROUTE(::ruvia::http_known_method::delete_, path, handler __VA_OPT__(, ) __VA_ARGS__)

#define RUVIA_PATCH(path, handler, ...) RUVIA_DETAIL_ADD_METHOD_ROUTE(::ruvia::http_known_method::patch, path, handler __VA_OPT__(, ) __VA_ARGS__)

#define RUVIA_HEAD(path, handler, ...) RUVIA_DETAIL_ADD_METHOD_ROUTE(::ruvia::http_known_method::head, path, handler __VA_OPT__(, ) __VA_ARGS__)

#define RUVIA_OPTIONS(path, handler, ...) RUVIA_DETAIL_ADD_METHOD_ROUTE(::ruvia::http_known_method::options, path, handler __VA_OPT__(, ) __VA_ARGS__)

// An extension method, routed by its exact wire token: PROPFIND, PURGE, LOCK.
// HTTP's method space is open (http_known_method is only this framework's fixed
// classification, never the wire value), but routes were keyed on that enum, so
// anything outside it answered 501 and could not be served at all.
//
// The token is case-sensitive per RFC 9110 9.1, must be a valid method token,
// and must NOT be one of the classified methods -- those keep the enum as their
// identity and their own macros. The path must be static; only the classified
// methods have dynamic-segment routes.
#define RUVIA_METHOD(method_token, path, handler, ...) ruvia_controller_access_type::template add_route<&ruvia_controller_type::handler __VA_OPT__(, ) __VA_ARGS__>(*ruvia_scope_, ruvia_models(), ::ruvia::http_known_method::unknown, method_token, path)

// Hono app.all: registers the handler for GET/POST/PUT/PATCH/DELETE/OPTIONS.
#define RUVIA_ALL(path, handler, ...)                                                                                \
    {                                                                                                                \
        auto&& ruvia_route_path = (path);                                                                            \
        for (const auto ruvia_route_method : ::ruvia::detail::ruvia_all_route_methods) {                             \
            RUVIA_DETAIL_ADD_METHOD_ROUTE(ruvia_route_method, ruvia_route_path, handler __VA_OPT__(, ) __VA_ARGS__); \
        }                                                                                                            \
    }

// Hono app.on: registers the handler for an explicit method x path list, e.g.
// RUVIA_ON((ruvia::http_known_method::put, ruvia::http_known_method::delete_),
//     ("/items/:id", "/legacy/:id"), handler).
#define RUVIA_ON(methods, paths, handler, ...)                                                                           \
    {                                                                                                                    \
        auto ruvia_route_methods = ::ruvia::detail::ruvia_method_list methods;                                           \
        auto ruvia_route_paths = ::ruvia::detail::ruvia_path_list paths;                                                 \
        for (const auto ruvia_route_method : ruvia_route_methods) {                                                      \
            for (const auto ruvia_route_path : ruvia_route_paths) {                                                      \
                RUVIA_DETAIL_ADD_METHOD_ROUTE(ruvia_route_method, ruvia_route_path, handler __VA_OPT__(, ) __VA_ARGS__); \
            }                                                                                                            \
        }                                                                                                                \
    }
#define RUVIA_GROUP_BEGIN(prefix, ...) \
    ruvia_controller_access_type::template with_route_group<__VA_ARGS__>(*ruvia_scope_, prefix, [](const ::ruvia::detail::controller_route_builder& ruvia_next_scope) { \
        struct ruvia_route_ctx final : ::ruvia::detail::route_group_context<decltype(ruvia_models() + ::ruvia::detail::route_models<__VA_ARGS__>())> {                                                 \
            void run() const {
#define RUVIA_GROUP_END                         \
    }                                           \
    }                                           \
    ;                                           \
    ruvia_route_ctx{{&ruvia_next_scope}}.run(); \
    });
