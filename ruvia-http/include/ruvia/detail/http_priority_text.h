#pragma once

#include <string_view>

#include "ruvia/http_priority.h"

namespace ruvia::detail {

// Canonical RFC 9218 Dictionary text backed by static storage.
[[nodiscard]] std::string_view http_priority_text(http_priority_fields fields) noexcept;

}  // namespace ruvia::detail
