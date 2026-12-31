#pragma once

#include <concepts>
#include <cstddef>
#include <exception>
#include <limits>
#include <type_traits>
#include <utility>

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
    explicit http_c_library_memory(const http_codec_memory_options& options);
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
    template <std::signed_integral result_type>
    void throw_if_nomem(result_type rc, int nomem_code) const {
        if (rc == static_cast<result_type>(nomem_code)) {
            rethrow_allocation_failure();
        }
    }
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

// First-failure-wins exception slot across C library callback frames
// (nghttp2, nghttp3, ngtcp2). Exceptions must never cross C frames: callbacks
// capture the first failure and return the C library's abort code, then the
// C++ owner poisons the connection and rethrows after the C call returns.
class c_callback_failure_slot final {
public:
    [[nodiscard]] bool has_failure() const noexcept {
        return failure_ != nullptr;
    }

    void record(std::exception_ptr failure) noexcept {
        if (!failure_ && failure) {
            failure_ = std::move(failure);
        }
    }

    void record_current() noexcept {
        if (!failure_) {
            failure_ = std::current_exception();
        }
    }

    [[nodiscard]] std::exception_ptr take() noexcept {
        return std::exchange(failure_, nullptr);
    }

    void rethrow_if_failed() {
        if (auto failure = take()) {
            std::rethrow_exception(failure);
        }
    }

    template <typename fn_type>
    [[nodiscard]] int guard(int err_code, fn_type&& fn) noexcept {
        try {
            if constexpr (std::is_void_v<std::invoke_result_t<fn_type>>) {
                std::forward<fn_type>(fn)();
                return 0;
            } else {
                return std::forward<fn_type>(fn)();
            }
        } catch (...) {
            record_current();
            return err_code;
        }
    }

    template <typename fn_type, typename on_catch_type>
    [[nodiscard]] int guard(int err_code, fn_type&& fn, on_catch_type&& on_catch) noexcept {
        try {
            if constexpr (std::is_void_v<std::invoke_result_t<fn_type>>) {
                std::forward<fn_type>(fn)();
                return 0;
            } else {
                return std::forward<fn_type>(fn)();
            }
        } catch (...) {
            record_current();
            std::forward<on_catch_type>(on_catch)();
            return err_code;
        }
    }

private:
    std::exception_ptr failure_;
};

}  // namespace ruvia::detail
