#pragma once

#include <string_view>

namespace ruvia::detail {

// RFC 7239 §§4–6: a generated field line contains one or more elements.
// Parameter names are unique within each element, not across the list.
[[nodiscard]] bool is_valid_forwarded_field(std::string_view value) noexcept;

}  // namespace ruvia::detail
