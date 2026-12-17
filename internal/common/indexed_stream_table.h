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

#ifndef RUVIA_LIFETIMEBOUND
#if defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::lifetimebound)
#define RUVIA_LIFETIMEBOUND [[clang::lifetimebound]]
#elif __has_cpp_attribute(msvc::lifetimebound)
#define RUVIA_LIFETIMEBOUND [[msvc::lifetimebound]]
#elif __has_cpp_attribute(gnu::lifetimebound)
#define RUVIA_LIFETIMEBOUND [[gnu::lifetimebound]]
#else
#define RUVIA_LIFETIMEBOUND
#endif
#else
#define RUVIA_LIFETIMEBOUND
#endif
#endif

namespace ruvia::detail {

// T owns a stream, T& registers an existing stream until its owner erases it.
// Only the stream address escapes, never the slot holding it. The first eight
// slots need no allocation; on overflow one index covers both sets of slots.
template <std::integral stream_id_type, typename mapped_type>
class indexed_stream_table final {
    using value_type = std::remove_reference_t<mapped_type>;
    static constexpr bool borrowed = std::is_lvalue_reference_v<mapped_type>;
    using inline_value = std::conditional_t<borrowed, value_type*, std::optional<value_type>>;
    struct overflow_entry final {
        stream_id_type id_;
        std::conditional_t<borrowed, value_type*, std::unique_ptr<value_type>> value_;
    };

    static constexpr std::size_t inline_capacity = 8;
    static constexpr std::size_t max_idle_overflow = 64;
    static constexpr std::uint32_t vacant = (std::numeric_limits<std::uint32_t>::max)();

    struct position final {
        std::uint32_t slot_{vacant};
        std::size_t bucket_{0};
    };

public:
    indexed_stream_table() noexcept = default;
    indexed_stream_table(const indexed_stream_table&) = delete;
    indexed_stream_table& operator=(const indexed_stream_table&) = delete;
    indexed_stream_table(indexed_stream_table&&) = delete;
    indexed_stream_table& operator=(indexed_stream_table&&) = delete;
    ~indexed_stream_table() = default;

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0;
    }

    [[nodiscard]] bool contains(stream_id_type id) const noexcept {
        return locate(id).slot_ != vacant;
    }

    [[nodiscard]] value_type* find(stream_id_type id) & noexcept RUVIA_LIFETIMEBOUND {
        const auto slot = locate(id).slot_;
        return slot == vacant ? nullptr : address(*this, slot);
    }
    value_type* find(stream_id_type) && = delete;

    [[nodiscard]] const value_type* find(stream_id_type id) const& noexcept RUVIA_LIFETIMEBOUND {
        const auto slot = locate(id).slot_;
        return slot == vacant ? nullptr : address(*this, slot);
    }
    const value_type* find(stream_id_type) const&& = delete;

