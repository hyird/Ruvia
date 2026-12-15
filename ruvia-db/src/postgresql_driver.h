#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "db_config_storage.h"
#include "db_pipeline.h"
#include "db_slot_socket.h"
#include "db_statement_cache.h"
#include "ruvia/db_executor.h"

struct pg_conn;
struct pg_result;

namespace ruvia::detail {

// Builds a structured error from a libpq connection / result diagnostic.
// Server primary messages are carried on db_error_info::server_message_ rather
// than embedded into what() to avoid leaking row values in generic exception logs.
[[nodiscard]] db_error postgresql_error(const pg_conn& connection, std::string_view operation, backend_error_code code, const pg_result* result = nullptr);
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

// Server-side named statement entry storing the prepared statement name alongside
// the expected Describe column OIDs and verified pool DDL epoch.
using postgresql_statement_name = std::array<char, 39>;

enum class postgresql_result_format : std::uint8_t {
    undescribed,
    text,
    binary,
};

struct postgresql_cached_statement final {
    postgresql_statement_name name_{};
    postgresql_result_format result_format_{postgresql_result_format::undescribed};
    std::vector<unsigned int> column_oids_{};
    std::uint64_t verified_ddl_epoch_{0};
};

using postgresql_statement_cache = db_statement_cache<postgresql_cached_statement>;

[[nodiscard]] postgresql_statement_name make_postgresql_statement_name(std::string_view sql, std::span<const unsigned int> types);

struct postgresql_driver;

struct postgresql_flight final {
    std::optional<postgresql_statement_cache::entry_ref> statement_{};
    std::size_t close_evicted_cmds_{0};
    std::size_t close_self_cmds_{0};
    std::size_t prepare_cmds_{0};
    std::size_t describe_cmds_{0};
    std::size_t setup_commands_{0};
    std::uint64_t describe_ddl_epoch_{0};
    bool parses_{false};
};

// What has been read of one flight's results, up to its Sync.
struct postgresql_flight_results final {
    std::size_t command_{0};
    std::uint64_t affected_rows_{0};
    std::optional<db_error> failure_{};
    std::exception_ptr output_failure_{};
    bool statement_failed_{false};
    bool stale_{false};
    bool stale_before_execution_{false};
    bool returned_rows_{false};
    bool parsed_{false};
    bool column_drift_{false};
    bool awaiting_sync_error_boundary_{false};
};

struct postgresql_pipeline_io final {
    using driver_type = postgresql_driver;
    using pool_type = db_pool<postgresql_driver>;
    using state_type = db_pipeline_state<postgresql_pipeline_io>;
    using member_type = db_pipeline_member<postgresql_pipeline_io>;
    using flight_type = postgresql_flight;

    struct group_state final {
        postgresql_flight_results head_results_{};
        // libpq holds output the socket has not accepted yet.
        bool flush_pending_{false};

        void reset() noexcept {
            head_results_ = {};
            flush_pending_ = false;
        }
    };

    // The statement text (kept by its caller), encoded parameters, and caching policy.
    struct statement_type final {
        statement_type(db_c_str_view sql, std::span<const db_value> params, db_statement_policy policy) :
            sql_(sql),
            encoded_(params),
            policy_(policy) {}

        db_c_str_view sql_;
        postgresql_params encoded_;
        db_statement_policy policy_;
    };

    [[nodiscard]] static statement_type prepare(db_c_str_view sql, std::span<const db_value> params, db_statement_policy policy);
    [[nodiscard]] static db_slot_socket::native_socket_type socket(pool_type& pool, std::size_t slot);
    static void open(state_type& state, std::size_t slot);
    [[nodiscard]] static bool queue(state_type& state, std::size_t slot, member_type& member, statement_type& statement, flight_type& flight);
    [[nodiscard]] static bool advance(state_type& state, std::size_t slot, member_type& reader);
    [[nodiscard]] static db_socket_readiness wanted(pool_type& pool, std::size_t slot) noexcept;
    static void exchange(state_type& state, std::size_t slot, db_socket_readiness ready);
    [[nodiscard]] static bool reusable(state_type& state, std::size_t slot) noexcept;
};

struct postgresql_session final {
    postgresql_statement_cache statements_;
    db_pipeline_group<postgresql_pipeline_io> pipeline_;
};

}  // namespace ruvia::detail
