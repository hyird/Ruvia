#pragma once

#if defined(RUVIA_ENABLE_HTTP3)

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <ngtcp2/ngtcp2.h>

#include "ruvia/http_codec_memory.h"

namespace ruvia::detail {

// Routes ngtcp2 native allocations with size tracking, exception capture, and
// a shared ceiling across ngtcp2 and its paired http3_connection.
class quic_native_memory final {
public:
    explicit quic_native_memory(const http_codec_memory_options& options) :
        native_budget_(options.max_bytes_),
        external_budget_(options.budget_),
        http3_budget_(options.max_bytes_,
            http_codec_allocation_callbacks{
                .context_ = this,
                .allocate_ = &allocate_http3_storage,
                .deallocate_ = &deallocate_http3_storage,
            }) {
        if (options.max_bytes_ == 0) {
            throw std::invalid_argument("native protocol memory budget must be positive");
        }
    }

    quic_native_memory(const quic_native_memory&) = delete;
    quic_native_memory& operator=(const quic_native_memory&) = delete;

    [[nodiscard]] http_codec_memory_options http3_memory_options() noexcept {
        return {
            .budget_ = external_budget_ != nullptr ? external_budget_ : &http3_budget_,
            .max_bytes_ = native_budget_,
        };
    }

    [[nodiscard]] ngtcp2_mem ngtcp2_table() noexcept {
        return ngtcp2_mem{
            this,
            &allocate,
            &deallocate,
            &allocate_zeroed,
            &reallocate,
        };
    }

    [[nodiscard]] std::size_t live_bytes() const noexcept {
        return live_bytes_;
    }

    [[nodiscard]] bool failed() const noexcept {
        return failure_ != nullptr;
    }

    void rethrow_if_failed() {
        if (auto failure = std::exchange(failure_, nullptr)) {
            std::rethrow_exception(failure);
        }
    }

    [[noreturn]] void rethrow_allocation_failure() const {
        if (failure_ != nullptr) {
            std::rethrow_exception(failure_);
        }
        throw std::bad_alloc();
    }

    template <std::signed_integral result_type>
    void throw_if_nomem(result_type rc, int nomem_code) const {
        if (rc == static_cast<result_type>(nomem_code)) {
            rethrow_allocation_failure();
        }
    }

    void clear_allocation_failure() noexcept {
        failure_ = nullptr;
    }

private:
    struct allocation_header final {
        std::size_t total_;
    };

    static constexpr std::size_t allocation_alignment = alignof(std::max_align_t);
    static constexpr std::size_t allocation_prefix_bytes = ((sizeof(allocation_header) + allocation_alignment - 1) / allocation_alignment) * allocation_alignment;

    [[nodiscard]] static std::byte* allocation_base(void* pointer) noexcept {
        return static_cast<std::byte*>(pointer) - allocation_prefix_bytes;
    }

    [[nodiscard]] static allocation_header read_allocation_header(void* pointer) noexcept {
        allocation_header header{};
        std::memcpy(&header, allocation_base(pointer), sizeof(header));
        return header;
    }

    static void write_allocation_header(std::byte* base, std::size_t total) noexcept {
        const allocation_header header{total};
        std::memcpy(base, &header, sizeof(header));
    }

    static void* allocate_http3_storage(std::size_t total_bytes, std::size_t alignment, void* context) {
        const auto& self = *static_cast<const quic_native_memory*>(context);
        // http_codec_memory::reserve_bytes() already added the new payload to
        // http3_budget_.live_bytes() before invoking this storage callback.
        if (self.http3_budget_.live_bytes() > self.native_budget_ - self.live_bytes_) {
            return nullptr;
        }
        return ::operator new(total_bytes, std::align_val_t{alignment});
    }

    static void deallocate_http3_storage(void* pointer, std::size_t total_bytes, std::size_t alignment, void*) noexcept {
        ::operator delete(pointer, total_bytes, std::align_val_t{alignment});
    }

    static void* allocate(std::size_t size, void* context) noexcept {
        if (context == nullptr) {
            return nullptr;
        }
        auto& self = *static_cast<quic_native_memory*>(context);
        const std::size_t effective_size = size == 0 ? std::size_t{1} : size;
        if (effective_size > (std::numeric_limits<std::size_t>::max)() - allocation_prefix_bytes) {
            return nullptr;
        }
        const std::size_t shared_http3 = self.external_budget_ == nullptr ? self.http3_budget_.live_bytes() : 0;
        if (shared_http3 >= self.native_budget_ || effective_size > self.native_budget_ - shared_http3 - self.live_bytes_) {
            return nullptr;
        }
        const std::size_t total = effective_size + allocation_prefix_bytes;
        try {
            auto* const base = static_cast<std::byte*>(::operator new(total, std::align_val_t{allocation_alignment}));
            write_allocation_header(base, total);
            self.live_bytes_ += effective_size;
            return base + allocation_prefix_bytes;
        } catch (...) {
            if (!self.failure_) {
                self.failure_ = std::current_exception();
            }
            return nullptr;
        }
    }

    static void deallocate(void* pointer, void* context) noexcept {
        if (pointer == nullptr || context == nullptr) {
            return;
        }
        auto& self = *static_cast<quic_native_memory*>(context);
        const auto header = read_allocation_header(pointer);
        auto* const base = allocation_base(pointer);
        ::operator delete(base, header.total_, std::align_val_t{allocation_alignment});
        self.live_bytes_ -= header.total_ - allocation_prefix_bytes;
    }

    static void* allocate_zeroed(std::size_t count, std::size_t size, void* context) noexcept {
        if (size != 0 && count > (std::numeric_limits<std::size_t>::max)() / size) {
            return nullptr;
        }
        const std::size_t requested = count * size;
        auto* const pointer = allocate(requested, context);
        if (pointer != nullptr) {
            std::memset(pointer, 0, requested == 0 ? std::size_t{1} : requested);
        }
        return pointer;
    }

    static void* reallocate(void* pointer, std::size_t size, void* context) noexcept {
        if (context == nullptr) {
            return nullptr;
        }
        if (pointer == nullptr) {
            return allocate(size, context);
        }
        const auto old_header = read_allocation_header(pointer);
        const std::size_t old_size = old_header.total_ - allocation_prefix_bytes;
        const std::size_t new_size = size == 0 ? std::size_t{1} : size;
        if (new_size == old_size) {
            return pointer;
        }
        void* const replacement = allocate(new_size, context);
        if (replacement == nullptr) {
            return nullptr;
        }
        const std::size_t copy_bytes = (std::min)(size, old_size);
        if (copy_bytes != 0) {
            std::memcpy(replacement, pointer, copy_bytes);
        }
        deallocate(pointer, context);
        return replacement;
    }

    std::size_t native_budget_;
    std::size_t live_bytes_{0};
    std::exception_ptr failure_;
    http_codec_memory* external_budget_{nullptr};
    http_codec_memory http3_budget_;
};

// First-failure-wins exception slot across ngtcp2 C callback frames.
class quic_callback_failure_slot final {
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

    void rethrow_if_failed() {
        if (auto failure = std::exchange(failure_, nullptr)) {
            std::rethrow_exception(failure);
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

#endif  // defined(RUVIA_ENABLE_HTTP3)
