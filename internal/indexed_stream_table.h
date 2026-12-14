#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#if !defined(RUVIA_LIFETIMEBOUND)
#if defined(__clang__)
#define RUVIA_LIFETIMEBOUND [[clang::lifetimebound]]
#elif defined(_MSC_VER) && _MSC_VER >= 1929
#define RUVIA_LIFETIMEBOUND [[msvc::lifetimebound]]
#else
#define RUVIA_LIFETIMEBOUND
#endif
#endif

namespace ruvia::detail {

// Address-stable stream table shared by Sans-I/O protocol engines and Web
// multiplexed sessions. Up to 8 concurrent streams live inline with zero heap
// allocation; overflow entries live in individual unique_ptr allocations
// indexed by an open-addressed hash table so stream pointers and borrowed
// views/signals remain stable across insertions, erasures, and reentrant
// traversal mutations. Supports any integral stream ID, including 0 (QUIC/H3).
template <std::integral stream_id_type, typename value_type>
class indexed_stream_table final {
public:
    indexed_stream_table() noexcept = default;
    indexed_stream_table(const indexed_stream_table&) = delete;
    indexed_stream_table& operator=(const indexed_stream_table&) = delete;
    indexed_stream_table(indexed_stream_table&&) noexcept = default;
    indexed_stream_table& operator=(indexed_stream_table&&) noexcept = default;
    ~indexed_stream_table() = default;

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0;
    }

    [[nodiscard]] bool contains(stream_id_type stream_id) const noexcept {
        return find(stream_id) != nullptr;
    }

    [[nodiscard]] value_type* find(stream_id_type stream_id) & noexcept RUVIA_LIFETIMEBOUND {
        if (const auto idx = find_inline_index(stream_id); idx != inline_capacity) {
            return &*inline_values_[idx];
        }
        if (const auto idx = find_overflow_index(stream_id); idx != no_overflow_index) {
            return overflow_values_[idx].get();
        }
        return nullptr;
    }
    value_type* find(stream_id_type) && = delete;

