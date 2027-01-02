#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ruvia/db_query_cache_store.h"
#include "ruvia/timeout_duration.h"
#include "sql/cache/db_query_cache_internal.h"

namespace ruvia {
namespace {

using clock_type = std::chrono::steady_clock;
using counters = std::map<std::string, std::uint64_t, std::less<>>;
using expectations = std::vector<db_cache_generation_expectation>;

struct entry final {
    std::string key_;
    std::shared_ptr<const std::string> value_;
    clock_type::time_point expires_;
};

struct shard final {
    using entries = std::list<entry>;
    using index = std::unordered_map<std::string_view, entries::iterator>;

    void retire(index::iterator it, entries& retired) {
        retired.splice(retired.end(), lru_, it->second);
        index_.erase(it);
    }

    std::mutex mutex_;
    std::size_t capacity_{};
    entries lru_;
    index index_;  // Keys borrow the stable list nodes, including across splice.
};

// The generation lock always precedes a shard lock. A snapshot or CAS holds
// it shared through the entry operation; one advance covers the whole batch.
// Retired nodes and replaced payloads are released outside both locks.
class memory_cache final {
public:
    explicit memory_cache(db_memory_query_cache_options options) :
        shards_((std::min)(options.shard_count_.value(), options.capacity_.value())),
        max_generation_keys_(options.max_generation_keys_.value()) {
        const auto capacity = options.capacity_.value();
        for (std::size_t index = 0; index < shards_.size(); ++index) {
            shards_[index].capacity_ = capacity / shards_.size() + (index < capacity % shards_.size() ? 1U : 0U);
        }
    }

    template <typename key_type>
    [[nodiscard]] db_cache_snapshot read(std::optional<std::string_view> key, std::span<const key_type> keys) {
        db_cache_snapshot result;
        result.generations_.reserve(keys.size());
        shard::entries retired;
        const std::shared_lock guard(generation_mutex_);
        for (const auto& name : keys) {
            result.generations_.push_back(generation(name));
        }
        if (key) {
            auto& bucket = select(*key);
            const std::lock_guard lock(bucket.mutex_);
            const auto it = bucket.index_.find(*key);
            if (it != bucket.index_.end()) {
                if (it->second->expires_ <= clock_type::now()) {
                    bucket.retire(it, retired);
                } else {
                    result.value_ = it->second->value_;
                    bucket.lru_.splice(bucket.lru_.begin(), bucket.lru_, it->second);
                }
            }
        }
        return result;
    }

    [[nodiscard]] bool store(std::string key, std::shared_ptr<const std::string> value, std::chrono::milliseconds ttl, const expectations& expected) {
        auto& bucket = select(key);
        shard::entries pending;
        auto& item = pending.emplace_back(std::move(key), std::move(value), clock_type::time_point{});
        const std::shared_lock guard(generation_mutex_);
        for (const auto& [name, version] : expected) {
            if (generation(name) != version) {
                return false;
            }
        }
        const std::lock_guard lock(bucket.mutex_);
        item.expires_ = deadline_after(ttl);
        const auto [it, inserted] = bucket.index_.try_emplace(item.key_, pending.begin());
        if (!inserted) {
            it->second->value_.swap(item.value_);
            it->second->expires_ = item.expires_;
            bucket.lru_.splice(bucket.lru_.begin(), bucket.lru_, it->second);
        } else {
            bucket.lru_.splice(bucket.lru_.begin(), pending);
            if (bucket.lru_.size() > bucket.capacity_) {
                bucket.retire(bucket.index_.find(bucket.lru_.back().key_), pending);
            }
        }
        return true;
    }

    void remove(std::string_view key) {
        auto& bucket = select(key);
        shard::entries retired;
        const std::shared_lock guard(generation_mutex_);
        const std::lock_guard lock(bucket.mutex_);
        if (const auto it = bucket.index_.find(key); it != bucket.index_.end()) {
            bucket.retire(it, retired);
        }
    }

    void clear_prefix(std::string_view prefix) {
        shard::entries retired;
        const std::unique_lock guard(generation_mutex_);
        for (auto& bucket : shards_) {
            for (auto it = bucket.index_.begin(); it != bucket.index_.end();) {
                if (it->first.starts_with(prefix)) {
                    bucket.retire(it++, retired);
                } else {
                    ++it;
                }
            }
        }
    }

