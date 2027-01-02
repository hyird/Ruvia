#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/db_config.h"
#include "ruvia/db_result.h"
#include "ruvia/operation_options.h"
#include "sql/query/db_query_plan.h"

namespace ruvia::detail {

inline constexpr std::string_view db_cache_generation_prefix = "gen:";
inline constexpr std::string_view db_cache_global_generation_tag = "__global__";
inline constexpr std::string_view db_cache_id_generation_tag_prefix = "id:";
// Keep generation counters shared across deployments, but never read an
// entry written by a deployment with different wire/dependency semantics.
inline constexpr std::string_view db_cache_id_entry_prefix = "v5:id:";
inline constexpr std::string_view db_cache_sql_entry_prefix = "v5:sql:";
inline constexpr std::size_t db_cache_digest_text_bytes = 64U;

struct validated_cache_frame final {
    bool tags_match_{false};
    std::size_t row_count_{0};
    std::size_t col_count_{0};
    std::string_view columns_bytes_{};
    std::string_view text_arena_{};
    std::string_view byte_arena_{};
    std::string_view decimals_bytes_{};
    std::string_view cells_bytes_{};
};

struct db_cache_id_invalidation_keys final {
    std::vector<std::string> shape_keys_{};
    std::vector<std::string> id_gen_keys_{};
};

inline void dedup_sorted_tags(std::vector<std::string>& tags) {
    std::ranges::sort(tags);
    const auto [first, last] = std::ranges::unique(tags);
    tags.erase(first, last);
}

[[noreturn]] inline void throw_db_cache_timeout() {
    throw db_error(backend_error_code::timeout, std::nullopt, "database query cache operation timed out");
}

inline void check_cache_operation(const operation_options& options, const operation_deadline& deadline) {
    if (options.stop_token_.stop_requested()) {
        throw db_error(backend_error_code::cancelled, std::nullopt, "database query cache operation cancelled");
    }
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
}

[[nodiscard]] inline operation_options remaining_cache_options(const operation_options& base, const operation_deadline& timeout) {
    check_cache_operation(base, timeout);
    return db_remaining_options(base, timeout);
}

[[nodiscard]] db_rows clone_db_rows(const db_rows& source);

[[nodiscard]] std::size_t compute_db_cache_entry_size(
    std::span<const std::string> entry_tags,
    const db_rows& rows);

[[nodiscard]] std::string encode_db_cache_entry(
    std::span<const std::string> entry_tags,
    std::span<const std::uint64_t> generations,
    const db_rows& rows,
    std::size_t exact_size);

[[nodiscard]] std::optional<validated_cache_frame> validate_db_cache_frame(
    std::string_view raw_bytes,
    std::span<const std::string> expected_tags,
    std::span<const std::uint64_t> current_generations);

[[nodiscard]] db_rows materialize_cached_rows(const validated_cache_frame& frame, std::shared_ptr<const std::string> shared_frame);

[[nodiscard]] std::optional<std::string> try_extract_id_generation_tag(
    std::string_view prefix,
    std::string_view cache_key);

[[nodiscard]] db_cache_id_invalidation_keys build_db_cache_id_invalidation_keys(
    std::string_view prefix,
    std::span<const std::string_view> ids);

// Returns false when the SQL contains ambiguous constructs that prevent safe caching.
[[nodiscard]] bool extract_sql_read_tags(
    std::string_view cursor,
    std::vector<std::string>& out_tags,
    db_driver dialect = db_driver::unspecified);

}  // namespace ruvia::detail
