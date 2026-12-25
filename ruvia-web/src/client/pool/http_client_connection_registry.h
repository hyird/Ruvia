#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include "client/exchange/http_client_deadlines.h"
#include "client/pool/http_client_config_storage.h"
#include "client/pool/http_client_idle_lru.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/http_message.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"

namespace ruvia::detail {

class http_client_pool;
class http_client_response_state;
class http_client_worker_limits;

[[nodiscard]] inline std::uint64_t transport_route_hash(std::string_view dial_host, std::uint16_t port, std::string_view server_name) noexcept {
    auto hash = fnv1a_offset_basis;
    for (const char ch : server_name.empty() ? dial_host : server_name) {
        hash = fnv1a_accumulate_byte(hash, http_ascii_to_lower(static_cast<unsigned char>(ch)));
    }
    hash = fnv1a_accumulate_byte(hash, static_cast<unsigned char>(port >> 8));
    return fnv1a_accumulate_byte(hash, static_cast<unsigned char>(port));
}

// Value-composed connection slot storage shared by TCP (HTTP/1 + HTTP/2) and
// HTTP/3 connection pools: address-stable ownership, sorted route-hash index,
// O(1) slot lookup by exchange index+serial, and reclamation of retired slots.
template <typename connection_type>
class client_connection_registry final {
public:
    struct route_slot final {
        std::uint64_t hash_;
        std::size_t index_;
    };

    client_connection_registry() noexcept = default;
    client_connection_registry(const client_connection_registry&) = delete;
    client_connection_registry& operator=(const client_connection_registry&) = delete;
    client_connection_registry(client_connection_registry&&) noexcept = default;
    client_connection_registry& operator=(client_connection_registry&&) noexcept = default;

    [[nodiscard]] connection_type* find_slot(std::size_t index, std::uint64_t serial) noexcept {
        if (index >= owners_.size()) {
            return nullptr;
        }
        auto* const connection_value = owners_[index].get();
        return connection_value != nullptr && connection_value->serial() == serial ? connection_value : nullptr;
    }

    template <typename factory_type>
    [[nodiscard]] connection_type* emplace(std::optional<std::uint64_t> reuse_hash, bool fresh, std::uint64_t serial, std::size_t& open_connections, factory_type&& factory) {
        auto index = first_free_;
        while (index < owners_.size() && owners_[index]) {
            ++index;
        }
        if (index == owners_.size()) {
            owners_.emplace_back();
        }
        auto owner = factory(index, serial);
        owner->fresh_ = fresh;
        if (reuse_hash) {
            const auto position = std::ranges::upper_bound(routes_, *reuse_hash, {}, &route_slot::hash_);
            routes_.insert(position, route_slot{*reuse_hash, index});
        }
        owners_[index] = std::move(owner);
        first_free_ = index + 1;
        ++open_connections;
        return owners_[index].get();
    }

    template <typename unlink_fn>
    [[nodiscard]] bool reclaim(std::size_t& open_connections, unlink_fn&& unlink_idle) noexcept {
        bool reclaimed = false;
        for (std::size_t index = 0; index < owners_.size(); ++index) {
            auto& owner = owners_[index];
            if (owner && owner->reclaimable()) {
                unlink_idle(owner->idle_node_);
                owner.reset();
                first_free_ = (std::min)(first_free_, index);
                --open_connections;
                reclaimed = true;
            }
        }
        if (reclaimed) {
            std::erase_if(routes_, [this](const route_slot& slot) noexcept {
                return !owners_[slot.index_];
            });
        }
        while (!owners_.empty() && !owners_.back()) {
            owners_.pop_back();
        }
        return reclaimed;
    }

    // Invokes `callback(connection_type&)` for each connection registered under
    // `reuse_hash`. Returning false stops iteration early.
    template <typename callback_type>
    void for_each_route(std::uint64_t reuse_hash, callback_type&& callback) noexcept {
        for (const auto& slot : std::ranges::equal_range(routes_, reuse_hash, {}, &route_slot::hash_)) {
            if (!callback(*owners_[slot.index_])) {
                break;
            }
        }
    }

    template <typename callback_type>
    void for_each(callback_type&& callback) const {
        for (const auto& owner : owners_) {
            if (owner) {
                callback(*owner);
            }
        }
    }

    template <typename predicate_type>
    [[nodiscard]] bool any_of(predicate_type&& predicate) noexcept {
        for (const auto& owner : owners_) {
            if (owner && predicate(*owner)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::vector<std::unique_ptr<connection_type>>& owners() noexcept {
        return owners_;
    }

    [[nodiscard]] const std::vector<std::unique_ptr<connection_type>>& owners() const noexcept {
        return owners_;
    }

    void clear() noexcept {
        auto retired_owners = std::exchange(owners_, {});
        routes_.clear();
        first_free_ = 0;
    }

private:
    std::vector<std::unique_ptr<connection_type>> owners_{};
    std::vector<route_slot> routes_{};
    std::size_t first_free_{0};
};

// Pool-level two-level intrusive LRU coordinator for idle HTTP/1 and
// multiplexed connections, synchronized with worker-wide idle limits.
class client_idle_lru_registry final {
public:
    client_idle_lru_registry(http_client_worker_limits& worker_limits, http_client_connection_limits limits) noexcept :
        worker_limits_(&worker_limits),
        limits_(limits) {}

    client_idle_lru_registry(const client_idle_lru_registry&) = delete;
    client_idle_lru_registry& operator=(const client_idle_lru_registry&) = delete;

    void link(http_client_idle_node& node, http_client_idle_kind kind, bool closing) noexcept;
    void unlink(http_client_idle_node& node) noexcept;
    void evict(http_client_idle_node& node) noexcept;
    void unlink_all() noexcept;
    void enforce_limits() noexcept;
    [[nodiscard]] bool close_least_recent(std::optional<http_client_idle_kind> kind) noexcept;

    [[nodiscard]] std::size_t idle_count() const noexcept {
        return idle_lists_[0].size() + idle_lists_[1].size();
    }

    [[nodiscard]] bool empty() const noexcept {
        return idle_lists_[0].empty() && idle_lists_[1].empty();
    }

private:
    using pool_idle_list = http_client_idle_lru_list<&http_client_idle_node::pool_link_>;

    http_client_worker_limits* worker_limits_;
    http_client_connection_limits limits_;
    std::array<pool_idle_list, 2> idle_lists_{};
};

// Shared admission waiter loop for TCP and HTTP/3 connection acquisition:
// arms cancellation against the response state, checks pool/stop/abandonment
// boundaries, invokes the protocol-specific selection pass, and awaits the
// pool admission signal when no slot is currently available.
template <typename connection_type, typename check_ended_fn, typename try_select_fn, typename wait_admission_fn>
[[nodiscard]] task<connection_type*> await_client_connection_admission(
    http_client_pool& pool,
    http_client_response_state& state_value,
    const stop_token& stop,
    const operation_deadline& acquire_timeout,
    void (*wake_admission)(void*) noexcept,
    check_ended_fn&& check_ended,
    try_select_fn&& try_select,
    wait_admission_fn&& wait_admission) {
    http_client_response_cancellation waiter(pool, state_value, &pool, wake_admission);
    waiter.arm(stop);
    for (;;) {
        check_ended();
        if (auto* const selected = try_select()) {
            co_return selected;
        }
        co_await wait_admission(acquire_timeout);
    }
}

}  // namespace ruvia::detail
