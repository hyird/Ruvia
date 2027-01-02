#include "postgresql/postgresql_driver.h"

#include <array>
#include <cstddef>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <libpq-fe.h>

#include "postgresql/postgresql_driver_internal.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/db_result.h"
#include "sql/execution/db_pipeline.h"
#include "sql/execution/db_pool.h"
#include "sql/execution/db_slot_socket.h"
#include "sql/query/db_sql_lexer.h"
#include "transport/dns/dns_resolver.h"
#include "transport/tls/client_tls.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] std::string_view postgresql_error_field(const PGresult& result_value, int field) noexcept {
    const char* value = PQresultErrorField(&result_value, field);
    return value == nullptr ? std::string_view{} : std::string_view(value);
}

[[nodiscard]] db_error_kind classify_postgresql_error(backend_error_code error_code, std::string_view state) noexcept {
    if (state == "23505") {
        return db_error_kind::unique_violation;
    }
    if (state == "23503") {
        return db_error_kind::foreign_key_violation;
    }
    if (state == "23514") {
        return db_error_kind::check_violation;
    }
    if (state == "23502") {
        return db_error_kind::not_null_violation;
    }
    if (state == "40001") {
        return db_error_kind::serialization_failure;
    }
    if (state == "40P01") {
        return db_error_kind::deadlock_detected;
    }
    if (state == "55P03") {
        return db_error_kind::lock_timeout;
    }
    if (state == "57014") {
        return db_error_kind::statement_timeout;
    }
    if (state.starts_with("08") || state == "57P01" || state == "57P02" || state == "57P03") {
        return db_error_kind::connection_lost;
    }
    if (state.starts_with("42")) {
        return db_error_kind::syntax_or_schema_error;
    }
    if (state.starts_with("22")) {
        return db_error_kind::data_conversion_error;
    }

    return default_db_error_kind(error_code);
}

[[nodiscard]] bool send_stream_query(postgresql_pool& pool, std::size_t index, db_c_str_view sql, std::span<const db_value> params, db_statement_commit& commit) {
    auto* connection = pool.slot(index).connection_;
    const postgresql_params encoded(params);
    if (PQenterPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
    }
    if (PQsendQueryParams(connection, sql.c_str(), encoded.count(), encoded.types(), encoded.values(), encoded.lengths(), encoded.formats(), 0) == 0) {
        throw postgresql_error(*connection, "PQsendQueryParams", backend_error_code::io_error);
    }
    commit = db_statement_commit::possible;
    if (PQsetSingleRowMode(connection) == 0) {
        throw postgresql_error(*connection, "PQsetSingleRowMode", backend_error_code::io_error);
    }
    if (PQsendPipelineSync(connection) == 0) {
        throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
    }
    return flush_postgresql(*connection);
}

task<void> finish_stream_query(postgresql_pool& pool, std::size_t index, const PGresult& terminal, const operation_deadline& deadline_value) {
    auto* connection = pool.slot(index).connection_;
    std::optional<db_error> failure;
    switch (PQresultStatus(&terminal)) {
        case PGRES_FATAL_ERROR:
            remember_sql_error(*connection, terminal, failure, "PostgreSQL stream");
            break;
        case PGRES_TUPLES_OK:
        case PGRES_COMMAND_OK:
        case PGRES_EMPTY_QUERY:
            break;
        default:
            throw postgresql_protocol_failure("PostgreSQL stream returned an unsupported result status");
    }

    try {
        for (;;) {
            if (PQisBusy(connection) != 0) {
                co_await wait_until_result_ready(pool, index, deadline_value);
            }
            const postgresql_result_owner boundary(PQgetResult(connection));
            if (boundary == nullptr) {
                break;
            }
            if (PQresultStatus(boundary.get()) != PGRES_FATAL_ERROR) {
                throw postgresql_protocol_failure("PostgreSQL stream command boundary is missing");
            }
            remember_sql_error(*connection, *boundary, failure, "PostgreSQL stream");
        }
        bool awaiting_sync_error_boundary = false;
        for (;;) {
            if (PQisBusy(connection) != 0) {
                co_await wait_until_result_ready(pool, index, deadline_value);
            }
            const postgresql_result_owner sync(PQgetResult(connection));
            if (consume_sync_result(*connection, sync.get(), failure, awaiting_sync_error_boundary, "PostgreSQL stream")) {
                break;
            }
        }
        if (PQexitPipelineMode(connection) == 0) {
            throw postgresql_error(*connection, "PQexitPipelineMode", backend_error_code::protocol_error);
        }
    } catch (const db_error& error) {
        const auto code = error.code();
        if (!failure.has_value() || code == backend_error_code::cancelled || code == backend_error_code::timeout || code == backend_error_code::closing) {
            throw;
        }
        pool.close_slot(index);
    }
    if (failure.has_value()) {
        throw std::move(*failure);
    }
}

