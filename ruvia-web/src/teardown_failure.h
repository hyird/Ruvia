#pragma once

#include <exception>
#include <string_view>

namespace ruvia::detail {

// The caller rethrows the first failure. Report only independent failures
// from later cleanup stages, after releasing any lifecycle locks.
void record_teardown_failure(std::exception_ptr& first, std::exception_ptr failure, std::string_view context) noexcept;

}  // namespace ruvia::detail
