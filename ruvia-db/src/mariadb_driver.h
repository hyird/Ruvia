#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "db_pipeline.h"
#include "db_slot_socket.h"
#include "db_statement_cache.h"
#include "ruvia/db_executor.h"

struct st_mysql;
struct st_mysql_res;
struct st_mysql_stmt;
struct st_mysql_field;
struct st_mysql_bind;

namespace ruvia::detail {

// Builds the error for a failed driver call from what libmariadb reports for
// it. A command_failed whose cause ended the connection is reported as
// io_error. Server error text can quote row values, so what() carries only
// errno and SQLSTATE for it; client-library and connect text is kept.
[[nodiscard]] db_error mariadb_error(std::string_view operation, unsigned int native_code, const char* sql_state, const char* message, backend_error_code code);
[[nodiscard]] db_error mysql_error(st_mysql& connection, std::string_view operation, backend_error_code code);

// A failed command after which the connection cannot carry another one: the
// client library failed or lost the exchange, or the server ended the session
// or read a packet it did not expect.
[[nodiscard]] bool mariadb_connection_failure(unsigned int native_code) noexcept;

// MariaDB's C API carries SQL and parameter lengths in unsigned long.
void validate_mariadb_sql_length(std::size_t length);
void validate_mariadb_parameters(std::span<const db_value> params);

void free_stored_result(void* result_value) noexcept;

struct mariadb_statement_classification final {
    // LOAD ... LOCAL INFILE or a leading executable comment must run alone on
    // the connection.
    bool exclusive_{false};
    // CALL or a leading executable comment may run a stored procedure.
    bool calls_routine_{false};
    // Whether `sql` names one of the session tracking variables.
    bool names_session_tracking_{false};
    // Whether the statement may be retained in the server-side statement cache
    // (not CALL, LOAD, SET, USE, or a leading executable comment).
    bool preparable_{true};
};

[[nodiscard]] mariadb_statement_classification classify_mariadb_statement(std::string_view sql) noexcept;

// Storage a bound parameter points at for the length of an execution.
union mariadb_param_value {
    long long signed_integer_;
    unsigned long long unsigned_integer_;
    double real_;
    signed char flag_;
};

// Storage of one result column between mysql_stmt_fetch() and decoding.
struct mariadb_column final {
    std::vector<char> buffer_;
    unsigned long length_{0};
    char null_{0};
    char error_{0};
};

struct mariadb_statement final {
    st_mysql_stmt* statement_{nullptr};
    std::size_t key_hash_{0};
};

// Server-side prepared statements of one MariaDB connection.
//
// Parameterized statements (!params.empty()) always execute in the native
// binary protocol (MYSQL_STMT): cached immediately when session tracking is
// active and the statement is preparable, or run as a transient one-shot
// MYSQL_STMT closed right after execution when session state cannot be cached.
// Parameterless statements run via COM_QUERY on first use (and when pipelined
// concurrently on the same connection) and promote to cached MYSQL_STMT on
// their second hit.
class mariadb_statement_cache final {
public:
    using entry_ref = db_statement_entry;

    mariadb_statement_cache();
    ~mariadb_statement_cache();

    mariadb_statement_cache(const mariadb_statement_cache&) = delete;
    mariadb_statement_cache& operator=(const mariadb_statement_cache&) = delete;

    [[nodiscard]] std::optional<entry_ref> find(std::string_view sql, std::span<const db_value> params, bool may_prepare);
    void clear() noexcept;

    [[nodiscard]] bool observe(st_mysql& connection);
    void connected(bool tracked) noexcept;
    void untrack() noexcept;
    void routine_called() noexcept;

    [[nodiscard]] mariadb_statement& entry(entry_ref statement);
    void reserve_retired(std::size_t count = 1);
    void retire(st_mysql_stmt* statement) noexcept;
    void refuse(std::size_t hash) noexcept;
    void refuse(entry_ref statement, std::size_t hash) noexcept;
    [[nodiscard]] bool refused(std::size_t hash) const noexcept;
    void invalidate();
    [[nodiscard]] bool usable() const noexcept;
    void lose_tracking() noexcept;
    void release_wide_column_buffers() noexcept;

