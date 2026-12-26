#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "db_test_harness.h"
#include "ruvia/db_client.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_repository.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace query_cache_test {

RUVIA_DB_ENTITY(record, "records", ruvia::db_column<"v", std::string>);

inline constexpr std::string_view cache_id = "item";
inline constexpr std::chrono::milliseconds cache_lifetime = std::chrono::minutes(1);

inline ruvia::task<std::string> read_one(const ruvia::db_executor& ex) {
    const auto row = co_await ex.with_cache({.id_ = cache_id, .duration_ = cache_lifetime}).repository<record>().query_builder().get_first();
    co_return row ? std::string(std::string_view(row->get<"v">())) : std::string("missing");
}

inline ruvia::task<std::vector<std::string>> read_many(const ruvia::db_executor& ex, std::string_view id = cache_id) {
    const auto rows = co_await ex.with_cache({.id_ = id, .duration_ = cache_lifetime}).repository<record>().query_builder().get_many();
    std::vector<std::string> values;
    for (const auto& row : rows) {
        values.emplace_back(std::string_view(row.get<"v">()));
    }
    co_return values;
}

inline ruvia::task<std::string> read_sql_cached(const ruvia::db_executor& ex, std::string_view param) {
    auto q = ex.with_cache({.duration_ = cache_lifetime}).repository<record>().query_builder();
    q.where(record::column<"v">() == param);
    const auto row = co_await q.get_first();
    co_return row ? std::string(std::string_view(row->get<"v">())) : std::string("missing");
}

inline std::string first_cell_str(const ruvia::db_rows& rows) {
    return rows.front()[0].as<std::string>().value();
}

struct read_outcome final {
    std::string value_{};
    std::optional<std::error_code> error_;
    bool done_{false};
};

inline ruvia::task<void> read_sql_into(ruvia::db_executor ex, std::string_view param, read_outcome& out) {
    try {
        out.value_ = co_await read_sql_cached(ex, param);
    } catch (const ruvia::db_error& e) {
        out.error_ = e.code();
    }
    out.done_ = true;
}

inline ruvia::task<void> read_many_into(ruvia::db_executor ex, read_outcome& out) {
    try {
        const auto vals = co_await read_many(ex);
        out.value_ = vals.empty() ? std::string("missing") : vals.front();
    } catch (const ruvia::db_error& e) {
        out.error_ = e.code();
    }
    out.done_ = true;
}

template <typename predicate_type>
inline ruvia::task<void> wait_until(const ruvia::worker_ref& worker, predicate_type ready) {
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        if (std::chrono::steady_clock::now() > give_up) {
            throw std::runtime_error("query cache test condition was not reached");
        }
        (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1));
    }
}

class memory_query_cache_store final : public ruvia::db_query_cache_store {
public:
    explicit memory_query_cache_store(std::optional<std::size_t> max_bytes = std::nullopt) noexcept :
        max_entry_bytes_(max_bytes) {}

    ruvia::task<ruvia::db_cache_snapshot> get(std::optional<std::string_view> key, std::span<const std::string_view> keys, ruvia::operation_options) override {
        return read(std::optional<std::string>(key), std::vector<std::string>(keys.begin(), keys.end()));
    }

    ruvia::task<bool> set(std::string_view key, std::string value, std::chrono::milliseconds ttl, ruvia::operation_options options) override {
        return compare_and_set(key, std::move(value), ttl, {}, std::move(options));
    }

    ruvia::task<void> remove(std::string_view key, ruvia::operation_options) override {
        ++remove_count_;
        std::string k(key);
        if (before_next_remove_) {
            co_await std::exchange(before_next_remove_, {})();
        }
        entries_.erase(k);
    }

    ruvia::task<void> clear_prefix(std::string_view prefix, ruvia::operation_options) override {
        std::erase_if(entries_, [prefix](const auto& item) {
            return item.first.starts_with(prefix);
        });
        co_return;
    }

    [[nodiscard]] bool accepts_entry_size(std::size_t bytes, std::size_t) const noexcept override {
        return !max_entry_bytes_ || bytes <= *max_entry_bytes_;
    }

    ruvia::task<bool> compare_and_set(std::string_view key, std::string value, std::chrono::milliseconds ttl, std::span<const ruvia::db_cache_generation_expectation> expected, ruvia::operation_options) override {
        ++set_count_;
        if (ttl.count() <= 0) {
            throw std::invalid_argument("cache ttl must be positive");
        }
        std::string k(key);
        std::vector<std::pair<std::string, std::uint64_t>> exp;
        exp.reserve(expected.size());
        for (const auto& item : expected) {
            exp.emplace_back(std::string(item.generation_key_), item.expected_generation_);
        }
        if (before_next_set_) {
            co_await std::exchange(before_next_set_, {})();
        }
        for (const auto& [gk, gv] : exp) {
            const auto it = generations_.find(gk);
            if ((it == generations_.end() ? 0 : it->second) != gv) {
                co_return false;
            }
        }
        entries_[std::move(k)] = std::make_shared<const std::string>(std::move(value));
        if (after_next_cas_) {
            co_await std::exchange(after_next_cas_, {})();
        }
        co_return true;
    }

    ruvia::task<void> advance_generations(std::span<const std::string_view> keys, ruvia::operation_options opts) override {
        if (before_next_advance_) {
            std::exchange(before_next_advance_, {})(opts);
        }
        for (const auto key : keys) {
            ++generations_[std::string(key)];
        }
        co_return;
    }

    ruvia::move_only_function<ruvia::task<void>()> before_next_set_, before_next_remove_, after_next_cas_;
    ruvia::move_only_function<void(const ruvia::operation_options&)> before_next_advance_;
    bool fail_next_generation_read_{false};
    std::map<std::string, std::shared_ptr<const std::string>, std::less<>> entries_{};
    std::map<std::string, std::uint64_t, std::less<>> generations_{};
    std::optional<std::size_t> max_entry_bytes_{};
    std::size_t get_count_{0}, set_count_{0}, remove_count_{0};

private:
    ruvia::task<ruvia::db_cache_snapshot> read(std::optional<std::string> key, std::vector<std::string> keys) {
        ruvia::db_cache_snapshot result;
        if (key) {
            ++get_count_;
            if (const auto it = entries_.find(*key); it != entries_.end()) {
                result.value_ = it->second;
            }
        }
        if (std::exchange(fail_next_generation_read_, false)) {
            throw std::runtime_error("cache generations unavailable");
        }
        result.generations_.reserve(keys.size());
        for (const auto& name : keys) {
            const auto it = generations_.find(name);
            result.generations_.push_back(it == generations_.end() ? 0 : it->second);
        }
        co_return result;
    }
};

template <typename callback_type>
inline void run_cached_client(const ruvia::db_config& cfg, std::shared_ptr<ruvia::db_query_cache_store> store, ruvia::db_cache_config cache_cfg, callback_type&& cb) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment att(io);
    ruvia::db_client client(att.loop(), cfg, std::move(store), cache_cfg);
    ruvia::test::drive_backend_client(att, client, std::forward<callback_type>(cb));
}

template <typename callback_type>
inline void run_cached_client(const ruvia::db_config& cfg, callback_type&& cb) {
    run_cached_client(cfg, std::make_shared<memory_query_cache_store>(), ruvia::db_cache_config{}, std::forward<callback_type>(cb));
}

}  // namespace query_cache_test
