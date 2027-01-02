#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <libpq-fe.h>

#include "postgresql/postgresql_driver_internal.h"
#include "ruvia/db_pipeline.h"
#include "sql/execution/db_pipeline.h"
#include "sql/execution/db_pool.h"
#include "sql/execution/db_slot_socket.h"

namespace ruvia::detail {
namespace {

void apply_postgresql_describe_result(
    postgresql_cached_statement& payload,
    const PGresult& result_value,
    std::uint64_t describe_ddl_epoch,
    bool check_existing_drift,
    bool& column_drift) {
    if (check_existing_drift && payload.result_format_ != postgresql_result_format::undescribed) {
        if (!postgresql_column_oids_match(result_value, payload.column_oids_)) {
            column_drift = true;
            return;
        }
    } else {
        const auto count = postgresql_field_count(result_value);
        payload.column_oids_.resize(count);
        bool binary = count != 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto oid = PQftype(&result_value, static_cast<int>(i));
            payload.column_oids_[i] = oid;
            binary = binary && pg_supports_binary_oid(oid);
        }
        payload.result_format_ = binary ? postgresql_result_format::binary : postgresql_result_format::text;
    }
    payload.verified_ddl_epoch_ = describe_ddl_epoch;
}

void consume_postgresql_setup_step(
    postgresql_statement_cache& statements,
    const postgresql_flight& flight,
    std::size_t sub_command_index,
    const PGresult& result_value,
    ExecStatusType status,
    std::string_view protocol_error_message,
    bool& parsed,
    bool& column_drift) {
    if (status != PGRES_COMMAND_OK) {
        throw postgresql_protocol_failure(protocol_error_message);
    }
    const std::size_t sentinel = flight.setup_commands_ + 1U;
    const std::size_t describe_cmd_idx = flight.describe_cmds_ > 0 ? (flight.setup_commands_ - 1U) : sentinel;
    const std::size_t prepare_cmd_idx = flight.prepare_cmds_ > 0 ? (flight.setup_commands_ - 1U - flight.describe_cmds_) : sentinel;
    if (flight.prepare_cmds_ > 0 && sub_command_index == prepare_cmd_idx) {
        parsed = true;
    }
    if (flight.describe_cmds_ > 0 && sub_command_index == describe_cmd_idx && flight.statement_.has_value()) {
        if (auto* payload = statements.payload(*flight.statement_)) {
            apply_postgresql_describe_result(*payload, result_value, flight.describe_ddl_epoch_, !flight.parses_, column_drift);
        }
    }
}

void verify_postgresql_tuple_oids(
    postgresql_statement_cache& statements,
    const postgresql_flight& flight,
    const PGresult& result_value,
    bool& column_drift) {
    if (!flight.statement_.has_value()) {
        return;
    }
    if (const auto* payload = statements.payload(*flight.statement_); payload != nullptr && payload->result_format_ != postgresql_result_format::undescribed) {
        if (!postgresql_column_oids_match(result_value, payload->column_oids_)) {
            column_drift = true;
        }
    }
}

}  // namespace

