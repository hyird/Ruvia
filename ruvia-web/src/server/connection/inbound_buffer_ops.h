#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "ruvia/byte_view.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_message.h"
#include "transport/inbound_buffer.h"

namespace ruvia::detail {

[[nodiscard]] inline std::size_t inbound_string_heap_bytes(const std::string& value) noexcept {
    static const std::size_t sso_capacity = std::string{}.capacity();
    return value.capacity() > sso_capacity ? value.capacity() : 0;
}

template <typename write_type, typename retire_type>
    requires std::is_nothrow_invocable_v<retire_type&, bool>
inline void grow_inbound_string_retiring(std::string& target, auto& reservation, std::size_t capacity, write_type write, bool same_account, retire_type retire_source) {
    // Charge the true peak capacity while both the old string and replacement
    // coexist in memory, then shrink to final_capacity once the old buffer and
    // source storage have been freed.
    const auto previous = reservation.bytes();
    const auto peak = capacity > (std::numeric_limits<std::size_t>::max)() - previous ? (std::numeric_limits<std::size_t>::max)() : previous + capacity;
    if (peak > previous) {
        reservation.resize_to(peak);
    }
    try {
        std::string replacement;
        replacement.reserve(capacity);
        replacement.append(target);
        write(replacement);
        const auto final_capacity = inbound_string_heap_bytes(replacement);
        if (final_capacity > capacity) {
            reservation.resize_to(previous + final_capacity);
        }
        target.swap(replacement);
        std::string{}.swap(replacement);
        retire_source(same_account);
        if (final_capacity < reservation.bytes()) {
            reservation.shrink_to(final_capacity);
        }
    } catch (...) {
        reservation.shrink_to(previous);
        throw;
    }
}

template <typename write_type>
inline void grow_inbound_string(std::string& target, inbound_buffer_reservation& reservation, std::size_t capacity, write_type write) {
    grow_inbound_string_retiring(target, reservation, capacity, write, false, [](bool) noexcept {});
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
inline void append_accounted_string(std::string& target, auto& reservation, std::string_view bytes, bool same_account, retire_type retire_source) {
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
        }, same_account, retire_source);
    } else {
        target.append(bytes);
        retire_source(false);
    }
}

template <typename retire_type>
    requires std::is_nothrow_invocable_v<retire_type&, bool>
inline void inbound_append_retiring(std::string& target, inbound_buffer_reservation& reservation, std::string_view bytes, inbound_buffer_reservation& source_reservation, retire_type retire_source) {
    append_accounted_string(target, reservation, bytes, reservation.account() == source_reservation.account(), retire_source);
}

inline void inbound_append(std::string& target, auto& reservation, std::string_view bytes) {
    append_accounted_string(target, reservation, bytes, false, [](bool) noexcept {});
}

inline void inbound_clear_retaining_small(std::string& target, inbound_buffer_reservation& reservation, std::size_t retained_bytes = http_retained_string_bytes) noexcept {
    http_clear_string_retaining_small(target, retained_bytes);
    reservation.shrink_to(inbound_string_heap_bytes(target));
}

inline void inbound_discard(std::string& target, inbound_buffer_reservation& reservation) noexcept {
    std::string{}.swap(target);
    reservation.clear();
}

void inbound_append_bytes(std::vector<std::byte>& target, inbound_buffer_reservation& reservation, byte_view bytes);

template <typename write_type>
inline decltype(auto) with_inbound_io_capacity(inbound_buffer_reservation& reservation, std::size_t peak_capacity, std::size_t final_capacity, write_type write) {
    const auto previous = reservation.bytes();
    if (reservation.account() == nullptr) {
        return write();
    }
    const auto charged_peak = (std::max)(peak_capacity, final_capacity);
    if (charged_peak > previous) {
        reservation.resize_to(charged_peak);
    }
    try {
        if constexpr (std::is_void_v<std::invoke_result_t<write_type&>>) {
            write();
            if (final_capacity < reservation.bytes()) {
                reservation.shrink_to(final_capacity);
            }
            return;
        } else {
            decltype(auto) result = write();
            if (final_capacity < reservation.bytes()) {
                reservation.shrink_to(final_capacity);
            }
            return result;
        }
    } catch (...) {
        reservation.shrink_to(previous);
        throw;
    }
}

[[nodiscard]] inline std::span<char> inbound_prepare(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::size_t bytes) {
    const auto plan = http_io_buffer_growth_plan::for_prepare(buffer, bytes);
    return with_inbound_io_capacity(reservation, plan.peak_bytes_, plan.final_capacity_, [&buffer, bytes] {
        return buffer.prepare(bytes);
    });
}

inline void inbound_reserve(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::size_t capacity) {
    const auto plan = http_io_buffer_growth_plan::for_reserve(buffer, capacity);
    if (!plan.reallocating_ && plan.final_capacity_ <= reservation.bytes()) {
        return;
    }
    with_inbound_io_capacity(reservation, plan.peak_bytes_, plan.final_capacity_, [&buffer, capacity] {
        buffer.reserve(capacity);
    });
}

inline void inbound_append(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::string_view bytes) {
    const auto plan = http_io_buffer_growth_plan::for_append(buffer, bytes);
    with_inbound_io_capacity(reservation, plan.peak_bytes_, plan.final_capacity_, [&buffer, bytes] {
        buffer.append(bytes);
    });
}

template <typename retire_type>
    requires std::is_nothrow_invocable_v<retire_type&, bool>
inline void inbound_append_retiring(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::string_view bytes, inbound_buffer_reservation& source_reservation, retire_type retire_source) {
    const auto plan = http_io_buffer_growth_plan::for_append(buffer, bytes);
    with_inbound_io_capacity(reservation, plan.peak_bytes_, plan.final_capacity_, [&buffer, bytes] {
        buffer.append(bytes);
    });
    retire_source(reservation.account() == source_reservation.account());
}

inline void inbound_shrink_to(http_io_buffer& buffer, inbound_buffer_reservation& reservation, std::size_t bytes) {
    const auto plan = http_io_buffer_growth_plan::for_shrink_to(buffer, bytes);
    if (plan.final_capacity_ != plan.old_capacity_) {
        buffer.shrink_to(bytes);
    }
    reservation.shrink_to(plan.final_capacity_);
}

}  // namespace ruvia::detail
