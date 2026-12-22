#include "ruvia/http_io_buffer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "fields/http_field_text.h"

namespace ruvia {
namespace {

// Keeps every offset and size representable as a pointer difference.
constexpr std::size_t max_io_buffer_bytes = static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());

}  // namespace

namespace detail {

http_io_buffer_growth_plan http_io_buffer_growth_plan::for_prepare(const http_io_buffer& buffer, std::size_t bytes) {
    const auto old_capacity = buffer.capacity_;
    const auto final_capacity = buffer.capacity_after_write(bytes);
    const bool reallocating = final_capacity > old_capacity;
    return {
        .old_capacity_ = old_capacity,
        .final_capacity_ = final_capacity,
        .peak_bytes_ = reallocating ? old_capacity + final_capacity : final_capacity,
        .reallocating_ = reallocating,
    };
}

http_io_buffer_growth_plan http_io_buffer_growth_plan::for_append(const http_io_buffer& buffer, std::string_view bytes) {
    const auto old_capacity = buffer.capacity_;
    if (bytes.empty() || bytes.size() <= old_capacity - buffer.end_) {
        return {
            .old_capacity_ = old_capacity,
            .final_capacity_ = old_capacity,
            .peak_bytes_ = old_capacity,
            .reallocating_ = false,
        };
    }
    const auto final_capacity = buffer.capacity_after_write(bytes.size());
    // Compaction writes only the relocated window. An alias overlapping that
    // destination forces a same-capacity reallocation snapshot instead.
    const bool reallocating = final_capacity > old_capacity || http_text_overlaps(bytes, std::string_view(buffer.storage_, buffer.size()));
    return {
        .old_capacity_ = old_capacity,
        .final_capacity_ = final_capacity,
        .peak_bytes_ = reallocating ? old_capacity + final_capacity : final_capacity,
        .reallocating_ = reallocating,
    };
}

http_io_buffer_growth_plan http_io_buffer_growth_plan::for_reserve(const http_io_buffer& buffer, std::size_t capacity) {
    if (capacity > max_io_buffer_bytes) {
        throw std::length_error("http_io_buffer size exceeds the addressable range");
    }
    const auto old_capacity = buffer.capacity_;
    const bool reallocating = capacity > old_capacity;
    const auto final_capacity = reallocating ? capacity : old_capacity;
    return {
        .old_capacity_ = old_capacity,
        .final_capacity_ = final_capacity,
        .peak_bytes_ = reallocating ? old_capacity + final_capacity : final_capacity,
        .reallocating_ = reallocating,
    };
}

http_io_buffer_growth_plan http_io_buffer_growth_plan::for_shrink_to(const http_io_buffer& buffer, std::size_t bytes) noexcept {
    const auto old_capacity = buffer.capacity_;
    const auto target = (std::max)(buffer.size(), bytes);
    if (old_capacity <= target) {
        return {
            .old_capacity_ = old_capacity,
            .final_capacity_ = old_capacity,
            .peak_bytes_ = old_capacity,
            .reallocating_ = false,
        };
    }
    const bool allocates_replacement = target != 0;
    return {
        .old_capacity_ = old_capacity,
        .final_capacity_ = target,
        .peak_bytes_ = allocates_replacement ? old_capacity + target : old_capacity,
        .reallocating_ = allocates_replacement,
    };
}

}  // namespace detail

http_io_buffer::http_io_buffer(http_io_buffer&& other) noexcept :
    storage_(std::exchange(other.storage_, nullptr)),
    capacity_(std::exchange(other.capacity_, 0)),
    begin_(std::exchange(other.begin_, 0)),
    end_(std::exchange(other.end_, 0)) {}

http_io_buffer& http_io_buffer::operator=(http_io_buffer&& other) noexcept {
    if (this != &other) {
        http_io_buffer retired(std::move(*this));
        storage_ = std::exchange(other.storage_, nullptr);
        capacity_ = std::exchange(other.capacity_, 0);
        begin_ = std::exchange(other.begin_, 0);
        end_ = std::exchange(other.end_, 0);
    }
    return *this;
}

http_io_buffer::~http_io_buffer() {
    release();
}