    template <typename... args_type>
        requires std::constructible_from<mapped_type, args_type...>
    [[nodiscard]] std::pair<value_type*, bool> try_emplace(stream_id_type id, args_type&&... args) & RUVIA_LIFETIMEBOUND {
        auto found = locate(id);
        if (found.slot_ != vacant) {
            return {address(*this, found.slot_), false};
        }
        const auto slot = static_cast<std::size_t>(std::countr_one(static_cast<std::uint8_t>(active_ | retired_)));
        const bool spill = slot == inline_capacity;
        if (spill) {
            if (overflow_.size() >= vacant - inline_capacity) {
                throw std::bad_alloc();
            }
            if (overflow_.size() == overflow_.capacity()) {
                overflow_.reserve((std::max)(std::size_t{2}, overflow_.size() * 2));
            }
        }
        if ((spill || !buckets_.empty()) && size_ >= buckets_.size() / 2) {
            if (buckets_.size() > buckets_.max_size() / 2) {
                throw std::bad_alloc();
            }
            const auto old_size = buckets_.size();
            buckets_.resize((std::max)(inline_capacity * 4, old_size * 2), vacant);
            rebuild_index(old_size);
            found.bucket_ = locate(id).bucket_;
        }

        // Allocate and construct before publishing the slot. Growth never
        // moves an object already borrowed by a driver or a codec callback.
        const auto index = spill ? inline_capacity + overflow_.size() : slot;
        if (spill) {
            if constexpr (borrowed) {
                overflow_.push_back({id, std::addressof(std::forward<args_type>(args)...)});
            } else {
                overflow_.push_back({id, std::make_unique<value_type>(std::forward<args_type>(args)...)});
            }
        } else {
            if constexpr (borrowed) {
                inline_values_[slot] = std::addressof(std::forward<args_type>(args)...);
            } else {
                inline_values_[slot].emplace(std::forward<args_type>(args)...);
            }
            inline_ids_[slot] = id;
            active_ |= static_cast<std::uint8_t>(1U << slot);
        }
        if (!buckets_.empty()) {
            buckets_[found.bucket_] = static_cast<std::uint32_t>(index);
        }
        ++size_;
        return {address(*this, index), true};
    }

    bool erase(stream_id_type id) noexcept {
        return erase_with(id, [](const value_type&) noexcept {});
    }

    template <typename before_destroy_type>
    bool erase_with(stream_id_type id, before_destroy_type&& before_destroy) noexcept {
        const auto [slot, bucket] = locate(id);
        if (slot == vacant) {
            return false;
        }
        before_destroy(*address(*this, slot));
        if (!buckets_.empty()) {
            erase_bucket(bucket);
        }
        --size_;
        if (slot < inline_capacity) {
            const auto bit = static_cast<std::uint8_t>(1U << slot);
            active_ ^= bit;
            if (iteration_depth_ != 0) {
                retired_ |= bit;
            }
            if constexpr (borrowed) {
                inline_values_[slot] = nullptr;
            } else {
                inline_values_[slot].reset();
            }
        } else if (iteration_depth_ != 0) {
            overflow_[slot - inline_capacity].value_ = nullptr;
            pending_compaction_ = true;
        } else {
            const auto index = slot - inline_capacity;
            if (index != overflow_.size() - 1) {
                auto& last = overflow_.back();
                buckets_[locate(last.id_).bucket_] = slot;
                overflow_[index] = std::move(last);
            }
            overflow_.pop_back();
        }
        if (!buckets_.empty() && overflow_.empty()) {
            release_index();
        }
        return true;
    }

    // A callback may erase this or another stream, insert, or nest a walk.
    // Keep indices stable and exclude new arrivals until this walk returns.
    template <typename callback_type>
    void for_each(callback_type&& callback) {
        iteration_guard guard(*this);
        const auto end = overflow_.size();
        for (auto mask = active_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto slot = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_values_[slot]) {
                invoke_visitor(callback, inline_ids_[slot], *inline_values_[slot]);
            }
        }
        for (std::size_t index = 0; index < end; ++index) {
            auto& entry = overflow_[index];
            if (entry.value_) {
                invoke_visitor(callback, entry.id_, *entry.value_);
            }
        }
    }

