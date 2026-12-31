#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/detail/middleware_registration.h"
#include "ruvia/fixed_string.h"
#include "ruvia/http_message.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
#include "ruvia/move_only_function.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_services.h"

namespace ruvia::detail {

[[nodiscard]] std::string join_route_group_path(std::string_view prefix, std::string_view path);
[[nodiscard]] std::string_view require_extended_connect_protocol(std::string_view protocol);

// Inline value storage for a member-function pointer on a final controller.
// The sealed host declaration owns it for the lifetime of every worker binding.
struct inline_member_action final {
    static constexpr std::size_t max_bytes = 24;
    alignas(std::max_align_t) std::byte storage_[max_bytes]{};

    template <typename member_ptr_type>
    [[nodiscard]] static inline_member_action make(member_ptr_type member) noexcept {
        static_assert(std::is_member_function_pointer_v<member_ptr_type>);
        static_assert(std::is_trivially_copyable_v<member_ptr_type>);
        static_assert(sizeof(member_ptr_type) <= max_bytes);
        static_assert(alignof(member_ptr_type) <= alignof(std::max_align_t));
        inline_member_action action{};
        std::memcpy(action.storage_, &member, sizeof(member));
        return action;
    }

    template <typename member_ptr_type>
    [[nodiscard]] member_ptr_type as() const noexcept {
        static_assert(std::is_member_function_pointer_v<member_ptr_type>);
        static_assert(std::is_trivially_copyable_v<member_ptr_type>);
        static_assert(sizeof(member_ptr_type) <= max_bytes);
        member_ptr_type member{};
        std::memcpy(&member, storage_, sizeof(member));
        return member;
    }
};

// One worker's bound dispatch target for a route: its worker-local controller
// or callable instance plus the immutable member-pointer storage (null for
// standalone callables).
struct bound_route_target final {
    void* instance_{nullptr};
    const inline_member_action* action_{nullptr};
};

// A declaration is complete before it enters the catalog. Only compilation
// assigns a worker slot, once per controller type across all route modules.
struct controller_action final {
    using factory_type = worker_instance (*)();
    const void* type_key_;
    factory_type create_;
    inline_member_action member_;
};

struct callable_descriptor final {
    worker_instance prototype_;
    // A move-only handler is itself the single worker's target.
    worker_instance (*clone_)(const void*){nullptr};

    template <typename callable_type>
    [[nodiscard]] static callable_descriptor make(callable_type&& callable) {
        using stored_type = std::decay_t<callable_type>;
        callable_descriptor result{erase_worker_instance(std::make_unique<stored_type>(std::forward<callable_type>(callable)))};
        if constexpr (std::copy_constructible<stored_type>) {
            result.clone_ = [](const void* prototype) {
                return erase_worker_instance(std::make_unique<stored_type>(*static_cast<const stored_type*>(prototype)));
            };
        }
        return result;
    }
};

using staged_route_target = std::variant<controller_action, callable_descriptor>;

// One declaration may bind several distinct built-in methods in caller order,
// or one case-sensitive extension token. No borrowed input survives the call.
class route_methods final {
public:
    static constexpr auto routable_count = static_cast<std::size_t>(http_known_method::connect);

    explicit route_methods(http_known_method method) noexcept :
        methods_{method} {}
    explicit route_methods(std::string_view token);
    explicit route_methods(std::span<const http_known_method> methods);

    [[nodiscard]] std::span<const http_known_method> values() const noexcept {
        return std::span(methods_).first(count_);
    }

    [[nodiscard]] std::string_view extension() const noexcept {
        return extension_;
    }

private:
    std::array<http_known_method, routable_count> methods_{};
    std::uint8_t count_{1};
    std::string extension_;
};

struct staged_websocket_upgrade final {
    route_stream_handler::invoke_type invoke_;
    websocket_route_config config_;
};

struct staged_tunnel_upgrade final {
    route_stream_handler::invoke_type invoke_;
    std::string protocol_;
    http_tunnel_route_config config_;
};

using staged_endpoint = std::variant<route_handler::invoke_type, route_stream_handler::invoke_type, staged_websocket_upgrade, staged_tunnel_upgrade>;

struct route_param_predicate final {
    std::string name_;
    move_only_function<bool(std::string_view) const> test_;

    [[nodiscard]] static std::shared_ptr<const route_param_predicate> take(where policy) {
        if (!policy.rule_) {
            throw std::invalid_argument("empty route parameter predicate");
        }
        return std::move(policy.rule_);
    }
};

// Only executable modifiers carry a worker factory. The two policy alternatives
// participate in route matching and body admission, never in dispatch.
using staged_route_modifier = std::variant<middleware_definition, std::shared_ptr<const route_param_predicate>, std::size_t>;

[[nodiscard]] inline std::size_t extract_body_limit_bytes(const body_limit& policy) noexcept {
    return policy.max_bytes();
}

template <route_modifier modifier_type, typename... value_types>
[[nodiscard]] staged_route_modifier capture_route_modifier(value_types&&... value) {
    using type = std::remove_cvref_t<modifier_type>;
    if constexpr (is_route_matcher<type>) {
        static_assert(sizeof...(value_types) == 1, "where must be passed as a value argument");
        return route_param_predicate::take(std::forward<value_types>(value)...);
    } else if constexpr (is_body_limit_policy<type>) {
        static_assert(sizeof...(value_types) == 1, "body_limit must be passed as a value argument");
        return extract_body_limit_bytes(std::forward<value_types>(value)...);
    } else if constexpr (route_policy<type>) {
        return std::size_t{type::ruvia_request_body_limit_bytes};
    } else if constexpr (sizeof...(value_types) == 0) {
        return middleware_definition::make<type>();
    } else {
        return middleware_definition::from_value(std::forward<value_types>(value)...);
    }
}

struct staged_route final {
    route_methods methods_;
    std::string path_;
    staged_endpoint endpoint_;
    std::vector<staged_route_modifier> modifiers_;
    staged_route_target target_;
};

// The one staged route declaration catalog shared by routes, route_group,
// application, http_server, http_server_group, test_app, and router.
class route_collection final {
public:
    route_collection() = default;
    route_collection(const route_collection&) = delete;
    route_collection& operator=(const route_collection&) = delete;
    route_collection(route_collection&&) noexcept = default;
    route_collection& operator=(route_collection&&) noexcept = default;

    [[nodiscard]] std::span<const staged_route> routes() const noexcept {
        return routes_;
    }

    void merge_from(route_collection&& other);

private:
    friend class route_registration_sink;
    std::vector<staged_route> routes_;
};

}  // namespace ruvia::detail