std::span<char> http_io_buffer::prepare(std::size_t bytes) & {
    if (capacity_ - end_ < bytes) {
        make_room(bytes);
    }
    return std::span<char>(storage_ + end_, bytes);
}

std::span<char> http_io_buffer::prepare_spare() & noexcept {
    if (end_ == capacity_ && begin_ >= size()) {
        move_window_to_front();
    }
    return std::span<char>(storage_ + end_, capacity_ - end_);
}

void http_io_buffer::commit(std::size_t bytes) {
    if (bytes > capacity_ - end_) {
        throw std::length_error("http_io_buffer commit exceeds the prepared space");
    }
    end_ += bytes;
}

void http_io_buffer::append(std::string_view bytes) {
    if (bytes.empty()) {
        return;
    }
    if (capacity_ - end_ < bytes.size()) {
        const auto plan = detail::http_io_buffer_growth_plan::for_append(*this, bytes);
        if (plan.reallocating_) {
            reallocate(plan.final_capacity_, bytes);
            return;
        }
        move_window_to_front();
    }
    std::memmove(storage_ + end_, bytes.data(), bytes.size());
    end_ += bytes.size();
}

void http_io_buffer::consume(std::size_t bytes) noexcept {
    begin_ += (std::min)(bytes, size());
    if (begin_ == end_) {
        clear();
    }
}

void http_io_buffer::reserve(std::size_t bytes) {
    const auto plan = detail::http_io_buffer_growth_plan::for_reserve(*this, bytes);
    if (plan.reallocating_) {
        reallocate(plan.final_capacity_);
    }
}

void http_io_buffer::shrink_to(std::size_t bytes) {
    const auto plan = detail::http_io_buffer_growth_plan::for_shrink_to(*this, bytes);
    if (plan.final_capacity_ != plan.old_capacity_) {
        reallocate(plan.final_capacity_);
    }
}

void http_io_buffer::clear_retaining_small(std::size_t retained_bytes) noexcept {
    clear();
    if (capacity_ > retained_bytes) {
        release();
    }
}

std::size_t http_io_buffer::capacity_after_write(std::size_t bytes) const {
    if (bytes <= capacity_ - end_) {
        return capacity_;
    }
    if (bytes > max_io_buffer_bytes - size()) {
        throw std::length_error("http_io_buffer size exceeds the addressable range");
    }
    // Charge compaction to the consumed prefix: moving the live bytes must
    // recover at least as many bytes. Otherwise grow once for future writes.
    if (capacity_ - size() >= bytes && begin_ >= size()) {
        return capacity_;
    }
    const auto doubled = capacity_ > max_io_buffer_bytes / 2 ? max_io_buffer_bytes : capacity_ * 2;
    return (std::max)(size() + bytes, doubled);
}

void http_io_buffer::make_room(std::size_t bytes) {
    const auto plan = detail::http_io_buffer_growth_plan::for_prepare(*this, bytes);
    if (plan.reallocating_) {
        reallocate(plan.final_capacity_);
        return;
    }
    move_window_to_front();
}

void http_io_buffer::move_window_to_front() noexcept {
    if (begin_ == 0) {
        return;
    }
    const auto live = size();
    std::memmove(storage_, storage_ + begin_, live);
    begin_ = 0;
    end_ = live;
}

void http_io_buffer::reallocate(std::size_t capacity, std::string_view tail) {
    const auto live = size();
    char* storage = capacity == 0 ? nullptr : std::allocator<char>{}.allocate(capacity);
    if (live != 0) {
        std::memcpy(storage, storage_ + begin_, live);
    }
    if (!tail.empty()) {
        std::memcpy(storage + live, tail.data(), tail.size());
    }
    // Publish the complete window before old storage can reenter its owner.
    http_io_buffer retired(std::move(*this));
    storage_ = storage;
    capacity_ = capacity;
    begin_ = 0;
    end_ = live + tail.size();
}

void http_io_buffer::release() noexcept {
    auto* const storage = std::exchange(storage_, nullptr);
    const auto capacity = std::exchange(capacity_, 0);
    begin_ = 0;
    end_ = 0;
    if (storage != nullptr) {
        std::allocator<char>{}.deallocate(storage, capacity);
    }
}

}  // namespace ruvia
