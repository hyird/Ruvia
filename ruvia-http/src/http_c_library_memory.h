#pragma once

#include <concepts>
#include <cstddef>
#include <exception>
#include <limits>

#include "ruvia/http_codec_memory.h"

namespace ruvia::detail {

// Routes C protocol-library (nghttp2, nghttp3, ngtcp2) and compression-codec
// (zlib, Brotli, zstd) allocations with size tracking and exception capture.
// C free() carries no size, so each block stores its header in a max-aligned
// prefix and realloc accounts net payload delta before copying on growth.
// C callbacks must never throw: an allocation exception is reported as nullptr
// and retained so the C++ owner can rethrow it after the C call returns.
//
// `max_bytes` caps the payload bytes live at once; a request past it is
// refused and remembered by budget_exceeded().
class http_c_library_memory final {
public:
    explicit http_c_library_memory(std::size_t max_bytes = (std::numeric_limits<std::size_t>::max)(), bool throw_on_budget_exceeded = false, http_codec_memory* memory = nullptr) noexcept;
    template <typename pointer_type>
        requires(std::same_as<pointer_type, http_codec_memory*> || std::same_as<pointer_type, std::nullptr_t>)
    explicit http_c_library_memory(pointer_type memory, std::size_t max_bytes = (std::numeric_limits<std::size_t>::max)(), bool throw_on_budget_exceeded = false) noexcept :
        native_budget_(max_bytes),
        throw_on_budget_exceeded_(throw_on_budget_exceeded),
        memory_(memory) {}
    ~http_c_library_memory();
    http_c_library_memory(const http_c_library_memory&) = delete;
    http_c_library_memory& operator=(const http_c_library_memory&) = delete;

    [[nodiscard]] std::size_t live_bytes() const noexcept {
        return live_bytes_;
    }
    [[nodiscard]] bool failed() const noexcept {
        return failure_ != nullptr;
    }
    void rethrow_if_failed();
    [[noreturn]] void rethrow_allocation_failure() const;
    void clear_allocation_failure() noexcept {
        failure_ = nullptr;
        budget_exceeded_ = false;
    }
    [[nodiscard]] bool budget_exceeded() const noexcept {
        return budget_exceeded_;
    }

    // Pre-reserves worst-case working-set bytes against both native_budget_ and
    // memory_ (throwing std::bad_alloc on excess) before entering C state init.
    void pre_reserve(std::size_t bytes);
    // Allows mid-encode allocations beyond initial reservation to fall back
    // when only the soft budget cap would reject them (avoiding exit() in C
    // codecs such as libbrotlienc).
    void enable_soft_budget_fallback() noexcept {
        soft_budget_fallback_ = true;
    }

    static void record_overflow_failure(void* context) noexcept;
    static void* allocate(std::size_t size, void* context) noexcept;
    static void deallocate(void* pointer, void* context) noexcept;
    static void* allocate_zeroed(std::size_t count, std::size_t size, void* context) noexcept;
    static void* reallocate(void* pointer, std::size_t size, void* context) noexcept;

    static void* allocate_opaque_first(void* context, std::size_t size) noexcept {
        return allocate(size, context);
    }
    static void deallocate_opaque_first(void* context, void* pointer) noexcept {
        deallocate(pointer, context);
    }

private:
    void release_budgeted(std::size_t delta) noexcept;

    std::size_t native_budget_;
    std::size_t live_bytes_{0};
    std::size_t initial_reserved_{0};
    std::size_t reserved_remaining_{0};
    std::exception_ptr failure_;
    bool budget_exceeded_{false};
    bool throw_on_budget_exceeded_{false};
    bool soft_budget_fallback_{false};
    http_codec_memory* memory_;
};

template <typename table_type>
[[nodiscard]] constexpr table_type make_c_library_mem_table(http_c_library_memory& memory) noexcept {
    return table_type{
        &memory,
        &http_c_library_memory::allocate,
        &http_c_library_memory::deallocate,
        &http_c_library_memory::allocate_zeroed,
        &http_c_library_memory::reallocate,
    };
}

}  // namespace ruvia::detail