// Probes DescribePrepared on an existing cached statement after DDL epochs advance.
// Returns true when metadata still matches cached shape, or false if the cached
// statement went stale / column OIDs drifted (forgetting the entry).
task<bool> verify_described_shape(postgresql_pool& pool, std::size_t index, postgresql_statement_cache::entry_ref entry_ref, const operation_deadline& deadline_value) {
    auto* connection = pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    auto* payload = statements.payload(entry_ref);
    if (payload == nullptr) {
        co_return false;
    }
    const auto send_epoch = pool.ddl_epoch();
    if (PQenterPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
    }
    if (PQsendDescribePrepared(connection, payload->name_.data()) == 0) {
        throw postgresql_error(*connection, "PQsendDescribePrepared", backend_error_code::io_error);
    }
    if (PQsendPipelineSync(connection) == 0) {
        throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
    }
    if (flush_postgresql(*connection)) {
        co_await flush_output(pool, index, deadline_value);
    }

    std::optional<db_error> failure;
    bool stale = false;
    bool drift = false;
    bool awaiting_sync_error_boundary = false;
    std::size_t cmd_idx = 0;
    for (;;) {
        if (PQisBusy(connection) != 0) {
            co_await wait_until_result_ready(pool, index, deadline_value);
        }
        const postgresql_result_owner res(PQgetResult(connection));
        if (cmd_idx == 1U) {
            if (consume_sync_result(*connection, res.get(), failure, awaiting_sync_error_boundary, "PostgreSQL describe")) {
                break;
            }
            continue;
        }
        if (res.get() == nullptr) {
            ++cmd_idx;
            continue;
        }
        const auto status = PQresultStatus(res.get());
        if (status == PGRES_PIPELINE_SYNC) {
            throw postgresql_protocol_failure("PostgreSQL pipeline Sync arrived early");
        }
        if (status == PGRES_PIPELINE_ABORTED) {
            continue;
        }
        if (status == PGRES_FATAL_ERROR) {
            if (PQstatus(connection) == CONNECTION_BAD) {
                throw postgresql_error(*connection, "PQsendDescribePrepared", backend_error_code::io_error, res.get());
            }
            stale = stale || postgresql_stale_statement(*res);
            remember_sql_error(*connection, *res, failure, "PostgreSQL describe");
            continue;
        }
        if (status == PGRES_COMMAND_OK) {
            apply_postgresql_describe_result(*payload, *res, send_epoch, true, drift);
        }
    }
    if (PQexitPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQexitPipelineMode", backend_error_code::protocol_error);
    }
    if (stale || drift) {
        (void)statements.forget(entry_ref, false);
        if (PQtransactionStatus(connection) == PQTRANS_INERROR && failure.has_value()) {
            throw std::move(*failure);
        }
        co_return false;
    }
    if (failure.has_value()) {
        throw std::move(*failure);
    }
    co_return true;
}

postgresql_flight queue_statement(
    postgresql_pool& pool,
    std::size_t slot_index,
    db_c_str_view sql,
    const postgresql_params& encoded,
    db_statement_policy policy,
    bool force_prepare) {
    auto* connection = pool.slot(slot_index).connection_;
    auto& statements = pool.slot(slot_index).session_.statements_;
    const auto count = encoded.count();
    const auto* values = encoded.values();
    const auto* types = encoded.types();
    const auto* lengths = encoded.lengths();
    const auto* formats = encoded.formats();
    const auto queue_failure = [connection](std::string_view op) {
        return postgresql_error(*connection, op, backend_error_code::io_error);
    };

    if (policy == db_statement_policy::unnamed_one_shot) {
        if (PQsendQueryParams(connection, sql.c_str(), count, types, values, lengths, formats, 0) == 0) {
            throw queue_failure("PQsendQueryParams");
        }
        return postgresql_flight{};
    }

    const auto lookup = statements.find(
        sql,
        encoded.type_span(),
        true,
        [](std::string_view s, std::span<const unsigned int> t) {
        return postgresql_cached_statement{.name_ = make_postgresql_statement_name(s, t)};
    },
        force_prepare);
    if (!lookup.statement_.has_value()) {
        if (PQsendQueryParams(connection, sql.c_str(), count, types, values, lengths, formats, 0) == 0) {
            throw queue_failure("PQsendQueryParams");
        }
        return postgresql_flight{};
    }

    postgresql_flight flight;
    flight.statement_ = lookup.statement_;
    flight.parses_ = lookup.inserted_;
    const auto& payload = *statements.payload(*lookup.statement_);
    const char* name = payload.name_.data();
    if (lookup.evicted_.has_value()) {
        if (PQsendClosePrepared(connection, lookup.evicted_->name_.data()) == 0) {
            throw queue_failure("PQsendClosePrepared");
        }
        flight.close_evicted_cmds_ = 1;
        ++flight.setup_commands_;
    }
    const auto send_epoch = pool.ddl_epoch();
    const bool epoch_drifted = !lookup.inserted_ && payload.verified_ddl_epoch_ != send_epoch;
    if (lookup.inserted_) {
        if (PQsendClosePrepared(connection, name) == 0) {
            throw queue_failure("PQsendClosePrepared");
        }
        if (PQsendPrepare(connection, name, sql.c_str(), count, types) == 0) {
            throw queue_failure("PQsendPrepare");
        }
        if (PQsendDescribePrepared(connection, name) == 0) {
            throw queue_failure("PQsendDescribePrepared");
        }
        flight.close_self_cmds_ = 1;
        flight.prepare_cmds_ = 1;
        flight.describe_cmds_ = 1;
        flight.describe_ddl_epoch_ = send_epoch;
        flight.setup_commands_ += 3;
    } else if (epoch_drifted) {
        if (PQsendDescribePrepared(connection, name) == 0) {
            throw queue_failure("PQsendDescribePrepared");
        }
        flight.describe_cmds_ = 1;
        flight.describe_ddl_epoch_ = send_epoch;
        ++flight.setup_commands_;
    }
    const int result_format = !epoch_drifted && payload.result_format_ == postgresql_result_format::binary ? 1 : 0;
    if (PQsendQueryPrepared(connection, name, count, values, lengths, formats, result_format) == 0) {
        throw queue_failure("PQsendQueryPrepared");
    }
    return flight;
}

