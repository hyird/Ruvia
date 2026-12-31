#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "ruvia/capability_scope.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"

namespace ruvia {

class request_io_metrics;

namespace detail {
class db_query_cache_state;
}  // namespace detail

// Compare the entire stamp: a namespace-wide invalidation also affects this table.
struct db_table_generation final {
    std::uint64_t global_{};
    std::uint64_t table_{};

    bool operator==(const db_table_generation&) const = default;
};

class db_query_result_cache final {
public:
    db_query_result_cache(const db_query_result_cache& other) noexcept;
    db_query_result_cache& operator=(const db_query_result_cache&) = delete;
    // Synchronous, scoped to this alias; nullopt if the store requires I/O.
    [[nodiscard]] std::optional<db_table_generation> table_generation(std::string_view table) const;
    // Removes the entries cached under each id passed to with_cache(), including the
    // get_first/get_exists/get_count results a repository builder derived from it.
    // Both ids and tags are consumed before returning the cold task.
    [[nodiscard]] task<void> remove(std::span<const std::string_view> ids) const;
    template <typename... ids_type>
        requires(sizeof...(ids_type) > 0 && (std::convertible_to<ids_type&&, std::string_view> && ...))
    [[nodiscard]] task<void> remove(ids_type&&... ids) const {
        const std::string_view views[]{std::string_view(ids)...};
        return remove(std::span<const std::string_view>(views));
    }
    task<void> remove(std::initializer_list<std::string_view>) const = delete;
    [[nodiscard]] task<void> invalidate_tags(std::span<const std::string_view> tags) const;
    template <typename... tags_type>
        requires(sizeof...(tags_type) > 0 && (std::convertible_to<tags_type&&, std::string_view> && ...))
    [[nodiscard]] task<void> invalidate_tags(tags_type&&... tags) const {
        const std::string_view views[]{std::string_view(tags)...};
        return invalidate_tags(std::span<const std::string_view>(views));
    }
    task<void> invalidate_tags(std::initializer_list<std::string_view>) const = delete;
    [[nodiscard]] task<void> clear() const;

private:
    friend class db_executor;
    db_query_result_cache(detail::db_query_cache_state& state_value, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) noexcept;
    void expire_capability() noexcept;
    detail::db_query_cache_state* state_;
    request_io_metrics* io_metrics_;
    operation_options options_;
    stop_token request_stop_;
    ::ruvia::capability_registration<&db_query_result_cache::expire_capability> registration_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
