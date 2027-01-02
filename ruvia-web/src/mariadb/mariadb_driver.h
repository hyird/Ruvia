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

#include "ruvia/db_result.h"
#include "sql/execution/db_config_storage.h"
#include "sql/execution/db_pipeline.h"
#include "sql/execution/db_slot_socket.h"
#include "sql/execution/db_statement_cache.h"

struct st_mysql;
struct st_mysql_res;
struct st_mysql_stmt;
struct st_mysql_field;
struct st_mysql_bind;

namespace ruvia::detail {

// Builds a structured error from what libmariadb reports. A command_failed
// whose cause ended the connection is promoted to io_error. Server message
// text is stored on db_error_info::server_message_ rather than what() for SQL
// errors to avoid leaking row values in generic exception messages.
[[nodiscard]] db_error mariadb_error(std::string_view operation, unsigned int native_code, const char* sql_state, const char* message, backend_error_code code);
[[nodiscard]] db_error mysql_error(st_mysql& connection, std::string_view operation, backend_error_code code);
void clear_mariadb_error(st_mysql& connection) noexcept;

[[nodiscard]] bool mariadb_connection_failure(unsigned int native_code) noexcept;
[[nodiscard]] bool possible_maria_commit_on_error(std::string_view sql) noexcept;
void reject_mariadb_statement(db_statement_commit* commit, unsigned int native_code, bool may_have_committed) noexcept;
void finish_mariadb_statement(const st_mysql& connection, db_statement_commit* commit) noexcept;

void validate_mariadb_sql_length(std::size_t length);
void validate_mariadb_parameters(std::span<const db_value> params);

struct mariadb_statement_classification final {
    bool exclusive_{false};
    bool calls_routine_{false};
    // A statement can end a transaction and start another without clearing IN_TRANS.
    db_statement_commit previous_commit_{db_statement_commit::none};
    bool names_session_tracking_{false};
    bool preparable_{true};
};

[[nodiscard]] mariadb_statement_classification classify_mariadb_statement(std::string_view sql) noexcept;

// Storage a bound parameter points at for the length of a prepared execution.
struct mariadb_param_value final {
    long long signed_integer_{0};
    unsigned long long unsigned_integer_{0};
    double real_{0.0};
    std::array<char, 64> buffer_{};
    signed char flag_{0};
};

// Fixed-width and short-value inline storage of one result column between
// mysql_stmt_fetch() and decoding; wider variable-length values stream directly
// into db_rows_storage (or the cache's shared 64 KiB-capped scratch buffer).
struct alignas(8) mariadb_column final {
    static constexpr std::size_t inline_capacity = 64;

    std::array<char, inline_capacity> inline_buffer_{};
    unsigned long length_{0};
    char null_{0};
    char error_{0};
};

struct mariadb_statement final {
    st_mysql_stmt* statement_{nullptr};
    std::size_t key_hash_{0};
};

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
    char empty_parameter_{'\0'};
    std::vector<unsigned int> types_;
    std::vector<st_mysql_bind> binds_;
    std::vector<mariadb_param_value> values_;
    std::vector<mariadb_column> columns_;
    std::string column_scratch_;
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

inline constexpr std::size_t mariadb_pipeline_send_budget = 64 * 1024;
inline constexpr std::size_t mariadb_pipeline_batch_limit = 16;

enum class mariadb_row_set_shape : std::uint8_t {
    none,
    single,
    extra,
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
        fetching,
        resetting,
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
    int fetched_{0};
    st_mysql_stmt* closing_{nullptr};
    mariadb_statement_result result_{};
    bool names_changed_{false};
    bool stale_{false};
    bool text_{false};
    bool may_commit_on_error_{false};
};

[[nodiscard]] mariadb_prepared_run start_mariadb_prepared(mariadb_statement_cache& cache, mariadb_statement_cache::entry_ref statement, std::span<const db_value> params) noexcept;
[[nodiscard]] mariadb_prepared_run start_mariadb_transient_prepared(mariadb_statement_cache& cache, std::string_view sql, std::span<const db_value> params);
[[nodiscard]] int resume_mariadb_prepared(st_mysql& connection, mariadb_prepared_run& run, int ready, db_rows* output, db_statement_commit* commit);
void abandon_mariadb_prepared(mariadb_prepared_run& run) noexcept;

[[nodiscard]] std::exception_ptr bind_mariadb_stmt_params(mariadb_statement_cache& cache, st_mysql_stmt& statement, std::span<const db_value> params);
[[nodiscard]] st_mysql_bind* bind_mariadb_stmt_results(mariadb_statement_cache& cache, const st_mysql_field* fields, std::size_t count);
void append_mysql_text_row(db_rows_storage& storage, const st_mysql_field* fields, std::size_t field_count, char** row, const unsigned long* lengths);
void append_mariadb_stmt_row(mariadb_statement_cache& cache, db_rows_storage& storage, st_mysql_stmt& statement);
[[nodiscard]] db_error mariadb_stmt_error(st_mysql_stmt& statement, std::string_view operation, backend_error_code code = backend_error_code::command_failed);

struct mariadb_driver;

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
    fetch_rows,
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
        st_mysql_res* streaming_{nullptr};
        char** current_row_{nullptr};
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
        db_statement_policy policy_;
    };

    [[nodiscard]] static statement_type prepare(std::string_view sql, std::span<const db_value> params, db_statement_policy policy);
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
