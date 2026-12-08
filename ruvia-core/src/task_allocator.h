#pragma once

#include <cstddef>

namespace ruvia::detail {

// Exactly one backend supplies these functions for the entire final link.
[[nodiscard]] void* allocate_task_storage(std::size_t bytes, std::size_t alignment);
void free_task_storage(void* block) noexcept;
void collect_task_allocator() noexcept;

}  // namespace ruvia::detail
