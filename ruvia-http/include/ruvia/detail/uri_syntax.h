#pragma once

#include <string_view>

namespace ruvia::detail {

// RFC 3986 §3 generic URI syntax: a scheme is required, a fragment is allowed.
[[nodiscard]] bool is_valid_uri(std::string_view value) noexcept;

}  // namespace ruvia::detail
