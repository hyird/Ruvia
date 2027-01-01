#pragma once

#include <cstdint>

#include "ruvia/intrusive_list.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

class http_client_pool;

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
    http_client_idle_link pool_link_{};
    http_client_idle_link worker_link_{};
    worker_timer_registration timer_{};
};

template <http_client_idle_link http_client_idle_node::* link_member>
using http_client_idle_lru_list = intrusive_list<http_client_idle_node, link_member>;

}  // namespace ruvia::detail
