#include "mariadb_driver.h"

#include <errmsg.h>
#include <mysql.h>
#include <mysqld_error.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <coroutine>
#include <cstdarg>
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
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "connection_lifecycle.h"
#include "db_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/db_executor.h"
#include "ruvia/decimal_text.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_header.h"
#include "tls.h"

namespace ruvia::detail {
namespace {

using mariadb_pool = db_pool<mariadb_driver>;

class mysql_library_env final {
public:
    mysql_library_env() {
        if (mysql_library_init(0, nullptr, nullptr) != 0) {
            throw db_error(backend_error_code::connect_failed, db_driver::mariadb, "failed to initialize the MariaDB client library");
        }
    }

    ~mysql_library_env() {
        mysql_library_end();
    }
};

class mysql_thread_env final {
public:
    mysql_thread_env() {
        if (mysql_thread_init() != 0) {
            throw db_error(backend_error_code::connect_failed, db_driver::mariadb, "failed to initialize the MariaDB client thread");
        }
    }

    ~mysql_thread_env() {
        mysql_thread_end();
    }
};

void ensure_mysql_thread_initialized() {
    static mysql_library_env library_env;
    static thread_local mysql_thread_env thread_env;
    (void)library_env;
    (void)thread_env;
}

// libmariadb's own timeouts are whole seconds; a positive millisecond limit
// rounds up so it never expires early.
[[nodiscard]] bool set_mysql_timeout(MYSQL& connection, mysql_option option, std::optional<timeout_duration> timeout) noexcept {
    if (!timeout.has_value()) {
        return true;
    }
    unsigned int seconds = 0;
    if (timeout->value().count() > 0) {
        const auto rounded = std::chrono::ceil<std::chrono::seconds>(timeout->value()).count();
        seconds = std::in_range<unsigned int>(rounded) ? static_cast<unsigned int>(rounded) : std::numeric_limits<unsigned int>::max();
    }
    return mysql_optionsv(&connection, option, &seconds) == 0;
}

// Which deadline ends a MariaDB wait: the operation's, or the timeout
// libmariadb asked for itself.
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

[[nodiscard]] db_error mysql_socket_error(std::string_view operation, std::error_code error) {
    std::string message(operation);
    if (error) {
        message.append(": ");
        message.append(error_code_text(error));
    }
    return db_error(backend_error_code::io_error, db_driver::mariadb, std::move(message), error ? std::optional<std::int64_t>(error.value()) : std::nullopt);
}

[[nodiscard]] db_slot_socket::native_socket_type mysql_native_socket(MYSQL& connection) noexcept {
    const auto native = mysql_get_socket(&connection);
    using native_socket_type = std::remove_cv_t<decltype(native)>;
    if (native == static_cast<native_socket_type>(MARIADB_INVALID_SOCKET)) {
        return db_slot_socket::invalid_socket;
    }
    return static_cast<db_slot_socket::native_socket_type>(native);
}

// Builds the error for a failed statement call. A statement the server
// rejected ends with its error packet, so the connection is idle again and
// the pool keeps it. A failure that leaves the connection unusable
// (mariadb_connection_failure()), or a result the server still has to send,
// leaves its state unknown: the slot is closed here, before the pool sees a
// command_failed it would otherwise keep -- unless the caller knows the
// exchange ended (`statement_only`).
[[nodiscard]] db_error mysql_statement_error(mariadb_pool& pool, std::size_t index, std::string_view operation, bool statement_only = false) {
    auto& connection = *pool.slot(index).connection_;
    auto error = mysql_error(connection, operation, backend_error_code::command_failed);
    if (error.code() == backend_error_code::command_failed && !statement_only && (mariadb_connection_failure(mysql_errno(&connection)) || mysql_more_results(&connection) != 0)) {
        pool.close_slot(index);
    }
    return error;
}

// A LOAD ... LOCAL INFILE whose file libmariadb would not send (it answers
// the server's request only for a command that starts with LOAD, so not one
// behind whitespace or a comment): it sent the server an empty file and read
// its response, which a lost connection would have replaced with its own
// error. Only the statement failed.
[[nodiscard]] bool mysql_local_infile_refused(MYSQL& connection, bool exclusive) noexcept {
    return exclusive && mysql_errno(&connection) == CR_UNKNOWN_ERROR;
}

// An unbuffered result borrows its connection, and mysql_free_result() would
// drain the unread rows through it synchronously, or through a connection
// that close_slot() already freed. Detach it first; the caller closes the
// connection, which discards those rows.
void discard_unbuffered_result(void* result_value) noexcept {
    if (auto* raw_result = static_cast<MYSQL_RES*>(result_value); raw_result != nullptr) {
        raw_result->handle = nullptr;
        mysql_free_result(raw_result);
    }
}

// One MariaDB wait: the mask libmariadb asked for, mapped onto a pool slot
// wait, and the outcome mapped back to the mask libmariadb continues with.
//
// A db_config deadline is this pool's to enforce, not the driver's. Reporting
// its expiry to MariaDB as MYSQL_WAIT_TIMEOUT only works where libmariadb has
// a matching timeout option of its own -- it has one for connect, none for a
// statement -- so a query deadline would be handed over and dropped. Failing
// here instead ends the operation, and the pool closes the connection: the
// statement may still be running server-side, which is exactly what a
// client-side timeout means.
struct mysql_wait final {
    db_driver_socket_wait<mariadb_driver> wait_;

    [[nodiscard]] bool await_ready() {
        return wait_.await_ready();
    }
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> handle) noexcept {
        return wait_.await_suspend(handle);
    }
    [[nodiscard]] int await_resume() {
        const auto wait_result = wait_.resume_raw();
        if (wait_result.expired_) {
            return MYSQL_WAIT_TIMEOUT;
        }
        if (wait_result.error_) {
            throw mysql_socket_error("waiting for MariaDB socket", wait_result.error_);
        }
        switch (wait_result.ready_) {
            case db_socket_readiness::read:
                return MYSQL_WAIT_READ;
            case db_socket_readiness::write:
                return MYSQL_WAIT_WRITE;
            case db_socket_readiness::error:
                return MYSQL_WAIT_EXCEPT;
            default:
                return MYSQL_WAIT_TIMEOUT;
        }
    }
};

[[nodiscard]] db_socket_readiness mysql_status_readiness(int status) noexcept {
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

[[nodiscard]] mysql_wait wait_for_mysql(mariadb_pool& pool, std::size_t index, int status, const operation_deadline& deadline_value) {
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
            throw db_error(backend_error_code::io_error, db_driver::mariadb, "MariaDB requested an unsupported empty wait");
        }
        return mysql_wait{db_driver_socket_wait<mariadb_driver>{pool, pool.sleep(index, selected_deadline.deadline_, deadline_value), selected_deadline.source_ == mysql_wait_deadline_source::operation}};
    }