private:
    template <typename table_type>
    [[nodiscard]] static auto* address(table_type& table, std::size_t slot) noexcept {
        return slot < inline_capacity ? std::addressof(*table.inline_values_[slot]) : std::addressof(*table.overflow_[slot - inline_capacity].value_);
    }

    template <typename callback_type>
    static void invoke_visitor(callback_type& callback, stream_id_type id, value_type& value) {
        if constexpr (std::is_invocable_v<callback_type&, stream_id_type, value_type&>) {
            callback(id, value);
        } else {
            callback(value);
        }
    }

    class iteration_guard final {
    public:
        explicit iteration_guard(indexed_stream_table& owner) noexcept :
            owner_(owner) {
            ++owner_.iteration_depth_;
        }
        iteration_guard(const iteration_guard&) = delete;
        iteration_guard& operator=(const iteration_guard&) = delete;
        ~iteration_guard() {
            if (--owner_.iteration_depth_ != 0) {
                return;
            }
            owner_.retired_ = 0;
            if (std::exchange(owner_.pending_compaction_, false)) {
                std::erase_if(owner_.overflow_, [](const overflow_entry& entry) noexcept {
                    return !entry.value_;
                });
                if (owner_.overflow_.empty()) {
                    owner_.release_index();
                } else {
                    owner_.rebuild_index(owner_.buckets_.size());
                }
            }
        }

    private:
        indexed_stream_table& owner_;
    };

    [[nodiscard]] static constexpr std::size_t hash_stream_id(stream_id_type id) noexcept {
        std::uint64_t x = static_cast<std::uint64_t>(static_cast<std::make_unsigned_t<stream_id_type>>(id));
        x ^= x >> 33U;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33U;
        x *= 0xc4ceb9fe1a85ec53ULL;
        x ^= x >> 33U;
        return static_cast<std::size_t>(x);
    }

    [[nodiscard]] stream_id_type id_at(std::size_t slot) const noexcept {
        return slot < inline_capacity ? inline_ids_[slot] : overflow_[slot - inline_capacity].id_;
    }

    [[nodiscard]] position locate(stream_id_type id) const noexcept {
        if (buckets_.empty()) {
            for (auto mask = active_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
                const auto slot = static_cast<std::uint32_t>(std::countr_zero(mask));
                if (inline_ids_[slot] == id) {
                    return {.slot_ = slot};
                }
            }
            return {};
        }
        const auto mask = buckets_.size() - 1;
        for (auto bucket = hash_stream_id(id) & mask;; bucket = (bucket + 1) & mask) {
            const auto slot = buckets_[bucket];
            if (slot == vacant || id_at(slot) == id) {
                return {slot, bucket};
            }
        }
    }

    // Close the probe chain in place. Move a bucket back only if the hole
    // lies on its search path, including across the end of the array.
    void erase_bucket(std::size_t hole) noexcept {
        const auto mask = buckets_.size() - 1;
        for (auto next = (hole + 1) & mask; buckets_[next] != vacant; next = (next + 1) & mask) {
            const auto home = hash_stream_id(id_at(buckets_[next])) & mask;
            if (((hole - home) & mask) < ((next - home) & mask)) {
                buckets_[hole] = buckets_[next];
                hole = next;
            }
        }
        buckets_[hole] = vacant;
    }

    void rebuild_index(std::size_t old_size) noexcept {
        std::fill_n(buckets_.begin(), old_size, vacant);
        for (auto mask = active_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto slot = static_cast<std::uint32_t>(std::countr_zero(mask));
            buckets_[locate(inline_ids_[slot]).bucket_] = slot;
        }
        for (std::size_t index = 0; index < overflow_.size(); ++index) {
            const auto& entry = overflow_[index];
            if (entry.value_) {
                buckets_[locate(entry.id_).bucket_] = static_cast<std::uint32_t>(inline_capacity + index);
            }
        }
    }

    void release_index() noexcept {
        // Don't rebuild the index each time concurrency crosses eight.
        if (overflow_.capacity() > max_idle_overflow) {
            std::vector<overflow_entry>().swap(overflow_);
            std::vector<std::uint32_t>().swap(buckets_);
        } else if (empty()) {
            buckets_.clear();
        }
    }

    std::array<stream_id_type, inline_capacity> inline_ids_{};
    std::array<inline_value, inline_capacity> inline_values_{};
    std::vector<overflow_entry> overflow_;
    std::vector<std::uint32_t> buckets_;
    std::size_t size_{0};
    std::size_t iteration_depth_{0};
    std::uint8_t active_{0};
    std::uint8_t retired_{0};
    bool pending_compaction_{false};
};

}  // namespace ruvia::detail
