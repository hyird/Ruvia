#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

namespace ruvia::detail {

// Tunnel readers hold each received payload with its memory reservation.
// An empty payload is a datagram, not an empty queue.
template <typename context_type>
class http3_datagram_queue final {
    static_assert(std::is_nothrow_move_constructible_v<context_type>);
    // Powers of two keep wraparound independent of the current head.
    static constexpr unsigned first_ring_capacity = 8;
    static constexpr unsigned max_count = 64;

    struct datagram final {
        context_type context_;
        std::string payload_;
    };

public:
    http3_datagram_queue() noexcept = default;
    http3_datagram_queue(const http3_datagram_queue&) = delete;
    http3_datagram_queue& operator=(const http3_datagram_queue&) = delete;

    [[nodiscard]] bool can_push(std::size_t bytes, std::size_t limit) const noexcept {
        return count_ < max_count && bytes_ <= limit && bytes <= limit - bytes_;
    }

    // Call can_push before copying or charging the payload. Growth is the
    // only throwing step and moves no entries until the new ring exists.
    void push(context_type context, std::string&& payload) {
        if (count_ == capacity_) {
            const auto capacity = ring_ ? capacity_ * 2 : first_ring_capacity;
            auto expanded = std::make_unique_for_overwrite<slot[]>(capacity);
            for (unsigned i = 0; i < count_; ++i) {
                expanded[i].emplace(std::move(*at(i)));
            }
            first_.reset();
            ring_ = std::move(expanded);
            capacity_ = capacity;
            head_ = 0;
        }
        bytes_ += payload.size();
        at(count_).emplace(std::move(context), std::move(payload));
        if (++count_ > peak_) {
            peak_ = count_;
        }
    }

    [[nodiscard]] std::optional<std::string> take_payload() noexcept {
        if (count_ == 0) {
            return std::nullopt;
        }
        auto& front = at(0);
        std::optional<std::string> payload(std::move(front->payload_));
        front.reset();
        bytes_ -= payload->size();
        head_ = (head_ + 1) & (capacity_ - 1);
        // Retain capacity for sustained bursts, not a subsequent trickle.
        if (--count_ == 0 && std::exchange(peak_, 0U) < capacity_ / 4) {
            clear();
        }
        return payload;
    }

    void clear() noexcept {
        first_.reset();
        ring_.reset();
        capacity_ = 1;
        head_ = 0;
        count_ = 0;
        peak_ = 0;
        bytes_ = 0;
    }

private:
    using slot = std::optional<datagram>;

    [[nodiscard]] slot& at(unsigned offset) noexcept {
        return ring_ ? ring_[(head_ + offset) & (capacity_ - 1)] : first_;
    }

    slot first_;
    std::unique_ptr<slot[]> ring_;
    std::size_t bytes_{};
    unsigned capacity_{1};
    unsigned head_{};
    unsigned count_{};
    unsigned peak_{};
};

}  // namespace ruvia::detail
