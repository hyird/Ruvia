#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <variant>

#include "ruvia/byte_view.h"
#include "ruvia/outbound_bytes.h"

namespace ruvia::detail {

// Unpublished copies can grow together. Adopted buffers are never resized.
// Bound the prefix a partial ACK can pin without splitting a large write.
class http3_output_chunk {
    template <typename>
    friend class http3_output_queue;

    static constexpr std::size_t max_run_bytes = 4096;
    static constexpr std::size_t inline_capacity = sizeof(outbound_bytes) - sizeof(std::size_t);

    struct inline_run final {
        explicit inline_run(std::size_t size) noexcept :
            size_(size) {}

        std::array<std::byte, inline_capacity> bytes_;
        std::size_t size_;
    };

    struct heap_run final {
        std::unique_ptr<std::byte[]> bytes_;
        std::size_t size_;
        std::size_t capacity_;
    };

public:
    http3_output_chunk() noexcept :
        storage_(std::in_place_type<inline_run>, std::size_t{0}) {}
    http3_output_chunk(const http3_output_chunk&) = delete;
    http3_output_chunk& operator=(const http3_output_chunk&) = delete;
    http3_output_chunk(http3_output_chunk&&) = delete;
    http3_output_chunk& operator=(http3_output_chunk&&) = delete;

    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* local = std::get_if<inline_run>(&storage_)) {
            return {local->bytes_.data(), local->size_};
        }
        if (const auto* run = std::get_if<heap_run>(&storage_)) {
            return {run->bytes_.get(), run->size_};
        }
        return std::get<outbound_bytes>(storage_).bytes();
    }
    byte_view bytes() const&& = delete;

    [[nodiscard]] outbound_bytes take_owner() && noexcept {
        return std::move(std::get<outbound_bytes>(storage_));
    }

private:
    void emplace(outbound_bytes&& owned) noexcept {
        storage_.emplace<outbound_bytes>(std::move(owned));
    }

    // Vacant slots always hold an empty inline run.
    void emplace(std::size_t size) {
        if (size <= inline_capacity) {
            std::get<inline_run>(storage_).size_ = size;
        } else {
            storage_.emplace<heap_run>(std::make_unique_for_overwrite<std::byte[]>(size), size, size);
        }
    }

    void reset() noexcept {
        storage_.emplace<inline_run>(std::size_t{0});
    }

    // Only for initializing the newly enqueued copy.
    [[nodiscard]] mutable_byte_view writable_bytes() & noexcept RUVIA_LIFETIMEBOUND {
        if (auto* local = std::get_if<inline_run>(&storage_)) {
            return {local->bytes_.data(), local->size_};
        }
        auto& run = std::get<heap_run>(storage_);
        return {run.bytes_.get(), run.size_};
    }

    [[nodiscard]] mutable_byte_view try_extend(std::size_t extra) & RUVIA_LIFETIMEBOUND {
        if (std::holds_alternative<outbound_bytes>(storage_)) {
            return {};
        }
        const auto prefix = writable_bytes();
        const auto used = prefix.size();
        if (used > max_run_bytes - extra) {
            return {};
        }
        const auto total = used + extra;
        auto* run = std::get_if<heap_run>(&storage_);
        if (run && total <= run->capacity_) {
            run->size_ = total;
            return {run->bytes_.get() + used, extra};
        }
        if (!run && total <= inline_capacity) {
            std::get<inline_run>(storage_).size_ = total;
            return {prefix.data() + used, extra};
        }
        // Grow from the live prefix, not unused capacity left by a previous write.
        const auto capacity = (std::min)(max_run_bytes, (std::max)(total, run ? 2 * used : 4 * inline_capacity));
        auto joined = std::make_unique_for_overwrite<std::byte[]>(capacity);
        std::memcpy(joined.get(), prefix.data(), used);
        auto& grown = storage_.emplace<heap_run>(std::move(joined), total, capacity);
        return {grown.bytes_.get() + used, extra};
    }

    std::variant<inline_run, heap_run, outbound_bytes> storage_;
};

// Only the unoffered suffix may be extended or withdrawn. Offering a chunk
// pins its address until ACK, even if QUIC initially commits zero bytes.
template <typename chunk_type>
class http3_output_queue final {
    // Appends, offers and ACKs advance independently. Keep their cursors on
    // stable blocks; a sliding ACK window can wrap within the same block.
    struct block final {
        static constexpr unsigned capacity = 16;

        [[nodiscard]] chunk_type& at(unsigned position) noexcept {
            return chunks_[position % capacity];
        }

