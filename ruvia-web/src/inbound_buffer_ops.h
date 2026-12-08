#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

#include "ruvia/http_io_buffer.h"
#include "ruvia/http_message.h"
#include "ruvia/inbound_buffer.h"

namespace ruvia::detail {

[[nodiscard]] inline std::size_t inbound_string_heap_bytes(const std::string& value) noexcept {
    static const std::size_t sso_capacity = std::string{}.capacity();
    return value.capacity() > sso_capacity ? value.capacity() : 0;
}

inline void inbound_reserve(std::string& target, inbound_buffer_reservation& reservation, std::size_t capacity) {
    if (capacity <= target.capacity()) {
        return;
    }
    static const std::size_t sso_capacity = std::string{}.capacity();
    if (capacity > sso_capacity) {
        reservation.resize_to(capacity);
    }
    try {
        target.reserve(capacity);
    } catch (...) {
        reservation.shrink_to(inbound_string_heap_bytes(target));
        throw;
    }
    reservation.resize_to(inbound_string_heap_bytes(target));
}

inline void inbound_resize(std::string& target, inbound_buffer_reservation& reservation, std::size_t new_size) {
    if (new_size > target.capacity()) {
        static const std::size_t sso_capacity = std::string{}.capacity();
        if (new_size > sso_capacity) {
            reservation.resize_to(new_size);
        }
        try {
            target.resize(new_size);
        } catch (...) {
            reservation.shrink_to(inbound_string_heap_bytes(target));
            throw;
        }
        reservation.resize_to(inbound_string_heap_bytes(target));
    } else {
        target.resize(new_size);
        reservation.shrink_to(inbound_string_heap_bytes(target));
    }
}

inline void inbound_append(std::string& target, inbound_buffer_reservation& reservation, std::string_view bytes) {
    if (bytes.empty()) {
        return;
    }
    if (bytes.size() > target.max_size() - target.size()) {
        throw std::length_error("inbound buffer length overflow");
    }
    const auto needed = target.size() + bytes.size();
    if (needed > target.capacity()) {
        const auto doubled = target.capacity() > target.max_size() / 2 ? target.max_size() : target.capacity() * 2;
        inbound_reserve(target, reservation, (std::max)(needed, doubled));
    }
    target.append(bytes.data(), bytes.size());
    reservation.resize_to(inbound_string_heap_bytes(target));
}

inline void inbound_clear_retaining_small(std::string& target, inbound_buffer_reservation& reservation, std::size_t retained_bytes = http_retained_string_bytes) noexcept {
    http_clear_string_retaining_small(target, retained_bytes);
    reservation.shrink_to(inbound_string_heap_bytes(target));
}

inline void inbound_discard(std::string& target, inbound_buffer_reservation& reservation) noexcept {
    std::string{}.swap(target);
    reservation.clear();
}

template <typename write_type>
inline decltype(auto) with_inbound_io_capacity(inbound_buffer_reservation& reservation, std::size_t capacity, write_type write) {
    const auto previous = reservation.bytes();
    if (capacity <= previous || reservation.account() == nullptr) {
        return write();
    }
    reservation.resize_to(capacity);
    try {
        return write();
    } catch (...) {
        reservation.shrink_to(previous);
        throw;
    }
}

[[nodiscard]] inline std::span<char> inbound_prepare(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::size_t bytes) {
    return with_inbound_io_capacity(reservation, buffer.capacity_after_write(bytes), [&buffer, bytes] {
        return buffer.prepare(bytes);
    });
}

inline void inbound_reserve(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::size_t capacity) {
    if (capacity <= buffer.capacity()) {
        return;
    }
    with_inbound_io_capacity(reservation, capacity, [&buffer, capacity] {
        buffer.reserve(capacity);
    });
}

inline void inbound_append(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::string_view bytes) {
    with_inbound_io_capacity(reservation, buffer.capacity_after_write(bytes.size()), [&buffer, bytes] {
        buffer.append(bytes);
    });
}

// A same-account source can fund the destination's growth. Its bytes and
// charge stay intact if the append fails. After it succeeds, retire_source
// must release the source storage and its charge if reclaim_source is true.
template <typename retire_type>
    requires std::is_nothrow_invocable_v<retire_type&, bool>
inline void inbound_append_retiring(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::string_view bytes, inbound_buffer_reservation& source_reservation, retire_type retire_source) {
    const auto capacity = buffer.capacity();
    const auto next_capacity = buffer.capacity_after_write(bytes.size());
    const auto reclaimed = reservation.account() == source_reservation.account() ? (std::min)(next_capacity - capacity, source_reservation.bytes()) : 0;
    with_inbound_io_capacity(reservation, next_capacity - reclaimed, [&buffer, bytes] {
        buffer.append(bytes);
    });
    retire_source(reclaimed != 0);
    // The source just released at least the balance that wasn't prepaid.
    reservation.resize_to(next_capacity);
}

inline void inbound_shrink_to(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::size_t bytes) {
    buffer.shrink_to(bytes);
    reservation.shrink_to(buffer.capacity());
}

}  // namespace ruvia::detail
