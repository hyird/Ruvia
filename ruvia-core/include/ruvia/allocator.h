#pragma once

#include <optional>

namespace ruvia {

// Optional purge tuning applied to the embedded mimalloc allocator.
// Unset fields keep their current settings. No-op under system allocator.
struct allocator_purge_options final {
    std::optional<long> purge_delay_ms_{};
    std::optional<long> arena_purge_mult_{};
    std::optional<bool> page_reclaim_on_free_{};
};

void configure_allocator_purge(allocator_purge_options options) noexcept;

// Collects the calling thread's mimalloc heap and, when `force` is true, forces
// the shared arenas to purge. Live allocations are untouched. A completely idle
// thread never runs mimalloc's deferred collection by itself, so a worker that
// went quiet calls this once on its own thread.
// Does nothing when Core uses the system allocator.
void collect_thread_heap(bool force = true) noexcept;

}  // namespace ruvia
