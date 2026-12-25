#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace ruvia::detail {

// Worker-affine O(1) generation-indexed cancellation/lookup directory.
// Tickets pack a 32-bit nonzero generation in the upper half and a 32-bit slot
// index in the lower half. Uncontended/uncanceled paths pay zero heap
// allocations until the first entry is registered.
template <typename pointer_type>
    requires std::is_pointer_v<pointer_type>
class indexed_waiter_directory final {
public:
    indexed_waiter_directory() noexcept = default;
    indexed_waiter_directory(const indexed_waiter_directory&) = delete;
    indexed_waiter_directory& operator=(const indexed_waiter_directory&) = delete;
    indexed_waiter_directory(indexed_waiter_directory&&) noexcept = default;
    indexed_waiter_directory& operator=(indexed_waiter_directory&&) noexcept = default;
    ~indexed_waiter_directory() = default;

    [[nodiscard]] std::uint64_t insert(pointer_type entry) {
        if (entry == nullptr) {
            throw std::logic_error("cannot register a null entry in indexed_waiter_directory");
        }
        std::uint32_t slot_index = no_slot;
        if (free_head_ != no_slot) {
            slot_index = free_head_;
            free_head_ = slots_[slot_index].next_free_;
            slots_[slot_index].next_free_ = no_slot;
            slots_[slot_index].entry_ = entry;
        } else {
            if (slots_.size() >= max_slots) {
                throw std::length_error("indexed_waiter_directory capacity exceeded");
            }
            if (slots_.size() == slots_.capacity()) {
                const std::size_t next_cap = slots_.capacity() == 0
                    ? std::size_t{16}
                    : (std::min)(max_slots, slots_.capacity() * 2);
                slots_.reserve(next_cap);
            }
            slot_index = static_cast<std::uint32_t>(slots_.size());
            slots_.push_back(slot_record{
                .entry_ = entry,
                .generation_ = initial_generation_floor_,
                .next_free_ = no_slot,
            });
        }
        ++active_count_;
        return encode_ticket(slot_index, slots_[slot_index].generation_);
    }

    [[nodiscard]] pointer_type find(std::uint64_t ticket) const noexcept {
        if (ticket == 0) {
            return nullptr;
        }
        const auto slot_index = decode_index(ticket);
        const auto generation = decode_generation(ticket);
        if (generation == 0 || slot_index >= slots_.size()) {
            return nullptr;
        }
        const auto& slot = slots_[slot_index];
        return slot.generation_ == generation ? slot.entry_ : nullptr;
    }

    pointer_type erase(std::uint64_t ticket) noexcept {
        if (ticket == 0) {
            return nullptr;
        }
        const auto slot_index = decode_index(ticket);
        const auto generation = decode_generation(ticket);
        if (generation == 0 || slot_index >= slots_.size()) {
            return nullptr;
        }
        auto& slot = slots_[slot_index];
        if (slot.generation_ != generation || slot.entry_ == nullptr) {
            return nullptr;
        }
        const pointer_type removed = std::exchange(slot.entry_, nullptr);
        slot.generation_ = advance_generation(slot.generation_);
        slot.next_free_ = free_head_;
        free_head_ = slot_index;
        --active_count_;
        if (active_count_ == 0 && !generation_wrapped_ && slots_.capacity() > max_idle_retained_slots) {
            std::vector<slot_record>().swap(slots_);
            free_head_ = no_slot;
        }
        return removed;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return active_count_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return active_count_ == 0;
    }

private:
    static constexpr std::uint32_t no_slot = (std::numeric_limits<std::uint32_t>::max)();
    static constexpr std::size_t max_slots = static_cast<std::size_t>(no_slot);
    static constexpr std::size_t max_idle_retained_slots = 64;

    struct slot_record final {
        pointer_type entry_{nullptr};
        std::uint32_t generation_{1};
        std::uint32_t next_free_{no_slot};
    };

    [[nodiscard]] static constexpr std::uint64_t encode_ticket(std::uint32_t index, std::uint32_t generation) noexcept {
        return (static_cast<std::uint64_t>(generation) << 32U) | static_cast<std::uint64_t>(index);
    }

    [[nodiscard]] static constexpr std::uint32_t decode_index(std::uint64_t ticket) noexcept {
        return static_cast<std::uint32_t>(ticket & 0xFFFFFFFFULL);
    }

    [[nodiscard]] static constexpr std::uint32_t decode_generation(std::uint64_t ticket) noexcept {
        return static_cast<std::uint32_t>(ticket >> 32U);
    }

    [[nodiscard]] std::uint32_t advance_generation(std::uint32_t current) noexcept {
        std::uint32_t next = current + 1U;
        if (next == 0) {
            next = 1U;
            generation_wrapped_ = true;
        }
        if (!generation_wrapped_ && next > initial_generation_floor_) {
            initial_generation_floor_ = next;
        }
        return next;
    }

    std::vector<slot_record> slots_;
    std::size_t active_count_{0};
    std::uint32_t free_head_{no_slot};
    std::uint32_t initial_generation_floor_{1};
    bool generation_wrapped_{false};
};

}  // namespace ruvia::detail
