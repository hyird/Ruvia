#include <algorithm>
#include <cstddef>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <mysql.h>

#include "mariadb/mariadb_driver_internal.h"
#include "ruvia/db_pipeline.h"
#include "ruvia/http_io_buffer.h"
#include "sql/execution/db_pipeline.h"
#include "sql/execution/db_pool.h"
#include "sql/execution/db_slot_socket.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] std::exception_ptr mysql_pipelined_failure(MYSQL& connection, std::string_view operation, bool statement_only = false) {
    auto error = mysql_error(connection, operation, backend_error_code::command_failed);
    if (error.code() != backend_error_code::command_failed || (!statement_only && (mariadb_connection_failure(mysql_errno(&connection)) || mysql_more_results(&connection) != 0))) {
        throw error;
    }
    return std::make_exception_ptr(std::move(error));
}

void start_mysql_operation(mariadb_pipeline_io::group_state& state_value, mariadb_operation operation, int status) noexcept {
    state_value.operation_ = operation;
    state_value.status_ = status;
    state_value.done_ = status == 0;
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
    const auto* member = state.group(index).record(0).member_;
    finish_mariadb_statement(connection, member == nullptr ? nullptr : member->commit_);
    complete_mysql_head(state, index, reader);
}

[[nodiscard]] bool consume_pipelined_mysql_row(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader, MYSQL& connection) {
    auto& group = state.group(index);
    auto& data = group.io_;
    auto* raw_result = data.streaming_;
    auto* row = std::exchange(data.current_row_, nullptr);
    auto& head = group.records_[group.head_];
    auto* member = head.member_;
    if (row != nullptr) {
        if (data.head_result_.row_sets_ == mariadb_row_set_shape::single && member != nullptr && member->rows_ != nullptr &&
            data.head_result_.output_failure_ == nullptr && data.head_result_.command_failure_ == nullptr) {
            store_mysql_text_row(*member->rows_, mysql_fetch_fields(raw_result), mysql_num_fields(raw_result), row, mysql_fetch_lengths(raw_result), data.head_result_.output_failure_);
        }
        return true;
    }

    mysql_free_result(std::exchange(data.streaming_, nullptr));
    if (mysql_errno(&connection) != 0) {
        if (member != nullptr && member->rows_ != nullptr) {
            db_result_access::clear(*member->rows_);
        }
        auto failure = mysql_pipelined_failure(connection, "mysql_fetch_row");
        if (data.head_result_.command_failure_ == nullptr) {
            data.head_result_.command_failure_ = std::move(failure);
        }
        complete_mysql_head(state, index, reader);
        return false;
    }
    advance_mysql_head(state, index, reader, connection);
    return false;
}

void pump_pipelined_mysql_rows(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader, MYSQL& connection) {
    auto& data = state.group(index).io_;
    while (data.streaming_ != nullptr) {
        const int status = mysql_fetch_row_start(&data.current_row_, data.streaming_);
        if (status != 0) {
            start_mysql_operation(data, mariadb_operation::fetch_rows, status);
            return;
        }
        if (!consume_pipelined_mysql_row(state, index, reader, connection)) {
            return;
        }
    }
}

void continue_mysql_head(mariadb_pipeline_io::state_type& state, std::size_t index, mariadb_pipeline_io::member_type& reader, MYSQL& connection) {
    if (mysql_field_count(&connection) == 0) {
        advance_mysql_head(state, index, reader, connection);
        return;
    }
    auto& group = state.group(index);
    auto& data = group.io_;
    clear_mariadb_error(connection);
    auto* raw_result = mysql_use_result(&connection);
    if (raw_result == nullptr) {
        data.head_result_.command_failure_ = mysql_pipelined_failure(connection, "mysql_use_result");
        complete_mysql_head(state, index, reader);
        return;
    }
    data.streaming_ = raw_result;
    const auto shape = data.head_result_.record_row_set();
    auto* member = group.records_[group.head_].member_;
    if (member != nullptr && member->rows_ != nullptr) {
        if (shape == mariadb_row_set_shape::single && data.head_result_.output_failure_ == nullptr && data.head_result_.command_failure_ == nullptr) {
            store_mysql_text_columns(*member->rows_, mysql_fetch_fields(raw_result), mysql_num_fields(raw_result), data.head_result_.output_failure_);
        } else if (shape == mariadb_row_set_shape::extra) {
            db_result_access::clear(*member->rows_);
        }
    }
    pump_pipelined_mysql_rows(state, index, reader, connection);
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
                const bool local_infile_refused = mysql_local_infile_refused(connection, head.flight_.exclusive_);
                if (head.member_ != nullptr) {
                    auto* commit = head.member_->commit_;
                    if (local_infile_refused && commit != nullptr) {
                        *commit = db_statement_commit::none;
                    } else {
                        reject_mariadb_statement(commit, mysql_errno(&connection), head.flight_.routine_ || head.flight_.exclusive_);
                    }
                }
                data.head_result_.command_failure_ = mysql_pipelined_failure(connection, "mysql_read_query_result", local_infile_refused);
                complete_mysql_head(state, index, reader);
                return;
            }
            data.head_result_.execution_ = mysql_text_execution(connection);
            continue_mysql_head(state, index, reader, connection);
            return;
        case mariadb_operation::fetch_rows:
            if (consume_pipelined_mysql_row(state, index, reader, connection)) {
                pump_pipelined_mysql_rows(state, index, reader, connection);
            }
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
                    start_mysql_operation(data, mariadb_operation::prepared, resume_mariadb_prepared(connection, run, 0, member->rows_, member->commit_));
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
    if (streaming_ != nullptr) {
        discard_unbuffered_result(std::exchange(streaming_, nullptr));
    }
    current_row_ = nullptr;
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