bool consume_flight_result(postgresql_pool& pool, std::size_t index, const postgresql_flight& flight, postgresql_flight_results& results, PGresult* next_result, postgresql_result_shape shape, db_rows* output, bool require_commit) {
    auto& connection = *pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    const std::string_view operation = shape == postgresql_result_shape::rows ? "PostgreSQL query" : "PostgreSQL execute";
    postgresql_result_owner result_value(next_result);
    if (results.command_ == flight.setup_commands_ + 1U) {
        return consume_sync_result(connection, result_value.get(), results.failure_, results.awaiting_sync_error_boundary_, operation);
    }
    if (result_value.get() == nullptr) {
        ++results.command_;
        return false;
    }
    const auto status = PQresultStatus(result_value.get());
    if (status == PGRES_PIPELINE_SYNC) {
        throw postgresql_protocol_failure("PostgreSQL pipeline Sync arrived early");
    }
    if (status == PGRES_PIPELINE_ABORTED) {
        return false;
    }
    if (status == PGRES_FATAL_ERROR) {
        if (PQstatus(&connection) == CONNECTION_BAD) {
            throw postgresql_error(connection, operation, backend_error_code::io_error, result_value.get());
        }
        if (!results.failure_.has_value()) {
            results.statement_failed_ = (results.command_ == flight.setup_commands_) || (flight.describe_cmds_ > 0 && !flight.parses_ && results.command_ + 1U == flight.setup_commands_);
            results.stale_ = postgresql_stale_statement(*result_value);
            results.stale_before_execution_ = postgresql_stale_before_execution(*result_value);
            results.failure_.emplace(postgresql_error(connection, operation, backend_error_code::command_failed, result_value.get()));
        }
        return false;
    }
    if (results.command_ < flight.setup_commands_) {
        consume_postgresql_setup_step(
            statements,
            flight,
            results.command_,
            *result_value,
            status,
            "PostgreSQL statement setup returned an unexpected result",
            results.parsed_,
            results.column_drift_);
        return false;
    }
    if (results.command_ != flight.setup_commands_ || (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK && status != PGRES_EMPTY_QUERY)) {
        throw postgresql_protocol_failure("PostgreSQL statement returned an unsupported result status");
    }
    if (status != PGRES_TUPLES_OK) {
        const std::string_view tag = PQcmdStatus(result_value.get());
        if (tag == "COMMIT") {
            results.boundary_ = db_statement_commit::confirmed;
        } else if (tag == "ROLLBACK") {
            results.boundary_ = db_statement_commit::rolled_back;
        }
        if (require_commit && results.boundary_ != db_statement_commit::confirmed) {
            results.failure_.emplace(backend_error_code::command_failed, db_driver::postgresql, "PostgreSQL transaction was not committed");
            return false;
        }
        results.affected_rows_ = postgresql_affected_rows(*result_value);
        return false;
    }
    if (results.returned_rows_) {
        throw postgresql_protocol_failure("PostgreSQL returned multiple tuple results");
    }
    results.returned_rows_ = true;
    verify_postgresql_tuple_oids(statements, flight, *result_value, results.column_drift_);
    if (shape == postgresql_result_shape::rows && output != nullptr && results.output_failure_ == nullptr) {
        try {
            materialize_result_storage(*output, *result_value);
        } catch (...) {
            db_result_access::clear(*output);
            results.output_failure_ = std::current_exception();
        }
    }
    return false;
}