    [[nodiscard]] const value_type* find(stream_id_type stream_id) const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto idx = find_inline_index(stream_id); idx != inline_capacity) {
            return &*inline_values_[idx];
        }
        if (const auto idx = find_overflow_index(stream_id); idx != no_overflow_index) {
            return overflow_values_[idx].get();
        }
        return nullptr;
    }
    const value_type* find(stream_id_type) const&& = delete;

    template <typename... args_type>
    [[nodiscard]] std::pair<value_type*, bool> try_emplace(stream_id_type stream_id, args_type&&... args) & RUVIA_LIFETIMEBOUND {
        if (auto* existing = find(stream_id); existing != nullptr) {
            return {existing, false};
        }
        if (inline_active_mask_ != full_inline_mask) {
            const auto slot_index = static_cast<std::size_t>(std::countr_one(inline_active_mask_));
            inline_values_[slot_index].emplace(std::forward<args_type>(args)...);
            inline_ids_[slot_index] = stream_id;
            inline_active_mask_ |= static_cast<std::uint8_t>(1U << slot_index);
            ++size_;
            return {&*inline_values_[slot_index], true};
        }
        auto allocated = std::make_unique<value_type>(std::forward<args_type>(args)...);
        ensure_overflow_append_capacity();
        auto* const raw = allocated.get();
        const std::size_t new_index = overflow_values_.size();
        overflow_ids_.push_back(stream_id);
        overflow_values_.push_back(std::move(allocated));
        ++size_;
        ++live_overflow_;
        insert_overflow_hash(stream_id, new_index);
        return {raw, true};
    }
    template <typename... args_type>
    std::pair<value_type*, bool> try_emplace(stream_id_type, args_type&&...) && = delete;

    bool erase(stream_id_type stream_id) noexcept {
        return erase_with(stream_id, [](const value_type&) noexcept {});
    }

    template <typename before_destroy_type>
    bool erase_with(stream_id_type stream_id, before_destroy_type&& before_destroy) noexcept {
        if (const auto idx = find_inline_index(stream_id); idx != inline_capacity) {
            before_destroy(*inline_values_[idx]);
            inline_active_mask_ &= static_cast<std::uint8_t>(~(1U << idx));
            inline_ids_[idx] = stream_id_type{};
            inline_values_[idx].reset();
            --size_;
            return true;
        }
        const auto idx = find_overflow_index(stream_id);
        if (idx == no_overflow_index) {
            return false;
        }
        before_destroy(*overflow_values_[idx]);
        erase_overflow_at(idx);
        --size_;
        --live_overflow_;
        return true;
    }

    void clear() noexcept {
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto idx = static_cast<std::size_t>(std::countr_zero(mask));
            inline_ids_[idx] = stream_id_type{};
            inline_values_[idx].reset();
        }
        inline_active_mask_ = 0;
        size_ = 0;
        live_overflow_ = 0;
        overflow_tombstones_ = 0;
        if (iteration_depth_ == 0) {
            overflow_values_.clear();
            overflow_ids_.clear();
            overflow_hash_.clear();
            pending_compaction_ = false;
        } else {
            for (auto& ptr : overflow_values_) {
                ptr.reset();
            }
            overflow_hash_.clear();
            pending_compaction_ = true;
        }
    }

    // Reentrant-safe traversal: callbacks may erase the current stream, erase
    // arbitrary other streams, or insert new streams without invalidating the
    // walk or visiting a newly inserted overflow entry out of turn.
    template <typename callback_type>
    void for_each(callback_type&& callback) {
        iteration_guard guard(*this);
        const std::uint8_t snapshot_mask = inline_active_mask_;
        for (auto mask = snapshot_mask; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto idx = static_cast<std::size_t>(std::countr_zero(mask));
            const auto bit = static_cast<std::uint8_t>(1U << idx);
            if ((inline_active_mask_ & bit) != 0 && inline_values_[idx].has_value()) {
                invoke_visitor(callback, inline_ids_[idx], *inline_values_[idx]);
            }
        }
        const std::size_t overflow_end = overflow_values_.size();
        for (std::size_t i = 0; i < overflow_end; ++i) {
            if (overflow_values_[i] != nullptr) {
                const stream_id_type id = overflow_ids_[i];
                invoke_visitor(callback, id, *overflow_values_[i]);
            }
        }
    }

    template <typename callback_type>
    void for_each(callback_type&& callback) const {
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto idx = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_values_[idx].has_value()) {
                invoke_visitor(callback, inline_ids_[idx], *inline_values_[idx]);
            }
        }
        for (std::size_t i = 0; i < overflow_values_.size(); ++i) {
            if (overflow_values_[i] != nullptr) {
                invoke_visitor(callback, overflow_ids_[i], *overflow_values_[i]);
            }
        }
    }

