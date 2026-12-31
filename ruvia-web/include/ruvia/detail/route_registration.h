#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_services.h"

namespace ruvia::detail {

[[nodiscard]] std::string join_route_group_path(std::string_view prefix, std::string_view path);
[[nodiscard]] std::string_view require_extended_connect_protocol(std::string_view protocol);

// Inline value storage for a member-function pointer on a final controller.
// Lives in the immutable compiled route plan and requires no per-route heap
// allocation.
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

// One deduplicated controller type registered by one or more routes.
// Each worker constructs and destroys its own instance on its own thread.
struct controller_descriptor final {
    const void* type_key_{nullptr};
    void* (*create_)(){nullptr};
    void (*destroy_)(void*) noexcept {nullptr};
};

template <typename controller_type>
[[nodiscard]] void* create_controller() {
    return std::make_unique<controller_type>().release();
}

template <typename controller_type>
void destroy_controller(void* controller_value) noexcept {
    std::default_delete<controller_type>{}(static_cast<controller_type*>(controller_value));
}

template <typename controller_type>
[[nodiscard]] controller_descriptor controller_descriptor_of() noexcept {
    static_assert(std::is_final_v<controller_type>, "controller must be final");
    static_assert(std::is_default_constructible_v<controller_type>, "controller must be default constructible");
    return {
        .type_key_ = type_key<controller_type>(),
        .create_ = &create_controller<controller_type>,
        .destroy_ = &destroy_controller<controller_type>,
    };
}

// Per-worker factory for a non-controller callable route. Copyable callables
// store an immutable prototype and clone one instance per worker. Move-only
// callables (e.g. capturing a unique_ptr on a single-worker router) own a
// single instance and are rejected if compiled for multi-worker hosts.
struct callable_descriptor final {
    std::shared_ptr<const void> prototype_{};
    void* (*create_)(const void* prototype){nullptr};
    void (*destroy_)(void*) noexcept {nullptr};
    std::shared_ptr<void> single_owner_{};

    [[nodiscard]] bool multi_worker_safe() const noexcept {
        return create_ != nullptr;
    }

    template <typename callable_type>
    [[nodiscard]] static callable_descriptor make(callable_type&& callable) {
        using stored_type = std::decay_t<callable_type>;
        if constexpr (std::copy_constructible<stored_type>) {
            auto proto = std::make_shared<const stored_type>(std::forward<callable_type>(callable));
            return {
                .prototype_ = std::move(proto),
                .create_ =
                    [](const void* raw_proto) -> void* {
                return std::make_unique<stored_type>(*static_cast<const stored_type*>(raw_proto)).release();
            },
                .destroy_ =
                    [](void* instance) noexcept {
                std::default_delete<stored_type>{}(static_cast<stored_type*>(instance));
            },
            };
        } else {
            return {
                .single_owner_ = std::make_shared<stored_type>(std::forward<callable_type>(callable)),
            };
        }
    }
};

struct staged_tunnel_upgrade final {
    std::string protocol_;
    http_tunnel_route_config config_;
};

struct staged_route final {
    std::string method_;
    std::string path_;
    // True when target_slot_ indexes controllers_, false when it indexes callables_.
    bool is_controller_{false};
    std::size_t target_slot_{0};
    inline_member_action member_action_{};
    std::variant<route_handler::invoke_type, route_stream_handler::invoke_type> invoke_;
    std::variant<std::monostate, websocket_route_config, staged_tunnel_upgrade> upgrade_;
    std::vector<controller_middleware_descriptor> modifiers_;
};

// The one staged route declaration catalog shared by routes, route_group,
// application, http_server, http_server_group, test_app, and router.
class route_collection final {
public:
    route_collection() = default;
    route_collection(const route_collection&) = default;
    route_collection& operator=(const route_collection&) = default;
    route_collection(route_collection&&) noexcept = default;
    route_collection& operator=(route_collection&&) noexcept = default;

    [[nodiscard]] bool empty() const noexcept {
        return routes_.empty();
    }

    [[nodiscard]] std::span<const controller_descriptor> controllers() const noexcept {
        return controllers_;
    }

    [[nodiscard]] std::span<const callable_descriptor> callables() const noexcept {
        return callables_;
    }

    [[nodiscard]] std::span<const staged_route> routes() const noexcept {
        return routes_;
    }

    [[nodiscard]] std::size_t ensure_controller(controller_descriptor descriptor);
    [[nodiscard]] std::size_t add_callable(callable_descriptor descriptor);
    void append_route(staged_route route);
    void merge_from(route_collection&& other);
    void clear() noexcept;

private:
    std::vector<controller_descriptor> controllers_;
    std::vector<callable_descriptor> callables_;
    std::vector<staged_route> routes_;
};

}  // namespace ruvia::detail
