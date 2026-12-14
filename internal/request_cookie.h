#pragma once

#include <concepts>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>
#include <vector>

#include "ruvia/http_header.h"

namespace ruvia {
class http_request;

namespace detail {
// All results borrow the request's field text; the vector owns only descriptors.
bool scan_request_cookies(const http_request& request, void* context, bool (*visit)(void* context, http_header_view cookie));

// Visits every Cookie name/value pair of `request` in wire order without
// allocating. A bool visitor stops traversal and returns false as soon as it
// returns false; a void visitor visits every pair and returns true.
template <typename visitor_type>
    requires std::invocable<visitor_type&, http_header_view> || std::invocable<visitor_type&, std::string_view, std::string_view>
bool scan_request_cookies(const http_request& request, visitor_type&& visitor) {
    auto& callback = visitor;
    return scan_request_cookies(request, static_cast<void*>(std::addressof(callback)), [](void* raw, http_header_view cookie) -> bool {
        auto& fn = *static_cast<std::remove_reference_t<visitor_type>*>(raw);
        if constexpr (std::invocable<visitor_type&, http_header_view>) {
            if constexpr (std::convertible_to<std::invoke_result_t<visitor_type&, http_header_view>, bool>) {
                return static_cast<bool>(fn(cookie));
            } else {
                fn(cookie);
                return true;
            }
        } else {
            if constexpr (std::convertible_to<std::invoke_result_t<visitor_type&, std::string_view, std::string_view>, bool>) {
                return static_cast<bool>(fn(cookie.name(), cookie.value()));
            } else {
                fn(cookie.name(), cookie.value());
                return true;
            }
        }
    });
}

[[nodiscard]] std::optional<std::string_view> find_first_request_cookie(const http_request& request, std::string_view name) noexcept;
[[nodiscard]] http_unique_field_lookup unique_request_cookie(const http_request& request, std::string_view name) noexcept;
[[nodiscard]] std::vector<http_header_view> request_cookie_fields(const http_request& request);
}  // namespace detail
}  // namespace ruvia