postgresql_flight_end finish_flight(postgresql_statement_cache& statements, const postgresql_flight& flight, const postgresql_flight_results& results, postgresql_result_shape shape, postgresql_flight_retry retry) noexcept {
    if (flight.statement_.has_value() && ((flight.parses_ && !results.parsed_) || results.column_drift_)) {
        (void)statements.forget(*flight.statement_, false);
    }
    if (results.failure_.has_value()) {
        if (results.statement_failed_ && flight.statement_.has_value() && !flight.parses_ && results.stale_) {
            (void)statements.forget(*flight.statement_, false);
            if (retry == postgresql_flight_retry::stale_before_execution && results.stale_before_execution_) {
                return postgresql_flight_end::retry;
            }
        }
        return postgresql_flight_end::failed;
    }
    if (results.output_failure_ != nullptr) {
        return postgresql_flight_end::output_failed;
    }
    if (shape == postgresql_result_shape::rows && !results.returned_rows_) {
        return postgresql_flight_end::rows_required;
    }
    if (shape == postgresql_result_shape::command && results.returned_rows_) {
        return postgresql_flight_end::rows_refused;
    }
    return postgresql_flight_end::completed;
}

std::exception_ptr flight_failure(postgresql_flight_end end, postgresql_flight_results& results) {
    switch (end) {
        case postgresql_flight_end::failed:
            return std::make_exception_ptr(std::move(*results.failure_));
        case postgresql_flight_end::output_failed:
            return results.output_failure_;
        case postgresql_flight_end::rows_required:
            return std::make_exception_ptr(std::invalid_argument("query() requires row-producing SQL"));
        case postgresql_flight_end::rows_refused:
            return std::make_exception_ptr(std::invalid_argument("execute() does not accept row-producing SQL"));
        case postgresql_flight_end::completed:
        case postgresql_flight_end::retry:
            std::terminate();
    }
    std::terminate();
}

postgresql_pipeline_io::statement_type postgresql_pipeline_io::prepare(db_c_str_view sql, std::span<const db_value> params, db_statement_policy policy) {
    return {sql, params, policy};
}

db_slot_socket::native_socket_type postgresql_pipeline_io::socket(pool_type& pool, std::size_t slot) {
    return postgresql_socket(pool, slot);
}

void postgresql_pipeline_io::open(state_type& state, std::size_t slot) {
    auto* connection = state.pool().slot(slot).connection_;
    if (PQenterPipelineMode(connection) == 0) {
        auto failure = postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
        state.pool().close_slot(slot);
        throw failure;
    }
}

bool postgresql_pipeline_io::queue(state_type& state, std::size_t index, member_type& member, statement_type& statement, flight_type& flight) {
    auto& slot = state.pool().slot(index);
    auto* connection = slot.connection_;
    bool flush_pending = false;
    try {
        flight = queue_statement(state.pool(), index, statement.sql_, statement.encoded_, statement.policy_, false);
        if (member.commit_ != nullptr) {
            *member.commit_ = db_statement_commit::possible;
        }
        if (PQsendPipelineSync(connection) == 0) {
            throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
        }
        flush_pending = flush_postgresql(*connection);
    } catch (...) {
        state.fail_group(index, std::current_exception());
        throw;
    }
    auto& data = slot.session_.pipeline_.io_;
    data.flush_pending_ = data.flush_pending_ || flush_pending;
    return flush_pending || (slot.wait_active_ && PQisBusy(connection) == 0);
}

