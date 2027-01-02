#include "mariadb/mariadb_driver.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <errmsg.h>
#include <mysql.h>
#include <mysqld_error.h>

#include "mariadb/mariadb_driver_internal.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/db_result.h"
#include "ruvia/decimal_text.h"
#include "ruvia/worker_ref.h"
#include "sql/execution/db_pipeline.h"
#include "sql/execution/db_pool.h"
#include "sql/execution/db_slot_socket.h"
#include "sql/query/db_sql_lexer.h"
#include "transport/tls/client_tls.h"

namespace ruvia::detail {
namespace {

class mysql_library_env final {
public:
    mysql_library_env() {
        if (mysql_library_init(0, nullptr, nullptr) != 0) {
            throw db_error(backend_error_code::connect_failed, db_driver::mariadb, "failed to initialize the MariaDB client library",
                db_error_info{.kind_ = db_error_kind::connection_lost});
        }
    }

    mysql_library_env(const mysql_library_env&) = delete;
    mysql_library_env& operator=(const mysql_library_env&) = delete;

    ~mysql_library_env() {
        mysql_library_end();
    }
};

void ensure_mysql_library_initialized() {
    static const mysql_library_env library_env;
    (void)library_env;
}

[[nodiscard]] bool set_mysql_timeout(MYSQL& connection, mysql_option option, std::optional<timeout_duration> timeout) noexcept {
    if (!timeout.has_value()) {
        return true;
    }
    unsigned int seconds = 0;
    if (timeout->value().count() > 0) {
        const auto rounded = std::chrono::ceil<std::chrono::seconds>(timeout->value()).count();
        seconds = std::in_range<unsigned int>(rounded) ? static_cast<unsigned int>(rounded) : (std::numeric_limits<unsigned int>::max)();
    }
    return mysql_optionsv(&connection, option, &seconds) == 0;
}

enum class mysql_wait_deadline_source : std::uint8_t {
    none,
    operation,
    driver,
};

struct mysql_wait_deadline final {
    std::optional<std::chrono::steady_clock::time_point> deadline_;
    mysql_wait_deadline_source source_{mysql_wait_deadline_source::none};
};

[[nodiscard]] mysql_wait_deadline select_mysql_wait_deadline(std::optional<std::chrono::steady_clock::time_point> operation_deadline_value, std::optional<std::chrono::steady_clock::time_point> driver_deadline) noexcept {
    if (operation_deadline_value && (!driver_deadline || *operation_deadline_value <= *driver_deadline)) {
        return {*operation_deadline_value, mysql_wait_deadline_source::operation};
    }
    if (driver_deadline) {
        return {*driver_deadline, mysql_wait_deadline_source::driver};
    }
    return {};
}

struct mysql_connection_deleter final {
    void operator()(MYSQL* connection) const noexcept {
        mariadb_driver::close_connection(*connection);
    }
};

using mysql_connection_owner = std::unique_ptr<MYSQL, mysql_connection_deleter>;

[[nodiscard]] db_error mysql_statement_error(mariadb_pool& pool, std::size_t index, std::string_view operation, bool statement_only = false) {
    auto& connection = *pool.slot(index).connection_;
    auto error = mysql_error(connection, operation, backend_error_code::command_failed);
    if (error.code() == backend_error_code::command_failed && !statement_only && (mariadb_connection_failure(mysql_errno(&connection)) || mysql_more_results(&connection) != 0)) {
        pool.close_slot(index);
    }
    return error;
}

struct mysql_unbuffered_res_deleter final {
    void operator()(MYSQL_RES* res) const noexcept {
        discard_unbuffered_result(res);
    }
};

using mysql_unbuffered_res_owner = std::unique_ptr<MYSQL_RES, mysql_unbuffered_res_deleter>;

task<int> exec_mysql_query(mariadb_pool& pool, std::size_t index, std::string_view sql, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    int query_result = 0;
    int status = mysql_real_query_start(&query_result, &connection, sql.data(), static_cast<unsigned long>(sql.size()));
    while (status != 0) {
        status = mysql_real_query_cont(&query_result, &connection, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    co_return query_result;
}

task<void> run_mysql_text_statement(mariadb_pool& pool, std::size_t index, std::string_view sql, const mariadb_statement_classification& classification, const operation_deadline& deadline_value, db_statement_commit* commit = nullptr, bool may_commit_on_error = false) {
    auto& connection = *pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    if (classification.names_session_tracking_) {
        statements.untrack();
    }
    if (classification.calls_routine_) {
        statements.routine_called();
    }
    int query_result = 0;
    if (commit != nullptr) {
        *commit = db_statement_commit::possible;
    }
    int status = mysql_real_query_start(&query_result, &connection, sql.data(), static_cast<unsigned long>(sql.size()));
    while (status != 0) {
        status = mysql_real_query_cont(&query_result, &connection, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    if (query_result != 0) {
        const bool local_infile_refused = mysql_local_infile_refused(connection, classification.exclusive_);
        if (local_infile_refused && commit != nullptr) {
            *commit = db_statement_commit::none;
        } else {
            reject_mariadb_statement(commit, mysql_errno(&connection), may_commit_on_error);
        }
        throw mysql_statement_error(pool, index, "mysql_real_query", local_infile_refused);
    }
}

void populate_mysql_column_names(std::vector<std::string>& names, const MYSQL_FIELD* fields, std::size_t count) {
    if (fields == nullptr || count == 0) {
        throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB result has no field metadata",
            db_error_info{.kind_ = db_error_kind::protocol_mismatch});
    }
    names.reserve(count);
    for (const auto& field : std::span(fields, count)) {
        if (field.name == nullptr) {
            throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB result has an unnamed field",
                db_error_info{.kind_ = db_error_kind::protocol_mismatch});
        }
        names.emplace_back(field.name, static_cast<std::size_t>(field.name_length));
    }
}

task<void> close_mysql_stmt_async(mariadb_pool& pool, std::size_t index, MYSQL_STMT*& stmt, const operation_deadline& deadline_value) {
    auto* closing = stmt;
    my_bool failed = 0;
    int status = mysql_stmt_close_start(&failed, closing);
    while (status != 0) {
        status = mysql_stmt_close_cont(&failed, closing, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    stmt = nullptr;
    if (failed != 0) {
        throw mysql_error(*pool.slot(index).connection_, "mysql_stmt_close", backend_error_code::io_error);
    }
}

task<void> close_retired_mysql_statements(mariadb_pool& pool, std::size_t index, const operation_deadline& deadline_value) {
    auto& statements = pool.slot(index).session_.statements_;
    while (!statements.retired_.empty()) {
        auto*& back = statements.retired_.back();
        try {
            co_await close_mysql_stmt_async(pool, index, back, deadline_value);
        } catch (...) {
            if (back == nullptr) {
                statements.retired_.pop_back();
            }
            throw;
        }
        statements.retired_.pop_back();
    }
}

task<bool> finish_mysql_stmt_results(mariadb_pool& pool, std::size_t index, MYSQL_STMT& stmt, const operation_deadline& deadline_value) {
    bool extra_row_set = false;
    while (mysql_stmt_more_results(&stmt) != 0) {
        int next_result = 0;
        int status = mysql_stmt_next_result_start(&next_result, &stmt);
        while (status != 0) {
            status = mysql_stmt_next_result_cont(&next_result, &stmt, co_await wait_for_mysql(pool, index, status, deadline_value));
        }
        if (next_result > 0) {
            throw mariadb_stmt_error(stmt, "mysql_stmt_next_result");
        }
        if (next_result < 0) {
            break;
        }
        if (mysql_stmt_field_count(&stmt) != 0) {
            extra_row_set = true;
            my_bool failed = 0;
            status = mysql_stmt_free_result_start(&failed, &stmt);
            while (status != 0) {
                status = mysql_stmt_free_result_cont(&failed, &stmt, co_await wait_for_mysql(pool, index, status, deadline_value));
            }
            if (failed != 0) {
                throw mariadb_stmt_error(stmt, "mysql_stmt_free_result", backend_error_code::io_error);
            }
        }
    }
    co_return extra_row_set;
}

[[nodiscard]] std::exception_ptr mariadb_extra_row_set_failure() {
    return std::make_exception_ptr(std::invalid_argument("SQL must not return more than one result set"));
}

template <typename result_type>
task<result_type> run_mysql_statement(
    mariadb_pool& pool,
    std::size_t index,
    std::string_view sql,
    std::span<const db_value> params,
    const operation_deadline& deadline_value,
    db_statement_policy policy,
    db_statement_commit* commit = nullptr) {
    constexpr bool returns_rows = std::is_same_v<result_type, db_rows>;
    constexpr auto intent = returns_rows ? mariadb_statement_intent::query : mariadb_statement_intent::execute;
    validate_mariadb_sql_length(sql.size());
    validate_mariadb_parameters(params);
    auto& slot = pool.slot(index);
    auto& statements = slot.session_.statements_;
    const auto classification = classify_mariadb_statement(sql);
    const bool may_commit_on_error = commit != nullptr &&
        (classification.calls_routine_ || classification.exclusive_ ||
            (mariadb_driver::transaction_open(*slot.connection_) && possible_maria_commit_on_error(sql)));
    if (classification.names_session_tracking_) {
        statements.untrack();
    }

    const auto deliver = [&](mariadb_statement_result& result, db_rows& rows) -> result_type {
        if (commit != nullptr && !result.command_failure_ && (*commit == db_statement_commit::none || classification.previous_commit_ == db_statement_commit::rolled_back)) {
            *commit = classification.previous_commit_ == db_statement_commit::none ? db_statement_commit::pending : classification.previous_commit_;
        }
        if (auto failure = take_mariadb_statement_failure(result, intent)) {
            std::rethrow_exception(failure);
        }
        if constexpr (returns_rows) {
            return std::move(rows);
        } else {
            return make_mysql_exec_result(result.execution_);
        }
    };
    const bool use_cache = (policy == db_statement_policy::cached);
    for (bool may_retry = true;; may_retry = false) {
        std::optional<mariadb_statement_cache::entry_ref> found;
        if (use_cache && classification.preparable_) {
            found = statements.find(sql, params, true);
        }
        if (!found.has_value() && params.empty()) {
            break;
        }
        if (classification.calls_routine_) {
            statements.routine_called();
        }
        auto& connection = *slot.connection_;
        auto output = db_result_access::make_result();
        auto run = found.has_value()
            ? start_mariadb_prepared(statements, *found, params)
            : start_mariadb_transient_prepared(statements, sql, params);
        run.may_commit_on_error_ = may_commit_on_error;
        db_rows* const target_rows = returns_rows ? &output : nullptr;
        while (run.step_ != mariadb_prepared_run::step::done) {
            int status = resume_mariadb_prepared(connection, run, 0, target_rows, commit);
            while (status != 0) {
                status = resume_mariadb_prepared(connection, run, co_await wait_for_mysql(pool, index, status, deadline_value), target_rows, commit);
            }
        }
        if (run.text_) {
            break;
        }
        if (run.stale_ && may_retry && (connection.server_status & SERVER_STATUS_IN_TRANS) == 0) {
            continue;
        }
        co_return deliver(run.result_, output);
    }

    co_await run_mysql_text_statement(pool, index, sql, classification, deadline_value, commit, may_commit_on_error);
    auto& connection = *slot.connection_;
    mariadb_statement_result result{.execution_ = mysql_text_execution(connection)};
    auto output = db_result_access::make_result();
    if (co_await stream_mysql_text_result(pool, index, returns_rows ? &output : nullptr, result.output_failure_, deadline_value)) {
        result.row_sets_ = mariadb_row_set_shape::single;
    }
    if (mysql_more_results(&connection) != 0) {
        if (co_await finish_mysql_results(pool, index, deadline_value)) {
            result.row_sets_ = mariadb_row_set_shape::extra;
        }
    }
    finish_mariadb_statement(connection, commit);
    co_return deliver(result, output);
}

[[nodiscard]] bool session_ended(unsigned int native_code) noexcept {
    switch (native_code) {
        case ER_SERVER_SHUTDOWN:
        case ER_FORCING_CLOSE:
        case ER_ABORTING_CONNECTION:
        case ER_NET_PACKET_TOO_LARGE:
        case ER_NET_READ_ERROR_FROM_PIPE:
        case ER_NET_FCNTL_ERROR:
        case ER_NET_PACKETS_OUT_OF_ORDER:
        case ER_NET_UNCOMPRESS_ERROR:
        case ER_NET_READ_ERROR:
        case ER_NET_READ_INTERRUPTED:
        case ER_NET_ERROR_ON_WRITE:
        case ER_NET_WRITE_INTERRUPTED:
        case ER_NEW_ABORTING_CONNECTION:
        case ER_CONNECTION_KILLED:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] db_error_kind classify_mariadb_error(backend_error_code error_code, unsigned int native_code, std::string_view sql_state) noexcept {
    switch (native_code) {
        case ER_DUP_ENTRY:
        case ER_DUP_ENTRY_WITH_KEY_NAME:
            return db_error_kind::unique_violation;
        case ER_NO_REFERENCED_ROW:
        case ER_NO_REFERENCED_ROW_2:
        case ER_ROW_IS_REFERENCED:
        case ER_ROW_IS_REFERENCED_2:
            return db_error_kind::foreign_key_violation;
        case ER_CONSTRAINT_FAILED:
            return db_error_kind::check_violation;
        case ER_BAD_NULL_ERROR:
        case ER_NO_DEFAULT_FOR_FIELD:
            return db_error_kind::not_null_violation;
        case ER_LOCK_DEADLOCK:
            return db_error_kind::deadlock_detected;
        case ER_LOCK_WAIT_TIMEOUT:
            return db_error_kind::lock_timeout;
        case ER_STATEMENT_TIMEOUT:
            return db_error_kind::statement_timeout;
        case ER_PARSE_ERROR:
        case ER_NO_SUCH_TABLE:
        case ER_BAD_FIELD_ERROR:
        case ER_NO_SUCH_TABLE_IN_ENGINE:
            return db_error_kind::syntax_or_schema_error;
        case ER_DATA_TOO_LONG:
        case ER_TRUNCATED_WRONG_VALUE:
        case ER_TRUNCATED_WRONG_VALUE_FOR_FIELD:
        case ER_WARN_DATA_OUT_OF_RANGE:
            return db_error_kind::data_conversion_error;
        default:
            break;
    }
    if (sql_state == "40001") {
        return db_error_kind::serialization_failure;
    }
    if (sql_state.starts_with("42")) {
        return db_error_kind::syntax_or_schema_error;
    }
    if (sql_state.starts_with("22")) {
        return db_error_kind::data_conversion_error;
    }
    if (error_code != backend_error_code::timeout && session_ended(native_code)) {
        return db_error_kind::connection_lost;
    }
    return default_db_error_kind(error_code);
}

}  // namespace

db_error mysql_socket_error(std::string_view operation, std::error_code error) {
    std::string message(operation);
    if (error) {
        message.append(": ");
        message.append(error_code_text(error));
    }
    return db_error(
        backend_error_code::io_error,
        db_driver::mariadb,
        std::move(message),
        db_error_info{
            .kind_ = db_error_kind::connection_lost,
            .vendor_code_ = error ? std::optional<std::int64_t>(error.value()) : std::nullopt,
        });
}

db_slot_socket::native_socket_type mysql_native_socket(MYSQL& connection) noexcept {
    const auto native = mysql_get_socket(&connection);
    using native_socket_type = std::remove_cv_t<decltype(native)>;
    if (native == static_cast<native_socket_type>(MARIADB_INVALID_SOCKET)) {
        return db_slot_socket::invalid_socket;
    }
    return static_cast<db_slot_socket::native_socket_type>(native);
}

bool mysql_local_infile_refused(MYSQL& connection, bool exclusive) noexcept {
    return exclusive && mysql_errno(&connection) == CR_UNKNOWN_ERROR;
}

void discard_unbuffered_result(void* result_value) noexcept {
    if (auto* raw_result = static_cast<MYSQL_RES*>(result_value); raw_result != nullptr) {
        raw_result->handle = nullptr;
        mysql_free_result(raw_result);
    }
}

db_socket_readiness mysql_status_readiness(int status) noexcept {
    db_socket_readiness wanted = db_socket_readiness::none;
    if ((status & MYSQL_WAIT_READ) != 0) {
        wanted = wanted | db_socket_readiness::read;
    }
    if ((status & MYSQL_WAIT_WRITE) != 0) {
        wanted = wanted | db_socket_readiness::write;
    }
    if ((status & MYSQL_WAIT_EXCEPT) != 0) {
        wanted = wanted | db_socket_readiness::error;
    }
    return wanted;
}

mysql_wait wait_for_mysql(mariadb_pool& pool, std::size_t index, int status, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    const auto operation_deadline_value = deadline_value.deadline();
    if (operation_deadline_value && *operation_deadline_value <= std::chrono::steady_clock::now()) {
        throw pool.timed_out();
    }
    std::optional<std::chrono::steady_clock::time_point> driver_deadline;
    if ((status & MYSQL_WAIT_TIMEOUT) != 0) {
        const auto milliseconds = mysql_get_timeout_value_ms(&connection);
        driver_deadline = deadline_after(std::chrono::milliseconds(milliseconds == 0 ? 1 : milliseconds));
    }
    const auto wanted = mysql_status_readiness(status);

    if (wanted == db_socket_readiness::none) {
        const auto selected_deadline = select_mysql_wait_deadline(operation_deadline_value, driver_deadline);
        if (!selected_deadline.deadline_) {
            throw db_error(backend_error_code::io_error, db_driver::mariadb, "MariaDB requested an unsupported empty wait",
                db_error_info{.kind_ = db_error_kind::connection_lost});
        }
        return mysql_wait{db_driver_socket_wait<mariadb_driver>{pool, pool.sleep(index, selected_deadline.deadline_, deadline_value), selected_deadline.source_ == mysql_wait_deadline_source::operation}};
    }

    const auto native = mysql_native_socket(connection);
    if (native == db_slot_socket::invalid_socket) {
        throw mysql_socket_error("MariaDB returned an invalid socket for an active wait", std::make_error_code(std::errc::bad_file_descriptor));
    }
    const auto selected_deadline = select_mysql_wait_deadline(deadline_value.constrained_by(db_io_timeout(pool.config(), wanted)).deadline(), driver_deadline);
    return mysql_wait{db_driver_socket_wait<mariadb_driver>{pool, pool.wait_socket(index, native, wanted, selected_deadline.deadline_, deadline_value), selected_deadline.source_ == mysql_wait_deadline_source::operation}};
}

mariadb_exec_summary mysql_text_execution(MYSQL& connection) noexcept {
    return {
        .affected_rows_ = static_cast<std::uint64_t>(mysql_affected_rows(&connection)),
        .insert_id_ = static_cast<std::uint64_t>(mysql_insert_id(&connection)),
    };
}

void store_mysql_text_columns(db_rows& output, const MYSQL_FIELD* fields, std::size_t count, std::exception_ptr& failure) {
    try {
        auto& storage = db_result_access::storage(output);
        populate_mysql_column_names(storage.column_names_, fields, count);
        db_result_access::finalize_columns(storage);
    } catch (...) {
        db_result_access::clear(output);
        failure = std::current_exception();
    }
}

void store_mysql_text_row(db_rows& output, const MYSQL_FIELD* fields, std::size_t count, MYSQL_ROW row, const unsigned long* lengths, std::exception_ptr& failure) {
    try {
        append_mysql_text_row(db_result_access::storage(output), fields, count, row, lengths);
    } catch (...) {
        db_result_access::clear(output);
        failure = std::current_exception();
    }
}

// Streams an unbuffered text-protocol result set directly into `*output` (when
// non-null) or drains it in O(1) memory, returning true when the command
// produced a row set.
task<bool> stream_mysql_text_result(mariadb_pool& pool, std::size_t index, db_rows* output, std::exception_ptr& output_failure, const operation_deadline& deadline_value, bool close_on_command_error) {
    auto& connection = *pool.slot(index).connection_;
    if (mysql_field_count(&connection) == 0) {
        if (mysql_errno(&connection) != 0) {
            throw mysql_statement_error(pool, index, "mysql_use_result", !close_on_command_error);
        }
        co_return false;
    }

    clear_mariadb_error(connection);
    mysql_unbuffered_res_owner raw_result(mysql_use_result(&connection));
    if (raw_result == nullptr) {
        throw mysql_statement_error(pool, index, "mysql_use_result", !close_on_command_error);
    }

    const auto field_count = static_cast<std::size_t>(mysql_num_fields(raw_result.get()));
    const auto* fields = mysql_fetch_fields(raw_result.get());
    if (output != nullptr && !output_failure) {
        store_mysql_text_columns(*output, fields, field_count, output_failure);
    }

    for (;;) {
        MYSQL_ROW row = nullptr;
        int status = mysql_fetch_row_start(&row, raw_result.get());
        while (status != 0) {
            status = mysql_fetch_row_cont(&row, raw_result.get(), co_await wait_for_mysql(pool, index, status, deadline_value));
        }
        if (row == nullptr) {
            break;
        }
        if (output != nullptr && !output_failure) {
            store_mysql_text_row(*output, fields, field_count, row, mysql_fetch_lengths(raw_result.get()), output_failure);
        }
    }

    mysql_free_result(raw_result.release());
    if (mysql_errno(&connection) != 0) {
        if (output != nullptr) {
            db_result_access::clear(*output);
        }
        throw mysql_statement_error(pool, index, "mysql_fetch_row", !close_on_command_error);
    }
    co_return true;
}

task<bool> finish_mysql_results(mariadb_pool& pool, std::size_t index, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    bool extra_row_set = false;
    std::exception_ptr output_failure;
    while (mysql_more_results(&connection) != 0) {
        int next_result = 0;
        int status = mysql_next_result_start(&next_result, &connection);
        while (status != 0) {
            status = mysql_next_result_cont(&next_result, &connection, co_await wait_for_mysql(pool, index, status, deadline_value));
        }
        if (next_result != 0) {
            throw mysql_statement_error(pool, index, "mysql_next_result");
        }
        if (co_await stream_mysql_text_result(pool, index, nullptr, output_failure, deadline_value)) {
            extra_row_set = true;
        }
    }
    co_return extra_row_set;
}

std::exception_ptr take_mariadb_statement_failure(mariadb_statement_result& result, mariadb_statement_intent intent) {
    if (result.command_failure_ != nullptr) {
        return std::move(result.command_failure_);
    }
    if (result.row_sets_ == mariadb_row_set_shape::extra) {
        return mariadb_extra_row_set_failure();
    }
    if (result.output_failure_ != nullptr) {
        return std::move(result.output_failure_);
    }
    if (intent == mariadb_statement_intent::query && result.row_sets_ == mariadb_row_set_shape::none) {
        return std::make_exception_ptr(std::invalid_argument("query() requires row-producing SQL"));
    }
    if (intent == mariadb_statement_intent::execute && result.row_sets_ == mariadb_row_set_shape::single) {
        return std::make_exception_ptr(std::invalid_argument("execute() does not accept row-producing SQL"));
    }
    return nullptr;
}

task<void> mariadb_driver::connect(pool_type& pool, std::size_t index, const operation_deadline& deadline_value) {
    const auto& config = pool.config();
    auto& slot = pool.slot(index);
    slot.session_.statements_.clear();
    slot.session_.stream_ = {};

    const std::string resolved_hosts = make_mariadb_resolved_host_list(co_await pool.resolve_host(index, deadline_value));

    ensure_mysql_library_initialized();
    mysql_connection_owner connection(mysql_init(nullptr));
    if (!connection) {
        throw db_error(backend_error_code::connect_failed, db_driver::mariadb, "mysql_init failed",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
    auto& initialized = *connection;
    if (mysql_optionsv(&initialized, MYSQL_OPT_NONBLOCK, nullptr) != 0) {
        throw mysql_error(initialized, "enabling MariaDB non-blocking I/O", backend_error_code::connect_failed);
    }
    if (mysql_optionsv(&initialized, MYSQL_SET_CHARSET_NAME, "utf8mb4") != 0) {
        throw mysql_error(initialized, "configuring MariaDB utf8mb4", backend_error_code::connect_failed);
    }
    if (!set_mysql_timeout(initialized, MYSQL_OPT_CONNECT_TIMEOUT, config.connect_timeout_)) {
        throw mysql_error(initialized, "configuring MariaDB connect timeout", backend_error_code::connect_failed);
    }
    const my_bool reconnect = 0;
    if (mysql_optionsv(&initialized, MYSQL_OPT_RECONNECT, &reconnect) != 0) {
        throw mysql_error(initialized, "disabling MariaDB automatic reconnect", backend_error_code::connect_failed);
    }
    const unsigned int local_infile = 0;
    if (mysql_optionsv(&initialized, MYSQL_OPT_LOCAL_INFILE, &local_infile) != 0) {
        throw mysql_error(initialized, "disabling MariaDB LOCAL INFILE", backend_error_code::connect_failed);
    }

    const bool use_tls = config.tls_.verifies_peer();
    const my_bool enforce_tls = use_tls ? 1 : 0;
    const my_bool disable_mariadb_host_check = 0;
    if (mysql_optionsv(&initialized, MYSQL_OPT_SSL_ENFORCE, &enforce_tls) != 0 ||
        mysql_optionsv(&initialized, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &disable_mariadb_host_check) != 0) {
        throw mysql_error(initialized, "configuring MariaDB TLS policy", backend_error_code::connect_failed);
    }
    if (use_tls) {
        const char* tls_versions = config.tls_.minimum_version_ == tls_version::tls_1_3 ? "TLSv1.3" : "TLSv1.2,TLSv1.3";
        if (mysql_optionsv(&initialized, MYSQL_OPT_TLS_VERSION, tls_versions) != 0) {
            throw mysql_error(initialized, "configuring MariaDB TLS versions", backend_error_code::connect_failed);
        }
        if (mysql_optionsv(&initialized, MYSQL_OPT_SSL_CIPHER, tls_cipher_suites) != 0) {
            throw mysql_error(initialized, "configuring MariaDB TLS ciphers", backend_error_code::connect_failed);
        }
    }

    pool.require_connecting(index, deadline_value);
    const unsigned long flags = use_tls ? static_cast<unsigned long>(CLIENT_SSL) : 0UL;
    const char* db_name = config.database_.empty() ? nullptr : config.database_.c_str();
    MYSQL* connected = nullptr;
    int status = 0;
    slot.connection_ = connection.release();
    {
        native_tls_context_scope tls_scope(borrowed_text(config.host_), pool.tls_storage());
        status = mysql_real_connect_start(
            &connected,
            slot.connection_,
            resolved_hosts.c_str(),
            config.username_.c_str(),
            config.password_.c_str(),
            db_name,
            config.port_,
            nullptr,
            flags);
        tls_scope.rethrow_failure();
    }
    pool.require_connecting(index, deadline_value);
    while (status != 0) {
        const auto ready = co_await wait_for_mysql(pool, index, status, deadline_value);
        pool.require_connecting(index, deadline_value);
        {
            native_tls_context_scope tls_scope(borrowed_text(config.host_), pool.tls_storage());
            status = mysql_real_connect_cont(&connected, slot.connection_, ready);
            tls_scope.rethrow_failure();
        }
        pool.require_connecting(index, deadline_value);
    }
    if (connected == nullptr) {
        throw mysql_error(*slot.connection_, "mysql_real_connect", backend_error_code::connect_failed);
    }
    if (!slot.session_.statements_.observe(*slot.connection_)) {
        throw mysql_error(*slot.connection_, "observing the MariaDB session", backend_error_code::connect_failed);
    }
    if (use_tls && mysql_get_ssl_cipher(slot.connection_) == nullptr) {
        throw db_error(backend_error_code::connect_failed, db_driver::mariadb, "MariaDB refused required TLS",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }

    const auto native = mysql_native_socket(*slot.connection_);
    if (native == db_slot_socket::invalid_socket) {
        throw mysql_socket_error("MariaDB connection has no waitable socket", {});
    }
    if (const auto error = set_db_socket_non_blocking(native); error) {
        throw mysql_socket_error("making MariaDB connection socket non-blocking", error);
    }

    // Enforce UTC session timezone on every newly established connection.
    if (co_await exec_mysql_query(pool, index, "SET time_zone = '+00:00'", deadline_value) != 0) {
        throw mysql_error(*slot.connection_, "setting MariaDB session time_zone to UTC", backend_error_code::connect_failed);
    }

    bool tracked = false;
    if ((slot.connection_->server_capabilities & CLIENT_SESSION_TRACKING) != 0) {
        if (co_await exec_mysql_query(pool, index, mariadb_session_tracking_setup, deadline_value) == 0) {
            tracked = mysql_field_count(slot.connection_) == 0;
        } else if (mariadb_connection_failure(mysql_errno(slot.connection_))) {
            throw mysql_error(*slot.connection_, "turning on MariaDB session tracking", backend_error_code::connect_failed);
        }
    }
    slot.session_.statements_.connected(tracked);
}

}  // namespace ruvia::detail

extern "C" {

static int ruvia_mariadb_refuse_sync_io_wait(my_socket, my_bool, int) noexcept {
    return 0;
}

}  // extern "C"

namespace ruvia::detail {

void mariadb_driver::close_connection(connection_type& connection) noexcept {
    if (const auto native = mysql_native_socket(connection); native != db_slot_socket::invalid_socket) {
        (void)set_db_socket_non_blocking(native);
        (void)mysql_optionsv(&connection, MARIADB_OPT_IO_WAIT, reinterpret_cast<void*>(&ruvia_mariadb_refuse_sync_io_wait));
    }
    mysql_close(&connection);
}

bool mariadb_driver::reusable_connection(connection_type& connection) noexcept {
    unsigned int status = 0;
    if (mysql_native_socket(connection) == db_slot_socket::invalid_socket || connection.status != MYSQL_STATUS_READY || mysql_more_results(&connection) != 0 || mariadb_get_infov(&connection, MARIADB_CONNECTION_SERVER_STATUS, &status) != 0) {
        return false;
    }
    return (status & SERVER_STATUS_IN_TRANS) == 0 && (status & SERVER_STATUS_AUTOCOMMIT) != 0 && (status & SERVER_MORE_RESULTS_EXIST) == 0;
}

bool mariadb_driver::can_rollback_on_drop(connection_type& connection) noexcept {
    unsigned int status = 0;
    return mysql_native_socket(connection) != db_slot_socket::invalid_socket && connection.status == MYSQL_STATUS_READY && mariadb_get_infov(&connection, MARIADB_CONNECTION_SERVER_STATUS, &status) == 0 && (status & SERVER_STATUS_IN_TRANS) != 0 && (status & SERVER_MORE_RESULTS_EXIST) == 0;
}

bool mariadb_driver::transaction_open(connection_type& connection) noexcept {
    return (connection.server_status & SERVER_STATUS_IN_TRANS) != 0;
}

bool mariadb_driver::idle_connection_alive(connection_type& connection) noexcept {
    const auto native = mysql_native_socket(connection);
    return native != db_slot_socket::invalid_socket && peek_db_idle_socket(native) == db_idle_socket_status::quiet;
}

task<db_rows> mariadb_driver::query(pool_type& pool, std::size_t index, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline_value, db_statement_policy policy, db_statement_commit* commit) {
    return run_mysql_statement<db_rows>(pool, index, sql, params, deadline_value, policy, commit);
}

task<db_exec_result> mariadb_driver::execute(pool_type& pool, std::size_t index, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline_value, db_statement_policy policy, db_statement_commit* commit) {
    return run_mysql_statement<db_exec_result>(pool, index, sql, params, deadline_value, policy, commit);
}

task<db_stream_start> mariadb_driver::start_stream(pool_type& pool, std::size_t index, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline_value, db_statement_commit& commit) {
    validate_mariadb_sql_length(sql.size());
    validate_mariadb_parameters(params);
    const auto classification = classify_mariadb_statement(sql);
    auto& slot = pool.slot(index);
    auto& statements = slot.session_.statements_;
    const bool may_commit_on_error = classification.calls_routine_ || classification.exclusive_;
    if (params.empty()) {
        co_await run_mysql_text_statement(pool, index, sql, classification, deadline_value, &commit, may_commit_on_error);
        auto& connection = *slot.connection_;
        try {
            mysql_unbuffered_res_owner result(mysql_use_result(&connection));
            if (result == nullptr) {
                if (mysql_field_count(&connection) != 0 || mysql_errno(&connection) != 0) {
                    throw mysql_error(connection, "mysql_use_result", backend_error_code::command_failed);
                }
                db_stream_start empty;
                empty.returns_rows_ = false;
                co_return empty;
            }
            db_stream_start start;
            populate_mysql_column_names(start.column_names_, mysql_fetch_fields(result.get()), mysql_num_fields(result.get()));
            slot.session_.stream_ = {result.release(), nullptr, &statements};
            start.result_ = &slot.session_.stream_;
            co_return start;
        } catch (...) {
            pool.close_slot(index);
            throw;
        }
    }

    if (classification.names_session_tracking_) {
        statements.untrack();
    }
    if (statements.changed_) {
        statements.invalidate();
    }
    co_await close_retired_mysql_statements(pool, index, deadline_value);
    statements.reserve_retired();
    auto* raw_stmt = mysql_stmt_init(slot.connection_);
    if (raw_stmt == nullptr) {
        throw std::bad_alloc();
    }
    struct stmt_guard final {
        explicit stmt_guard(mariadb_statement_cache& cache, MYSQL_STMT* stmt) noexcept :
            cache_(cache),
            stmt_(stmt) {}
        stmt_guard(const stmt_guard&) = delete;
        stmt_guard& operator=(const stmt_guard&) = delete;

        ~stmt_guard() {
            if (stmt_ != nullptr) {
                if (prepared_on_server_) {
                    cache_.retire(stmt_);
                } else {
                    (void)mysql_stmt_close(stmt_);
                }
                cache_.release_wide_column_buffers();
            }
        }

        mariadb_statement_cache& cache_;
        MYSQL_STMT* stmt_;
        bool prepared_on_server_{false};
    } guard{statements, raw_stmt};

    int failed = 0;
    int status = mysql_stmt_prepare_start(&failed, raw_stmt, sql.data(), static_cast<unsigned long>(sql.size()));
    while (status != 0) {
        guard.prepared_on_server_ = true;
        status = mysql_stmt_prepare_cont(&failed, raw_stmt, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    if (failed != 0) {
        guard.prepared_on_server_ = false;
        throw mariadb_stmt_error(*raw_stmt, "mysql_stmt_prepare");
    }
    guard.prepared_on_server_ = true;
    if (auto bind_failure = bind_mariadb_stmt_params(statements, *raw_stmt, params); bind_failure != nullptr) {
        co_await close_mysql_stmt_async(pool, index, guard.stmt_, deadline_value);
        std::rethrow_exception(bind_failure);
    }
    if (classification.calls_routine_) {
        statements.routine_called();
    }
    commit = db_statement_commit::possible;
    status = mysql_stmt_execute_start(&failed, raw_stmt);
    while (status != 0) {
        status = mysql_stmt_execute_cont(&failed, raw_stmt, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    if (failed != 0) {
        reject_mariadb_statement(&commit, mysql_stmt_errno(raw_stmt), may_commit_on_error);
        throw mariadb_stmt_error(*raw_stmt, "mysql_stmt_execute");
    }
    const auto field_count = static_cast<std::size_t>(mysql_stmt_field_count(raw_stmt));
    if (field_count == 0) {
        const bool extra_row_set = co_await finish_mysql_stmt_results(pool, index, *raw_stmt, deadline_value);
        co_await close_mysql_stmt_async(pool, index, guard.stmt_, deadline_value);
        if (extra_row_set) {
            std::rethrow_exception(mariadb_extra_row_set_failure());
        }
        db_stream_start empty;
        empty.returns_rows_ = false;
        co_return empty;
    }
    auto& connection = *slot.connection_;
    try {
        if (raw_stmt->fields == nullptr || mysql_field_count(&connection) != field_count) {
            throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB stream statement field metadata does not match the result",
                db_error_info{.kind_ = db_error_kind::protocol_mismatch});
        }
        db_stream_start start;
        populate_mysql_column_names(start.column_names_, connection.fields, field_count);
        auto* binds = bind_mariadb_stmt_results(statements, raw_stmt->fields, field_count);
        if (mysql_stmt_bind_result(raw_stmt, binds) != 0) {
            throw mariadb_stmt_error(*raw_stmt, "mysql_stmt_bind_result");
        }
        slot.session_.stream_ = {nullptr, std::exchange(guard.stmt_, nullptr), &statements};
        start.result_ = &slot.session_.stream_;
        co_return start;
    } catch (...) {
        // The connector still links this handle from MYSQL. Let close_slot
        // detach statements before the cache frees their storage.
        statements.retire(std::exchange(guard.stmt_, nullptr));
        pool.close_slot(index);
        throw;
    }
}

task<void> mariadb_driver::close_stream(pool_type& pool, std::size_t index, void*& result_value, const operation_deadline& deadline_value) {
    // Cap how many unread rows close_stream() drains to keep the connection
    // reusable. Large unconsumed streams evict the slot instead of blocking.
    constexpr std::size_t max_close_drain_rows = 64;
    auto* stream = static_cast<mariadb_stream_state*>(result_value);
    if (stream->stmt_ != nullptr) {
        auto* stmt = stream->stmt_;
        auto& statements = *stream->cache_;
        bool drained = false;
        for (std::size_t count = 0; count <= max_close_drain_rows; ++count) {
            int fetched = 0;
            int status = mysql_stmt_fetch_start(&fetched, stmt);
            while (status != 0) {
                status = mysql_stmt_fetch_cont(&fetched, stmt, co_await wait_for_mysql(pool, index, status, deadline_value));
            }
            if (fetched == MYSQL_NO_DATA) {
                drained = true;
                break;
            }
            if (fetched != 0 && fetched != MYSQL_DATA_TRUNCATED) {
                statements.release_wide_column_buffers();
                throw mariadb_stmt_error(*stmt, "mysql_stmt_fetch");
            }
        }
        if (!drained) {
            discard_stream(std::exchange(result_value, nullptr));
            pool.close_slot(index);
            co_return;
        }
        statements.release_wide_column_buffers();
        const bool extra_row_set = co_await finish_mysql_stmt_results(pool, index, *stmt, deadline_value);
        co_await close_mysql_stmt_async(pool, index, stream->stmt_, deadline_value);
        result_value = nullptr;
        if (extra_row_set) {
            std::rethrow_exception(mariadb_extra_row_set_failure());
        }
        co_return;
    }

    auto* raw_result = stream->text_result_;
    std::size_t drained_rows = 0;
    while (!raw_result->eof) {
        MYSQL_ROW row = nullptr;
        int status = mysql_fetch_row_start(&row, raw_result);
        while (status != 0) {
            status = mysql_fetch_row_cont(&row, raw_result, co_await wait_for_mysql(pool, index, status, deadline_value));
        }
        if (row == nullptr) {
            break;
        }
        // As for prepared results, the packet after the last allowed row
        // can still be EOF or a server error.
        if (++drained_rows > max_close_drain_rows) {
            discard_stream(std::exchange(result_value, nullptr));
            pool.close_slot(index);
            co_return;
        }
    }
    auto& connection = *pool.slot(index).connection_;
    if (mysql_errno(&connection) != 0) {
        throw mysql_error(connection, "mysql_fetch_row", backend_error_code::command_failed);
    }
    mysql_free_result(raw_result);
    stream->text_result_ = nullptr;
    result_value = nullptr;
    if (mysql_more_results(&connection) != 0) {
        if (co_await finish_mysql_results(pool, index, deadline_value)) {
            std::rethrow_exception(mariadb_extra_row_set_failure());
        }
    }
}

task<db_stream_step> mariadb_driver::read_stream_row(pool_type& pool, std::size_t index, void*& result_value, db_rows_storage& row_storage, const operation_deadline& deadline_value) {
    auto* stream = static_cast<mariadb_stream_state*>(result_value);
    if (stream->stmt_ != nullptr) {
        auto* stmt = stream->stmt_;
        auto& statements = *stream->cache_;
        int fetched = 0;
        int status = mysql_stmt_fetch_start(&fetched, stmt);
        while (status != 0) {
            status = mysql_stmt_fetch_cont(&fetched, stmt, co_await wait_for_mysql(pool, index, status, deadline_value));
        }
        if (fetched == MYSQL_NO_DATA) {
            statements.release_wide_column_buffers();
            const bool extra_row_set = co_await finish_mysql_stmt_results(pool, index, *stmt, deadline_value);
            co_await close_mysql_stmt_async(pool, index, stream->stmt_, deadline_value);
            result_value = nullptr;
            if (extra_row_set) {
                std::rethrow_exception(mariadb_extra_row_set_failure());
            }
            co_return db_stream_step::exhausted;
        }
        if (fetched != 0 && fetched != MYSQL_DATA_TRUNCATED) {
            statements.release_wide_column_buffers();
            throw mariadb_stmt_error(*stmt, "mysql_stmt_fetch");
        }
        const auto field_count = static_cast<std::size_t>(stmt->field_count);
        if (row_storage.column_names_.size() != field_count) {
            throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB stream row does not match its column metadata",
                db_error_info{.kind_ = db_error_kind::protocol_mismatch});
        }
        db_result_access::clear_stream_row(row_storage);
        append_mariadb_stmt_row(statements, row_storage, *stmt);
        co_return db_stream_step::row;
    }

    auto* raw_result = stream->text_result_;
    MYSQL_ROW row = nullptr;
    int status = mysql_fetch_row_start(&row, raw_result);
    while (status != 0) {
        status = mysql_fetch_row_cont(&row, raw_result, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    if (row == nullptr) {
        auto& connection = *pool.slot(index).connection_;
        if (mysql_errno(&connection) != 0) {
            throw mysql_error(connection, "mysql_fetch_row", backend_error_code::command_failed);
        }
        mysql_free_result(raw_result);
        stream->text_result_ = nullptr;
        result_value = nullptr;
        if (mysql_more_results(&connection) != 0 && co_await finish_mysql_results(pool, index, deadline_value)) {
            std::rethrow_exception(mariadb_extra_row_set_failure());
        }
        co_return db_stream_step::exhausted;
    }
    const auto field_count = static_cast<std::size_t>(mysql_num_fields(raw_result));
    if (row_storage.column_names_.size() != field_count) {
        throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB row is missing field metadata or lengths",
            db_error_info{.kind_ = db_error_kind::protocol_mismatch});
    }
    db_result_access::clear_stream_row(row_storage);
    append_mysql_text_row(row_storage, mysql_fetch_fields(raw_result), field_count, row, mysql_fetch_lengths(raw_result));
    co_return db_stream_step::row;
}

void mariadb_driver::discard_stream(void* result) noexcept {
    if (result == nullptr) {
        return;
    }
    auto* stream = static_cast<mariadb_stream_state*>(result);
    if (stream->text_result_ != nullptr) {
        discard_unbuffered_result(std::exchange(stream->text_result_, nullptr));
    }
    if (stream->stmt_ != nullptr) {
        stream->cache_->retire(std::exchange(stream->stmt_, nullptr));
        stream->cache_->release_wide_column_buffers();
    }
}

void validate_mariadb_sql_length(std::size_t length) {
    if (length > (std::numeric_limits<unsigned long>::max)()) {
        throw std::length_error("MariaDB SQL is too large for the client API");
    }
}

db_error mariadb_error(std::string_view operation, unsigned int native_code, const char* sql_state, const char* message, backend_error_code error_code) {
    const bool library_text = error_code == backend_error_code::connect_failed || native_code == 0 || (native_code >= CR_MIN_ERROR && native_code <= CR_MAX_ERROR) || (native_code >= CER_MIN_ERROR && native_code <= CER_MAX_ERROR);
    if (error_code == backend_error_code::command_failed && (native_code == CR_SERVER_GONE_ERROR || native_code == CR_SERVER_LOST || native_code == CR_ERR_NET_READ || native_code == CR_ERR_NET_WRITE || session_ended(native_code))) {
        error_code = backend_error_code::io_error;
    }
    const std::string_view state_view = (sql_state != nullptr && sql_state[0] != '\0') ? std::string_view(sql_state) : std::string_view{};
    const std::string_view server_msg_view = (message != nullptr && message[0] != '\0') ? std::string_view(message) : std::string_view{};
    const std::string_view message_view = library_text ? server_msg_view : std::string_view{};
    std::array<char, max_decimal_size> digits;
    const std::string_view code_view = native_code != 0 ? format_decimal(digits, static_cast<std::uint64_t>(native_code)) : std::string_view{};
    std::string error;
    error.reserve(operation.size() + 7U + (code_view.empty() ? 0U : 9U + code_view.size()) + (state_view.empty() ? 0U : 12U + state_view.size()) + (message_view.empty() ? 0U : 2U + message_view.size()));
    error.append(operation);
    error.append(" failed");
    if (!code_view.empty()) {
        error.append(" [errno=");
        error.append(code_view);
        error.push_back(']');
    }
    if (!state_view.empty()) {
        error.append(" [sqlstate=");
        error.append(state_view);
        error.push_back(']');
    }
    if (!message_view.empty()) {
        error.append(": ");
        error.append(message_view);
    }
    return db_error(
        error_code,
        db_driver::mariadb,
        error,
        db_error_info{
            .kind_ = classify_mariadb_error(error_code, native_code, state_view),
            .vendor_code_ = native_code == 0 ? std::nullopt : std::optional<std::int64_t>(static_cast<std::int64_t>(native_code)),
            .sqlstate_ = state_view,
            .server_message_ = server_msg_view,
        });
}

void clear_mariadb_error(st_mysql& connection) noexcept {
    connection.net.last_errno = 0;
    connection.net.last_error[0] = '\0';
    std::memcpy(connection.net.sqlstate, "00000", 6);
}

db_error mysql_error(st_mysql& connection, std::string_view operation, backend_error_code error_code) {
    return mariadb_error(operation, mysql_errno(&connection), mysql_sqlstate(&connection), mysql_error(&connection), error_code);
}

bool mariadb_connection_failure(unsigned int native_code) noexcept {
    return native_code == 0 || (native_code >= CR_MIN_ERROR && native_code <= CR_MAX_ERROR) || (native_code >= CER_MIN_ERROR && native_code <= CER_MAX_ERROR) || session_ended(native_code);
}

// ERR packets carry no transaction status. Ordinary DML doesn't implicitly
// commit, but DDL/control SQL and routines can commit before returning an ERR.
bool possible_maria_commit_on_error(std::string_view sql) noexcept {
    const auto keyword = leading_sql_keyword(sql, db_driver::mariadb);
    return sql.find("/*!") != sql.npos || sql.find("/*M!") != sql.npos ||
        !(sql_ascii_iequals(keyword, "SELECT") || sql_ascii_iequals(keyword, "INSERT") ||
            sql_ascii_iequals(keyword, "UPDATE") || sql_ascii_iequals(keyword, "DELETE") ||
            sql_ascii_iequals(keyword, "REPLACE") || sql_ascii_iequals(keyword, "WITH"));
}

void reject_mariadb_statement(db_statement_commit* commit, unsigned int native_code, bool may_have_committed) noexcept {
    if (commit != nullptr && !may_have_committed && !mariadb_connection_failure(native_code)) {
        *commit = db_statement_commit::none;
    }
}

void finish_mariadb_statement(const st_mysql& connection, db_statement_commit* commit) noexcept {
    if (commit != nullptr) {
        *commit = (connection.server_status & SERVER_STATUS_IN_TRANS) != 0 ? db_statement_commit::none : db_statement_commit::confirmed;
    }
}

}  // namespace ruvia::detail
