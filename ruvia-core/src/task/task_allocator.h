#pragma once

#include <cstddef>
#include <optional>

namespace ruvia::detail {

// Exactly one backend supplies these functions for the entire final link.
[[nodiscard]] void* allocate_task_storage(std::size_t bytes, std::size_t alignment);
void free_task_storage(void* block) noexcept;
void collect_task_allocator(bool force) noexcept;
void configure_task_allocator_purge(std::optional<long> purge_delay_ms, std::optional<long> arena_purge_mult, std::optional<bool> page_reclaim_on_free) noexcept;

}  // namespace ruvia::detail
