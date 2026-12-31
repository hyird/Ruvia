#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>

#include "ruvia/stop_token.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

class http_client_pool;
class http_client_response_state;

template <typename node_type>
struct intrusive_list_link final {
    node_type* prev_{nullptr};
    node_type* next_{nullptr};
};

// Reusable doubly-linked intrusive list parameterized by its embedded link
// member pointer. Unlinked nodes always have prev_ == next_ == nullptr.
template <typename node_type, auto link_member>
    requires std::same_as<decltype(link_member), intrusive_list_link<node_type> node_type::*>
class intrusive_list final {
public:
    constexpr intrusive_list() noexcept = default;
    intrusive_list(const intrusive_list&) = delete;
    intrusive_list& operator=(const intrusive_list&) = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] bool empty() const noexcept {
        return head_ == nullptr;
    }
    [[nodiscard]] node_type* front() const noexcept {
        return head_;
    }
    [[nodiscard]] node_type* back() const noexcept {
        return tail_;
    }
    [[nodiscard]] bool contains(const node_type& node) const noexcept {
        return (node.*link_member).prev_ != nullptr || head_ == &node;
    }

    void push_back(node_type& node) noexcept {
        auto& link = node.*link_member;
        link.prev_ = tail_;
        link.next_ = nullptr;
        if (tail_ != nullptr) {
            (tail_->*link_member).next_ = &node;
        } else {
            head_ = &node;
        }
        tail_ = &node;
        ++size_;
    }

    void erase(node_type& node) noexcept {
        auto& link = node.*link_member;
        if (link.prev_ != nullptr) {
            (link.prev_->*link_member).next_ = link.next_;
        } else {
            head_ = link.next_;
        }
        if (link.next_ != nullptr) {
            (link.next_->*link_member).prev_ = link.prev_;
        } else {
            tail_ = link.prev_;
        }
        link.prev_ = nullptr;
        link.next_ = nullptr;
        --size_;
    }

    template <typename callback_type>
    void for_each(callback_type&& callback) noexcept(noexcept(callback(*head_))) {
        for (auto* current = head_; current != nullptr;) {
            auto* const following = (current->*link_member).next_;
            callback(*current);
            current = following;
        }
    }

private:
    node_type* head_{nullptr};
    node_type* tail_{nullptr};
    std::size_t size_{0};
};

enum class http_client_idle_kind : std::uint8_t {
    http1 = 0,
    multiplexed = 1,
};

struct http_client_idle_node;

using http_client_idle_link = intrusive_list_link<http_client_idle_node>;

// Embedded by value in http_client_connection and http3_client_connection for
// synchronous O(1) per-pool and per-worker LRU tracking without eviction scans.
struct http_client_idle_node final {
    http_client_pool* pool_{nullptr};
    void* owner_{nullptr};
    void (*evict_)(void*) noexcept {nullptr};
    std::uint64_t order_{0};
    http_client_idle_kind kind_{http_client_idle_kind::http1};
    bool linked_{false};
    http_client_idle_link pool_link_{};
    http_client_idle_link worker_link_{};
    worker_timer_registration timer_{};
};

template <http_client_idle_link http_client_idle_node::* link_member>
using http_client_idle_lru_list = intrusive_list<http_client_idle_node, link_member>;

// O(1) indexed cancellation directory entry embedded on the waiting stack frame.
struct http_client_cancel_entry final {
    void* context_{nullptr};
    void (*cancel_)(void*) noexcept {nullptr};

    void cancel() const noexcept {
        if (cancel_ != nullptr) {
            cancel_(context_);
        }
    }
};

class http_client_cancellation_guard final {
public:
    http_client_cancellation_guard(http_client_pool& pool, void* context, void (*on_cancel)(void*) noexcept);
    http_client_cancellation_guard(const http_client_cancellation_guard&) = delete;
    http_client_cancellation_guard& operator=(const http_client_cancellation_guard&) = delete;
    http_client_cancellation_guard(http_client_cancellation_guard&&) = delete;
    http_client_cancellation_guard& operator=(http_client_cancellation_guard&&) = delete;
    ~http_client_cancellation_guard();

    [[nodiscard]] std::uint64_t ticket() const noexcept {
        return directory_lease_.ticket_;
    }
    void arm(const stop_token& stop);

private:
    struct directory_lease final {
        http_client_pool& pool_;
        std::uint64_t ticket_{0};
        directory_lease(http_client_pool& pool, http_client_cancel_entry& entry);
        ~directory_lease();
    };

    http_client_cancel_entry entry_;
    directory_lease directory_lease_;
    std::uint64_t registered_ticket_{0};
    // Declared last so stop_registration joins before the directory slot is released.
    worker_cancellation_registration<worker_cancellation_target<http_client_pool>> registration_;
};

class http_client_response_cancellation final {
public:
    http_client_response_cancellation(http_client_pool& pool, http_client_response_state& response, void* context, void (*on_cancel)(void*) noexcept);
    http_client_response_cancellation(const http_client_response_cancellation&) = delete;
    http_client_response_cancellation& operator=(const http_client_response_cancellation&) = delete;
    http_client_response_cancellation(http_client_response_cancellation&&) = delete;
    http_client_response_cancellation& operator=(http_client_response_cancellation&&) = delete;
    ~http_client_response_cancellation();

    [[nodiscard]] std::uint64_t ticket() const noexcept {
        return guard_.ticket();
    }
    void arm(const stop_token& stop) {
        guard_.arm(stop);
    }

private:
    http_client_response_state& response_;
    http_client_cancellation_guard guard_;
};

}  // namespace ruvia::detail
