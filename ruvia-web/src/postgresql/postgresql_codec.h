#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/db_result.h"
#include "ruvia/model_scalars.h"

struct pg_result;

namespace ruvia::detail {

void append_unescaped_postgresql_bytea(db_rows_storage& storage, std::string_view text);

// 强类型标量以二进制绑定；UTC 时间戳、文本、超出 int64_t 的整数与需由
// SQL 上下文定型的参数不指定 OID，采用服务器目标类型的文本输入函数。
struct postgresql_params final {
    static constexpr std::size_t inline_capacity = 4;
    static constexpr std::size_t inline_scratch_size = 64;
    static constexpr std::size_t value_slot_size = 48;

    postgresql_params() noexcept = default;
    explicit postgresql_params(std::span<const db_value> params);
    postgresql_params(const postgresql_params&) = delete;
    postgresql_params& operator=(const postgresql_params&) = delete;
    postgresql_params(postgresql_params&& other) noexcept;
    postgresql_params& operator=(postgresql_params&&) = delete;

    // Validates parameters and populates only the OID vector for statement-cache probing.
    void encode_types(std::span<const db_value> params);
    // Encodes parameter types, pointers, lengths, and formats, reusing any retained heap buffers.
    void encode(std::span<const db_value> params);

    [[nodiscard]] int count() const noexcept {
        return static_cast<int>(count_);
    }

    [[nodiscard]] const char* const* values() const noexcept {
        if (count_ == 0) {
            return nullptr;
        }
        return count_ <= inline_capacity ? inline_values_.data() : heap_values_.data();
    }

    [[nodiscard]] const unsigned int* types() const noexcept {
        if (count_ == 0) {
            return nullptr;
        }
        return count_ <= inline_capacity ? inline_types_.data() : heap_types_.data();
    }

    [[nodiscard]] const int* lengths() const noexcept {
        if (count_ == 0) {
            return nullptr;
        }
        return count_ <= inline_capacity ? inline_lengths_.data() : heap_lengths_.data();
    }

    [[nodiscard]] const int* formats() const noexcept {
        if (count_ == 0) {
            return nullptr;
        }
        return count_ <= inline_capacity ? inline_formats_.data() : heap_formats_.data();
    }

    [[nodiscard]] std::span<const unsigned int> type_span() const noexcept {
        return {types(), count_};
    }

    std::size_t count_{0};
    std::array<char, inline_scratch_size> inline_scratch_{};
    std::array<const char*, inline_capacity> inline_values_{};
    std::array<unsigned int, inline_capacity> inline_types_{};
    std::array<int, inline_capacity> inline_lengths_{};
    std::array<int, inline_capacity> inline_formats_{};
    std::array<std::uint8_t, inline_capacity> inline_scratch_offsets_{};
    std::uint8_t inline_scratch_mask_{0};
    std::vector<char> heap_scratch_;
    std::vector<const char*> heap_values_;
    std::vector<unsigned int> heap_types_;
    std::vector<int> heap_lengths_;
    std::vector<int> heap_formats_;
};

// PostgreSQL text input uses a BC suffix and permits years wider than four digits.
using pg_temporal_buffer = std::span<char, postgresql_params::value_slot_size>;
[[nodiscard]] std::string_view encode_pg_date(pg_temporal_buffer slot, civil_date value);
[[nodiscard]] std::string_view encode_pg_timestamp(pg_temporal_buffer slot, utc_microseconds value);

// Server-side named statement entry storing the prepared statement name alongside
// the expected Describe column OIDs and verified pool DDL epoch.
using postgresql_statement_name = std::array<char, 39>;

[[nodiscard]] postgresql_statement_name make_postgresql_statement_name(std::string_view sql, std::span<const unsigned int> types);

[[nodiscard]] db_error postgresql_protocol_failure(std::string_view message);
[[nodiscard]] std::uint64_t postgresql_affected_rows(pg_result& result_value) noexcept;
[[nodiscard]] std::size_t postgresql_field_count(const pg_result& result_value);
void populate_postgresql_column_names(std::vector<std::string>& column_names, pg_result& result_value, std::size_t field_count);
[[nodiscard]] bool pg_supports_binary_oid(unsigned int oid) noexcept;
[[nodiscard]] bool postgresql_column_oids_match(const pg_result& result_value, std::span<const unsigned int> expected);
void materialize_result_storage(db_rows& output, pg_result& result_value);
void materialize_stream_single_row(pg_result& result_value, db_rows_storage& row_storage);

}  // namespace ruvia::detail
