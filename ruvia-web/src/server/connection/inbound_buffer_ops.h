#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "ruvia/byte_view.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_message.h"
#include "ruvia/inbound_buffer.h"

namespace ruvia::detail {

[[nodiscard]] inline std::size_t inbound_string_heap_bytes(const std::string& value) noexcept {
    static const std::size_t sso_capacity = std::string{}.capacity();
    return value.capacity() > sso_capacity ? value.capacity() : 0;
}

template <typename write_type, typename retire_type>
    requires std::is_nothrow_invocable_v<retire_type&, bool>
inline void grow_inbound_string_retiring(std::string& target, inbound_buffer_reservation& reservation, std::size_t capacity, write_type write, inbound_buffer_reservation* source_reservation, retire_type retire_source) {
    // Reserve the final charge against the existing reservation, factoring in
    // any capacity a same-account source will release once the copy succeeds.
    // Keep the old value and source alive until the replacement fits.
    const auto previous = reservation.bytes();
    const auto growth = capacity > previous ? capacity - previous : 0;
    const auto pre_reclaimed = source_reservation != nullptr && reservation.account() == source_reservation->account() ? (std::min)(growth, source_reservation->bytes()) : 0;
    if (capacity - pre_reclaimed > previous) {
        reservation.resize_to(capacity - pre_reclaimed);
    }
    try {
        std::string replacement;
        replacement.reserve(capacity);
        replacement.append(target);
        write(replacement);
        const auto final_capacity = inbound_string_heap_bytes(replacement);
        const auto final_growth = final_capacity > previous ? final_capacity - previous : 0;
        const auto reclaimed = source_reservation != nullptr && reservation.account() == source_reservation->account() ? (std::min)(final_growth, source_reservation->bytes()) : 0;
        if (final_capacity - reclaimed > reservation.bytes()) {
            reservation.resize_to(final_capacity - reclaimed);
        }
        target.swap(replacement);
        std::string{}.swap(replacement);
        retire_source(reclaimed != 0);
        // The source just released at least the balance that wasn't prepaid.
        reservation.resize_to(final_capacity);
    } catch (...) {
        reservation.shrink_to(previous);
        throw;
    }
}

template <typename write_type>
inline void grow_inbound_string(std::string& target, inbound_buffer_reservation& reservation, std::size_t capacity, write_type write) {
    grow_inbound_string_retiring(target, reservation, capacity, write, nullptr, [](bool) noexcept {});
}

inline void inbound_reserve(std::string& target, inbound_buffer_reservation& reservation, std::size_t capacity) {
    if (capacity > target.capacity()) {
        grow_inbound_string(target, reservation, capacity, [](std::string&) noexcept {});
    }
}

inline void inbound_resize(std::string& target, inbound_buffer_reservation& reservation, std::size_t new_size) {
    if (new_size > target.capacity()) {
        grow_inbound_string(target, reservation, new_size, [new_size](std::string& replacement) {
            replacement.resize(new_size);
        });
    } else {
        target.resize(new_size);
    }
}

template <typename retire_type>
    requires std::is_nothrow_invocable_v<retire_type&, bool>
inline void inbound_append_retiring(std::string& target, inbound_buffer_reservation& reservation, std::string_view bytes, inbound_buffer_reservation& source_reservation, retire_type retire_source) {
    if (bytes.empty()) {
        retire_source(false);
        return;
    }
    if (bytes.size() > target.max_size() - target.size()) {
        throw std::length_error("inbound buffer length overflow");
    }
    const auto needed = target.size() + bytes.size();
    if (needed > target.capacity()) {
        const auto heap = inbound_string_heap_bytes(target);
        const auto doubled = heap > target.max_size() / 2 ? target.max_size() : heap * 2;
        grow_inbound_string_retiring(target, reservation, (std::max)(needed, doubled), [bytes](std::string& replacement) {
            replacement.append(bytes);
        }, &source_reservation, retire_source);
    } else {
        target.append(bytes);
        retire_source(false);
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
        const auto heap = inbound_string_heap_bytes(target);
        const auto doubled = heap > target.max_size() / 2 ? target.max_size() : heap * 2;
        grow_inbound_string(target, reservation, (std::max)(needed, doubled), [bytes](std::string& replacement) {
            replacement.append(bytes);
        });
    } else {
        target.append(bytes);
    }
}

inline void inbound_clear_retaining_small(std::string& target, inbound_buffer_reservation& reservation, std::size_t retained_bytes = http_retained_string_bytes) noexcept {
    http_clear_string_retaining_small(target, retained_bytes);
    reservation.shrink_to(inbound_string_heap_bytes(target));
}

inline void inbound_discard(std::string& target, inbound_buffer_reservation& reservation) noexcept {
    std::string{}.swap(target);
    reservation.clear();
}

inline void inbound_append_bytes(std::vector<std::byte>& target, inbound_buffer_reservation& reservation, byte_view bytes) {
    if (bytes.empty()) {
        return;
    }
    if (bytes.size() > target.max_size() - target.size()) {
        throw std::length_error("inbound buffer length overflow");
    }
    const auto needed = target.size() + bytes.size();
    if (needed <= target.capacity()) {
        target.insert(target.end(), bytes.begin(), bytes.end());
        return;
    }
    const auto previous = reservation.bytes();
    const auto current_capacity = target.capacity();
    const auto doubled = current_capacity > target.max_size() / 2 ? target.max_size() : current_capacity * 2;
    const auto capacity = (std::max)(needed, doubled);
    if (capacity > previous) {
        reservation.resize_to(capacity);
    }
    try {
        std::vector<std::byte> replacement;
        replacement.reserve(capacity);
        replacement.insert(replacement.end(), target.begin(), target.end());
        replacement.insert(replacement.end(), bytes.begin(), bytes.end());
        const auto final_capacity = replacement.capacity();
        if (final_capacity > reservation.bytes()) {
            reservation.resize_to(final_capacity);
        }
        target.swap(replacement);
        std::vector<std::byte>{}.swap(replacement);
        reservation.shrink_to(final_capacity);
    } catch (...) {
        reservation.shrink_to(previous);
        throw;
    }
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
    const auto plan = http_io_buffer_growth_plan::for_prepare(buffer, bytes);
    return with_inbound_io_capacity(reservation, plan.final_capacity_, [&buffer, bytes] {
        return buffer.prepare(bytes);
    });
}

inline void inbound_reserve(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::size_t capacity) {
    const auto plan = http_io_buffer_growth_plan::for_reserve(buffer, capacity);
    if (!plan.reallocating_ && plan.final_capacity_ <= reservation.bytes()) {
        return;
    }
    with_inbound_io_capacity(reservation, plan.final_capacity_, [&buffer, capacity] {
        buffer.reserve(capacity);
    });
}

inline void inbound_append(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::string_view bytes) {
    const auto plan = http_io_buffer_growth_plan::for_append(buffer, bytes);
    with_inbound_io_capacity(reservation, plan.final_capacity_, [&buffer, bytes] {
        buffer.append(bytes);
    });
}

// A same-account source can fund the destination's growth. Its bytes and
// charge stay intact if the append fails. After it succeeds, retire_source
// must release the source storage and its charge if reclaim_source is true.
template <typename retire_type>
    requires std::is_nothrow_invocable_v<retire_type&, bool>
inline void inbound_append_retiring(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::string_view bytes, inbound_buffer_reservation& source_reservation, retire_type retire_source) {
    const auto plan = http_io_buffer_growth_plan::for_append(buffer, bytes);
    const auto previous = reservation.bytes();
    const auto growth = plan.final_capacity_ > previous ? plan.final_capacity_ - previous : 0;
    const auto reclaimed = reservation.account() == source_reservation.account() ? (std::min)(growth, source_reservation.bytes()) : 0;
    with_inbound_io_capacity(reservation, plan.final_capacity_ - reclaimed, [&buffer, bytes] {
        buffer.append(bytes);
    });
    retire_source(reclaimed != 0);
    // The source just released at least the balance that wasn't prepaid.
    reservation.resize_to(plan.final_capacity_);
}

inline void inbound_shrink_to(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::size_t bytes) {
    const auto plan = http_io_buffer_growth_plan::for_shrink_to(buffer, bytes);
    if (plan.final_capacity_ != plan.old_capacity_) {
        buffer.shrink_to(bytes);
    }
    reservation.shrink_to(plan.final_capacity_);
}

}  // namespace ruvia::detail
