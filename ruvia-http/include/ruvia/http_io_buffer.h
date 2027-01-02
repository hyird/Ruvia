#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"

namespace ruvia {

// Retention table: the most storage a reusable ruvia-http buffer keeps once it
// is drained. Anything larger goes back to the allocator, so one large message
// or head never stays pinned to an idle connection or worker, while buffers
// within the bound are reused without reallocating.

// Worker-local temporary strings and buffers (heads, client write buffers).
inline constexpr std::size_t http_retained_string_bytes = 4096;

// Clear a temporary buffer, returning unusually large storage to the allocator
// while retaining small allocations for repeated worker-local operations.
inline void http_clear_string_retaining_small(std::string& target, std::size_t retained_bytes = http_retained_string_bytes) noexcept {
    target.clear();
    if (target.capacity() <= retained_bytes) {
        return;
    }
    std::string empty;
    target.swap(empty);
}

class http_io_buffer;

namespace detail {

// Exact capacity and transient allocation overlap of one http_io_buffer
// mutation before it runs. When reallocating_ is true, both the existing
// storage (old_capacity_) and the replacement (final_capacity_) are live
// until the readable window (and any aliased append slice) has been copied, so
// peak_bytes_ equals old_capacity_ + final_capacity_; otherwise the peak
// is old_capacity_, including when shrink_to(0) releases empty storage.
struct http_io_buffer_growth_plan final {
    std::size_t old_capacity_{0};
    std::size_t final_capacity_{0};
    std::size_t peak_bytes_{0};
    bool reallocating_{false};

    [[nodiscard]] static http_io_buffer_growth_plan for_prepare(const http_io_buffer& buffer, std::size_t bytes);
    [[nodiscard]] static http_io_buffer_growth_plan for_append(const http_io_buffer& buffer, std::string_view bytes);
    [[nodiscard]] static http_io_buffer_growth_plan for_append(const http_io_buffer& buffer, byte_view bytes) {
        return for_append(buffer, as_chars(bytes));
    }
    [[nodiscard]] static http_io_buffer_growth_plan for_reserve(const http_io_buffer& buffer, std::size_t capacity);
    [[nodiscard]] static http_io_buffer_growth_plan for_shrink_to(const http_io_buffer& buffer, std::size_t bytes) noexcept;
};

}  // namespace detail

// Byte buffer for transport input: a readable window followed by writable
// space. A read fills the span prepare() or prepare_spare() returns; commit()
// publishes the bytes it wrote. Unlike std::string, growing for a read never
// initializes the bytes the read is about to overwrite, and uninitialized
// bytes are never part of the readable window.
// Every storage borrow requires an lvalue owner. Keep the storage alive until
// its readable view or writable span has been consumed, including pending I/O.
//
// consume() only advances the window, so views of readable bytes stay valid
// until the next prepare(), prepare_spare(), append(), reserve(), shrink_to()
// or clear_retaining_small(). Compaction only moves live bytes when the
// consumed prefix covers them; existing writable tail space is used first.
class http_io_buffer final {
public:
    http_io_buffer() noexcept = default;
    http_io_buffer(const http_io_buffer&) = delete;
    http_io_buffer& operator=(const http_io_buffer&) = delete;
    http_io_buffer(http_io_buffer&& other) noexcept;
    // Releases existing storage, then takes the readable window and capacity.
    // The source becomes empty and reusable; self-assignment has no effect.
    http_io_buffer& operator=(http_io_buffer&& other) noexcept;
    ~http_io_buffer();

    // Readable bytes.
    [[nodiscard]] char* data() & noexcept RUVIA_LIFETIMEBOUND {
        return storage_ + begin_;
    }
    [[nodiscard]] const char* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return storage_ + begin_;
    }
    char* data() && = delete;
    const char* data() const&& = delete;
    [[nodiscard]] std::size_t size() const noexcept {
        return end_ - begin_;
    }
    [[nodiscard]] bool empty() const noexcept {
        return begin_ == end_;
    }
    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::string_view(data(), size());
    }
    std::string_view view() const&& = delete;
    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::as_bytes(std::span<const char>(data(), size()));
    }
    byte_view bytes() const&& = delete;
    [[nodiscard]] mutable_byte_view mutable_bytes() & noexcept RUVIA_LIFETIMEBOUND {
        return std::as_writable_bytes(std::span<char>(data(), size()));
    }
    mutable_byte_view mutable_bytes() && = delete;
    // Bytes the storage holds without reallocating, readable bytes included.
    [[nodiscard]] std::size_t capacity() const noexcept {
        return capacity_;
    }

    // Capacity after preparing or appending `bytes` more bytes, without
    // moving the readable window or allocating. Throws std::length_error
    // when the size exceeds the addressable range.
    [[nodiscard]] std::size_t capacity_after_write(std::size_t bytes) const;

    // Exactly `bytes` uninitialized writable bytes after the readable ones.
    // Compacts when the consumed prefix covers the live bytes and makes room;
    // otherwise grows geometrically to amortize small read/write cycles.
    // Throws std::length_error when the size exceeds the addressable range.
    [[nodiscard]] std::span<char> prepare(std::size_t bytes) & RUVIA_LIFETIMEBOUND;
    std::span<char> prepare(std::size_t) && = delete;
    [[nodiscard]] mutable_byte_view prepare_bytes(std::size_t bytes) & RUVIA_LIFETIMEBOUND {
        return std::as_writable_bytes(prepare(bytes));
    }
    mutable_byte_view prepare_bytes(std::size_t) && = delete;
    // Returns the current writable tail without growing. Only when that tail
    // is empty and the consumed prefix covers the live bytes is it reclaimed.
    // The result may be empty even when capacity() > size(); a reader must
    // prepare() more room before issuing I/O if no spare space is returned.
    [[nodiscard]] std::span<char> prepare_spare() & noexcept RUVIA_LIFETIMEBOUND;
    std::span<char> prepare_spare() && = delete;
    [[nodiscard]] mutable_byte_view prepare_spare_bytes() & noexcept RUVIA_LIFETIMEBOUND {
        return std::as_writable_bytes(prepare_spare());
    }
    mutable_byte_view prepare_spare_bytes() && = delete;
    // Appends the first `bytes` bytes of the writable space, which the caller
    // has written. Throws std::length_error past the storage.
    void commit(std::size_t bytes);
    // Appends a copy of `bytes`, which may alias this buffer.
    // A slice of the readable window can be appended without allocating
    // when the existing storage can be compacted to make room.
    void append(std::string_view bytes);
    void append(byte_view bytes) {
        append(as_chars(bytes));
    }
    // Drops the first min(bytes, size()) readable bytes without moving any.
    void consume(std::size_t bytes) noexcept;

    // Grows the storage to at least `bytes` (exactly `bytes` when it grows).
    void reserve(std::size_t bytes);
    // Releases storage beyond max(size(), bytes).
    void shrink_to(std::size_t bytes);
    // Drops every readable byte and keeps the storage.
    void clear() noexcept {
        begin_ = 0;
        end_ = 0;
    }
    // Drops every readable byte and returns storage larger than
    // `retained_bytes` to the allocator.
    void clear_retaining_small(std::size_t retained_bytes = http_retained_string_bytes) noexcept;

private:
    friend struct detail::http_io_buffer_growth_plan;

    void make_room(std::size_t bytes);
    void move_window_to_front() noexcept;
    void reallocate(std::size_t capacity, std::string_view tail = {});
    void release() noexcept;

    char* storage_{nullptr};
    std::size_t capacity_{0};
    std::size_t begin_{0};
    std::size_t end_{0};
};

}  // namespace ruvia
