#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "indexed_waiter_directory.h"

namespace ruvia::detail {

// Shared bounded-pipeline load tracker + O(1) roomiest-group selector used by
// both SQL (depth 16) and Redis (depth 32) worker-local connection pools.
// Tracks eligible shareable connection slots in load buckets [0 .. max_depth - 1]
// with O(1) bucket bitmask lookup and O(1) slot relocation on load/eligibility
// transitions, eliminating repeated O(W * S) linear scans across pool slots.
template <std::size_t max_depth>
    requires(max_depth > 0 && max_depth <= 64)
class pipeline_load_buckets final {
public:
    static constexpr std::uint32_t unlinked = (std::numeric_limits<std::uint32_t>::max)();

    pipeline_load_buckets() noexcept {
        bucket_heads_.fill(unlinked);
    }

    void resize(std::size_t slot_count) {
        nodes_.assign(slot_count, slot_node{});
        bucket_heads_.fill(unlinked);
        nonempty_mask_ = 0;
    }

    // Updates a slot's shareability and current load (pending + reserved).
    // A slot is shareable only when eligible && load < max_depth.
    void update(std::size_t slot, bool eligible, std::size_t load) noexcept {
        if (slot >= nodes_.size()) {
            return;
        }
        const std::uint8_t target_bucket = (eligible && load < max_depth)
            ? static_cast<std::uint8_t>(load)
            : unbucketed;
        auto& node = nodes_[slot];
        if (node.bucket_ == target_bucket) {
            return;
        }
        if (node.bucket_ != unbucketed) {
            unlink(static_cast<std::uint32_t>(slot), node.bucket_);
        }
        if (target_bucket != unbucketed) {
            link_front(static_cast<std::uint32_t>(slot), target_bucket);
        }
    }

    void remove(std::size_t slot) noexcept {
        update(slot, false, 0);
    }

    [[nodiscard]] std::optional<std::size_t> roomiest_slot() const noexcept {
        if (nonempty_mask_ == 0) {
            return std::nullopt;
        }
        const auto lowest_bucket = static_cast<std::size_t>(std::countr_zero(nonempty_mask_));
        const std::uint32_t head = bucket_heads_[lowest_bucket];
        return head == unlinked ? std::nullopt : std::optional<std::size_t>(head);
    }

private:
    static constexpr std::uint8_t unbucketed = 0xFFU;

    struct slot_node final {
        std::uint32_t prev_{unlinked};
        std::uint32_t next_{unlinked};
        std::uint8_t bucket_{unbucketed};
    };

    void link_front(std::uint32_t slot, std::uint8_t bucket) noexcept {
        auto& node = nodes_[slot];
        const std::uint32_t head = bucket_heads_[bucket];
        node.prev_ = unlinked;
        node.next_ = head;
        node.bucket_ = bucket;
        if (head != unlinked) {
            nodes_[head].prev_ = slot;
        } else {
            nonempty_mask_ |= (std::uint64_t{1} << bucket);
        }
        bucket_heads_[bucket] = slot;
    }

    void unlink(std::uint32_t slot, std::uint8_t bucket) noexcept {
        auto& node = nodes_[slot];
        if (node.prev_ != unlinked) {
            nodes_[node.prev_].next_ = node.next_;
        } else {
            bucket_heads_[bucket] = node.next_;
            if (node.next_ == unlinked) {
                nonempty_mask_ &= ~(std::uint64_t{1} << bucket);
            }
        }
        if (node.next_ != unlinked) {
            nodes_[node.next_].prev_ = node.prev_;
        }
        node.prev_ = unlinked;
        node.next_ = unlinked;
        node.bucket_ = unbucketed;
    }

    std::vector<slot_node> nodes_;
    std::array<std::uint32_t, max_depth> bucket_heads_{};
    std::uint64_t nonempty_mask_{0};
};

// Intrusive FIFO queue for exclusive or shared admission waiters paired with
// arrival-order barrier queries.
template <typename node_type, node_type* node_type::* prev_member, node_type* node_type::* next_member>
class intrusive_admission_fifo final {
public:
    void push_back(node_type& node) noexcept {
        node.*prev_member = tail_;
        node.*next_member = nullptr;
        if (tail_ != nullptr) {
            tail_->*next_member = &node;
        } else {
            head_ = &node;
        }
        tail_ = &node;
    }

    void erase(node_type& node) noexcept {
        node_type* const prev = node.*prev_member;
        node_type* const next = node.*next_member;
        if (prev != nullptr) {
            prev->*next_member = next;
        } else if (head_ == &node) {
            head_ = next;
        }
        if (next != nullptr) {
            next->*prev_member = prev;
        } else if (tail_ == &node) {
            tail_ = prev;
        }
        node.*prev_member = nullptr;
        node.*next_member = nullptr;
    }

    [[nodiscard]] node_type* front() const noexcept {
        return head_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return head_ == nullptr;
    }

private:
    node_type* head_{nullptr};
    node_type* tail_{nullptr};
};

}  // namespace ruvia::detail