    db_statement_cache<mariadb_statement> statements_;
    std::vector<st_mysql_stmt*> retired_;
    st_mysql_stmt* transient_stmt_{nullptr};
    std::string transient_sql_;
    std::array<std::size_t, db_statement_cache<mariadb_statement>::capacity> refused_{};
    std::size_t next_refused_{0};
    bool tracked_{false};
    bool all_variables_{false};
    bool schema_tracked_{false};
    bool untracked_{false};
    bool client_utf8mb4_{true};
    bool connection_utf8mb4_{true};
    bool changed_{false};
    bool verify_{false};
    // Stable, writable storage for zero-length binds.
    char empty_parameter_{'\0'};
    std::vector<unsigned int> types_;
    std::vector<st_mysql_bind> binds_;
    std::vector<mariadb_param_value> values_;
    std::vector<mariadb_column> columns_;
    std::size_t column_bytes_{0};
};

inline constexpr std::string_view mariadb_tracked_variables =
    "sql_mode,old_mode,character_set_client,character_set_connection,character_set_results,time_zone,"
    "div_precision_increment,default_week_format,lc_time_names,max_sort_length,group_concat_max_len,"
    "session_track_system_variables,session_track_schema";

inline constexpr auto mariadb_session_tracking_storage = [] {
    constexpr std::string_view prefix = "SET SESSION session_track_system_variables = '";
    constexpr std::string_view suffix = "', session_track_schema = ON";
    std::array<char, prefix.size() + mariadb_tracked_variables.size() + suffix.size()> statement{};
    auto out = statement.begin();
    for (const auto part : std::array{prefix, mariadb_tracked_variables, suffix}) {
        for (const char byte : part) {
            *out++ = byte;
        }
    }
    return statement;
}();
inline constexpr std::string_view mariadb_session_tracking_setup(mariadb_session_tracking_storage.data(), mariadb_session_tracking_storage.size());

enum class mariadb_row_set_shape : std::uint8_t {
    none,
    single,
    extra,  // At least one row set beyond the one the caller can consume.
};

struct mariadb_exec_summary final {
    std::uint64_t affected_rows_{0};
    std::uint64_t insert_id_{0};
};

struct mariadb_statement_result final {
    std::exception_ptr command_failure_{};
    std::exception_ptr output_failure_{};
    mariadb_exec_summary execution_{};
    mariadb_row_set_shape row_sets_{mariadb_row_set_shape::none};

    [[nodiscard]] mariadb_row_set_shape record_row_set() noexcept {
        row_sets_ = row_sets_ == mariadb_row_set_shape::none ? mariadb_row_set_shape::single : mariadb_row_set_shape::extra;
        return row_sets_;
    }
};

struct mariadb_prepared_run final {
    enum class step : std::uint8_t {
        verifying,
        verified,
        close,
        prepare,
        execute,
        executing,
        storing,
        resetting,
        rows,
        next_result,
        draining,
        close_transient,
        done,
    };