template <typename result_type>
task<result_type> run_single_statement(
    postgresql_pool& pool,
    std::size_t index,
    db_c_str_view sql,
    std::span<const db_value> params,
    const operation_deadline& deadline_value,
    db_statement_policy policy,
    db_statement_commit* commit,
    postgresql_single_boundary required = postgresql_single_boundary::none) {
    constexpr auto shape = std::is_same_v<result_type, db_rows> ? postgresql_result_shape::rows : postgresql_result_shape::command;
    const postgresql_params encoded(params);
    auto* connection = pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    bool force_prepare = false;

    for (bool may_retry = true;; may_retry = false) {
        if (policy == db_statement_policy::cached && !force_prepare) {
            const auto probe = statements.peek(sql, encoded.type_span());
            if (probe.has_value()) {
                auto* payload = statements.payload(*probe);
                if (payload != nullptr && payload->verified_ddl_epoch_ != pool.ddl_epoch()) {
                    if (!co_await verify_described_shape(pool, index, *probe, deadline_value)) {
                        force_prepare = true;
                    }
                }
            }
        }

        if (PQenterPipelineMode(connection) == 0) {
            throw postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
        }
        const auto flight = queue_statement(pool, index, sql, encoded, policy, force_prepare);
        if (commit != nullptr) {
            *commit = db_statement_commit::possible;
        }
        force_prepare = false;
        if (PQsendPipelineSync(connection) == 0) {
            throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
        }
        if (flush_postgresql(*connection)) {
            co_await flush_output(pool, index, deadline_value);
        }

        auto output = db_result_access::make_result();
        postgresql_flight_results results;
        for (;;) {
            while (PQisBusy(connection) != 0) {
                co_await wait_for_postgresql(pool, index, db_socket_readiness::read, deadline_value);
                (void)exchange_postgresql_io(*connection, false);
            }
            const bool synced = consume_flight_result(pool, index, flight, results, PQgetResult(connection), shape, shape == postgresql_result_shape::rows ? &output : nullptr);
            if (commit != nullptr) {
                if (results.failure_) {
                    *commit = db_statement_commit::none;
                } else if (synced) {
                    // Local shape and decoding errors do not undo a server commit.
                    // AND CHAIN starts the next transaction before Sync. A
                    // ROLLBACK tag also covers ROLLBACK TO, which stays open.
                    if (results.boundary_ == db_statement_commit::confirmed ||
                        (results.boundary_ == db_statement_commit::rolled_back && postgresql_driver::classify_transaction_boundary(sql) != postgresql_single_boundary::none)) {
                        *commit = results.boundary_;
                    } else if (const auto open = postgresql_driver::transaction_open(*connection)) {
                        *commit = *open ? db_statement_commit::pending : db_statement_commit::confirmed;
                    }
                }
            }
            if (synced) {
                break;
            }
        }

        if (PQexitPipelineMode(connection) == 0) {
            throw postgresql_error(*connection, "PQexitPipelineMode", backend_error_code::protocol_error);
        }

        // Only the framework's plain COMMIT/ROLLBACK must leave the session
        // idle. A contradictory acknowledgement cannot rule out a commit.
        if (required != postgresql_single_boundary::none && !results.failure_) {
            const bool committed = results.boundary_ == db_statement_commit::confirmed;
            const bool rolled_back = results.boundary_ == db_statement_commit::rolled_back;
            const bool valid_tag = rolled_back || (committed && required == postgresql_single_boundary::commit);
            if (!valid_tag || results.returned_rows_ || PQtransactionStatus(connection) != PQTRANS_IDLE) {
                throw postgresql_protocol_failure("PostgreSQL transaction completion did not match the requested boundary");
            }
            if (required == postgresql_single_boundary::commit && rolled_back) {
                results.failure_.emplace(backend_error_code::command_failed, db_driver::postgresql, "PostgreSQL transaction was not committed");
            }
        }
        const auto retry = may_retry && PQtransactionStatus(connection) == PQTRANS_IDLE
            ? postgresql_flight_retry::stale_before_execution
            : postgresql_flight_retry::forbidden;
        const auto end = finish_flight(statements, flight, results, shape, retry);
        if (end == postgresql_flight_end::retry) {
            force_prepare = true;
            continue;
        }
        if (end != postgresql_flight_end::completed) {
            std::rethrow_exception(flight_failure(end, results));
        }
        if constexpr (shape == postgresql_result_shape::rows) {
            co_return output;
        } else {
            co_return db_result_access::make_exec_result(results.affected_rows_);
        }
    }
}

}  // namespace

