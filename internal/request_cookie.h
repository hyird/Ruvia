#pragma once

#include <string_view>
#include <vector>

#include "ruvia/http_header.h"

namespace ruvia {
class http_request;

namespace detail {
// Both results borrow the request's field text; the vector owns only descriptors.
[[nodiscard]] http_unique_field_lookup unique_request_cookie(const http_request& request, std::string_view name) noexcept;
[[nodiscard]] std::vector<http_header_view> request_cookie_fields(const http_request& request);
}  // namespace detail
}  // namespace ruvia
