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

void collect_task_allocator() noexcept {
#if !defined(RUVIA_CORE_SYSTEM_ALLOCATOR)
    // mi_collect() serves the calling thread's heap; forcing also purges the shared arenas.
    mi_collect(true);
#endif
}

}  // namespace ruvia::detail
