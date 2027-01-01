#pragma once

#include <cstddef>
#include <exception>
#include <memory>
#include <stdexcept>

namespace ruvia {

// One address-stable membership. A node participating in several lists at
// once embeds a separate link for each role. The caller serializes access.
template <typename node_type>
class intrusive_list_link final {
public:
    intrusive_list_link() noexcept = default;
    intrusive_list_link(const intrusive_list_link&) = delete;
    intrusive_list_link& operator=(const intrusive_list_link&) = delete;
    ~intrusive_list_link() {
        if (linked()) {
            std::terminate();
        }
    }

    [[nodiscard]] bool linked() const noexcept {
        return owner_ != nullptr;
    }
    [[nodiscard]] node_type* previous() const noexcept {
        return previous_;
    }
    [[nodiscard]] node_type* next() const noexcept {
        return next_;
    }

private:
    template <typename t_type, intrusive_list_link<t_type> t_type::*>
    friend class intrusive_list;

    // Identity only. A singleton has neither neighbour, just like a free link.
    const void* owner_{nullptr};
    node_type* previous_{nullptr};
    node_type* next_{nullptr};
};

// Non-owning, allocation-free FIFO with constant-time cancellation. Only the
// list that inserted a link can remove it, even during transfer between lists.
template <typename node_type, intrusive_list_link<node_type> node_type::* link_member>
class intrusive_list final {
    static_assert(link_member != nullptr);

public:
    intrusive_list() noexcept = default;
    intrusive_list(const intrusive_list&) = delete;
    intrusive_list& operator=(const intrusive_list&) = delete;
    ~intrusive_list() {
        clear();
    }

    [[nodiscard]] bool empty() const noexcept {
        return head_ == nullptr;
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] node_type* front() const noexcept {
        return head_;
    }
    [[nodiscard]] bool contains(const node_type& node) const noexcept {
        return (node.*link_member).owner_ == this;
    }

    void push_back(node_type& node) & {
        auto& link = node.*link_member;
        if (link.linked()) [[unlikely]] {
            throw std::logic_error("intrusive list link is already in use");
        }
        link.owner_ = this;
        link.previous_ = tail_;
        if (tail_) {
            (tail_->*link_member).next_ = std::addressof(node);
        } else {
            head_ = std::addressof(node);
        }
        tail_ = std::addressof(node);
        ++size_;
    }

    [[nodiscard]] bool remove(node_type& node) noexcept {
        if (!contains(node)) {
            return false;
        }
        unlink(node);
        return true;
    }

    [[nodiscard]] node_type* try_pop_front() noexcept {
        auto* node = head_;
        if (node) {
            unlink(*node);
        }
        return node;
    }

    void clear() noexcept {
        while (head_) {
            unlink(*head_);
        }
    }

    // A visitor may unlink and destroy the current node, not its successors.
    template <typename visitor_type>
        requires requires(visitor_type& visit, node_type& node) { visit(node); }
    void for_each(visitor_type&& visit) const noexcept(noexcept(visit(*head_))) {
        for (auto* node = head_; node;) {
            auto* next = (node->*link_member).next_;
            visit(*node);
            node = next;
        }
    }

private:
    void unlink(node_type& node) noexcept {
        auto& link = node.*link_member;
        if (link.previous_) {
            (link.previous_->*link_member).next_ = link.next_;
        } else {
            head_ = link.next_;
        }
        if (link.next_) {
            (link.next_->*link_member).previous_ = link.previous_;
        } else {
            tail_ = link.previous_;
        }
        link.previous_ = nullptr;
        link.next_ = nullptr;
        link.owner_ = nullptr;
        --size_;
    }

    node_type* head_{nullptr};
    node_type* tail_{nullptr};
    std::size_t size_{0};
};

}  // namespace ruvia
