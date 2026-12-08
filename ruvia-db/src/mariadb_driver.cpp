#include "mariadb_driver.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <coroutine>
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

#include <errmsg.h>
#include <mysql.h>
#include <mysqld_error.h>

#include "db_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/client_tls.h"
#include "ruvia/db_executor.h"
#include "ruvia/decimal_text.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"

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

    mysql_library_env(const mysql_library_env&) = delete;
    mysql_library_env& operator=(const mysql_library_env&) = delete;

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

    mysql_thread_env(const mysql_thread_env&) = delete;
    mysql_thread_env& operator=(const mysql_thread_env&) = delete;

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

struct mysql_connection_deleter final {
    void operator()(MYSQL* connection) const noexcept {
        ensure_mysql_thread_initialized();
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

[[nodiscard]] bool mysql_local_infile_refused(MYSQL& connection, bool exclusive) noexcept {
    return exclusive && mysql_errno(&connection) == CR_UNKNOWN_ERROR;
}

void discard_unbuffered_result(void* result_value) noexcept {
    if (auto* raw_result = static_cast<MYSQL_RES*>(result_value); raw_result != nullptr) {
        raw_result->handle = nullptr;
        mysql_free_result(raw_result);
    }
}

struct mysql_wait final {
    db_driver_socket_wait<mariadb_driver> wait_;

    [[nodiscard]] bool await_ready() {
        return wait_.await_ready();
    }
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept {
        return wait_.await_suspend(continuation);
    }
    void operator&() const = delete;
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

task<void> run_mysql_text_statement(mariadb_pool& pool, std::size_t index, std::string_view sql, const mariadb_statement_classification& classification, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    if (classification.names_session_tracking_) {
        statements.untrack();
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

task<void> close_mysql_stmt_async(mariadb_pool& pool, std::size_t index, MYSQL_STMT*& stmt, const operation_deadline& deadline_value) {
    auto* closing = stmt;
    my_bool failed = 0;
    int status = mysql_stmt_close_start(&failed, closing);
    while (status != 0) {
        status = mysql_stmt_close_cont(&failed, closing, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    // libmariadb frees the MYSQL_STMT handle once mysql_stmt_close reaches
    // status == 0, even if the server-side close packet fails.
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

[[nodiscard]] std::exception_ptr mysql_pipelined_failure(MYSQL& connection, std::string_view operation, bool statement_only = false) {
    auto error = mysql_error(connection, operation, backend_error_code::command_failed);
    if (error.code() != backend_error_code::command_failed || (!statement_only && (mariadb_connection_failure(mysql_errno(&connection)) || mysql_more_results(&connection) != 0))) {
        throw error;
    }
    return std::make_exception_ptr(std::move(error));
}

using mariadb_group = db_pipeline_group<mariadb_pipeline_io>;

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

enum class mariadb_statement_intent : std::uint8_t {
    query,
    execute,
};

[[nodiscard]] constexpr std::optional<std::uint64_t> mysql_insert_id_if_present(const mariadb_exec_summary& execution) noexcept {
    return execution.insert_id_ == 0 ? std::nullopt : std::optional<std::uint64_t>(execution.insert_id_);
}

[[nodiscard]] constexpr db_exec_result make_mysql_exec_result(const mariadb_exec_summary& execution) noexcept {
    return db_result_access::make_exec_result(execution.affected_rows_, mysql_insert_id_if_present(execution));
}

[[nodiscard]] std::exception_ptr mariadb_extra_row_set_failure() {
    return std::make_exception_ptr(std::invalid_argument("SQL must not return more than one result set"));
}

[[nodiscard]] std::exception_ptr take_mariadb_statement_failure(mariadb_statement_result& result, mariadb_statement_intent intent) {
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

[[nodiscard]] db_pipeline_outcome make_mysql_outcome(mariadb_statement_result& result, mariadb_statement_intent intent) {
    db_pipeline_outcome outcome{.failure_ = take_mariadb_statement_failure(result, intent)};
    if (outcome.failure_ == nullptr && intent == mariadb_statement_intent::execute) {
        outcome.affected_rows_ = result.execution_.affected_rows_;
        outcome.insert_id_ = mysql_insert_id_if_present(result.execution_);
    }
    return outcome;
}

void complete_mysql_head(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader) {
    auto& group = state.group(index);
    auto& data = group.io_;
    auto& head = group.records_[group.head_];
    db_pipeline_outcome outcome;
    if (head.member_ != nullptr) {
        outcome = make_mysql_outcome(data.head_result_, head.returns_rows_ ? mariadb_statement_intent::query : mariadb_statement_intent::execute);
    }
    data.bytes_in_flight_ -= head.flight_.size_;
    --data.sent_;
    data.head_result_ = {};
    state.complete_head(index, reader, std::move(outcome));
}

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
            outcome = make_mysql_outcome(run.result_, head.returns_rows_ ? mariadb_statement_intent::query : mariadb_statement_intent::execute);
        }
    }
    --data.sent_;
    data.prepared_ = {};
    state.complete_head(index, reader, std::move(outcome));
}

// Starts the head statement's next result, or completes the head when none remains.
void advance_mysql_head(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader, MYSQL& connection) {
    if (mysql_more_results(&connection) != 0) {
        auto& data = state.group(index).io_;
        int next_result = 0;
        const int status = mysql_next_result_start(&next_result, &connection);
        data.result_ = next_result;
        start_mysql_operation(data, mariadb_operation::next_result, status);
        return;
    }
    complete_mysql_head(state, index, reader);
}

void continue_mysql_head(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader, MYSQL& connection) {
    if (mysql_field_count(&connection) != 0) {
        start_mysql_store(state.group(index).io_, connection);
        return;
    }
    advance_mysql_head(state, index, reader, connection);
}

void take_mysql_row_set(mariadb_group& group, MYSQL_RES* stored) {
    auto& data = group.io_;
    auto& head = group.records_[group.head_];
    auto* member = head.member_;
    auto& result = data.head_result_;
    if (result.record_row_set() != mariadb_row_set_shape::single || member == nullptr || member->rows_ == nullptr) {
        free_stored_result(stored);
        return;
    }
    auto& output = *member->rows_;
    db_result_access::own_raw_result(output, stored, &free_stored_result);
    try {
        materialize_mysql_rows(output, *stored);
    } catch (...) {
        db_result_access::clear(output);
        result.output_failure_ = std::current_exception();
    }
}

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
            const auto size_limit = (std::numeric_limits<std::size_t>::max)();
            const auto amortized_bytes = record.flight_.size_ <= size_limit / 4 ? record.flight_.size_ * 4 : size_limit;
            http_clear_string_retaining_small(data.send_buffer_, (std::max)(mariadb_pipeline_send_budget, amortized_bytes));
            return;
        }
        case mariadb_operation::read:
            if (data.result_ != 0) {
                const auto& head = group.records_[group.head_];
                data.head_result_.command_failure_ = mysql_pipelined_failure(connection, "mysql_read_query_result", mysql_local_infile_refused(connection, head.flight_.exclusive_));
                complete_mysql_head(state, index, reader);
                return;
            }
            data.head_result_.execution_ = {
                .affected_rows_ = static_cast<std::uint64_t>(mysql_affected_rows(&connection)),
                .insert_id_ = static_cast<std::uint64_t>(mysql_insert_id(&connection)),
            };
            continue_mysql_head(state, index, reader, connection);
            return;
        case mariadb_operation::store:
            if (auto* stored = std::exchange(data.stored_, nullptr); stored != nullptr) {
                take_mysql_row_set(group, stored);
            } else {
                data.head_result_.command_failure_ = mysql_pipelined_failure(connection, "mysql_store_result");
                complete_mysql_head(state, index, reader);
                return;
            }
            advance_mysql_head(state, index, reader, connection);
            return;
        case mariadb_operation::next_result:
            if (data.result_ != 0) {
                auto failure = mysql_pipelined_failure(connection, "mysql_next_result");
                if (data.head_result_.command_failure_ == nullptr) {
                    data.head_result_.command_failure_ = std::move(failure);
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
                if (run.step_ != mariadb_prepared_run::step::done) {
                    start_mysql_operation(data, mariadb_operation::prepared, resume_mariadb_prepared(connection, run, 0));
                    return;
                }
            }
            if (run.text_) {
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
    head_result_ = {};
}

mariadb_pipeline_io::statement_type mariadb_pipeline_io::prepare(std::string_view sql, std::span<const db_value> params) {
    validate_mariadb_sql_length(sql.size());
    validate_mariadb_parameters(params);
    return {sql, params, classify_mariadb_statement(sql)};
}

db_slot_socket::native_socket_type mariadb_pipeline_io::socket(pool_type& pool, std::size_t slot) {
    const auto native = mysql_native_socket(*pool.slot(slot).connection_);
    if (native == db_slot_socket::invalid_socket) {
        throw mysql_socket_error("MariaDB connection has no waitable socket", {});
    }
    return native;
}

void mariadb_pipeline_io::open(state_type&, std::size_t) {}

bool mariadb_pipeline_io::queue(state_type& state, std::size_t index, member_type&, statement_type& statement, flight_type& flight) {
    if (statement.classification_.names_session_tracking_) {
        state.pool().slot(index).session_.statements_.untrack();
    }
    flight = {
        statement.sql_,
        statement.params_,
        0,
        false,
        statement.classification_.exclusive_,
        statement.classification_.calls_routine_,
        statement.classification_.preparable_,
        false,
    };
    return false;
}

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
            ++data.sent_;
            return true;
        }
        const auto& head = group.record(0);
        const bool behind_responses = data.sent_ != 0;
        auto& statements = slot.session_.statements_;
        if (!record.flight_.params_.empty()) {
            if (!behind_responses) {
                std::optional<mariadb_statement_cache::entry_ref> found;
                if (record.flight_.preparable_) {
                    found = statements.find(record.flight_.sql_, record.flight_.params_, true);
                }
                record.flight_.sent_ = true;
                ++data.sent_;
                if (record.flight_.routine_) {
                    statements.routine_called();
                }
                data.prepared_ = found.has_value() ? start_mariadb_prepared(statements, *found, record.flight_.params_) : start_mariadb_transient_prepared(statements, record.flight_.sql_, record.flight_.params_);
                start_mysql_operation(data, mariadb_operation::prepared, resume_mariadb_prepared(connection, data.prepared_, 0));
                return true;
            }
        } else {
            const bool may_send = !behind_responses || (!record.flight_.exclusive_ && !(head.flight_.exclusive_ && head.flight_.sent_));
            if (may_send) {
                const bool alone_on_slot = !behind_responses && group.pending_ == 1;
                std::optional<mariadb_statement_cache::entry_ref> found;
                if (record.flight_.preparable_ && !record.flight_.counted_) {
                    record.flight_.counted_ = true;
                    found = statements.find(record.flight_.sql_, {}, alone_on_slot);
                }
                if (found.has_value()) {
                    record.flight_.sent_ = true;
                    ++data.sent_;
                    data.prepared_ = start_mariadb_prepared(statements, *found, {});
                    start_mysql_operation(data, mariadb_operation::prepared, resume_mariadb_prepared(connection, data.prepared_, 0));
                    return true;
                }
                if (data.bytes_in_flight_ == 0 || data.bytes_in_flight_ + record.flight_.sql_.size() <= mariadb_pipeline_send_budget) {
                    data.send_buffer_.assign(record.flight_.sql_);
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

db_socket_readiness mariadb_pipeline_io::wanted(pool_type& pool, std::size_t slot) noexcept {
    const auto& data = pool.slot(slot).session_.pipeline_.io_;
    if (data.operation_ == mariadb_operation::none) {
        return db_socket_readiness::none;
    }
    const auto wanted = mysql_status_readiness(data.status_);
    return wanted == db_socket_readiness::none ? db_socket_readiness::read : wanted;
}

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
        case mariadb_operation::prepared:
            status = resume_mariadb_prepared(connection, data.prepared_, mask);
            break;
        case mariadb_operation::none:
            return;
    }
    data.status_ = status;
    data.done_ = status == 0;
}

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
    slot.session_.stream_ = {};
    auto resolved_hosts = make_mariadb_resolved_host_list(co_await pool.resolve_host(index, deadline_value));

    ensure_mysql_thread_initialized();
    mysql_connection_owner connection(mysql_init(nullptr));
    if (!connection) {
        throw db_error(backend_error_code::connect_failed, db_driver::mariadb, "mysql_init failed");
    }
    auto& initialized = *connection;
    if (mysql_optionsv(&initialized, MYSQL_OPT_NONBLOCK, nullptr) != 0) {
        throw mysql_error(initialized, "enabling MariaDB non-blocking I/O", backend_error_code::connect_failed);
    }
    if (mysql_optionsv(&initialized, MYSQL_SET_CHARSET_NAME, "utf8mb4") != 0) {
        throw mysql_error(initialized, "configuring MariaDB utf8mb4", backend_error_code::connect_failed);
    }
    if (!set_mysql_timeout(initialized, MYSQL_OPT_CONNECT_TIMEOUT, config.connect_timeout_) || !set_mysql_timeout(initialized, MYSQL_OPT_READ_TIMEOUT, config.read_timeout_) || !set_mysql_timeout(initialized, MYSQL_OPT_WRITE_TIMEOUT, config.write_timeout_)) {
        throw mysql_error(initialized, "configuring MariaDB timeouts", backend_error_code::connect_failed);
    }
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
    MYSQL* connected = nullptr;
    int status;
    struct connect_inputs final {
        std::string hosts_;
        std::string username_;
        std::string password_;
        std::string database_;
        std::string tls_host_;
        std::uint64_t tls_record_limit_;
        unsigned int port_;
        unsigned long flags_;
    };
    pool.require_connecting(index, deadline_value);
    // Connector/C resumes the start call across readiness waits. Keep its
    // argument buffers at fixed addresses until the native startup completes.
    auto startup = std::make_shared<const connect_inputs>(connect_inputs{
        .hosts_ = std::move(resolved_hosts),
        .username_ = config.username_,
        .password_ = config.password_,
        .database_ = config.database_,
        .tls_host_ = use_tls ? config.host_ : std::string{},
        .tls_record_limit_ = config.tls_.max_outgoing_records_,
        .port_ = config.port_,
        .flags_ = use_tls ? static_cast<unsigned long>(CLIENT_SSL) : 0UL,
    });
    {
        auto step = co_await pool.run_connect_step(index, deadline_value, [connection = std::move(connection), input = startup]() mutable {
            ensure_mysql_thread_initialized();
            MYSQL* step_connected = nullptr;
            native_tls_context_scope tls_scope(input->tls_host_, input->tls_record_limit_);
            const auto step_status = mysql_real_connect_start(&step_connected, connection.get(), input->hosts_.c_str(), input->username_.c_str(), input->password_.c_str(), input->database_.empty() ? nullptr : input->database_.c_str(), input->port_, nullptr, input->flags_);
            tls_scope.rethrow_failure();
            return std::tuple(std::move(connection), step_connected, step_status);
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
            auto step = co_await pool.run_connect_step(index, deadline_value, [connection = mysql_connection_owner(std::exchange(slot.connection_, nullptr)), input = startup, ready]() mutable {
                ensure_mysql_thread_initialized();
                MYSQL* step_connected = nullptr;
                native_tls_context_scope tls_scope(input->tls_host_, input->tls_record_limit_);
                const auto step_status = mysql_real_connect_cont(&step_connected, connection.get(), ready);
                tls_scope.rethrow_failure();
                return std::tuple(std::move(connection), step_connected, step_status);
            });
            slot.connection_ = std::get<0>(step).release();
            connected = std::get<1>(step);
            status = std::get<2>(step);
        }
        pool.require_connecting(index, deadline_value);
    }
    if (connected == nullptr) {
        throw mysql_error(initialized, "mysql_real_connect", backend_error_code::connect_failed);
    }
    if (!slot.session_.statements_.observe(initialized)) {
        throw mysql_error(initialized, "observing the MariaDB session", backend_error_code::connect_failed);
    }
    startup.reset();
    if (use_tls && mysql_get_ssl_cipher(&initialized) == nullptr) {
        throw db_error(backend_error_code::connect_failed, db_driver::mariadb, "MariaDB refused required TLS");
    }

    const auto native = mysql_native_socket(initialized);
    if (native == db_slot_socket::invalid_socket) {
        throw mysql_socket_error("MariaDB connection has no waitable socket", {});
    }
    if (const auto error = set_db_socket_non_blocking(native); error) {
        throw mysql_socket_error("making MariaDB connection socket non-blocking", error);
    }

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

namespace {

// Reports every readiness wait as timed out. Only synchronous libmariadb calls
// reach it: the async _start/_cont API waits through its own context.
int mariadb_refuse_sync_io_wait(my_socket, my_bool, int) noexcept {
    return 0;
}

}  // namespace

void mariadb_driver::close_connection(connection_type& connection) noexcept {
    // mysql_close() can write COM_QUIT synchronously, even during failed
    // startup. Drop the quit if the peer is not reading instead of waiting.
    if (const auto native = mysql_native_socket(connection); native != db_slot_socket::invalid_socket) {
        (void)set_db_socket_non_blocking(native);
        (void)mysql_optionsv(&connection, MARIADB_OPT_IO_WAIT, reinterpret_cast<void*>(&mariadb_refuse_sync_io_wait));
    }
    mysql_close(&connection);
}

bool mariadb_driver::reusable_connection(connection_type& connection) noexcept {
    unsigned int status = 0;
    if (mysql_more_results(&connection) != 0 || mariadb_get_infov(&connection, MARIADB_CONNECTION_SERVER_STATUS, &status) != 0) {
        return false;
    }
    return (status & SERVER_STATUS_IN_TRANS) == 0 && (status & SERVER_STATUS_AUTOCOMMIT) != 0;
}

bool mariadb_driver::idle_connection_alive(connection_type& connection) noexcept {
    const auto native = mysql_native_socket(connection);
    return native != db_slot_socket::invalid_socket && peek_db_idle_socket(native) == db_idle_socket_status::quiet;
}

namespace {

template <typename result_type>
task<result_type> run_mysql_cached(mariadb_pool& pool, std::size_t index, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline_value) {
    constexpr bool returns_rows = std::is_same_v<result_type, db_rows>;
    constexpr auto intent = returns_rows ? mariadb_statement_intent::query : mariadb_statement_intent::execute;
    validate_mariadb_sql_length(sql.size());
    validate_mariadb_parameters(params);
    auto& slot = pool.slot(index);
    auto& statements = slot.session_.statements_;
    const auto classification = classify_mariadb_statement(sql);
    if (classification.names_session_tracking_) {
        statements.untrack();
    }
    for (bool may_retry = true;; may_retry = false) {
        std::optional<mariadb_statement_cache::entry_ref> found;
        if (classification.preparable_) {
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
        auto run = found.has_value() ? start_mariadb_prepared(statements, *found, params) : start_mariadb_transient_prepared(statements, sql, params);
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
        if (auto failure = take_mariadb_statement_failure(run.result_, intent)) {
            std::rethrow_exception(failure);
        }
        if constexpr (returns_rows) {
            co_return output;
        } else {
            co_return make_mysql_exec_result(run.result_.execution_);
        }
    }
    co_await run_mysql_text_statement(pool, index, sql, classification, deadline_value);
    auto& connection = *slot.connection_;
    mariadb_statement_result result{
        .execution_ = {
            .affected_rows_ = static_cast<std::uint64_t>(mysql_affected_rows(&connection)),
            .insert_id_ = static_cast<std::uint64_t>(mysql_insert_id(&connection)),
        },
    };
    auto output = db_result_access::make_result();
    auto* raw_result = co_await store_mysql_result(pool, index, deadline_value);
    if (raw_result == nullptr && (mysql_field_count(&connection) != 0 || mysql_errno(&connection) != 0)) {
        throw mysql_statement_error(pool, index, "mysql_store_result");
    }
    if (raw_result != nullptr) {
        result.row_sets_ = mariadb_row_set_shape::single;
        if constexpr (returns_rows) {
            db_result_access::own_raw_result(output, raw_result, &free_stored_result);
        } else {
            free_stored_result(raw_result);
        }
    }
    if (mysql_more_results(&connection) != 0 && co_await finish_mysql_results(pool, index, deadline_value)) {
        result.row_sets_ = mariadb_row_set_shape::extra;
    }
    if (auto failure = take_mariadb_statement_failure(result, intent)) {
        std::rethrow_exception(failure);
    }
    if constexpr (returns_rows) {
        materialize_mysql_rows(output, *raw_result);
        co_return output;
    } else {
        co_return make_mysql_exec_result(result.execution_);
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
    validate_mariadb_sql_length(sql.size());
    validate_mariadb_parameters(params);
    const auto classification = classify_mariadb_statement(sql);
    auto& slot = pool.slot(index);
    auto& statements = slot.session_.statements_;
    if (params.empty()) {
        co_await run_mysql_text_statement(pool, index, sql, classification, deadline_value);
        auto& connection = *slot.connection_;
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
        if (field_count == 0 || fields_value == nullptr) {
            throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB stream result has no field metadata");
        }
        start.column_names_.reserve(field_count);
        for (std::size_t i = 0; i < field_count; ++i) {
            if (fields_value[i].name == nullptr) {
                throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB stream result has an unnamed field");
            }
            start.column_names_.emplace_back(fields_value[i].name, static_cast<std::size_t>(fields_value[i].name_length));
        }
        slot.session_.stream_ = {result.release(), nullptr, &statements};
        start.result_ = &slot.session_.stream_;
        co_return start;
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
            }
        }

        mariadb_statement_cache& cache_;
        MYSQL_STMT* stmt_;
        bool prepared_on_server_{false};
    } guard{statements, raw_stmt};

    int failed = 0;
    int status = mysql_stmt_prepare_start(&failed, raw_stmt, sql.data(), static_cast<unsigned long>(sql.size()));
    while (status != 0) {
        // Retire on unwind if socket wait cancels/times out mid-prepare.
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
    status = mysql_stmt_execute_start(&failed, raw_stmt);
    while (status != 0) {
        status = mysql_stmt_execute_cont(&failed, raw_stmt, co_await wait_for_mysql(pool, index, status, deadline_value));
    }
    if (failed != 0) {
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
    if (raw_stmt->fields == nullptr || connection.fields == nullptr || mysql_field_count(&connection) != field_count) {
        throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB stream statement field metadata does not match the result");
    }
    auto* binds = bind_mariadb_stmt_results(statements, raw_stmt->fields, field_count, true);
    if (mysql_stmt_bind_result(raw_stmt, binds) != 0) {
        throw mariadb_stmt_error(*raw_stmt, "mysql_stmt_bind_result");
    }
    db_stream_start start;
    start.column_names_.reserve(field_count);
    for (std::size_t i = 0; i < field_count; ++i) {
        const auto& field = connection.fields[i];
        if (field.name == nullptr) {
            throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB stream result has an unnamed field");
        }
        start.column_names_.emplace_back(field.name, static_cast<std::size_t>(field.name_length));
    }
    slot.session_.stream_ = {nullptr, std::exchange(guard.stmt_, nullptr), &statements};
    start.result_ = &slot.session_.stream_;
    co_return start;
}

task<void> mariadb_driver::close_stream(pool_type& pool, std::size_t index, void*& result_value, const operation_deadline& deadline_value) {
    auto* stream = static_cast<mariadb_stream_state*>(result_value);
    if (stream->stmt_ != nullptr) {
        auto* stmt = stream->stmt_;
        auto& statements = *stream->cache_;
        for (;;) {
            int fetched = 0;
            int status = mysql_stmt_fetch_start(&fetched, stmt);
            while (status != 0) {
                status = mysql_stmt_fetch_cont(&fetched, stmt, co_await wait_for_mysql(pool, index, status, deadline_value));
            }
            if (fetched == MYSQL_NO_DATA) {
                break;
            }
            if (fetched != 0 && fetched != MYSQL_DATA_TRUNCATED) {
                statements.release_wide_column_buffers();
                throw mariadb_stmt_error(*stmt, "mysql_stmt_fetch");
            }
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
    mysql_free_result(raw_result);
    stream->text_result_ = nullptr;
    result_value = nullptr;
    if (mysql_more_results(&connection) != 0 && co_await finish_mysql_results(pool, index, deadline_value)) {
        std::rethrow_exception(mariadb_extra_row_set_failure());
    }
}

task<db_stream_step> mariadb_driver::read_stream_row(pool_type& pool, std::size_t index, void*& result_value, std::vector<db_field>& fields, std::vector<std::string>& column_names, const operation_deadline& deadline_value) {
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
            co_return db_stream_end::exhausted;
        }
        if (fetched != 0 && fetched != MYSQL_DATA_TRUNCATED) {
            statements.release_wide_column_buffers();
            throw mariadb_stmt_error(*stmt, "mysql_stmt_fetch");
        }
        const auto field_count = static_cast<std::size_t>(stmt->field_count);
        fields.clear();
        fields.reserve(field_count);
        for (std::size_t i = 0; i < field_count; ++i) {
            fields.push_back(decode_mariadb_stmt_field(*stmt, i, stmt->fields[i], statements.binds_[i], statements.columns_[i]));
        }
        co_return db_result_access::borrowed_row(fields.data(), fields.size(), column_names.data(), column_names.size());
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
        co_return db_stream_end::exhausted;
    }
    const auto field_count = static_cast<std::size_t>(mysql_num_fields(raw_result));
    const auto* lengths = mysql_fetch_lengths(raw_result);
    co_return db_result_access::materialize_stream_row(fields, column_names, field_count, [&](std::size_t i) -> std::optional<std::string_view> {
        return row[i] == nullptr ? std::nullopt : std::optional<std::string_view>(std::string_view(row[i], lengths[i]));
    });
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

namespace {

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
    const bool library_text = error_code == backend_error_code::connect_failed || native_code == 0 || (native_code >= CR_MIN_ERROR && native_code <= CR_MAX_ERROR) || (native_code >= CER_MIN_ERROR && native_code <= CER_MAX_ERROR);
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

db_error mysql_error(st_mysql& connection, std::string_view operation, backend_error_code error_code) {
    return mariadb_error(operation, mysql_errno(&connection), mysql_sqlstate(&connection), mysql_error(&connection), error_code);
}

bool mariadb_connection_failure(unsigned int native_code) noexcept {
    return native_code == 0 || (native_code >= CR_MIN_ERROR && native_code <= CR_MAX_ERROR) || (native_code >= CER_MIN_ERROR && native_code <= CER_MAX_ERROR) || session_ended(native_code);
}

void free_stored_result(void* result_value) noexcept {
    mysql_free_result(static_cast<st_mysql_res*>(result_value));
}

}  // namespace ruvia::detail