    void advance(counters& increments) {
        std::optional<counters> retired;
        const std::unique_lock guard(generation_mutex_);
        std::size_t new_keys = 0;
        auto peak = peak_epoch_;
        for (auto& [name, count] : increments) {
            const auto it = generations_.find(name);
            const auto current = it == generations_.end() ? floor_epoch_ : it->second;
            if (current > (std::numeric_limits<std::uint64_t>::max)() - count) {
                throw std::overflow_error("database query cache generation overflow");
            }
            const auto next = current + count;
            if (next > peak) {
                peak = next;
            }
            if (it == generations_.end()) {
                // New nodes transfer directly; existing nodes retain their delta.
                count = next;
                ++new_keys;
            }
        }
        // Bound generation counter cardinality: rolling floor_epoch_ strictly
        // above every existing generation immediately invalidates all prior
        // cached frames and in-flight CAS expectations without losing monotonicity.
        if (new_keys > max_generation_keys_ - generations_.size()) {
            if (peak == (std::numeric_limits<std::uint64_t>::max)()) {
                throw std::overflow_error("database query cache generation overflow");
            }
            // Retire the entire map in constant time; free its nodes after unlock.
            generations_.swap(retired.emplace());
            floor_epoch_ = peak + 1;
            peak_epoch_ = floor_epoch_;
            return;
        }
        // New nodes are already allocated. No partial advance on allocation failure.
        generations_.merge(increments);
        for (const auto& [name, count] : increments) {
            generations_.find(name)->second += count;
        }
        peak_epoch_ = peak;
    }

private:
    [[nodiscard]] shard& select(std::string_view key) noexcept {
        return shards_[std::hash<std::string_view>{}(key) % shards_.size()];
    }

    [[nodiscard]] std::uint64_t generation(std::string_view key) const {
        const auto it = generations_.find(key);
        return it == generations_.end() ? floor_epoch_ : it->second;
    }

    std::vector<shard> shards_;
    std::shared_mutex generation_mutex_;
    counters generations_;
    std::uint64_t floor_epoch_{0};
    // Generations only increase between rollovers, so no rescan is needed.
    std::uint64_t peak_epoch_{0};
    std::size_t max_generation_keys_{65536};
};

// The plugin API returns cold tasks. Own all borrowed inputs and keep the
// backing state alive until the task starts, even if its handle was dropped.
template <typename action_type>
task<std::invoke_result_t<action_type, memory_cache&>> run(std::shared_ptr<memory_cache> cache, operation_options options, action_type action) {
    detail::check_cache_operation(options, operation_deadline(options.timeout_));
    co_return action(*cache);
}

class memory_query_cache_store final : public db_query_cache_store {
public:
    explicit memory_query_cache_store(db_memory_query_cache_options options) :
        cache_(std::make_shared<memory_cache>(options)),
        max_entry_bytes_(options.max_entry_bytes_.value()) {}

    std::string_view backend_name() const noexcept override {
        return "memory";
    }

    std::optional<db_cache_snapshot> get_shared(std::optional<std::string_view> key, std::span<const std::string_view> keys) const override {
        return cache_->read(key, keys);
    }

    task<db_cache_snapshot> get(std::optional<std::string> key, std::vector<std::string> keys, operation_options options) override {
        return run(cache_, std::move(options), [key = std::move(key), keys = std::move(keys)](memory_cache& cache) {
            return cache.read(key, std::span<const std::string>(keys));
        });
    }

    task<void> remove(std::string key, operation_options options) override {
        return run(cache_, std::move(options), [key = std::move(key)](memory_cache& cache) {
            cache.remove(key);
        });
    }

    task<void> remove_many(std::vector<std::string> keys, operation_options options) override {
        return remove_batch(cache_, std::move(keys), std::move(options));
    }

    task<void> clear_prefix(std::string prefix, operation_options options) override {
        return run(cache_, std::move(options), [prefix = std::move(prefix)](memory_cache& cache) {
            cache.clear_prefix(prefix);
        });
    }

    bool accepts_entry_size(std::size_t size, std::size_t) const noexcept override {
        return size <= max_entry_bytes_;
    }

    task<bool> compare_and_set(std::string key, std::string value, timeout_duration ttl, std::vector<db_cache_generation_expectation> expected, operation_options options) override {
        const auto ttl_ms = ceil_milliseconds(ttl.value());
        if (ttl_ms <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("database query cache TTL must be positive");
        }
        if (!accepts_entry_size(value.size(), expected.size())) {
            return run(cache_, std::move(options), [](memory_cache&) {
                return false;
            });
        }
        return run(cache_, std::move(options), [key = std::move(key), value = std::make_shared<const std::string>(std::move(value)), ttl_ms, owned = std::move(expected)](memory_cache& cache) mutable {
            return cache.store(std::move(key), std::move(value), ttl_ms, owned);
        });
    }

    task<void> advance_generations(std::vector<std::string> keys, operation_options options) override {
        counters increments;
        for (auto& key : keys) {
            ++increments[std::move(key)];
        }
        return run(cache_, std::move(options), [increments = std::move(increments)](memory_cache& cache) mutable {
            cache.advance(increments);
        });
    }

private:
    static task<void> remove_batch(std::shared_ptr<memory_cache> cache, std::vector<std::string> keys, operation_options options) {
        // Each removal takes its own shard lock. A stop or deadline can
        // become visible between keys, including during the final removal.
        const operation_deadline deadline(options.timeout_);
        detail::check_cache_operation(options, deadline);
        for (const auto& key : keys) {
            cache->remove(key);
            detail::check_cache_operation(options, deadline);
        }
        co_return;
    }

    std::shared_ptr<memory_cache> cache_;
    std::size_t max_entry_bytes_;
};

}  // namespace

std::shared_ptr<db_query_cache_store> make_memory_query_cache_store(db_memory_query_cache_options options) {
    return std::make_shared<memory_query_cache_store>(options);
}

}  // namespace ruvia
