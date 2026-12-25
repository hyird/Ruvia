#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

namespace ruvia::detail {

// Registration rules shared by controller declarations and explicit routers.
[[nodiscard]] std::string join_route_group_path(std::string_view prefix, std::string_view path);
[[nodiscard]] std::string_view require_extended_connect_protocol(std::string_view protocol);

class router;

template <typename controller_type>
class controller_registration_access;

// A route plan declares routes once. Each worker then creates its own instance.
struct controller_registrar final {
    void* (*create_)(){nullptr};
    void (*destroy_)(void* controller) noexcept = nullptr;
    void (*register_routes_)(router&, std::size_t slot){nullptr};

    [[nodiscard]] friend bool operator==(const controller_registrar&, const controller_registrar&) noexcept = default;
};

template <typename controller_type>
[[nodiscard]] void* create_controller() {
    return std::make_unique<controller_type>().release();
}

template <typename controller_type>
void destroy_controller(void* controller_value) noexcept {
    std::default_delete<controller_type>{}(static_cast<controller_type*>(controller_value));
}

// RUVIA_ROUTES_END, router::controllers and test_app::controllers use the
// same descriptor, independent of how a host discovers its controllers.
template <typename controller_type>
[[nodiscard]] controller_registrar controller_registrar_of() noexcept {
    static_assert(std::is_final_v<controller_type>, "controller must be final");
    static_assert(std::is_default_constructible_v<controller_type>, "controller must be default constructible");

    return {.create_ = &create_controller<controller_type>, .destroy_ = &destroy_controller<controller_type>, .register_routes_ = &controller_registration_access<controller_type>::register_routes};
}

}  // namespace ruvia::detail