mariadb_pipeline_io::statement_type mariadb_pipeline_io::prepare(std::string_view sql, std::span<const db_value> params, db_statement_policy policy) {
    validate_mariadb_sql_length(sql.size());
    validate_mariadb_parameters(params);
    return {sql, params, classify_mariadb_statement(sql), policy};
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
        statement.classification_.preparable_ && (statement.policy_ == db_statement_policy::cached),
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
                data.prepared_.may_commit_on_error_ = record.flight_.routine_ || record.flight_.exclusive_;
                start_mysql_operation(data, mariadb_operation::prepared, resume_mariadb_prepared(connection, data.prepared_, 0, record.member_->rows_, record.member_->commit_));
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
                if (alone_on_slot && found.has_value()) {
                    record.flight_.sent_ = true;
                    ++data.sent_;
                    data.prepared_ = start_mariadb_prepared(statements, *found, {});
                    start_mysql_operation(data, mariadb_operation::prepared, resume_mariadb_prepared(connection, data.prepared_, 0, record.member_->rows_, record.member_->commit_));
                    return true;
                }
                if (data.bytes_in_flight_ == 0 || data.bytes_in_flight_ + record.flight_.sql_.size() <= mariadb_pipeline_send_budget) {
                    data.send_buffer_.assign(record.flight_.sql_);
                    record.flight_.size_ = data.send_buffer_.size();
                    if (record.flight_.routine_) {
                        statements.routine_called();
                    }
                    int sent = 0;
                    if (record.member_->commit_ != nullptr) {
                        *record.member_->commit_ = db_statement_commit::possible;
                    }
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
        case mariadb_operation::fetch_rows:
            status = mysql_fetch_row_cont(&data.current_row_, data.streaming_, mask);
            break;
        case mariadb_operation::next_result:
            status = mysql_next_result_cont(&data.result_, &connection, mask);
            break;
        case mariadb_operation::prepared: {
            const auto* member = slot.session_.pipeline_.record(0).member_;
            status = resume_mariadb_prepared(connection, data.prepared_, mask, member == nullptr ? nullptr : member->rows_, member == nullptr ? nullptr : member->commit_);
            break;
        }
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

task<std::vector<db_pipeline_result>> mariadb_driver::execute_pipeline(pool_type& pool, std::size_t index, db_pipeline_batch& batch, const operation_deadline& deadline_value) {
    const auto commands = batch.commands_;
    for (const auto& cmd : commands) {
        validate_mariadb_sql_length(cmd.statement_.sql_.size());
        validate_mariadb_parameters(cmd.statement_.params_);
    }

    auto& slot = pool.slot(index);
    auto& connection = *slot.connection_;
    auto& statements = slot.session_.statements_;

    std::vector<db_pipeline_result> out;
    out.reserve(commands.size());

    std::vector<mariadb_statement_classification> classifications;
    classifications.reserve(commands.size());
    for (const auto& cmd : commands) {
        classifications.push_back(classify_mariadb_statement(cmd.statement_.sql_));
    }

    std::size_t pending_begin = 0;
    const auto record_boundary = [&](std::size_t pos, db_statement_commit progress, bool known_prefix) {
        if (progress == db_statement_commit::none || progress == db_statement_commit::pending) {
            return;
        }
        if (progress == db_statement_commit::rolled_back) {
            // An earlier ERR can hide an implicit commit. Only remove writes
            // known to belong to the transaction that was rolled back.
            if (known_prefix && batch.track_cache_writes_) {
                batch.discard_inherited_writes_ |= pending_begin == 0;
                for (auto& cmd : commands.subspan(pending_begin, pos + 1 - pending_begin)) {
                    cmd.statement_.precomputed_writes_.emplace();
                }
            }
        } else {
            batch.committed_prefix_ = pos + 1;
        }
        pending_begin = pos + 1;
        // Even a possible boundary makes earlier savepoints unsafe to use.
        batch.ended_transaction_ = true;
    };

    auto can_batch_com_query = [&](std::size_t cmd_index) {
        const auto& cmd = commands[cmd_index];
        if (!cmd.statement_.params_.empty()) {
            return false;
        }
        const auto& cls = classifications[cmd_index];
        if (cls.exclusive_ || cls.calls_routine_) {
            return false;
        }
        if (cmd.policy_ == db_statement_policy::cached && statements.find(cmd.statement_.sql_, {}, false).has_value()) {
            return false;
        }
        return true;
    };

    std::optional<std::size_t> non_batchable_index;
    std::size_t i = 0;
    while (i < commands.size()) {
        const bool first_batchable = (non_batchable_index.has_value() && *non_batchable_index == i)
            ? false
            : can_batch_com_query(i);
        if (!first_batchable) {
            non_batchable_index.reset();
            const auto& cmd = commands[i];
            batch.possibly_applied_ = i + 1;
            auto progress = db_statement_commit::none;
            try {
                if (cmd.returns_rows_) {
                    out.emplace_back(co_await mariadb_driver::query(pool, index, cmd.statement_.sql_, cmd.statement_.params_, deadline_value, cmd.policy_, &progress));
                } else {
                    out.emplace_back(co_await mariadb_driver::execute(pool, index, cmd.statement_.sql_, cmd.statement_.params_, deadline_value, cmd.policy_, &progress));
                }
            } catch (...) {
                // A prepared command can complete before result delivery fails.
                if (progress == db_statement_commit::none) {
                    batch.possibly_applied_ = i;
                } else if (progress == db_statement_commit::possible) {
                    batch.ended_transaction_ = true;
                } else {
                    record_boundary(i, progress, true);
                }
                throw;
            }
            record_boundary(i, progress, true);
            ++i;
            continue;
        }

        std::size_t batch_end = i + 1;
        std::size_t bytes = commands[i].statement_.sql_.size();
        while (batch_end < commands.size() && (batch_end - i) < mariadb_pipeline_batch_limit) {
            const std::size_t next_bytes = commands[batch_end].statement_.sql_.size();
            if (bytes + next_bytes > mariadb_pipeline_send_budget) {
                break;
            }
            if (!can_batch_com_query(batch_end)) {
                non_batchable_index = batch_end;
                break;
            }
            bytes += next_bytes;
            ++batch_end;
        }

        // Send all parameterless COM_QUERY commands in this chunk first.
        std::size_t sent_count = 0;
        std::exception_ptr send_failure;
        for (std::size_t k = i; k < batch_end; ++k) {
            const auto& cmd = commands[k];
            if (classifications[k].names_session_tracking_) {
                statements.untrack();
            }
            int sent = 0;
            // COM_QUERYs commit independently. A later ERR does not undo an
            // earlier write or prevent a following command already on the wire.
            batch.possibly_applied_ = k + 1;
            // An opaque command can reopen a transaction even before an ERR.
            batch.ended_transaction_ |= classifications[k].previous_commit_ == db_statement_commit::possible;
            int status = mysql_send_query_start(&sent, &connection, cmd.statement_.sql_.data(), static_cast<unsigned long>(cmd.statement_.sql_.size()));
            while (status != 0) {
                status = mysql_send_query_cont(&sent, &connection, co_await wait_for_mysql(pool, index, status, deadline_value));
            }
            if (sent != 0) {
                auto err = mysql_error(connection, "mysql_send_query", backend_error_code::io_error);
                if (sent_count == 0) {
                    throw err;
                }
                send_failure = std::make_exception_ptr(std::move(err));
                break;
            }
            ++sent_count;
        }

        // Always drain all sent_count query responses on the wire before propagating command failures.
        std::exception_ptr first_failure;
        std::size_t drained_count = 0;
        try {
            for (std::size_t k = 0; k < sent_count; ++k) {
                auto& cmd = commands[i + k];
                my_bool failed = 0;
                int status = mysql_read_query_result_start(&failed, &connection);
                while (status != 0) {
                    status = mysql_read_query_result_cont(&failed, &connection, co_await wait_for_mysql(pool, index, status, deadline_value));
                }
                if (failed != 0) {
                    auto err = mysql_error(connection, "mysql_read_query_result", backend_error_code::command_failed);
                    if (err.code() != backend_error_code::command_failed || mariadb_connection_failure(mysql_errno(&connection)) || mysql_more_results(&connection) != 0) {
                        throw err;
                    }
                    // Later COM_QUERYs have already been submitted. Exclude
                    // only the rejected DML, not the rest of the batch.
                    if (batch.track_cache_writes_ && !possible_maria_commit_on_error(cmd.statement_.sql_)) {
                        cmd.statement_.precomputed_writes_.emplace();
                    }
                    if (first_failure == nullptr) {
                        first_failure = std::make_exception_ptr(std::move(err));
                    }
                    ++drained_count;
                    continue;
                }

                mariadb_statement_result result{.execution_ = mysql_text_execution(connection)};
                auto rows = db_result_access::make_result();
                const bool want_rows = cmd.returns_rows_ && first_failure == nullptr && send_failure == nullptr;
                bool stream_command_failed = false;
                try {
                    if (co_await stream_mysql_text_result(pool, index, want_rows ? &rows : nullptr, result.output_failure_, deadline_value, false)) {
                        result.row_sets_ = mariadb_row_set_shape::single;
                    }
                } catch (const db_error& stream_err) {
                    if (stream_err.code() != backend_error_code::command_failed || mariadb_connection_failure(mysql_errno(&connection))) {
                        throw;
                    }
                    if (first_failure == nullptr) {
                        first_failure = std::current_exception();
                    }
                    stream_command_failed = true;
                }
                if (mysql_more_results(&connection) != 0) {
                    try {
                        if (co_await finish_mysql_results(pool, index, deadline_value)) {
                            result.row_sets_ = mariadb_row_set_shape::extra;
                        }
                    } catch (const db_error& extra_err) {
                        if (!slot.connected_ || slot.connection_ == nullptr ||
                            extra_err.code() != backend_error_code::command_failed ||
                            mariadb_connection_failure(mysql_errno(&connection)) ||
                            mysql_more_results(&connection) != 0) {
                            throw;
                        }
                        if (first_failure == nullptr) {
                            first_failure = std::current_exception();
                        }
                        ++drained_count;
                        continue;
                    }
                }
                ++drained_count;
                if (stream_command_failed) {
                    continue;
                }
                const auto previous = classifications[i + k].previous_commit_;
                const auto progress = transaction_open(connection) || previous == db_statement_commit::rolled_back ? previous : db_statement_commit::confirmed;
                record_boundary(i + k, progress, first_failure == nullptr);

                const auto intent = cmd.returns_rows_ ? mariadb_statement_intent::query : mariadb_statement_intent::execute;
                if (auto failure = take_mariadb_statement_failure(result, intent)) {
                    if (first_failure == nullptr) {
                        first_failure = std::move(failure);
                    }
                    continue;
                }
                if (first_failure == nullptr && send_failure == nullptr) {
                    if (cmd.returns_rows_) {
                        out.emplace_back(std::move(rows));
                    } else {
                        out.emplace_back(make_mysql_exec_result(result.execution_));
                    }
                }
            }
        } catch (const db_error& err) {
            const bool undrained = drained_count < sent_count ||
                (slot.connected_ && slot.connection_ != nullptr && mysql_more_results(&connection) != 0);
            if (undrained || send_failure != nullptr) {
                pool.close_slot(index);
                if (send_failure != nullptr && err.code() != backend_error_code::cancelled && err.code() != backend_error_code::closing) {
                    std::rethrow_exception(send_failure);
                }
                if (err.code() == backend_error_code::command_failed) {
                    throw db_error(
                        backend_error_code::protocol_error,
                        db_driver::mariadb,
                        err.what(),
                        db_error_info{
                            .kind_ = db_error_kind::protocol_mismatch,
                            .vendor_code_ = err.vendor_code(),
                            .sqlstate_ = err.sqlstate().value_or(std::string_view{}),
                            .server_message_ = err.server_message().value_or(std::string_view{}),
                        });
                }
            }
            throw;
        } catch (...) {
            if (drained_count < sent_count || send_failure != nullptr) {
                pool.close_slot(index);
            }
            throw;
        }
        if (send_failure != nullptr) {
            pool.close_slot(index);
            std::rethrow_exception(send_failure);
        }
        if (first_failure != nullptr) {
            std::rethrow_exception(first_failure);
        }
        i = batch_end;
    }

    co_return out;
}

}  // namespace ruvia::detail