bool postgresql_pipeline_io::advance(state_type& state, std::size_t index, member_type& reader) {
    auto& slot = state.pool().slot(index);
    auto* connection = slot.connection_;
    if (PQisBusy(connection) != 0) {
        return false;
    }
    auto& reading = slot.session_.pipeline_;
    auto& record = reading.records_[reading.head_];
    auto* member = record.member_;
    auto& results = reading.io_.head_results_;
    const auto shape = record.returns_rows_ ? postgresql_result_shape::rows : postgresql_result_shape::command;
    const bool synced = consume_flight_result(state.pool(), index, record.flight_, results, PQgetResult(connection), shape, member == nullptr ? nullptr : member->rows_);
    if (member != nullptr && member->commit_ != nullptr && results.failure_.has_value()) {
        *member->commit_ = db_statement_commit::none;
    }
    if (!synced) {
        return true;
    }
    // libpq reports a transaction status only once nothing follows in its
    // queue; later flights make it PQTRANS_ACTIVE. A shared statement never
    // runs inside a transaction block, so a status libpq cannot tell yet is
    // outside one.
    const auto status = PQtransactionStatus(connection);
    if (member != nullptr && member->commit_ != nullptr && !results.failure_.has_value()) {
        if (status == PQTRANS_IDLE || status == PQTRANS_ACTIVE) {
            *member->commit_ = db_statement_commit::confirmed;
        } else if (status == PQTRANS_INTRANS || status == PQTRANS_INERROR) {
            *member->commit_ = db_statement_commit::none;
        }
    }
    const auto retry = member != nullptr && member->may_retry_ && (status == PQTRANS_IDLE || status == PQTRANS_ACTIVE)
        ? postgresql_flight_retry::stale_before_execution
        : postgresql_flight_retry::forbidden;
    const auto end = finish_flight(slot.session_.statements_, record.flight_, results, shape, retry);
    db_pipeline_outcome outcome;
    if (end == postgresql_flight_end::retry) {
        outcome.retry_ = true;
    } else if (end == postgresql_flight_end::completed) {
        outcome.affected_rows_ = results.affected_rows_;
    } else if (member != nullptr) {
        outcome.failure_ = flight_failure(end, results);
    }
    results = {};
    state.complete_head(index, reader, std::move(outcome));
    return true;
}

db_socket_readiness postgresql_pipeline_io::wanted(pool_type& pool, std::size_t slot) noexcept {
    return pool.slot(slot).session_.pipeline_.io_.flush_pending_ ? db_socket_readiness::read | db_socket_readiness::write : db_socket_readiness::read;
}

void postgresql_pipeline_io::exchange(state_type& state, std::size_t index, db_socket_readiness) {
    auto& slot = state.pool().slot(index);
    auto& data = slot.session_.pipeline_.io_;
    data.flush_pending_ = exchange_postgresql_io(*slot.connection_, data.flush_pending_);
}

bool postgresql_pipeline_io::reusable(state_type& state, std::size_t index) noexcept {
    auto& slot = state.pool().slot(index);
    auto* connection = slot.connection_;
    return slot.session_.pipeline_.pending_ == 0 && PQexitPipelineMode(connection) != 0;
}

template class db_pipeline_state<postgresql_pipeline_io>;

