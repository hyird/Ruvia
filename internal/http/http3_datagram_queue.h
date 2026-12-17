#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>

#include "ruvia/byte_view.h"

namespace ruvia::detail {

// QUIC queues prefixed bytes with their stream ID. Tunnel readers queue the
// unprefixed payload with its reservation. Neither may split a datagram or
// confuse an empty payload with an empty queue.
template <typename context_type>
class http3_datagram_queue final {
    static_assert(std::is_nothrow_move_constructible_v<context_type>);
    // Powers of two keep wraparound independent of the current head.
    static constexpr unsigned first_ring_capacity = 8;
    static constexpr unsigned max_count = 64;

public:
    struct datagram final {
        context_type context_;
        std::string payload_;
    };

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

    // ngtcp2 borrows the front only during a write, until it accepts it or
    // declines it. No queue mutation is allowed during that borrow.
    [[nodiscard]] datagram* front() & noexcept RUVIA_LIFETIMEBOUND {
        return count_ == 0 ? nullptr : &*at(0);
    }

    void pop_front() noexcept {
        retire_front(at(0)->payload_.size());
    }

    [[nodiscard]] std::optional<std::string> take_payload() noexcept {
        if (count_ == 0) {
            return std::nullopt;
        }
        std::optional<std::string> payload(std::move(at(0)->payload_));
        retire_front(payload->size());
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

    void retire_front(std::size_t bytes) noexcept {
        at(0).reset();
        bytes_ -= bytes;
        head_ = (head_ + 1) & (capacity_ - 1);
        // Reuse the ring for sustained bursts, but do not pin a large
        // burst's slots once traffic falls back to a trickle.
        if (--count_ == 0 && std::exchange(peak_, 0U) < capacity_ / 4) {
            clear();
        }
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