private:
    static constexpr std::size_t inline_capacity = 8;
    static constexpr std::uint8_t full_inline_mask = 0xFFU;
    static constexpr std::size_t no_overflow_index = (std::numeric_limits<std::size_t>::max)();
    static constexpr std::uint32_t hash_tombstone = (std::numeric_limits<std::uint32_t>::max)();
    static constexpr std::size_t overflow_hash_threshold = 8;

    class iteration_guard final {
    public:
        explicit iteration_guard(indexed_stream_table& owner) noexcept :
            owner_(owner) {
            ++owner_.iteration_depth_;
        }
        iteration_guard(const iteration_guard&) = delete;
        iteration_guard& operator=(const iteration_guard&) = delete;
        ~iteration_guard() {
            --owner_.iteration_depth_;
            if (owner_.iteration_depth_ == 0 && owner_.pending_compaction_) {
                owner_.compact_overflow();
            }
        }

    private:
        indexed_stream_table& owner_;
    };

    template <typename callback_type, typename ref_type>
    static void invoke_visitor(callback_type& callback, stream_id_type id, ref_type& value) {
        if constexpr (std::is_invocable_v<callback_type&, stream_id_type, ref_type&>) {
            callback(id, value);
        } else {
            callback(value);
        }
    }

    [[nodiscard]] static constexpr std::size_t hash_stream_id(stream_id_type stream_id) noexcept {
        std::uint64_t x = static_cast<std::uint64_t>(static_cast<std::make_unsigned_t<stream_id_type>>(stream_id));
        x ^= x >> 33U;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33U;
        x *= 0xc4ceb9fe1a85ec53ULL;
        x ^= x >> 33U;
        return static_cast<std::size_t>(x);
    }

    [[nodiscard]] std::size_t find_inline_index(stream_id_type stream_id) const noexcept {
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto idx = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_ids_[idx] == stream_id) {
                return idx;
            }
        }
        return inline_capacity;
    }

    [[nodiscard]] std::size_t find_overflow_index(stream_id_type stream_id) const noexcept {
        if (live_overflow_ == 0) {
            return no_overflow_index;
        }
        if (!overflow_hash_.empty()) {
            const std::size_t mask = overflow_hash_.size() - 1;
            for (std::size_t probe = hash_stream_id(stream_id) & mask;; probe = (probe + 1) & mask) {
                const std::uint32_t slot = overflow_hash_[probe];
                if (slot == 0) {
                    return no_overflow_index;
                }
                if (slot != hash_tombstone) {
                    const std::size_t index = static_cast<std::size_t>(slot - 1U);
                    if (overflow_values_[index] != nullptr && overflow_ids_[index] == stream_id) {
                        return index;
                    }
                }
            }
        }
        const std::size_t count = overflow_values_.size();
        for (std::size_t i = 0; i < count; ++i) {
            if (overflow_values_[i] != nullptr && overflow_ids_[i] == stream_id) {
                return i;
            }
        }
        return no_overflow_index;
    }

    void ensure_overflow_append_capacity() {
        const std::size_t needed = overflow_values_.size() + 1;
        if (needed >= static_cast<std::size_t>(hash_tombstone)) {
            throw std::bad_alloc();
        }
        if (overflow_ids_.capacity() < needed) {
            overflow_ids_.reserve((std::max)(std::size_t{8}, overflow_ids_.capacity() * 2));
        }
        if (overflow_values_.capacity() < needed) {
            overflow_values_.reserve((std::max)(std::size_t{8}, overflow_values_.capacity() * 2));
        }
    }

    void rebuild_overflow_hash() noexcept {
        if (live_overflow_ < overflow_hash_threshold) {
            overflow_hash_.clear();
            overflow_tombstones_ = 0;
            return;
        }
        const std::size_t desired = std::bit_ceil((std::max)(std::size_t{16}, live_overflow_ * 2));
        try {
            overflow_hash_.assign(desired, 0);
        } catch (const std::bad_alloc&) {
            overflow_hash_.clear();
            overflow_tombstones_ = 0;
            return;
        }
        overflow_tombstones_ = 0;
        const std::size_t mask = desired - 1;
        const std::size_t count = overflow_values_.size();
        for (std::size_t i = 0; i < count; ++i) {
            if (overflow_values_[i] == nullptr) {
                continue;
            }
            for (std::size_t probe = hash_stream_id(overflow_ids_[i]) & mask;; probe = (probe + 1) & mask) {
                if (overflow_hash_[probe] == 0) {
                    overflow_hash_[probe] = static_cast<std::uint32_t>(i + 1U);
                    break;
                }
            }
        }
    }

    void insert_overflow_hash(stream_id_type stream_id, std::size_t index) noexcept {
        if (overflow_hash_.empty()) {
            if (live_overflow_ >= overflow_hash_threshold) {
                rebuild_overflow_hash();
            }
            return;
        }
        if ((live_overflow_ + overflow_tombstones_) * 2 >= overflow_hash_.size()) {
            rebuild_overflow_hash();
            return;
        }
        const std::size_t mask = overflow_hash_.size() - 1;
        std::size_t first_tombstone = no_overflow_index;
        for (std::size_t probe = hash_stream_id(stream_id) & mask;; probe = (probe + 1) & mask) {
            const std::uint32_t slot = overflow_hash_[probe];
            if (slot == hash_tombstone) {
                if (first_tombstone == no_overflow_index) {
                    first_tombstone = probe;
                }
                continue;
            }
            if (slot == 0) {
                if (first_tombstone != no_overflow_index) {
                    overflow_hash_[first_tombstone] = static_cast<std::uint32_t>(index + 1U);
                    --overflow_tombstones_;
                } else {
                    overflow_hash_[probe] = static_cast<std::uint32_t>(index + 1U);
                }
                return;
            }
        }
    }

    void mark_hash_tombstone(stream_id_type stream_id, std::size_t index) noexcept {
        if (overflow_hash_.empty()) {
            return;
        }
        const std::size_t mask = overflow_hash_.size() - 1;
        const std::uint32_t expected = static_cast<std::uint32_t>(index + 1U);
        for (std::size_t probe = hash_stream_id(stream_id) & mask;; probe = (probe + 1) & mask) {
            const std::uint32_t slot = overflow_hash_[probe];
            if (slot == 0) {
                return;
            }
            if (slot == expected) {
                overflow_hash_[probe] = hash_tombstone;
                ++overflow_tombstones_;
                return;
            }
        }
    }

    void update_hash_slot(stream_id_type stream_id, std::size_t old_index, std::size_t new_index) noexcept {
        if (overflow_hash_.empty()) {
            return;
        }
        const std::size_t mask = overflow_hash_.size() - 1;
        const std::uint32_t expected = static_cast<std::uint32_t>(old_index + 1U);
        for (std::size_t probe = hash_stream_id(stream_id) & mask;; probe = (probe + 1) & mask) {
            const std::uint32_t slot = overflow_hash_[probe];
            if (slot == 0) {
                return;
            }
            if (slot == expected) {
                overflow_hash_[probe] = static_cast<std::uint32_t>(new_index + 1U);
                return;
            }
        }
    }

    void erase_overflow_at(std::size_t index) noexcept {
        const stream_id_type removed_id = overflow_ids_[index];
        overflow_values_[index].reset();
        mark_hash_tombstone(removed_id, index);
        if (iteration_depth_ != 0) {
            pending_compaction_ = true;
            return;
        }
        const std::size_t last = overflow_values_.size() - 1;
        if (index != last) {
            const stream_id_type moved_id = overflow_ids_[last];
            overflow_ids_[index] = moved_id;
            overflow_values_[index] = std::move(overflow_values_[last]);
            update_hash_slot(moved_id, last, index);
        }
        overflow_ids_.pop_back();
        overflow_values_.pop_back();
        if (overflow_values_.empty()) {
            overflow_hash_.clear();
            overflow_tombstones_ = 0;
        } else if (!overflow_hash_.empty() && overflow_tombstones_ * 4 >= overflow_hash_.size()) {
            rebuild_overflow_hash();
        }
    }

    void compact_overflow() noexcept {
        pending_compaction_ = false;
        std::size_t write = 0;
        const std::size_t count = overflow_values_.size();
        for (std::size_t read = 0; read < count; ++read) {
            if (overflow_values_[read] == nullptr) {
                continue;
            }
            if (write != read) {
                overflow_ids_[write] = overflow_ids_[read];
                overflow_values_[write] = std::move(overflow_values_[read]);
            }
            ++write;
        }
        overflow_ids_.resize(write);
        overflow_values_.resize(write);
        rebuild_overflow_hash();
    }

    std::array<stream_id_type, inline_capacity> inline_ids_{};
    std::uint8_t inline_active_mask_{0};
    std::array<std::optional<value_type>, inline_capacity> inline_values_{};
    std::vector<stream_id_type> overflow_ids_;
    std::vector<std::unique_ptr<value_type>> overflow_values_;
    std::vector<std::uint32_t> overflow_hash_;
    std::size_t size_{0};
    std::size_t live_overflow_{0};
    std::size_t overflow_tombstones_{0};
    std::size_t iteration_depth_{0};
    bool pending_compaction_{false};
};

}  // namespace ruvia::detail