    const auto native = mysql_native_socket(connection);
    if (native == db_slot_socket::invalid_socket) {
        throw mysql_socket_error("MariaDB returned an invalid socket for an active wait", std::make_error_code(std::errc::bad_file_descriptor));
    }
    // Native MariaDB options round to seconds; enforce the public millisecond
    // limit here, like the shared pipeline and PostgreSQL socket paths.
    const auto selected_deadline = select_mysql_wait_deadline(deadline_value.constrained_by(db_io_timeout(pool.config(), wanted)).deadline(), driver_deadline);
    return mysql_wait{db_driver_socket_wait<mariadb_driver>{pool, pool.wait_socket(index, native, wanted, selected_deadline.deadline_, deadline_value), selected_deadline.source_ == mysql_wait_deadline_source::operation}};
}

task<int> exec_mysql_query(mariadb_pool& pool, std::size_t index, std::string_view sql, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    int query_result = 0;
    int status = mysql_real_query_start(&query_result, &connection, sql.data(), static_cast<unsigned long>(sql.size()));
    while (status != 0) {
        status = mysql_real_query_cont(&query_result, &connection, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    co_return query_result;
}
// The session's client character set, read for a string parameter whose
// escape depends on it (mariadb_escape_needs_charset()).
task<const MARIADB_CHARSET_INFO*> query_mysql_charset(mariadb_pool& pool, std::size_t index, const operation_deadline& deadline_value);

// Nothing else runs on the connection, so the session is current for an
// interpolation that depends on it.
task<void> run_mysql_statement(mariadb_pool& pool, std::size_t index, std::string_view sql, const mariadb_statement_classification& classification, std::span<const db_value> params, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    if (classification.names_session_tracking_) {
        statements.untrack();
    }
    std::string interpolated_sql;
    if (!params.empty()) {
        const auto param_traits = inspect_mariadb_parameters(params);
        const MARIADB_CHARSET_INFO* charset = nullptr;
        if (mariadb_escape_needs_charset(connection, param_traits.has_ambiguous_backslash_)) {
            charset = statements.client_utf8mb4() ? &mariadb_utf8mb4_charset() : co_await query_mysql_charset(pool, index, deadline_value);
        }
        interpolate_sql(connection, sql, params, interpolated_sql, charset);
        sql = interpolated_sql;
    }
    validate_mariadb_sql_length(sql.size());
    if (classification.calls_routine_) {
        statements.routine_called();
    }
    int query_result = 0;
    int status = mysql_real_query_start(&query_result, &connection, sql.data(), static_cast<unsigned long>(sql.size()));
    while (status != 0) {
        status = mysql_real_query_cont(&query_result, &connection, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    if (query_result != 0) {
        throw mysql_statement_error(pool, index, "mysql_real_query", mysql_local_infile_refused(connection, classification.exclusive_));
    }
}

task<MYSQL_RES*> store_mysql_result(mariadb_pool& pool, std::size_t index, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    MYSQL_RES* result_value = nullptr;
    int status = mysql_store_result_start(&result_value, &connection);
    while (status != 0) {
        status = mysql_store_result_cont(&result_value, &connection, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    co_return result_value;
}

task<const MARIADB_CHARSET_INFO*> query_mysql_charset(mariadb_pool& pool, std::size_t index, const operation_deadline& deadline_value) {
    if (co_await exec_mysql_query(pool, index, mariadb_charset_query, deadline_value) != 0) {
        throw mysql_statement_error(pool, index, "reading the MariaDB session character set");
    }
    auto* result = co_await store_mysql_result(pool, index, deadline_value);
    if (result == nullptr) {
        throw mysql_statement_error(pool, index, "reading the MariaDB session character set");
    }
    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> owned(result, &mysql_free_result);
    co_return &mariadb_queried_charset(*result);
}

// A CALL that returns rows ends with a separate status result, and the
// connection refuses every later command until that result has been read.
// Only status results may follow; a further row set is read and dropped so
// the connection is idle when the statement is refused. Returns whether there
// was one.
task<bool> finish_mysql_results(mariadb_pool& pool, std::size_t index, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    bool extra_row_set = false;
    while (mysql_more_results(&connection) != 0) {
        int next_result = 0;
        int status = mysql_next_result_start(&next_result, &connection);
        while (status != 0) {
            status = mysql_next_result_cont(&next_result, &connection, co_await wait_for_mysql(pool, index, status, deadline_value));
        }
        if (next_result != 0) {
            throw mysql_statement_error(pool, index, "mysql_next_result");
        }
        if (mysql_field_count(&connection) != 0) {
            auto* extra = co_await store_mysql_result(pool, index, deadline_value);
            if (extra == nullptr) {
                throw mysql_statement_error(pool, index, "mysql_store_result");
            }
            free_stored_result(extra);
            extra_row_set = true;
        }
    }
    co_return extra_row_set;
}

// Points the rows of a result `output` already owns at its fields.
void materialize_mysql_rows(db_rows& output, MYSQL_RES& raw_result) {
    const auto field_count = static_cast<std::size_t>(mysql_num_fields(&raw_result));
    const auto row_count = static_cast<std::size_t>(mysql_num_rows(&raw_result));
    auto& result_fields = db_result_access::fields(output);
    auto& result_column_names = db_result_access::column_names(output);
    db_result_access::reserve_result(output, row_count, field_count);
    const auto* fields_value = mysql_fetch_fields(&raw_result);
    for (std::size_t i = 0; i < field_count; ++i) {
        result_column_names.emplace_back(fields_value[i].name, static_cast<std::size_t>(fields_value[i].name_length));
    }
    while (auto* row = mysql_fetch_row(&raw_result)) {
        const auto* lengths = mysql_fetch_lengths(&raw_result);
        const auto row_start = result_fields.size();
        for (std::size_t i = 0; i < field_count; ++i) {
            if (row[i] == nullptr) {
                result_fields.push_back(db_result_access::null_field());
                continue;
            }
            result_fields.push_back(db_result_access::borrowed_field(std::string_view(row[i], lengths[i])));
        }
        db_result_access::append_row(output, row_start, field_count);
    }
}

// A failed response of a pipelined statement. The server rejected the
// statement alone, so the next response follows; a failure that leaves the
// connection unusable, or results the server still has to send, leave the
// connection out of step and fail it for every statement on it -- unless the
// caller knows the exchange ended (`statement_only`).
[[nodiscard]] std::exception_ptr mysql_pipelined_failure(MYSQL& connection, std::string_view operation, bool statement_only = false) {
    auto error = mysql_error(connection, operation, backend_error_code::command_failed);
    if (error.code() != backend_error_code::command_failed || (!statement_only && (mariadb_connection_failure(mysql_errno(&connection)) || mysql_more_results(&connection) != 0))) {
        throw error;
    }
    return std::make_exception_ptr(std::move(error));
}

using mariadb_group = db_pipeline_group<mariadb_pipeline_io>;

// Records an operation just started: finished at once, or suspended with the
// wait mask exchange() continues it with.
void start_mysql_operation(mariadb_pipeline_io::group_state& state_value, mariadb_operation operation, int status) noexcept {
    state_value.operation_ = operation;
    state_value.status_ = status;
    state_value.done_ = status == 0;
}

void start_mysql_store(mariadb_pipeline_io::group_state& state_value, MYSQL& connection) noexcept {
    MYSQL_RES* stored = nullptr;
    const int status = mysql_store_result_start(&stored, &connection);
    state_value.stored_ = stored;
    start_mysql_operation(state_value, mariadb_operation::store, status);
}

// After a response of the head statement: its row set, its next result, or
// its end.
void continue_mysql_head(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader, MYSQL& connection);

[[nodiscard]] constexpr db_exec_result make_mysql_exec_result(std::uint64_t affected_rows, std::uint64_t insert_id) noexcept {
    return db_result_access::make_exec_result(affected_rows, insert_id == 0 ? std::nullopt : std::optional<std::uint64_t>(insert_id));
}

void populate_mysql_outcome(db_pipeline_outcome& outcome, const std::exception_ptr& failure, bool extra_row_set, const std::exception_ptr& output_failure, bool returns_rows, bool returned_rows, std::uint64_t affected_rows, std::uint64_t insert_id) {
    outcome.failure_ = mariadb_statement_failure(failure, extra_row_set, output_failure, returns_rows, returned_rows);
    if (outcome.failure_ == nullptr && !returns_rows) {
        outcome.affected_rows_ = affected_rows;
        if (insert_id != 0) {
            outcome.insert_id_ = insert_id;
        }
    }
}
// Hands the head statement's outcome on. Only its first result counts for
// affected rows.
void complete_mysql_head(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader) {
    auto& group = state.group(index);
    auto& data = group.io_;
    auto& head = group.records_[group.head_];
    db_pipeline_outcome outcome;
    if (head.member_ != nullptr) {
        populate_mysql_outcome(outcome, data.head_failure_, data.head_extra_row_set_, data.head_output_failure_, head.returns_rows_, data.head_returned_rows_, data.head_affected_rows_, data.head_insert_id_);
    }
    data.bytes_in_flight_ -= head.flight_.size_;
    --data.sent_;
    data.head_failure_ = nullptr;
    data.head_output_failure_ = nullptr;
    data.head_affected_rows_ = 0;
    data.head_insert_id_ = 0;
    data.head_returned_rows_ = false;
    data.head_extra_row_set_ = false;
    state.complete_head(index, reader, std::move(outcome));
}

// Hands the outcome of the head statement's prepared run on. A statement the
// cache had to drop as stale runs once more outside a transaction; inside
// one it fails, and the transaction's owner decides what follows.
void complete_mysql_prepared_head(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader, MYSQL& connection) {
    auto& group = state.group(index);
    auto& data = group.io_;
    auto& head = group.records_[group.head_];
    auto& run = data.prepared_;
    db_pipeline_outcome outcome;
    if (head.member_ != nullptr) {
        if (run.stale_ && head.member_->may_retry_ && (connection.server_status & SERVER_STATUS_IN_TRANS) == 0) {
            outcome.retry_ = true;
        } else {
            populate_mysql_outcome(outcome, run.failure_, run.extra_row_set_, run.output_failure_, head.returns_rows_, run.returned_rows_, run.affected_rows_, run.insert_id_);
        }
    }
    --data.sent_;
    data.prepared_ = {};
    state.complete_head(index, reader, std::move(outcome));
}

void continue_mysql_head(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader, MYSQL& connection) {
    auto& data = state.group(index).io_;
    if (mysql_field_count(&connection) != 0) {
        start_mysql_store(data, connection);
        return;
    }
    if (mysql_more_results(&connection) != 0) {
        int next_result = 0;
        const int status = mysql_next_result_start(&next_result, &connection);
        data.result_ = next_result;
        start_mysql_operation(data, mariadb_operation::next_result, status);
        return;
    }
    complete_mysql_head(state, index, reader);
}

// Keeps the head statement's first row set for its caller, if it still wants
// it; a failure to keep it (an allocation in the caller's resource) fails only
// that statement, whose responses are still read to their end.
void take_mysql_row_set(mariadb_group& group, MYSQL_RES* stored) {
    auto& data = group.io_;
    auto& head = group.records_[group.head_];
    auto* member = head.member_;
    if (data.head_returned_rows_) {
        data.head_extra_row_set_ = true;
    }
    if (data.head_returned_rows_ || member == nullptr || member->rows_ == nullptr) {
        data.head_returned_rows_ = true;
        free_stored_result(stored);
        return;
    }
    data.head_returned_rows_ = true;
    auto& output = *member->rows_;
    db_result_access::own_raw_result(output, stored, &free_stored_result);
    try {
        materialize_mysql_rows(output, *stored);
    } catch (...) {
        db_result_access::clear(output);
        data.head_output_failure_ = std::current_exception();
    }
}

// Settles the operation exchange() or its start finished.
void finish_mysql_operation(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader, MYSQL& connection) {
    auto& group = state.group(index);
    auto& data = group.io_;
    const auto operation = std::exchange(data.operation_, mariadb_operation::none);
    data.done_ = false;
    switch (operation) {
        case mariadb_operation::send: {
            if (data.result_ != 0) {
                throw mysql_error(connection, "mysql_send_query", backend_error_code::io_error);
            }
            auto& record = group.record(data.sent_);
            record.flight_.sent_ = true;
            data.bytes_in_flight_ += record.flight_.size_;
            ++data.sent_;
            const auto size_limit = std::numeric_limits<std::size_t>::max();
            const auto amortized_bytes = record.flight_.size_ <= size_limit / 4 ? record.flight_.size_ * 4 : size_limit;
            http_clear_string_retaining_small(data.send_buffer_, std::max(mariadb_pipeline_send_budget, amortized_bytes));
            return;
        }
        case mariadb_operation::read:
            if (data.result_ != 0) {
                const auto& head = group.records_[group.head_];
                data.head_failure_ = mysql_pipelined_failure(connection, "mysql_read_query_result", mysql_local_infile_refused(connection, head.flight_.exclusive_));
                complete_mysql_head(state, index, reader);
                return;
            }
            data.head_affected_rows_ = static_cast<std::uint64_t>(mysql_affected_rows(&connection));
            data.head_insert_id_ = static_cast<std::uint64_t>(mysql_insert_id(&connection));
            continue_mysql_head(state, index, reader, connection);
            return;
        case mariadb_operation::charset_query: {
            if (data.result_ != 0) {
                throw mysql_error(connection, "reading the MariaDB session character set", backend_error_code::io_error);
            }
            MYSQL_RES* stored = nullptr;
            const int status = mysql_store_result_start(&stored, &connection);
            data.stored_ = stored;
            start_mysql_operation(data, mariadb_operation::charset_store, status);
            return;
        }
        case mariadb_operation::charset_store: {
            auto* stored = std::exchange(data.stored_, nullptr);
            if (stored == nullptr) {
                throw mysql_error(connection, "reading the MariaDB session character set", backend_error_code::io_error);
            }
            std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> owned(stored, &mysql_free_result);
            try {
                group.record(0).flight_.charset_ = &mariadb_queried_charset(*stored);
            } catch (const std::invalid_argument&) {
                // A character set libmariadb cannot escape for: the head fails
                // on its own, unsent.
                db_pipeline_outcome outcome;
                outcome.failure_ = std::current_exception();
                state.complete_head(index, reader, std::move(outcome));
            }
            return;
        }
        case mariadb_operation::store:
            if (auto* stored = std::exchange(data.stored_, nullptr); stored != nullptr) {
                take_mysql_row_set(group, stored);
            } else {
                // A lost connection also yields no result, and libmariadb
                // resets the field count when it drops the connection.
                data.head_failure_ = mysql_pipelined_failure(connection, "mysql_store_result");
                complete_mysql_head(state, index, reader);
                return;
            }
            if (mysql_more_results(&connection) != 0) {
                int next_result = 0;
                const int status = mysql_next_result_start(&next_result, &connection);
                data.result_ = next_result;
                start_mysql_operation(data, mariadb_operation::next_result, status);
                return;
            }
            complete_mysql_head(state, index, reader);
            return;
        case mariadb_operation::next_result:
            if (data.result_ != 0) {
                auto failure = mysql_pipelined_failure(connection, "mysql_next_result");
                if (data.head_failure_ == nullptr) {
                    data.head_failure_ = std::move(failure);
                }
                complete_mysql_head(state, index, reader);
                return;
            }
            continue_mysql_head(state, index, reader, connection);
            return;
        case mariadb_operation::prepared: {
            auto& run = data.prepared_;
            auto& head = group.records_[group.head_];
            auto* member = head.member_;
            if (run.step_ == mariadb_prepared_run::step::execute) {
                if (member == nullptr) {
                    abandon_mariadb_prepared(run);
                } else {
                    start_mysql_operation(data, mariadb_operation::prepared, resume_mariadb_prepared(connection, run, 0));
                    return;
                }
            } else if (run.step_ == mariadb_prepared_run::step::rows) {
                take_mariadb_prepared_rows(run, member == nullptr ? nullptr : member->rows_);
                start_mysql_operation(data, mariadb_operation::prepared, resume_mariadb_prepared(connection, run, 0));
                return;
            }
            if (run.text_) {
                // The server refused to prepare it, its result is not
                // readable as text, or the session stopped tracking what
                // the cache relies on: it goes out as text.
                head.flight_.sent_ = false;
                --data.sent_;
                data.prepared_ = {};
                return;
            }
            complete_mysql_prepared_head(state, index, reader, connection);
            return;
        }
        case mariadb_operation::none:
            return;
    }
}

}  // namespace

void mariadb_pipeline_io::group_state::reset() noexcept {
    if (stored_ != nullptr) {
        free_stored_result(std::exchange(stored_, nullptr));
    }
    operation_ = mariadb_operation::none;
    status_ = 0;
    done_ = false;
    result_ = 0;
    sent_ = 0;
    bytes_in_flight_ = 0;
    batched_ = false;
    prepared_ = {};
    head_failure_ = nullptr;
    head_output_failure_ = nullptr;
    head_affected_rows_ = 0;
    head_insert_id_ = 0;
    head_returned_rows_ = false;
    head_extra_row_set_ = false;
}

mariadb_pipeline_io::statement_type mariadb_pipeline_io::prepare(std::string_view sql, std::span<const db_value> params) {
    const auto classification = classify_mariadb_statement(sql);
    const auto param_traits = params.empty() ? mariadb_parameter_traits{} : inspect_mariadb_parameters(params);
    const bool deferred = !params.empty() && (classification.has_backslash_ || param_traits.has_backslash_);
    return {sql, params, std::string(), classification, deferred, param_traits.has_ambiguous_backslash_};
}

db_slot_socket::native_socket_type mariadb_pipeline_io::socket(pool_type& pool, std::size_t slot) {
    const auto native = mysql_native_socket(*pool.slot(slot).connection_);
    if (native == db_slot_socket::invalid_socket) {
        throw mysql_socket_error("MariaDB connection has no waitable socket", {});
    }
    return native;
}

// A connection between commands needs nothing to carry a group.
void mariadb_pipeline_io::open(state_type&, std::size_t) {}

// A refused parameter fails the statement, whichever protocol would run it.
// Interpolation happens here unless it depends on the session, which only the
// responses before the statement settle; the command is sent by the reader
// once the connection stands between two responses.
bool mariadb_pipeline_io::queue(state_type& state, std::size_t index, member_type&, statement_type& statement, flight_type& flight) {
    if (statement.classification_.names_session_tracking_) {
        state.pool().slot(index).session_.statements_.untrack();
    }
    const bool deferred = statement.deferred_;
    std::string_view sql = statement.sql_;
    if (!statement.params_.empty() && !deferred) {
        if (statement.interpolated_.empty()) {
            interpolate_sql(*state.pool().slot(index).connection_, statement.sql_, statement.params_, statement.interpolated_);
        }
        sql = statement.interpolated_;
    }
    validate_mariadb_sql_length(sql.size());
    flight = {deferred ? std::string_view{} : sql, statement.sql_, statement.params_, (!statement.params_.empty() && !deferred) ? &statement.interpolated_ : nullptr, 0, false, deferred, statement.classification_.exclusive_, statement.classification_.calls_routine_, false, statement.ambiguous_backslash_};
    return false;
}

// Between two responses the reader first sends what is queued, within the
// budget, then reads the next response; an operation in progress continues
// once exchange() finished it. After sending it pauses for one worker turn
// before reading, since a read that has to wait for its response blocks every
// send until the response is in: statements arriving in the same turn go out
// with the ones just sent. A cached statement that is the only one its worker
// runs goes prepared at once; statements arriving meanwhile wait for its
// response, as they would behind a text response being read.
bool mariadb_pipeline_io::advance(state_type& state, std::size_t index, member_type& reader) {
    auto& slot = state.pool().slot(index);
    auto& group = slot.session_.pipeline_;
    auto& data = group.io_;
    auto& connection = *slot.connection_;
    if (data.operation_ != mariadb_operation::none) {
        if (!data.done_) {
            return false;
        }
        finish_mysql_operation(state, index, reader, connection);
        return true;
    }
    if (data.sent_ < group.pending_) {
        auto& record = group.record(data.sent_);
        if (record.member_ == nullptr) {
            // Abandoned before it was sent: it is dropped when it is the head.
            ++data.sent_;
            return true;
        }
        // Behind unread responses only what they cannot change goes out:
        // a deferred or exclusive statement waits until it is the head, and
        // nothing follows an exclusive one on the wire.
        const auto& head = group.record(0);
        const bool behind_responses = data.sent_ != 0;
        const bool may_send = !behind_responses || (!record.flight_.deferred_ && !record.flight_.exclusive_ && !(head.flight_.exclusive_ && head.flight_.sent_));
        if (may_send) {
            auto& statements = slot.session_.statements_;
            // A prepared execution cannot share the connection, and it waits
            // for its own response where a text command's wait overlaps
            // others': measured, it only pays when the statement has the
            // worker to itself.
            const bool alone = !behind_responses && group.pending_ == 1 && state.statements() == 1;
            // Each statement counts as one use, however often the reader
            // comes back to it (a character set read first, the send budget
            // full, a prepared run that fell back to text).
            std::optional<mariadb_statement_cache::entry_ref> found;
            if (!record.flight_.exclusive_ && !record.flight_.counted_) {
                record.flight_.counted_ = true;
                found = statements.find(record.flight_.statement_sql_, record.flight_.params_, alone);
            }
            if (found.has_value()) {
                record.flight_.sent_ = true;
                ++data.sent_;
                data.prepared_ = start_mariadb_prepared(statements, *found, record.flight_.params_);
                start_mysql_operation(data, mariadb_operation::prepared, resume_mariadb_prepared(connection, data.prepared_, 0));
                return true;
            }
            if (data.bytes_in_flight_ == 0 || data.bytes_in_flight_ + record.flight_.sql_.size() <= mariadb_pipeline_send_budget) {
                if (record.flight_.deferred_) {
                    if (record.flight_.charset_ == nullptr && mariadb_escape_needs_charset(connection, record.flight_.ambiguous_backslash_)) {
                        // Its escape depends on the session's client
                        // character set. Every response before it has been
                        // read, so a tracked session's report of it is
                        // current; otherwise a statement before may have
                        // changed it unreported, and it is read first.
                        if (statements.client_utf8mb4()) {
                            record.flight_.charset_ = &mariadb_utf8mb4_charset();
                        } else {
                            int result = 0;
                            const int status = mysql_real_query_start(&result, &connection, mariadb_charset_query.data(), static_cast<unsigned long>(mariadb_charset_query.size()));
                            data.result_ = result;
                            start_mysql_operation(data, mariadb_operation::charset_query, status);
                            return true;
                        }
                    }
                    // Every response before it has been read: the session
                    // libmariadb saw last is the one the server runs it in.
                    try {
                        interpolate_sql(connection, record.flight_.statement_sql_, record.flight_.params_, data.send_buffer_, record.flight_.charset_);
                    } catch (...) {
                        // Its own failure; nothing was sent.
                        db_pipeline_outcome outcome;
                        outcome.failure_ = std::current_exception();
                        state.complete_head(index, reader, std::move(outcome));
                        return true;
                    }
                } else if (record.flight_.interpolated_ != nullptr && !record.flight_.interpolated_->empty()) {
                    if (record.flight_.interpolated_->capacity() > data.send_buffer_.capacity()) {
                        data.send_buffer_.swap(*record.flight_.interpolated_);
                    } else {
                        data.send_buffer_.assign(*record.flight_.interpolated_);
                    }
                    std::string().swap(*record.flight_.interpolated_);
                    record.flight_.sql_ = data.send_buffer_;
                } else {
                    data.send_buffer_.assign(record.flight_.sql_);
                }
                record.flight_.size_ = data.send_buffer_.size();
                if (record.flight_.routine_) {
                    statements.routine_called();
                }
                int sent = 0;
                const int status = mysql_send_query_start(&sent, &connection, data.send_buffer_.data(), static_cast<unsigned long>(data.send_buffer_.size()));
                data.result_ = sent;
                start_mysql_operation(data, mariadb_operation::send, status);
                data.batched_ = true;
                return true;
            }
        }
    }
    if (!group.records_[group.head_].flight_.sent_) {
        --data.sent_;
        state.complete_head(index, reader, {});
        return true;
    }
    if (data.batched_) {
        data.batched_ = false;
        return false;
    }
    my_bool failed = 0;
    const int status = mysql_read_query_result_start(&failed, &connection);
    data.result_ = failed;
    start_mysql_operation(data, mariadb_operation::read, status);
    return true;
}

// No operation in progress asks for the reader's pause of one turn.
db_socket_readiness mariadb_pipeline_io::wanted(pool_type& pool, std::size_t slot) noexcept {
    const auto& data = pool.slot(slot).session_.pipeline_.io_;
    if (data.operation_ == mariadb_operation::none) {
        return db_socket_readiness::none;
    }
    const auto wanted = mysql_status_readiness(data.status_);
    // A wait for libmariadb's own timeout alone is bounded by the pool's I/O
    // timeout instead, which needs a socket to wait on.
    return wanted == db_socket_readiness::none ? db_socket_readiness::read : wanted;
}

// libmariadb's own read and write timeouts are not passed on: the pool bounds
// each stretch without progress itself.
void mariadb_pipeline_io::exchange(state_type& state, std::size_t index, db_socket_readiness ready) {
    auto& slot = state.pool().slot(index);
    auto& data = slot.session_.pipeline_.io_;
    auto& connection = *slot.connection_;
    int mask = 0;
    if (has_db_socket_readiness(ready, db_socket_readiness::read)) {
        mask |= MYSQL_WAIT_READ;
    }
    if (has_db_socket_readiness(ready, db_socket_readiness::write)) {
        mask |= MYSQL_WAIT_WRITE;
    }
    if (has_db_socket_readiness(ready, db_socket_readiness::error)) {
        mask |= MYSQL_WAIT_EXCEPT;
    }
    int status = 0;
    switch (data.operation_) {
        case mariadb_operation::send:
            status = mysql_send_query_cont(&data.result_, &connection, mask);
            break;
        case mariadb_operation::read: {
            my_bool failed = 0;
            status = mysql_read_query_result_cont(&failed, &connection, mask);
            data.result_ = failed;
            break;
        }
        case mariadb_operation::store:
            status = mysql_store_result_cont(&data.stored_, &connection, mask);
            break;
        case mariadb_operation::next_result:
            status = mysql_next_result_cont(&data.result_, &connection, mask);
            break;
        case mariadb_operation::charset_query:
            status = mysql_real_query_cont(&data.result_, &connection, mask);
            break;
        case mariadb_operation::charset_store:
            status = mysql_store_result_cont(&data.stored_, &connection, mask);
            break;
        case mariadb_operation::prepared:
            status = resume_mariadb_prepared(connection, data.prepared_, mask);
            break;
        case mariadb_operation::none:
            return;
    }
    data.status_ = status;
    data.done_ = status == 0;
}

// Responses nobody reads are still on their way while an operation runs or a
// sent statement is unread. release_slot() checks the native session state
// after the group reaches this protocol boundary.
bool mariadb_pipeline_io::reusable(state_type& state, std::size_t index) noexcept {
    auto& slot = state.pool().slot(index);
    auto& group = slot.session_.pipeline_;
    if (group.io_.operation_ != mariadb_operation::none) {
        return false;
    }
    for (std::size_t offset = 0; offset < group.pending_; ++offset) {
        if (group.record(offset).flight_.sent_) {
            return false;
        }
    }
    return true;
}

template class db_pipeline_state<mariadb_pipeline_io>;

task<void> mariadb_driver::connect(pool_type& pool, std::size_t index, const operation_deadline& deadline_value) {
    const auto& config = pool.config();
    auto& slot = pool.slot(index);
    slot.session_.statements_.clear();
    auto resolved_hosts = make_mariadb_resolved_host_list(co_await pool.resolve_host(index, deadline_value));

    ensure_mysql_thread_initialized();
    slot.connection_ = mysql_init(nullptr);
    if (slot.connection_ == nullptr) {
        throw db_error(backend_error_code::connect_failed, db_driver::mariadb, "mysql_init failed");
    }
    auto& initialized = *slot.connection_;
    if (mysql_optionsv(&initialized, MYSQL_OPT_NONBLOCK, nullptr) != 0) {
        throw mysql_error(initialized, "enabling MariaDB non-blocking I/O", backend_error_code::connect_failed);
    }
    // Pin the connection charset before connecting: utf8mb4 carries full
    // Unicode whatever the server or client library default, and keeps 0x5C
    // meaning only backslash, so escaping a string parameter needs no more
    // than the server status until a statement changes the character set
    // (interpolate_sql()). Set here (not via SET NAMES) so it also governs
    // the handshake.
    if (mysql_optionsv(&initialized, MYSQL_SET_CHARSET_NAME, "utf8mb4") != 0) {
        throw mysql_error(initialized, "configuring MariaDB utf8mb4", backend_error_code::connect_failed);
    }
    if (!set_mysql_timeout(initialized, MYSQL_OPT_CONNECT_TIMEOUT, config.connect_timeout_) || !set_mysql_timeout(initialized, MYSQL_OPT_READ_TIMEOUT, config.read_timeout_) || !set_mysql_timeout(initialized, MYSQL_OPT_WRITE_TIMEOUT, config.write_timeout_)) {
        throw mysql_error(initialized, "configuring MariaDB timeouts", backend_error_code::connect_failed);
    }
    // The pool keeps one registered duplicate of the connection socket and
    // tells sockets apart by handle value, so the driver must never silently
    // replace its socket. A lost connection fails the operation and the pool
    // reconnects through a fresh connection instead.
    const my_bool reconnect = 0;
    if (mysql_optionsv(&initialized, MYSQL_OPT_RECONNECT, &reconnect) != 0) {
        throw mysql_error(initialized, "disabling MariaDB automatic reconnect", backend_error_code::connect_failed);
    }
    const unsigned int local_infile = 0;
    if (mysql_optionsv(&initialized, MYSQL_OPT_LOCAL_INFILE, &local_infile) != 0) {
        throw mysql_error(initialized, "disabling MariaDB LOCAL INFILE", backend_error_code::connect_failed);
    }

    const bool use_tls = config.tls_.mode_ == client_tls_mode::verify_identity;
    const my_bool enforce_tls = use_tls ? 1 : 0;
    if (mysql_optionsv(&initialized, MYSQL_OPT_SSL_ENFORCE, &enforce_tls) != 0 || mysql_optionsv(&initialized, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &enforce_tls) != 0) {
        throw mysql_error(initialized, "configuring MariaDB authenticated TLS", backend_error_code::connect_failed);
    }
    if (use_tls) {
        const char* tls_versions = config.tls_.minimum_version_ == tls_version::tls_1_3 ? "TLSv1.3" : "TLSv1.2,TLSv1.3";
        if (mysql_optionsv(&initialized, MYSQL_OPT_TLS_VERSION, tls_versions) != 0) {
            throw mysql_error(initialized, "configuring MariaDB TLS versions", backend_error_code::connect_failed);
        }
        if (mysql_optionsv(&initialized, MYSQL_OPT_SSL_CIPHER, tls_cipher_suites) != 0) {
            throw mysql_error(initialized, "configuring MariaDB TLS ciphers", backend_error_code::connect_failed);
        }
        const auto set_path = [&initialized](mysql_option option, const tls_file_name& path) {
            if (mysql_optionsv(&initialized, option, tls_file_name_c_str(path)) != 0) {
                throw mysql_error(initialized, "configuring MariaDB TLS credentials", backend_error_code::connect_failed);
            }
        };
        if (config.tls_.ca_file_.has_value()) {
            set_path(MYSQL_OPT_SSL_CA, *config.tls_.ca_file_);
        }
        if (config.tls_.identity_.has_value()) {
            set_path(MYSQL_OPT_SSL_CERT, config.tls_.identity_->certificate_chain_file_);
            set_path(MYSQL_OPT_SSL_KEY, config.tls_.identity_->private_key_file_);
        }
    }
    using connection_owner = std::unique_ptr<MYSQL, decltype(&mysql_close)>;
    MYSQL* connected = nullptr;
    int status;
    auto startup_config = std::make_shared<const db_config_storage>(config);
    auto startup_hosts = std::make_shared<const std::string>(std::move(resolved_hosts));
    pool.require_connecting(index, deadline_value);
    {
        auto step = co_await pool.run_connect_step(index, deadline_value, [connection = connection_owner(std::exchange(slot.connection_, nullptr), &mysql_close), input = startup_config, resolved_hosts = startup_hosts]() mutable {
            const auto& config = *input;
            ensure_mysql_thread_initialized();
            const bool use_tls = config.tls_.mode_ == client_tls_mode::verify_identity;
            const auto flags = use_tls ? static_cast<unsigned long>(CLIENT_SSL) : 0UL;
            MYSQL* connected = nullptr;
            native_tls_context_scope tls_scope(use_tls ? config.host_ : std::string_view{}, config.tls_.max_outgoing_records_);
            const auto status = mysql_real_connect_start(&connected, connection.get(), resolved_hosts->c_str(), config.username_.c_str(), config.password_.c_str(), config.database_.empty() ? nullptr : config.database_.c_str(), config.port_, nullptr, flags);
            tls_scope.rethrow_failure();
            return std::tuple(std::move(connection), connected, status);
        });
        slot.connection_ = std::get<0>(step).release();
        connected = std::get<1>(step);
        status = std::get<2>(step);
    }
    pool.require_connecting(index, deadline_value);
    while (status != 0) {
        const auto ready = co_await wait_for_mysql(pool, index, status, deadline_value);
        pool.require_connecting(index, deadline_value);
        {
            auto step = co_await pool.run_connect_step(index, deadline_value, [connection = connection_owner(std::exchange(slot.connection_, nullptr), &mysql_close), host = std::string(use_tls ? config.host_ : std::string_view{}), limit = config.tls_.max_outgoing_records_, ready]() mutable {
                ensure_mysql_thread_initialized();
                MYSQL* connected = nullptr;
                native_tls_context_scope tls_scope(host, limit);
                const auto status = mysql_real_connect_cont(&connected, connection.get(), ready);
                tls_scope.rethrow_failure();
                return std::tuple(std::move(connection), connected, status);
            });
            slot.connection_ = std::get<0>(step).release();
            connected = std::get<1>(step);
            status = std::get<2>(step);
        }
        pool.require_connecting(index, deadline_value);
    }
    // Startup owns no worker-affine session callback. Observe only after the
    // native connection returns to its worker, before tracking is enabled.
    if (!slot.session_.statements_.observe(initialized)) {
        throw mysql_error(initialized, "observing the MariaDB session", backend_error_code::connect_failed);
    }
    startup_hosts.reset();
    startup_config.reset();
    if (connected == nullptr) {
        throw mysql_error(initialized, "mysql_real_connect", backend_error_code::connect_failed);
    }
    if (use_tls && mysql_get_ssl_cipher(&initialized) == nullptr) {
        throw db_error(backend_error_code::connect_failed, db_driver::mariadb, "MariaDB refused required TLS");
    }

    // MariaDB's non-blocking API suspends by yielding out of a fibre when
    // the socket reports EAGAIN. Connect leaves that socket in blocking
    // mode, so every later mysql_*_start() ran the entire statement inside
    // the call instead of returning a wait mask: the worker's event loop
    // stopped for as long as the query took -- no other connection on it
    // progressed, no timer fired, and no deadline could be enforced,
    // because nothing was running to enforce it. Switching the descriptor
    // restores the suspend the API is built around.
    const auto native = mysql_native_socket(initialized);
    if (native == db_slot_socket::invalid_socket) {
        throw mysql_socket_error("MariaDB connection has no waitable socket", {});
    }
    if (const auto error = set_db_socket_non_blocking(native); error) {
        throw mysql_socket_error("making MariaDB connection socket non-blocking", error);
    }

    // Prepared statements keep the session state they were parsed in, so the
    // statement cache has to hear of every change of it: tracking of the
    // variables a statement depends on (mariadb_tracked_variables) and of the
    // schema is turned on. A server without session tracking, or one that
    // refuses this, runs nothing prepared.
    bool tracked = false;
    if ((initialized.server_capabilities & CLIENT_SESSION_TRACKING) != 0) {
        if (co_await exec_mysql_query(pool, index, mariadb_session_tracking_setup, deadline_value) == 0) {
            tracked = mysql_field_count(&initialized) == 0;
        } else if (mariadb_connection_failure(mysql_errno(&initialized))) {
            throw mysql_error(initialized, "turning on MariaDB session tracking", backend_error_code::connect_failed);
        }
    }
    slot.session_.statements_.connected(tracked);
}

void mariadb_driver::close_connection(connection_type& connection) noexcept {
    mysql_close(&connection);
}

bool mariadb_driver::reusable_connection(connection_type& connection) noexcept {
    unsigned int status = 0;
    if (mysql_more_results(&connection) != 0 || mariadb_get_infov(&connection, MARIADB_CONNECTION_SERVER_STATUS, &status) != 0) {
        return false;
    }
    return (status & SERVER_STATUS_IN_TRANS) == 0 && (status & SERVER_STATUS_AUTOCOMMIT) != 0;
}

// The server sends nothing between commands except the error packet that
// precedes its own close (wait_timeout, KILL, shutdown), so any byte, the end
// of the stream or a socket error retires the connection.
bool mariadb_driver::idle_connection_alive(connection_type& connection) noexcept {
    const auto native = mysql_native_socket(connection);
    return native != db_slot_socket::invalid_socket && peek_db_idle_socket(native) == db_idle_socket_status::quiet;
}

namespace {

// A statement on a connection its caller holds exclusively (a transaction's
// statements and control commands): prepared once the connection's cache has
// it, as text otherwise. A statement the server no longer held runs once more
// outside a transaction; inside one it fails, and the transaction's owner
// decides what follows.
template <typename result_type>
task<result_type> run_mysql_cached(mariadb_pool& pool, std::size_t index, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline_value) {
    constexpr bool returns_rows = std::is_same_v<result_type, db_rows>;
    auto& slot = pool.slot(index);
    auto& statements = slot.session_.statements_;
    const auto classification = classify_mariadb_statement(sql);
    if (classification.names_session_tracking_) {
        statements.untrack();
    }
    for (bool may_retry = true;; may_retry = false) {
        const auto found = statements.find(sql, params, true);
        if (!found.has_value()) {
            break;
        }
        auto& connection = *slot.connection_;
        auto output = db_result_access::make_result();
        auto run = start_mariadb_prepared(statements, *found, params);
        while (run.step_ != mariadb_prepared_run::step::done) {
            if (run.step_ == mariadb_prepared_run::step::rows) {
                take_mariadb_prepared_rows(run, returns_rows ? &output : nullptr);
                continue;
            }
            int status = resume_mariadb_prepared(connection, run, 0);
            while (status != 0) {
                status = resume_mariadb_prepared(connection, run, co_await wait_for_mysql(pool, index, status, deadline_value));
            }
        }
        if (run.text_) {
            break;
        }
        if (run.stale_ && may_retry && (connection.server_status & SERVER_STATUS_IN_TRANS) == 0) {
            continue;
        }
        if (auto failure = mariadb_statement_failure(run.failure_, run.extra_row_set_, run.output_failure_, returns_rows, run.returned_rows_)) {
            std::rethrow_exception(failure);
        }
        if constexpr (returns_rows) {
            co_return output;
        } else {
            co_return make_mysql_exec_result(run.affected_rows_, run.insert_id_);
        }
    }
    co_await run_mysql_statement(pool, index, sql, classification, params, deadline_value);
    auto& connection = *slot.connection_;
    const auto affected_rows = static_cast<std::uint64_t>(mysql_affected_rows(&connection));
    const auto insert_id = static_cast<std::uint64_t>(mysql_insert_id(&connection));
    auto output = db_result_access::make_result();
    auto* raw_result = co_await store_mysql_result(pool, index, deadline_value);
    // A lost connection also yields no result, and libmariadb resets the
    // field count when it drops the connection, so only mysql_errno() tells a
    // failed transfer from a statement without a row set.
    if (raw_result == nullptr && (mysql_field_count(&connection) != 0 || mysql_errno(&connection) != 0)) {
        throw mysql_statement_error(pool, index, "mysql_store_result");
    }
    if (raw_result != nullptr) {
        if constexpr (returns_rows) {
            db_result_access::own_raw_result(output, raw_result, &free_stored_result);
        } else {
            free_stored_result(raw_result);
        }
    }
    const bool extra_row_set = mysql_more_results(&connection) != 0 ? co_await finish_mysql_results(pool, index, deadline_value) : false;
    if (auto failure = mariadb_statement_failure(nullptr, extra_row_set, nullptr, returns_rows, raw_result != nullptr)) {
        std::rethrow_exception(failure);
    }
    if constexpr (returns_rows) {
        materialize_mysql_rows(output, *raw_result);
        co_return output;
    } else {
        co_return make_mysql_exec_result(affected_rows, insert_id);
    }
}

}  // namespace

task<db_rows> mariadb_driver::query(pool_type& pool, std::size_t index, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline_value) {
    return run_mysql_cached<db_rows>(pool, index, sql, params, deadline_value);
}

task<db_exec_result> mariadb_driver::execute(pool_type& pool, std::size_t index, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline_value) {
    return run_mysql_cached<db_exec_result>(pool, index, sql, params, deadline_value);
}

task<db_stream_start> mariadb_driver::start_stream(pool_type& pool, std::size_t index, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline_value) {
    co_await run_mysql_statement(pool, index, sql, classify_mariadb_statement(sql), params, deadline_value);
    auto& connection = *pool.slot(index).connection_;
    std::unique_ptr<MYSQL_RES, decltype(&discard_unbuffered_result)> result(mysql_use_result(&connection), &discard_unbuffered_result);
    if (result == nullptr) {
        if (mysql_field_count(&connection) != 0 || mysql_errno(&connection) != 0) {
            throw mysql_error(connection, "mysql_use_result", backend_error_code::command_failed);
        }
        db_stream_start empty;
        empty.returns_rows_ = false;
        co_return empty;
    }
    db_stream_start start;
    const auto field_count = static_cast<std::size_t>(mysql_num_fields(result.get()));
    const auto* fields_value = mysql_fetch_fields(result.get());
    start.column_names_.reserve(field_count);
    for (std::size_t i = 0; i < field_count; ++i) {
        start.column_names_.emplace_back(fields_value[i].name, static_cast<std::size_t>(fields_value[i].name_length));
    }
    start.result_ = result.release();
    co_return start;
}

namespace {

// Reads an unbuffered result through its end and frees it, then the results
// that may follow it; a further row set fails the stream as for any statement.
// `result_value` is null once freed.
task<void> finish_mysql_stream(mariadb_pool& pool, std::size_t index, void*& result_value, const operation_deadline& deadline_value) {
    auto* raw_result = static_cast<MYSQL_RES*>(result_value);
    // The result-set terminator carries the final server status:
    // https://mariadb.com/docs/server/reference/clientserver-protocol/4-server-response-packets/eof_packet
    // libmariadb's free_result drains unread rows without decoding that
    // status, so fetch through EOF before asking whether more results
    // follow. No rows are materialized for an explicitly closed stream.
    while (!raw_result->eof) {
        MYSQL_ROW row = nullptr;
        int status = mysql_fetch_row_start(&row, raw_result);
        while (status != 0) {
            status = mysql_fetch_row_cont(&row, raw_result, co_await wait_for_mysql(pool, index, status, deadline_value));
        }
        if (row == nullptr) {
            break;
        }
    }
    auto& connection = *pool.slot(index).connection_;
    if (mysql_errno(&connection) != 0) {
        throw mysql_error(connection, "mysql_fetch_row", backend_error_code::command_failed);
    }
    // EOF detached the native result from its connection; freeing it
    // cannot perform I/O or discard another result's status.
    mysql_free_result(raw_result);
    result_value = nullptr;
    if (mysql_more_results(&connection) != 0 && co_await finish_mysql_results(pool, index, deadline_value)) {
        std::rethrow_exception(mariadb_statement_failure(nullptr, true, nullptr, true, true));
    }
}

}  // namespace

task<db_stream_step> mariadb_driver::read_stream_row(pool_type& pool, std::size_t index, void*& result_value, std::vector<db_field>& fields, std::vector<std::string>& column_names, const operation_deadline& deadline_value) {
    auto* raw_result = static_cast<MYSQL_RES*>(result_value);
    MYSQL_ROW row = nullptr;
    int status = mysql_fetch_row_start(&row, raw_result);
    while (status != 0) {
        status = mysql_fetch_row_cont(&row, raw_result, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    if (row == nullptr) {
        // With mysql_use_result(), a NULL row means either the end of the
        // rows or a failed read; only mysql_errno() tells them apart.
        auto& connection = *pool.slot(index).connection_;
        if (mysql_errno(&connection) != 0) {
            throw mysql_error(connection, "mysql_fetch_row", backend_error_code::command_failed);
        }
        mysql_free_result(raw_result);
        result_value = nullptr;
        if (mysql_more_results(&connection) != 0 && co_await finish_mysql_results(pool, index, deadline_value)) {
            std::rethrow_exception(mariadb_statement_failure(nullptr, true, nullptr, true, true));
        }
        co_return db_stream_end::exhausted;
    }
    const auto field_count = static_cast<std::size_t>(mysql_num_fields(raw_result));
    const auto* lengths = mysql_fetch_lengths(raw_result);
    co_return db_result_access::materialize_stream_row(fields, column_names, field_count, [&](std::size_t i) -> std::optional<std::string_view> {
        return row[i] == nullptr ? std::nullopt : std::optional<std::string_view>(std::string_view(row[i], lengths[i]));
    });
}

task<void> mariadb_driver::close_stream(pool_type& pool, std::size_t index, void*& result_value, const operation_deadline& deadline_value) {
    return finish_mysql_stream(pool, index, result_value, deadline_value);
}

void mariadb_driver::discard_stream(void* result) noexcept {
    discard_unbuffered_result(result);
}

namespace {

// A server error after which the server ends the session, or which shows
// that it read a packet it did not expect.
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

}  // namespace

void validate_mariadb_sql_length(std::size_t length) {
    if (length > (std::numeric_limits<unsigned long>::max)()) {
        throw std::length_error("MariaDB SQL is too large for the client API");
    }
}

db_error mariadb_error(std::string_view operation, unsigned int native_code, const char* sql_state, const char* message, backend_error_code error_code) {
    // A server error's text can quote row and parameter values (`Duplicate
    // entry '...'`), so only errno and SQLSTATE name it. libmariadb's own
    // errors, and a connection no statement ran on, carry no row data and
    // keep their text.
    const bool library_text = error_code == backend_error_code::connect_failed || native_code == 0 || (native_code >= CR_MIN_ERROR && native_code <= CR_MAX_ERROR) || (native_code >= CER_MIN_ERROR && native_code <= CER_MAX_ERROR);
    // A statement that failed because the connection did is an I/O failure,
    // not a statement the server rejected.
    if (error_code == backend_error_code::command_failed && (native_code == CR_SERVER_GONE_ERROR || native_code == CR_SERVER_LOST || native_code == CR_ERR_NET_READ || native_code == CR_ERR_NET_WRITE || session_ended(native_code))) {
        error_code = backend_error_code::io_error;
    }
    const std::string_view state_view = (sql_state != nullptr && sql_state[0] != '\0') ? std::string_view(sql_state) : std::string_view{};
    const std::string_view message_view = (library_text && message != nullptr && message[0] != '\0') ? std::string_view(message) : std::string_view{};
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
    return db_error(error_code, db_driver::mariadb, error, native_code == 0 ? std::nullopt : std::optional<std::int64_t>(native_code), sql_state == nullptr ? std::string_view{} : std::string_view(sql_state));
}

db_error mysql_error(const st_mysql& connection, std::string_view operation, backend_error_code error_code) {
    auto* mutable_connection = const_cast<st_mysql*>(&connection);
    return mariadb_error(operation, mysql_errno(mutable_connection), mysql_sqlstate(mutable_connection), mysql_error(mutable_connection), error_code);
}

bool mariadb_connection_failure(unsigned int native_code) noexcept {
    // libmariadb's own errors (the CR_ range and its extended CER_ range), and
    // a failure without a code, which has no known cause.
    return native_code == 0 || (native_code >= CR_MIN_ERROR && native_code <= CR_MAX_ERROR) || (native_code >= CER_MIN_ERROR && native_code <= CER_MAX_ERROR) || session_ended(native_code);
}

void free_stored_result(void* result_value) noexcept {
    mysql_free_result(static_cast<st_mysql_res*>(result_value));
}

}  // namespace ruvia::detail