        std::array<chunk_type, capacity> chunks_;
        std::unique_ptr<block> next_;
        // Only the head links back to the tail. Ownership runs forward.
        block* previous_{nullptr};
        // [begin, provided) is pinned, [provided, end) is still editable.
        // Rebase all three together when the front wraps.
        std::uint16_t begin_{0};
        std::uint16_t provided_{0};
        std::uint16_t end_{0};
    };

public:
    http3_output_queue() = default;
    http3_output_queue(const http3_output_queue&) = delete;
    http3_output_queue& operator=(const http3_output_queue&) = delete;
    http3_output_queue(http3_output_queue&&) = delete;
    http3_output_queue& operator=(http3_output_queue&&) = delete;

    ~http3_output_queue() {
        // Never recurse through an outstanding stream's block chain.
        while (head_) {
            auto retired = std::move(head_);
            head_ = std::move(retired->next_);
        }
    }

    // Fill the returned suffix before offering it or appending again.
    [[nodiscard]] mutable_byte_view append_copy(std::size_t size) & RUVIA_LIFETIMEBOUND {
        if (size < http3_output_chunk::max_run_bytes && has_unprovided()) {
            if (const auto dst = pending_tail().try_extend(size); !dst.empty()) {
                return dst;
            }
        }
        return emplace_back(size).writable_bytes();
    }

    void adopt(outbound_bytes&& owner) {
        emplace_back(std::move(owner));
    }

    [[nodiscard]] bool has_unprovided() const noexcept {
        return first_state_ == state::pending || reader_;
    }

    [[nodiscard]] chunk_type& pending_tail() noexcept {
        if (!head_) {
            return first_;
        }
        auto& tail = *head_->previous_;
        return tail.at(tail.end_ - 1);
    }

    [[nodiscard]] chunk_type& provide() noexcept {
        if (first_state_ == state::pending) {
            first_state_ = state::offered;
            return first_;
        }
        auto& current = *reader_;
        auto& chunk = current.at(current.provided_++);
        if (current.provided_ == current.end_) {
            reader_ = current.next_.get();
        }
        return chunk;
    }

    [[nodiscard]] const chunk_type* in_flight() const noexcept {
        if (first_state_ != state::empty) {
            return first_state_ == state::offered ? &first_ : nullptr;
        }
        return head_ && head_->provided_ != head_->begin_ ? &head_->at(head_->begin_) : nullptr;
    }

    void pop_front() noexcept {
        if (first_state_ != state::empty) {
            first_.reset();
            first_state_ = state::empty;
            return;
        }
        auto& front = *head_;
        auto& chunk = front.at(front.begin_++);
        if (front.begin_ == front.end_) {
            auto retired = std::move(head_);
            head_ = std::move(retired->next_);
            if (head_) {
                head_->previous_ = retired->previous_;
            }
            return;
        }
        chunk.reset();
        if (front.begin_ == block::capacity) {
            front.begin_ = 0;
            front.provided_ -= block::capacity;
            front.end_ -= block::capacity;
        }
    }

    void pop_back() noexcept {
        if (!head_) {
            first_.reset();
            first_state_ = state::empty;
            return;
        }
        auto& tail = *head_->previous_;
        --tail.end_;
        if (reader_ == &tail && tail.provided_ == tail.end_) {
            reader_ = nullptr;
        }
        if (tail.end_ != tail.begin_) {
            tail.at(tail.end_).reset();
        } else if (&tail == head_.get()) {
            head_.reset();
        } else {
            head_->previous_ = tail.previous_;
            tail.previous_->next_.reset();
        }
    }

private:
    template <typename value_type>
    chunk_type& emplace_back(value_type&& value) {
        if (first_state_ == state::empty && !head_) {
            first_.emplace(std::forward<value_type>(value));
            first_state_ = state::pending;
            return first_;
        }
        auto* tail = head_ ? head_->previous_ : nullptr;
        if (tail && tail->end_ < tail->begin_ + block::capacity) {
            auto& chunk = tail->at(tail->end_);
            chunk.emplace(std::forward<value_type>(value));
            if (!reader_) {
                reader_ = tail;
            }
            ++tail->end_;
            return chunk;
        }
        auto next = std::make_unique_for_overwrite<block>();
        auto& chunk = next->at(0);
        chunk.emplace(std::forward<value_type>(value));
        next->end_ = 1;
        next->previous_ = tail;
        if (!reader_) {
            reader_ = next.get();
        }
        auto& link = tail ? tail->next_ : head_;
        link = std::move(next);
        head_->previous_ = link.get();
        return chunk;
    }

    enum class state : std::uint8_t {
        empty,
        pending,
        offered,
    };
    chunk_type first_;
    std::unique_ptr<block> head_;
    block* reader_{nullptr};
    state first_state_{state::empty};
};

}  // namespace ruvia::detail
