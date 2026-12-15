#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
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
    explicit http3_output_chunk(outbound_bytes&& owned) noexcept :
        storage_(std::move(owned)) {}

    explicit http3_output_chunk(std::size_t size) :
        storage_(std::in_place_type<inline_run>, size) {
        if (size > inline_capacity) {
            storage_.emplace<heap_run>(std::make_unique_for_overwrite<std::byte[]>(size), size, size);
        }
    }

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
public:
    // Fill the returned suffix before offering it or appending again.
    [[nodiscard]] mutable_byte_view append_copy(std::size_t size) & RUVIA_LIFETIMEBOUND {
        if (auto* tail = size < http3_output_chunk::max_run_bytes ? pending_tail() : nullptr) {
            if (const auto dst = tail->try_extend(size); !dst.empty()) {
                return dst;
            }
        }
        return emplace_back(size).writable_bytes();
    }

    void adopt(outbound_bytes&& owner) {
        emplace_back(std::move(owner));
    }

    [[nodiscard]] bool has_unprovided() const noexcept {
        return provided_ < static_cast<std::size_t>(first_.has_value()) + (overflow_ ? overflow_->size() : 0);
    }

    [[nodiscard]] chunk_type* pending_tail() noexcept {
        if (!has_unprovided()) {
            return nullptr;
        }
        return has_overflow() ? &overflow_->back() : &*first_;
    }

    [[nodiscard]] chunk_type& provide() noexcept {
        const auto index = provided_++;
        if (first_ && index == 0) {
            return *first_;
        }
        return (*overflow_)[index - static_cast<std::size_t>(first_.has_value())];
    }

    [[nodiscard]] const chunk_type* in_flight() const noexcept {
        if (provided_ == 0) {
            return nullptr;
        }
        return first_ ? &*first_ : &overflow_->front();
    }

    void pop_front() noexcept {
        if (first_) {
            first_.reset();
        } else {
            overflow_->pop_front();
        }
        --provided_;
    }

    void pop_back() noexcept {
        if (has_overflow()) {
            overflow_->pop_back();
        } else {
            first_.reset();
        }
    }

private:
    template <typename value_type>
    chunk_type& emplace_back(value_type&& value) {
        if (!first_ && !has_overflow()) {
            return first_.emplace(std::forward<value_type>(value));
        }
        if (!overflow_) {
            overflow_ = std::make_unique<std::deque<chunk_type>>();
        }
        return overflow_->emplace_back(std::forward<value_type>(value));
    }

    [[nodiscard]] bool has_overflow() const noexcept {
        return overflow_ && !overflow_->empty();
    }

    std::optional<chunk_type> first_;
    std::unique_ptr<std::deque<chunk_type>> overflow_;
    std::size_t provided_{0};
};

}  // namespace ruvia::detail