db_slot_socket::native_socket_type postgresql_socket(postgresql_pool& pool, std::size_t slot) {
    const auto native = PQsocket(pool.slot(slot).connection_);
    if (native < 0) {
        throw db_error(backend_error_code::io_error, db_driver::postgresql, "PostgreSQL connection socket is unavailable",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
    return static_cast<db_slot_socket::native_socket_type>(native);
}

bool flush_postgresql(pg_conn& connection) {
    const auto status = PQflush(&connection);
    if (status < 0) {
        throw postgresql_error(connection, "PQflush", backend_error_code::io_error);
    }
    return status != 0;
}

bool exchange_postgresql_io(pg_conn& connection, bool output_pending) {
    if (PQconsumeInput(&connection) == 0) {
        throw postgresql_error(connection, "PQconsumeInput", backend_error_code::io_error);
    }
    return output_pending && flush_postgresql(connection);
}

db_driver_socket_wait<postgresql_driver> wait_for_postgresql(postgresql_pool& pool, std::size_t index, db_socket_readiness wanted, const operation_deadline& deadline_value) {
    if (deadline_value.expired()) {
        throw pool.timed_out();
    }
    return db_driver_socket_wait<postgresql_driver>{
        pool,
        pool.wait_socket(
            index,
            postgresql_socket(pool, index),
            wanted,
            deadline_value.constrained_by(db_io_timeout(pool.config(), wanted)).deadline(),
            deadline_value)
    };
}

task<void> flush_output(postgresql_pool& pool, std::size_t index, const operation_deadline& deadline_value) {
    auto& connection = *pool.slot(index).connection_;
    do {
        co_await wait_for_postgresql(pool, index, db_socket_readiness::read | db_socket_readiness::write, deadline_value);
    } while (exchange_postgresql_io(connection, true));
}

task<void> wait_until_result_ready(postgresql_pool& pool, std::size_t index, const operation_deadline& deadline_value) {
    auto* connection = pool.slot(index).connection_;
    while (PQisBusy(connection) != 0) {
        co_await wait_for_postgresql(pool, index, db_socket_readiness::read, deadline_value);
        (void)exchange_postgresql_io(*connection, false);
    }
}

bool postgresql_stale_statement(const PGresult& result_value) noexcept {
    const auto state = postgresql_error_field(result_value, PG_DIAG_SQLSTATE);
    return state == "26000" || state == "0A000";
}

bool postgresql_stale_before_execution(const PGresult& result_value) noexcept {
    const auto state = postgresql_error_field(result_value, PG_DIAG_SQLSTATE);
    const auto routine = postgresql_error_field(result_value, PG_DIAG_SOURCE_FUNCTION);
    return (state == "26000" && routine == "FetchPreparedStatement") || (state == "0A000" && routine == "RevalidateCachedQuery");
}

void remember_sql_error(pg_conn& connection, const PGresult& result_value, std::optional<db_error>& failure, std::string_view operation) {
    if (PQstatus(&connection) == CONNECTION_BAD) {
        throw postgresql_error(connection, operation, backend_error_code::io_error, &result_value);
    }
    if (!failure.has_value()) {
        failure.emplace(postgresql_error(connection, operation, backend_error_code::command_failed, &result_value));
    }
}

bool consume_sync_result(pg_conn& connection, const PGresult* result_value, std::optional<db_error>& failure, bool& awaiting_error_boundary, std::string_view operation) {
    if (result_value == nullptr) {
        if (std::exchange(awaiting_error_boundary, false)) {
            return false;
        }
    } else {
        const auto status = PQresultStatus(result_value);
        if (status == PGRES_PIPELINE_SYNC) {
            return true;
        }
        if (status == PGRES_FATAL_ERROR) {
            remember_sql_error(connection, *result_value, failure, operation);
            awaiting_error_boundary = true;
            return false;
        }
    }
    throw postgresql_protocol_failure("PostgreSQL pipeline ended without its Sync");
}

postgresql_transaction_control postgresql_control(std::string_view sql) noexcept {
    const auto next_word = [&sql] {
        const auto word = leading_sql_keyword(sql, db_driver::postgresql);
        sql.remove_prefix(static_cast<std::size_t>(word.data() - sql.data()) + word.size());
        return word;
    };
    auto word = next_word();
    while (word.empty() && sql.starts_with(';')) {
        sql.remove_prefix(1);
        word = next_word();
    }
    if (sql_ascii_iequals(word, "PREPARE")) {
        return {sql_ascii_iequals(next_word(), "TRANSACTION") ? postgresql_boundary::prepare : postgresql_boundary::none};
    }
    const bool commits = sql_ascii_iequals(word, "COMMIT") || sql_ascii_iequals(word, "END");
    const bool rolls_back = sql_ascii_iequals(word, "ROLLBACK") || sql_ascii_iequals(word, "ABORT");
    if (!commits && !rolls_back) {
        return {};
    }

    word = next_word();
    if (sql_ascii_iequals(word, "PREPARED")) {
        return {commits ? postgresql_boundary::commit_prepared : postgresql_boundary::none};
    }
    if (sql_ascii_iequals(word, "WORK") || sql_ascii_iequals(word, "TRANSACTION")) {
        word = next_word();
    }
    if (rolls_back && sql_ascii_iequals(word, "TO")) {
        return {};
    }
    return {
        commits ? postgresql_boundary::commit : postgresql_boundary::rollback,
        sql_ascii_iequals(word, "AND") && sql_ascii_iequals(next_word(), "CHAIN"),
    };
}

db_error postgresql_error(const pg_conn& connection, std::string_view operation, backend_error_code error_code, const pg_result* result_value) {
    if (error_code == backend_error_code::command_failed && PQstatus(&connection) == CONNECTION_BAD) {
        error_code = backend_error_code::io_error;
    }
    std::string error(operation);
    error.append(" failed");
    std::string_view state_view{};
    std::string_view message_view{};
    std::string_view constraint_view{};
    std::string_view table_view{};
    std::string_view column_view{};
    if (result_value != nullptr) {
        state_view = postgresql_error_field(*result_value, PG_DIAG_SQLSTATE);
        message_view = postgresql_error_field(*result_value, PG_DIAG_MESSAGE_PRIMARY);
        constraint_view = postgresql_error_field(*result_value, PG_DIAG_CONSTRAINT_NAME);
        table_view = postgresql_error_field(*result_value, PG_DIAG_TABLE_NAME);
        column_view = postgresql_error_field(*result_value, PG_DIAG_COLUMN_NAME);
        const std::array<std::pair<std::string_view, std::string_view>, 4> fields{{
            {" [sqlstate=", state_view},
            {" [constraint=", constraint_view},
            {" [table=", table_view},
            {" [column=", column_view},
        }};
        for (const auto& [label, value] : fields) {
            if (!value.empty()) {
                error.append(label);
                error.append(value);
                error.push_back(']');
            }
        }
    } else if (error_code == backend_error_code::connect_failed) {
        const char* message = PQerrorMessage(&connection);
        if (message != nullptr && message[0] != '\0') {
            while (*message == ' ' || *message == '\r' || *message == '\n') {
                ++message;
            }
            message_view = message;
            while (!message_view.empty() && (message_view.back() == '\r' || message_view.back() == '\n')) {
                message_view.remove_suffix(1);
            }
        }
        if (!message_view.empty()) {
            error.append(": ");
            error.append(message_view);
        }
    }
    return db_error(
        error_code,
        db_driver::postgresql,
        error,
        db_error_info{
            .kind_ = classify_postgresql_error(error_code, state_view),
            .vendor_code_ = std::nullopt,
            .sqlstate_ = state_view,
            .server_message_ = message_view,
            .constraint_name_ = constraint_view,
            .table_name_ = table_view,
            .column_name_ = column_view,
        });
}

task<void> postgresql_driver::connect(pool_type& pool, std::size_t index, const operation_deadline& deadline_value) {
    const auto& config = pool.config();
    auto& slot = pool.slot(index);
    slot.session_.statements_.clear();

    auto tls_host = config.tls_.tls_host(config.host_);
    if (tls_host.ends_with('.') && !is_client_ip_address(tls_host)) {
        tls_host.remove_suffix(1);
    }
    const bool use_tls = config.tls_.verifies_peer();
    pool.require_connecting(index, deadline_value);

    auto resolved_hosts = make_postgresql_resolved_host_list(tls_host, co_await pool.resolve_host(index, deadline_value));
    pool.require_connecting(index, deadline_value);

    const auto port = format_db_port(config.port_);
    const char* minimum_tls = config.tls_.minimum_version_ == tls_version::tls_1_3 ? "TLSv1.3" : "TLSv1.2";
    const std::array<const char*, 14> keywords{
        "host",
        "hostaddr",
        "port",
        "user",
        "password",
        "dbname",
        "client_encoding",
        "options",
        "sslmode",
        "sslcertmode",
        "sslsni",
        "gssencmode",
        "ssl_min_protocol_version",
        nullptr
    };
    const std::array<const char*, 14> values{
        resolved_hosts.hosts_.c_str(),
        resolved_hosts.addresses_.c_str(),
        port.data(),
        config.username_.c_str(),
        config.password_.c_str(),
        config.database_.c_str(),
        "UTF8",
        "-c TimeZone=UTC",
        use_tls ? "require" : "disable",
        "disable",
        "0",
        "disable",
        minimum_tls,
        nullptr
    };

    {
        native_tls_context_scope tls_scope(borrowed_text(config.host_), pool.tls_storage());
        slot.connection_ = PQconnectStartParams(keywords.data(), values.data(), 0);
        tls_scope.rethrow_failure();
    }
    pool.require_connecting(index, deadline_value);
    if (slot.connection_ == nullptr) {
        throw db_error(backend_error_code::connect_failed, db_driver::postgresql, "PQconnectStartParams failed",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
    if (PQstatus(slot.connection_) == CONNECTION_BAD) {
        throw postgresql_error(*slot.connection_, "PQconnectStartParams", backend_error_code::connect_failed);
    }

    auto status = PGRES_POLLING_WRITING;
    while (status == PGRES_POLLING_READING || status == PGRES_POLLING_WRITING || status == PGRES_POLLING_ACTIVE) {
        if (status != PGRES_POLLING_ACTIVE) {
            co_await wait_for_postgresql(
                pool,
                index,
                status == PGRES_POLLING_READING ? db_socket_readiness::read : db_socket_readiness::write,
                deadline_value);
        }
        pool.require_connecting(index, deadline_value);
        {
            native_tls_context_scope tls_scope(borrowed_text(config.host_), pool.tls_storage());
            status = PQconnectPoll(slot.connection_);
            tls_scope.rethrow_failure();
        }
        pool.require_connecting(index, deadline_value);
    }

    if (status != PGRES_POLLING_OK || PQstatus(slot.connection_) != CONNECTION_OK) {
        throw postgresql_error(*slot.connection_, "PQconnectPoll", backend_error_code::connect_failed);
    }
    if (use_tls && PQsslInUse(slot.connection_) != 1) {
        throw db_error(backend_error_code::connect_failed, db_driver::postgresql, "PostgreSQL refused required TLS",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
    if (PQsetnonblocking(slot.connection_, 1) != 0) {
        throw postgresql_error(*slot.connection_, "PQsetnonblocking", backend_error_code::connect_failed);
    }
}

void postgresql_driver::close_connection(connection_type& connection) noexcept {
    PQfinish(&connection);
}

bool postgresql_driver::reusable_connection(connection_type& connection) noexcept {
    return PQstatus(&connection) == CONNECTION_OK && PQisBusy(&connection) == 0 && transaction_open(connection) == false && PQpipelineStatus(&connection) == PQ_PIPELINE_OFF;
}

bool postgresql_driver::can_rollback_on_drop(connection_type& connection) noexcept {
    return transaction_open(connection) == true && PQpipelineStatus(&connection) == PQ_PIPELINE_OFF && PQisBusy(&connection) == 0;
}

bool postgresql_driver::transaction_started(connection_type& connection) noexcept {
    // An aborted transaction can be rolled back, but cannot accept new work.
    return PQstatus(&connection) == CONNECTION_OK && PQtransactionStatus(&connection) == PQTRANS_INTRANS;
}

std::optional<bool> postgresql_driver::transaction_open(connection_type& connection) noexcept {
    if (PQstatus(&connection) != CONNECTION_OK) {
        return std::nullopt;
    }
    switch (PQtransactionStatus(&connection)) {
        case PQTRANS_IDLE:
            return false;
        case PQTRANS_INTRANS:
        case PQTRANS_INERROR:
            return true;
        case PQTRANS_ACTIVE:
        case PQTRANS_UNKNOWN:
            return std::nullopt;
    }
    return std::nullopt;
}

bool postgresql_driver::idle_connection_alive(connection_type& connection) noexcept {
    const auto native = PQsocket(&connection);
    if (PQstatus(&connection) != CONNECTION_OK || PQpipelineStatus(&connection) != PQ_PIPELINE_OFF || native < 0) {
        return false;
    }
    const auto driver_socket = static_cast<db_slot_socket::native_socket_type>(native);
    auto status = peek_db_idle_socket(driver_socket);
    if (status == db_idle_socket_status::pending_data) {
        if (PQconsumeInput(&connection) == 0 || PQstatus(&connection) != CONNECTION_OK) {
            return false;
        }
        status = peek_db_idle_socket(driver_socket);
    }
    return status == db_idle_socket_status::quiet;
}

postgresql_single_boundary postgresql_driver::classify_transaction_boundary(std::string_view sql) noexcept {
    switch (postgresql_control(sql).boundary_) {
        case postgresql_boundary::commit:
        case postgresql_boundary::commit_prepared:
            return postgresql_single_boundary::commit;
        case postgresql_boundary::rollback:
            return postgresql_single_boundary::rollback;
        case postgresql_boundary::none:
        case postgresql_boundary::prepare:
            return postgresql_single_boundary::none;
    }
    return postgresql_single_boundary::none;
}

task<db_rows> postgresql_driver::query(pool_type& pool, std::size_t index, db_c_str_view sql, std::span<const db_value> params, const operation_deadline& deadline_value, db_statement_policy policy, db_statement_commit* commit) {
    return run_single_statement<db_rows>(pool, index, sql, params, deadline_value, policy, commit);
}

task<db_exec_result> postgresql_driver::execute(pool_type& pool, std::size_t index, db_c_str_view sql, std::span<const db_value> params, const operation_deadline& deadline_value, db_statement_policy policy, db_statement_commit* commit) {
    return run_single_statement<db_exec_result>(pool, index, sql, params, deadline_value, policy, commit);
}

task<db_exec_result> postgresql_driver::finish_transaction(pool_type& pool, std::size_t index, const operation_deadline& deadline_value, db_statement_commit* commit) {
    const auto required = commit ? postgresql_single_boundary::commit : postgresql_single_boundary::rollback;
    return run_single_statement<db_exec_result>(pool, index, commit ? "COMMIT" : "ROLLBACK", {}, deadline_value, pool.config().statement_policy_, commit, required);
}

task<db_stream_start> postgresql_driver::start_stream(pool_type& pool, std::size_t index, db_c_str_view sql, std::span<const db_value> params, const operation_deadline& deadline_value, db_statement_commit& commit) {
    if (send_stream_query(pool, index, sql, params, commit)) {
        co_await flush_output(pool, index, deadline_value);
    }
    auto* connection = pool.slot(index).connection_;
    if (PQisBusy(connection) != 0) {
        co_await wait_until_result_ready(pool, index, deadline_value);
    }
    postgresql_result_owner first(PQgetResult(connection));
    if (first.get() == nullptr) {
        throw postgresql_protocol_failure("PostgreSQL stream ended without its result");
    }
    db_stream_start result;
    const auto status = PQresultStatus(first.get());
    if (status == PGRES_SINGLE_TUPLE || status == PGRES_TUPLES_OK) {
        const auto count = postgresql_field_count(*first);
        populate_postgresql_column_names(result.column_names_, *first, count);
        result.result_ = first.release();
        co_return result;
    }
    try {
        co_await finish_stream_query(pool, index, *first, deadline_value);
    } catch (const db_error& error) {
        if (error.code() == backend_error_code::command_failed) {
            commit = db_statement_commit::none;
        }
        throw;
    }
    result.returns_rows_ = false;
    co_return result;
}

task<db_stream_step> postgresql_driver::read_stream_row(pool_type& pool, std::size_t index, void*& pending_result, db_rows_storage& row_storage, const operation_deadline& deadline_value) {
    auto* connection = pool.slot(index).connection_;
    postgresql_result_owner result_value(static_cast<PGresult*>(std::exchange(pending_result, nullptr)));
    if (result_value.get() == nullptr) {
        if (PQisBusy(connection) != 0) {
            co_await wait_until_result_ready(pool, index, deadline_value);
        }
        result_value.reset(PQgetResult(connection));
    }
    if (result_value.get() == nullptr) {
        throw postgresql_protocol_failure("PostgreSQL stream ended without its result");
    }
    const auto status = PQresultStatus(result_value.get());
    if (status == PGRES_SINGLE_TUPLE) {
        materialize_stream_single_row(*result_value, row_storage);
        co_return db_stream_step::row;
    }
    if (status == PGRES_TUPLES_OK && postgresql_field_count(*result_value) != row_storage.column_names_.size()) {
        throw postgresql_protocol_failure("PostgreSQL stream result does not match its column metadata");
    }
    co_await finish_stream_query(pool, index, *result_value, deadline_value);
    co_return status == PGRES_TUPLES_OK ? db_stream_step::exhausted : db_stream_step::no_row_set;
}

void postgresql_driver::close_stream(pool_type& pool, std::size_t index, void*& pending_result) noexcept {
    discard_stream(std::exchange(pending_result, nullptr));
    pool.close_slot(index);
}

void postgresql_driver::discard_stream(void* pending_result) noexcept {
    PQclear(static_cast<PGresult*>(pending_result));
}

}  // namespace ruvia::detail
