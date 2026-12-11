#include "task_allocator.h"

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
#if defined(RUVIA_CORE_SYSTEM_ALLOCATOR)
#if defined(_WIN32)
    if (void* block = _aligned_malloc(bytes, alignment)) {
        return block;
    }
#else
    if (alignment <= alignof(std::max_align_t)) {
        if (void* block = std::malloc(bytes)) {
            return block;
        }
    } else {
        void* block = nullptr;
        if (::posix_memalign(&block, alignment, bytes) == 0) {
            return block;
        }
    }
#endif
#else
    static_assert(alignof(std::max_align_t) <= 16);
    if (void* block = alignment <= alignof(std::max_align_t) ? mi_malloc(bytes) : mi_malloc_aligned(bytes, alignment)) {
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