    mariadb_statement_cache* cache_{nullptr};
    std::optional<mariadb_statement_cache::entry_ref> cached_entry_{};
    std::span<const db_value> params_{};
    step step_{step::done};
    bool started_{false};
    st_mysql_stmt* closing_{nullptr};
    mariadb_statement_result result_{};
    bool names_changed_{false};
    bool stale_{false};
    // Only set when a parameterless cached candidate falls back to COM_QUERY.
    bool text_{false};
};

[[nodiscard]] mariadb_prepared_run start_mariadb_prepared(mariadb_statement_cache& cache, mariadb_statement_cache::entry_ref statement, std::span<const db_value> params) noexcept;
[[nodiscard]] mariadb_prepared_run start_mariadb_transient_prepared(mariadb_statement_cache& cache, std::string_view sql, std::span<const db_value> params);
[[nodiscard]] int resume_mariadb_prepared(st_mysql& connection, mariadb_prepared_run& run, int ready);
void take_mariadb_prepared_rows(mariadb_prepared_run& run, db_rows* output);
void abandon_mariadb_prepared(mariadb_prepared_run& run) noexcept;

// Shared helpers for unbuffered parameterized streaming (MYSQL_STMT).
[[nodiscard]] std::exception_ptr bind_mariadb_stmt_params(mariadb_statement_cache& cache, st_mysql_stmt& statement, std::span<const db_value> params);
[[nodiscard]] st_mysql_bind* bind_mariadb_stmt_results(mariadb_statement_cache& cache, const st_mysql_field* fields, std::size_t count, bool unbuffered);
[[nodiscard]] db_field decode_mariadb_stmt_field(st_mysql_stmt& statement, std::size_t index, const st_mysql_field& field, const st_mysql_bind& bind, const mariadb_column& column);
[[nodiscard]] db_error mariadb_stmt_error(st_mysql_stmt& statement, std::string_view operation, backend_error_code code = backend_error_code::command_failed);

struct mariadb_driver;

inline constexpr std::size_t mariadb_pipeline_send_budget = 64 * 1024;

struct mariadb_flight final {
    std::string_view sql_{};
    std::span<const db_value> params_{};
    std::size_t size_{0};
    bool sent_{false};
    bool exclusive_{false};
    bool routine_{false};
    bool preparable_{true};
    bool counted_{false};
};

enum class mariadb_operation : std::uint8_t {
    none,
    send,
    read,
    store,
    next_result,
    prepared,
};

struct mariadb_pipeline_io final {
    using driver_type = mariadb_driver;
    using pool_type = db_pool<mariadb_driver>;
    using state_type = db_pipeline_state<mariadb_pipeline_io>;
    using member_type = db_pipeline_member<mariadb_pipeline_io>;
    using flight_type = mariadb_flight;

    struct group_state final {
        group_state() :
            send_buffer_() {}

        void reset() noexcept;

        mariadb_operation operation_{mariadb_operation::none};
        int status_{0};
        bool done_{false};
        int result_{0};
        st_mysql_res* stored_{nullptr};
        std::size_t sent_{0};
        std::size_t bytes_in_flight_{0};
        bool batched_{false};
        std::string send_buffer_;
        mariadb_statement_result head_result_{};
        mariadb_prepared_run prepared_{};
    };

    struct statement_type final {
        std::string_view sql_;
        std::span<const db_value> params_;
        mariadb_statement_classification classification_{};
    };

    [[nodiscard]] static statement_type prepare(std::string_view sql, std::span<const db_value> params);
    [[nodiscard]] static db_slot_socket::native_socket_type socket(pool_type& pool, std::size_t slot);
    static void open(state_type& state, std::size_t slot);
    [[nodiscard]] static bool queue(state_type& state, std::size_t slot, member_type& member, statement_type& statement, flight_type& flight);
    [[nodiscard]] static bool advance(state_type& state, std::size_t slot, member_type& reader);
    [[nodiscard]] static db_socket_readiness wanted(pool_type& pool, std::size_t slot) noexcept;
    static void exchange(state_type& state, std::size_t slot, db_socket_readiness ready);
    [[nodiscard]] static bool reusable(state_type& state, std::size_t slot) noexcept;
};

struct mariadb_stream_state final {
    st_mysql_res* text_result_{nullptr};
    st_mysql_stmt* stmt_{nullptr};
    mariadb_statement_cache* cache_{nullptr};
};

struct mariadb_session final {
    mariadb_statement_cache statements_;
    db_pipeline_group<mariadb_pipeline_io> pipeline_;
    mariadb_stream_state stream_;
};

}  // namespace ruvia::detail
