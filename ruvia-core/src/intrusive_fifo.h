#pragma once

#include <memory>
#include <utility>

namespace ruvia::detail {

// Non-owning FIFO over stable nodes with a next_ link. The caller serializes
// access and keeps nodes alive until it removes them.
template <typename node_type>
class intrusive_fifo final {
public:
    intrusive_fifo() noexcept = default;
    intrusive_fifo(const intrusive_fifo&) = delete;
    intrusive_fifo& operator=(const intrusive_fifo&) = delete;

    void push_back(node_type& node) noexcept {
        node.next_ = nullptr;
        auto* const appended = std::addressof(node);
        if (tail_ == nullptr) {
            head_ = appended;
        } else {
            tail_->next_ = appended;
        }
        tail_ = appended;
    }

    // Requires a nonempty queue.
    [[nodiscard]] node_type& pop_front() noexcept {
        auto& node = *head_;
        head_ = node.next_;
        if (head_ == nullptr) {
            tail_ = nullptr;
        }
        return node;
    }

    [[nodiscard]] node_type* take_all() noexcept {
        tail_ = nullptr;
        return std::exchange(head_, nullptr);
    }

private:
    node_type* head_{nullptr};
    node_type* tail_{nullptr};
};

}  // namespace ruvia::detail