task<std::vector<db_pipeline_result>> postgresql_driver::execute_pipeline(pool_type& pool, std::size_t index, db_pipeline_batch& batch, const operation_deadline& deadline_value) {
    const auto commands = batch.commands_;
    if (commands.empty()) {
        co_return std::vector<db_pipeline_result>{};
    }

    auto* connection = pool.slot(index).connection_;
    auto& statements = pool.slot(index).session_.statements_;
    postgresql_params encoder;

    // Validate all command parameters upfront and revalidate any cached statements
    // whose pool DDL epoch drifted before entering batch pipeline mode.
    std::vector<std::uint8_t> force_prepare;
    for (std::size_t i = 0; i < commands.size(); ++i) {
        encoder.encode_types(commands[i].statement_.params_);
        if (commands[i].policy_ != db_statement_policy::cached) {
            continue;
        }
        const auto probe = statements.peek(commands[i].statement_.sql_, encoder.type_span());
        if (probe.has_value()) {
            auto* payload = statements.payload(*probe);
            if (payload != nullptr && payload->verified_ddl_epoch_ != pool.ddl_epoch()) {
                if (!co_await verify_described_shape(pool, index, *probe, deadline_value)) {
                    if (force_prepare.empty()) {
                        force_prepare.assign(commands.size(), 0U);
                    }
                    force_prepare[i] = 1U;
                }
            }
        }
    }

    if (PQenterPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQenterPipelineMode", backend_error_code::io_error);
    }

    struct batch_entry final {
        postgresql_flight flight_{};
        postgresql_transaction_control control_{};
        bool returns_rows_{false};
        bool tuple_seen_{false};
        bool parsed_{false};
        bool drift_{false};
    };

    std::vector<batch_entry> entries;
    entries.reserve(commands.size());
    std::vector<db_pipeline_result> out;
    out.reserve(commands.size());
    std::optional<db_error> first_error;
    std::exception_ptr first_non_db_error;

    std::size_t recv_cmd_idx = 0;
    std::size_t recv_sub_cmd = 0;
    bool awaiting_sync_error_boundary = false;
    bool sync_queued = false;
    bool sync_done = false;
    bool server_failed = false;
    bool explicit_transaction = transaction_open(*connection).value_or(false);
    auto& progress = batch.postgresql_.emplace();
    std::size_t queued_commit_end = 0;
    std::size_t queued_transaction_exit = 0;
    // An unacknowledged COMMIT can take effect even before the sole Sync.
    // Sync can commit the tail only if it leaves no explicit transaction open.
    const auto update_commit_progress = [&] {
        auto end = progress.pending_begin_;
        if (!server_failed) {
            if (sync_queued && (!explicit_transaction || queued_transaction_exit > progress.pending_begin_)) {
                end = commands.size();
            } else {
                end = (std::max)(end, queued_commit_end);
            }
        }
        progress.pending_commit_end_ = end;
        progress.pending_commit_ = end > progress.pending_begin_ ? db_statement_commit::possible : db_statement_commit::none;
    };
    const auto confirm_boundary = [&](std::size_t end, db_postgresql_batch::boundary boundary, bool chains) {
        batch.ended_transaction_ = true;
        if (boundary == db_postgresql_batch::boundary::committed) {
            if (batch.track_cache_writes_) {
                if (!progress.committed_.empty() && progress.committed_.back().end_ == progress.pending_begin_) {
                    progress.committed_.back().end_ = end;
                } else {
                    progress.committed_.push_back({progress.pending_begin_, end});
                }
            }
            batch.committed_prefix_ = end;
            batch.possibly_applied_ = (std::max)(batch.possibly_applied_, end);
        }
        if (progress.first_boundary_ == db_postgresql_batch::boundary::none) {
            progress.first_boundary_ = boundary;
        }
        progress.pending_begin_ = end;
        explicit_transaction = chains;
        update_commit_progress();
    };
    const auto record_server_failure = [&] {
        server_failed = true;
        // Inside an explicit transaction, commands before recv_cmd_idx already
        // executed and survive if the caller rolls back to an earlier
        // SAVEPOINT and commits.
        batch.possibly_applied_ = explicit_transaction ? (std::max)(batch.committed_prefix_, recv_cmd_idx) : batch.committed_prefix_;
        progress.sent_end_ = batch.possibly_applied_;
        update_commit_progress();
    };

    auto consume_result_record = [&](PGresult* raw) {
        postgresql_result_owner res(raw);
        while (recv_cmd_idx < entries.size()) {
            auto& ent = entries[recv_cmd_idx];
            const std::size_t total_sub = ent.flight_.setup_commands_ + 1U;
            if (recv_sub_cmd >= total_sub) {
                ++recv_cmd_idx;
                recv_sub_cmd = 0;
                continue;
            }
            if (res.get() == nullptr) {
                ++recv_sub_cmd;
                if (recv_sub_cmd >= total_sub) {
                    ++recv_cmd_idx;
                    recv_sub_cmd = 0;
                }
                return;
            }
            const auto status = PQresultStatus(res.get());
            if (status == PGRES_PIPELINE_SYNC) {
                throw postgresql_protocol_failure("PostgreSQL batch pipeline Sync arrived early");
            }
            if (status == PGRES_PIPELINE_ABORTED) {
                return;
            }
            if (status == PGRES_FATAL_ERROR) {
                if (PQstatus(connection) == CONNECTION_BAD) {
                    throw postgresql_error(*connection, "PostgreSQL pipeline", backend_error_code::io_error, res.get());
                }
                record_server_failure();
                if (ent.flight_.statement_.has_value() && postgresql_stale_statement(*res)) {
                    (void)statements.forget(*ent.flight_.statement_, false);
                }
                if (!first_error.has_value() && first_non_db_error == nullptr) {
                    first_error.emplace(postgresql_error(*connection, "PostgreSQL pipeline", backend_error_code::command_failed, res.get()));
                }
                return;
            }
            if (recv_sub_cmd < ent.flight_.setup_commands_) {
                consume_postgresql_setup_step(
                    statements,
                    ent.flight_,
                    recv_sub_cmd,
                    *res,
                    status,
                    "PostgreSQL pipeline setup returned an unexpected result",
                    ent.parsed_,
                    ent.drift_);
                return;
            }
            if (status == PGRES_TUPLES_OK) {
                if (ent.tuple_seen_) {
                    throw postgresql_protocol_failure("PostgreSQL returned multiple tuple results in pipeline");
                }
                ent.tuple_seen_ = true;
                verify_postgresql_tuple_oids(statements, ent.flight_, *res, ent.drift_);
                if (ent.returns_rows_) {
                    if (!first_error.has_value() && first_non_db_error == nullptr) {
                        try {
                            auto rows = db_result_access::make_result();
                            materialize_result_storage(rows, *res);
                            out.emplace_back(std::move(rows));
                        } catch (...) {
                            first_non_db_error = std::current_exception();
                        }
                    }
                } else if (first_non_db_error == nullptr && !first_error.has_value()) {
                    first_non_db_error = std::make_exception_ptr(std::invalid_argument("pipeline execute() does not accept row-producing SQL"));
                }
                return;
            }
            if (status == PGRES_COMMAND_OK || status == PGRES_EMPTY_QUERY) {
                const std::string_view tag = PQcmdStatus(res.get());
                if (tag == "COMMIT" || tag == "COMMIT PREPARED") {
                    confirm_boundary(recv_cmd_idx + 1U, db_postgresql_batch::boundary::committed, ent.control_.chains_);
                } else if ((tag == "ROLLBACK" && (ent.control_.boundary_ == postgresql_boundary::rollback || ent.control_.boundary_ == postgresql_boundary::commit)) || tag == "PREPARE TRANSACTION") {
                    confirm_boundary(recv_cmd_idx + 1U, db_postgresql_batch::boundary::discarded, ent.control_.chains_);
                } else if (tag == "BEGIN") {
                    explicit_transaction = true;
                    update_commit_progress();
                }
                if (ent.returns_rows_) {
                    if (first_non_db_error == nullptr && !first_error.has_value()) {
                        first_non_db_error = std::make_exception_ptr(std::invalid_argument("pipeline query() requires row-producing SQL"));
                    }
                } else if (!first_error.has_value() && first_non_db_error == nullptr) {
                    out.emplace_back(db_result_access::make_exec_result(postgresql_affected_rows(*res)));
                }
                return;
            }
            throw postgresql_protocol_failure("PostgreSQL pipeline returned an unsupported result status");
        }
        if (!sync_queued) {
            throw postgresql_protocol_failure("PostgreSQL pipeline produced unexpected trailing result before Sync");
        }
        sync_done = consume_sync_result(*connection, res.get(), first_error, awaiting_sync_error_boundary, "PostgreSQL pipeline");
        if (first_error.has_value()) {
            record_server_failure();
        }
        if (sync_done && !server_failed) {
            progress.pending_commit_end_ = progress.pending_begin_;
            progress.pending_commit_ = db_statement_commit::none;
            if (PQtransactionStatus(connection) == PQTRANS_IDLE && progress.pending_begin_ < commands.size()) {
                progress.pending_commit_end_ = commands.size();
                progress.pending_commit_ = db_statement_commit::confirmed;
            }
        }
    };

    for (std::size_t i = 0; i < commands.size(); ++i) {
        batch_entry ent;
        ent.returns_rows_ = commands[i].returns_rows_;
        ent.control_ = postgresql_control(commands[i].statement_.sql_);
        if (ent.control_.boundary_ == postgresql_boundary::commit || ent.control_.boundary_ == postgresql_boundary::commit_prepared) {
            queued_commit_end = i + 1U;
            update_commit_progress();
        }
        if (ent.control_.boundary_ != postgresql_boundary::none && !ent.control_.chains_) {
            queued_transaction_exit = i + 1U;
        }
        encoder.encode(commands[i].statement_.params_);
        const bool forced = !force_prepare.empty() && force_prepare[i] != 0U;
        if (!server_failed) {
            progress.sent_end_ = i + 1U;
        }
        ent.flight_ = queue_statement(pool, index, commands[i].statement_.sql_, encoder, commands[i].policy_, forced);
        entries.push_back(std::move(ent));
        while (flush_postgresql(*connection)) {
            co_await wait_for_postgresql(pool, index, db_socket_readiness::read | db_socket_readiness::write, deadline_value);
            if (PQconsumeInput(connection) == 0) {
                throw postgresql_error(*connection, "PQconsumeInput", backend_error_code::io_error);
            }
            while (recv_cmd_idx < entries.size() && PQisBusy(connection) == 0) {
                consume_result_record(PQgetResult(connection));
            }
        }
        while (recv_cmd_idx < entries.size() && PQisBusy(connection) == 0) {
            consume_result_record(PQgetResult(connection));
        }
    }

    sync_queued = true;
    if (!server_failed) {
        batch.possibly_applied_ = commands.size();
    }
    update_commit_progress();
    if (PQsendPipelineSync(connection) == 0) {
        throw postgresql_error(*connection, "PQsendPipelineSync", backend_error_code::io_error);
    }
    if (flush_postgresql(*connection)) {
        co_await flush_output(pool, index, deadline_value);
    }
    while (!sync_done) {
        while (PQisBusy(connection) != 0) {
            co_await wait_for_postgresql(pool, index, db_socket_readiness::read, deadline_value);
            (void)exchange_postgresql_io(*connection, false);
        }
        consume_result_record(PQgetResult(connection));
    }

    if (PQexitPipelineMode(connection) == 0) {
        throw postgresql_error(*connection, "PQexitPipelineMode", backend_error_code::protocol_error);
    }

    for (auto& ent : entries) {
        if ((ent.flight_.parses_ && !ent.parsed_) || ent.drift_) {
            if (ent.flight_.statement_.has_value()) {
                (void)statements.forget(*ent.flight_.statement_, false);
            }
        }
    }

    if (first_error.has_value()) {
        throw std::move(*first_error);
    }
    if (first_non_db_error != nullptr) {
        std::rethrow_exception(first_non_db_error);
    }
    co_return out;
}

}  // namespace ruvia::detail
