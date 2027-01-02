#pragma once

#include <string>
#include <string_view>

namespace ruvia::detail {

// Both request builders own their target; name and value do not borrow it.
void append_request_query(std::string& target, std::string_view name, std::string_view value);

}  // namespace ruvia::detail
