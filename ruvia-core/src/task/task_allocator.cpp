#include "task/task_allocator.h"

#include <cstddef>
#include <new>

#if defined(RUVIA_CORE_SYSTEM_ALLOCATOR)
#include <cstdlib>
#if defined(_WIN32)
#include <malloc.h>
#endif
#else
#include <mimalloc.h>
#if defined(_WIN32)
#include <mimalloc-new-delete.h>
#endif
#endif

namespace ruvia::detail {

void* allocate_task_storage(std::size_t bytes, std::size_t alignment) {
    // Coroutine frames allocated through non-aligned promise::operator new must
    // satisfy __STDCPP_DEFAULT_NEW_ALIGNMENT__ (16 bytes on x64 MSVC, where
    // alignof(std::max_align_t) is only 8 and SSE movaps stores assume 16-byte
    // frame alignment).
    const std::size_t min_alignment = __STDCPP_DEFAULT_NEW_ALIGNMENT__;
    const std::size_t effective_alignment = alignment < min_alignment ? min_alignment : alignment;
#if defined(RUVIA_CORE_SYSTEM_ALLOCATOR)
#if defined(_WIN32)
    if (void* block = _aligned_malloc(bytes, effective_alignment)) {
        return block;
    }
#else
    if (effective_alignment <= alignof(std::max_align_t) && bytes >= effective_alignment) {
        if (void* block = std::malloc(bytes)) {
            return block;
        }
    } else {
        void* block = nullptr;
        if (::posix_memalign(&block, effective_alignment, bytes) == 0) {
            return block;
        }
    }
#endif
#else
    static_assert(alignof(std::max_align_t) <= 16);
    if (void* block = effective_alignment <= 16 && bytes >= effective_alignment ? mi_malloc(bytes) : mi_malloc_aligned(bytes, effective_alignment)) {
        return block;
    }
#endif
    throw std::bad_alloc();
}

void free_task_storage(void* block) noexcept {
#if defined(RUVIA_CORE_SYSTEM_ALLOCATOR)
#if defined(_WIN32)
    _aligned_free(block);
#else
    std::free(block);
#endif
#else
    mi_free(block);
#endif
}

void collect_task_allocator(bool force) noexcept {
#if !defined(RUVIA_CORE_SYSTEM_ALLOCATOR)
    mi_collect(force);
#else
    (void)force;
#endif
}

void configure_task_allocator_purge(std::optional<long> purge_delay_ms, std::optional<long> arena_purge_mult, std::optional<bool> page_reclaim_on_free) noexcept {
#if !defined(RUVIA_CORE_SYSTEM_ALLOCATOR)
    if (purge_delay_ms.has_value()) {
        mi_option_set(mi_option_purge_delay, *purge_delay_ms);
    }
    if (arena_purge_mult.has_value()) {
        mi_option_set(mi_option_arena_purge_mult, *arena_purge_mult);
    }
    if (page_reclaim_on_free.has_value()) {
        mi_option_set(mi_option_page_reclaim_on_free, *page_reclaim_on_free ? 1L : 0L);
    }
#else
    (void)purge_delay_ms;
    (void)arena_purge_mult;
    (void)page_reclaim_on_free;
#endif
}

}  // namespace ruvia::detail
