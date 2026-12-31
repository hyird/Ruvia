#include "ruvia/allocator.h"

#include "task/task_allocator.h"

namespace ruvia {

void configure_allocator_purge(allocator_purge_options options) noexcept {
    detail::configure_task_allocator_purge(options.purge_delay_ms_, options.arena_purge_mult_, options.page_reclaim_on_free_);
}

void collect_thread_heap(bool force) noexcept {
    detail::collect_task_allocator(force);
}

}  // namespace ruvia
