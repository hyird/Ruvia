#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <utility>

namespace ruvia::detail {

// DATA and ORIGIN bytes stay at the same address from the first offer until
// ACK. The provided prefix is relative to the current front, not a lifetime
// counter. Never refill the inline slot ahead of outstanding overflow chunks.
template <typename chunk_type>
class http3_output_queue final {
public:
    template <typename... args_type>
    chunk_type& emplace_back(args_type&&... args) {
        if (!first_ && !has_overflow()) {
            return first_.emplace(std::forward<args_type>(args)...);
        }
        if (!overflow_) {
            overflow_ = std::make_unique<std::deque<chunk_type>>();
        }
        return overflow_->emplace_back(std::forward<args_type>(args)...);
    }

    [[nodiscard]] bool has_unprovided() const noexcept {
        return provided_ < static_cast<std::size_t>(first_.has_value()) + (overflow_ ? overflow_->size() : 0);
    }

    [[nodiscard]] chunk_type& next_to_provide() noexcept {
        if (first_ && provided_ == 0) {
            return *first_;
        }
        return (*overflow_)[provided_ - static_cast<std::size_t>(first_.has_value())];
    }

    void advance_provide_cursor() noexcept {
        ++provided_;
    }

    [[nodiscard]] bool has_provided() const noexcept {
        return provided_ != 0;
    }

    [[nodiscard]] const chunk_type& front() const noexcept {
        return first_ ? *first_ : overflow_->front();
    }

    void pop_front() noexcept {
        if (first_) {
            first_.reset();
        } else {
            overflow_->pop_front();
        }
        --provided_;
    }

    [[nodiscard]] chunk_type& back() noexcept {
        return has_overflow() ? overflow_->back() : *first_;
    }

    void pop_back() noexcept {
        if (has_overflow()) {
            overflow_->pop_back();
        } else {
            first_.reset();
        }
    }

private:
    [[nodiscard]] bool has_overflow() const noexcept {
        return overflow_ && !overflow_->empty();
    }

    std::optional<chunk_type> first_;
    // A stream with no backlog does not carry a deque's map and iterators.
    std::unique_ptr<std::deque<chunk_type>> overflow_;
    std::size_t provided_{0};
};

}  // namespace ruvia::detail
