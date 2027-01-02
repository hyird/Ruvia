#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "postgresql/postgresql_codec.h"
#include "ruvia/db_result.h"
#include "sql/execution/db_config_storage.h"
#include "sql/execution/db_pipeline.h"
#include "sql/execution/db_slot_socket.h"
#include "sql/execution/db_statement_cache.h"

struct pg_conn;
struct pg_result;

namespace ruvia::detail {

// Builds a structured error from a libpq connection / result diagnostic.
// Server primary messages are carried on db_error_info::server_message_ rather
// than embedded into what() to avoid leaking row values in generic exception logs.
[[nodiscard]] db_error postgresql_error(const pg_conn& connection, std::string_view operation, backend_error_code code, const pg_result* result = nullptr);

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
    db_statement_commit boundary_{db_statement_commit::none};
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
