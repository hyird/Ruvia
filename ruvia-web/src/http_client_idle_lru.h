#pragma once

#include <cstddef>
#include <cstdint>

#include "ruvia/stop_token.h"
#include "ruvia/worker_cancellation.h"

namespace ruvia::detail {

class http_client_pool;
class http_client_response_state;

enum class http_client_idle_kind : std::uint8_t {
    http1 = 0,
    multiplexed = 1,
};

struct http_client_idle_node;

struct http_client_idle_link final {
    http_client_idle_node* prev_{nullptr};
    http_client_idle_node* next_{nullptr};
};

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
};

template <http_client_idle_link http_client_idle_node::* link_member>
class http_client_idle_lru_list final {
public:
    constexpr http_client_idle_lru_list() noexcept = default;
    http_client_idle_lru_list(const http_client_idle_lru_list&) = delete;
    http_client_idle_lru_list& operator=(const http_client_idle_lru_list&) = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] bool empty() const noexcept {
        return head_ == nullptr;
    }
    [[nodiscard]] http_client_idle_node* oldest() const noexcept {
        return head_;
    }
    [[nodiscard]] http_client_idle_node* newest() const noexcept {
        return tail_;
    }

    void push_back(http_client_idle_node& node) noexcept {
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

    void erase(http_client_idle_node& node) noexcept {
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

private:
    http_client_idle_node* head_{nullptr};
    http_client_idle_node* tail_{nullptr};
    std::size_t size_{0};
};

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
