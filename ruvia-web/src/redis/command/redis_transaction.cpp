#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include "data/transaction_retry.h"
#include "redis/command/redis_codec.h"
#include "redis/connection/redis_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/failure_report.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

namespace {

enum class watched_tx_outcome : std::uint8_t {
    pending,
    committed,
    aborted_conflict,
    discarded,
};

}  // namespace

task<void> redis_pool::unwatch(redis_connection& connection, const operation_deadline& deadline, const stop_token& stop) {
    check_operation(deadline, stop);
    connection.write_buffer().assign("*1\r\n$7\r\nUNWATCH\r\n");
    co_await connection.write_request(deadline);
    auto reply = co_await connection.read_reply(deadline);
    check_operation(deadline, stop);
    decode_redis_ok(std::move(reply));
}

void redis_pool::transaction_reply::throw_if_error(std::size_t command_count) const {
    // Only queued commands have a zero-based position in the user's batch.
    if (index_ != 0 && index_ <= command_count) {
        throw_if_redis_transaction_reply_error(value_, index_ - 1);
    } else if (value_.is_error()) {
        throw redis_server_error(value_.error());
    }
}

class redis_watched_session final {
public:
    redis_watched_session(redis_pool& pool, std::size_t slot, redis_connection& connection, const operation_deadline& deadline, const stop_token& stop, bool& watch_active) :
        pool_(pool),
        slot_(slot),
        connection_(connection),
        deadline_(deadline),
        stop_(stop),
        watch_active_(watch_active),
        scope_(pool.worker()) {}

    [[nodiscard]] capability_scope& scope() noexcept {
        return scope_;
    }

    [[nodiscard]] task<redis_value> execute_raw(redis_owned_command command) {
        auto lane = acquire_command();
        try {
            redis_pool::prepare_write_buffer(connection_.write_buffer(), command);
            co_await connection_.write_request(deadline_);
            redis_value reply;
            if (auto buffered = connection_.try_read_buffered_reply()) {
                reply = std::move(*buffered);
            } else {
                reply = co_await connection_.read_reply(deadline_);
            }
            pool_.check_operation(deadline_, stop_);
            co_return reply;
        } catch (...) {
            connection_tainted_ = true;
            connection_.close();
            throw;
        }
    }

    [[nodiscard]] task<void> execute_direct(redis_owned_command command, redis_direct_sink& sink) {
        auto lane = acquire_command();
        std::exception_ptr sink_failure;
        try {
            redis_pool::prepare_write_buffer(connection_.write_buffer(), command);
            co_await connection_.write_request(deadline_);
            if (!connection_.try_read_buffered_reply_direct(&sink, sink_failure)) {
                co_await connection_.finish_direct_reply(deadline_, sink_failure);
            }
            pool_.check_operation(deadline_, stop_);
        } catch (...) {
            connection_tainted_ = true;
            connection_.close();
            throw;
        }
        if (sink_failure != nullptr) {
            std::rethrow_exception(sink_failure);
        }
    }

    [[nodiscard]] task<std::optional<std::vector<redis_value>>> execute_exec(redis_batch_wire commands) {
        auto lane = acquire_command();
        // Previously prepared commands must not run once this attempt leaves WATCH.
        scope_.seal();
        const auto queued_count = commands.size();
        redis_pool::transaction_reply reply{};
        connection_tainted_ = true;
        try {
            reply = co_await pool_.execute_transaction(slot_, commands, deadline_, stop_);
            connection_tainted_ = false;
        } catch (...) {
            connection_.close();
            throw;
        }
        // A rejected MULTI leaves WATCH active. Otherwise EXEC has settled
        // the transaction or execute_transaction has closed the socket.
        watch_active_ = reply.index_ == 0;
        reply.throw_if_error(queued_count);
        if (reply.value_.is_null()) {
            outcome_ = watched_tx_outcome::aborted_conflict;
            co_return std::nullopt;
        }
        outcome_ = watched_tx_outcome::committed;
        co_return std::move(reply.value_).take_array();
    }

    [[nodiscard]] task<void> execute_discard() {
        auto lane = acquire_command();
        scope_.seal();
        connection_tainted_ = true;
        try {
            co_await pool_.unwatch(connection_, deadline_, stop_);
            watch_active_ = false;
            connection_tainted_ = false;
            outcome_ = watched_tx_outcome::discarded;
        } catch (...) {
            connection_.close();
            throw;
        }
    }

    bool connection_tainted_{false};
    watched_tx_outcome outcome_{watched_tx_outcome::pending};

private:
    [[nodiscard]] lane_lease acquire_command() {
        auto lane = acquire_lane(command_active_, "redis watched transaction already has a command in flight");
        if (connection_tainted_) {
            throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
        }
        try {
            pool_.check_operation(deadline_, stop_);
            connection_.require_idle();
        } catch (...) {
            connection_tainted_ = true;
            connection_.close();
            throw;
        }
        return lane;
    }

    redis_pool& pool_;
    std::size_t slot_;
    redis_connection& connection_;
    operation_deadline deadline_;
    const stop_token& stop_;
    bool& watch_active_;
    bool command_active_{false};
    capability_scope scope_;
};

capability_scope& watched_session_scope(redis_watched_session& session) noexcept {
    return session.scope();
}

task<redis_value> run_redis_watched_session_raw(redis_watched_session& session, redis_owned_command command) {
    return session.execute_raw(std::move(command));
}

task<void> run_redis_watched_session_direct(redis_watched_session& session, redis_owned_command command, redis_direct_sink& sink) {
    return session.execute_direct(std::move(command), sink);
}

task<std::optional<std::vector<redis_value>>> run_redis_watched_session_exec(redis_watched_session& session, redis_batch_wire commands) {
    return session.execute_exec(std::move(commands));
}

task<void> run_redis_watched_session_discard(redis_watched_session& session) {
    return session.execute_discard();
}

task<redis_pool::transaction_reply> redis_pool::execute_transaction(std::size_t slot, redis_batch_wire& commands, const operation_deadline& deadline, const stop_token& stop) {
    // A foreign stop is visible before the worker runs its queued slot abort.
    // Do not start MULTI or submit EXEC across that handoff.
    check_operation(deadline, stop);
    auto& connection = *connections_[slot];
    // Prepare the complete body before entering MULTI. Redis would execute
    // the commands outside a transaction if MULTI were rejected.
    const auto count = commands.size();
    auto body = std::move(connection.write_buffer());
    commands.drain_to(body, "*1\r\n$4\r\nEXEC\r\n");
    connection.write_buffer().assign("*1\r\n$5\r\nMULTI\r\n");
    co_await connection.write_request(deadline);
    {
        auto reply = co_await connection.read_reply(deadline);
        check_operation(deadline, stop);
        if (reply.is_error()) {
            co_return transaction_reply{0, std::move(reply)};
        }
        decode_redis_ok(std::move(reply));
        // No queued command has been sent yet. An extra frame cannot be
        // its QUEUED acknowledgement or the result of EXEC.
        connection.require_idle();
    }

    connection.write_buffer() = std::move(body);
    co_await connection.write_request(deadline);
    // Keep only the first queue error, but drain through EXEC before the
    // caller can report it and return this connection to the pool.
    std::optional<transaction_reply> first_error;
    for (std::size_t index = 1;; ++index) {
        auto reply = connection.try_read_buffered_reply();
        if (!reply) {
            reply.emplace(co_await connection.read_reply(deadline));
        }
        check_operation(deadline, stop);
        if (index > count) {
            if (reply->is_error()) {
                // Only EXECABORT confirms that Redis discarded MULTI. A
                // rejected EXEC can leave the socket in queueing mode.
                const auto error = reply->error();
                if (error != "EXECABORT" && !error.starts_with("EXECABORT ")) {
                    connection.close();
                }
            } else if (first_error || (reply->is_null() ? !connection.is_null_array() : !reply->is_array() || reply->array().size() != count)) {
                throw redis_error(backend_error_code::protocol_error, "unexpected redis transaction EXEC reply");
            }
            if (first_error) {
                co_return std::move(*first_error);
            }
            co_return transaction_reply{index, std::move(*reply)};
        }
        if (reply->is_error()) {
            if (!first_error) {
                first_error.emplace(transaction_reply{index, std::move(*reply)});
            }
        } else if (!reply->is_simple_string() || reply->string() != "QUEUED") {
            throw redis_error(backend_error_code::protocol_error, "unexpected redis transaction queue reply");
        }
    }
}

task<bool> redis_pool::execute_watched_transaction(
    redis_owned_command watch_command,
    function_ref<task<void>(redis_watch_session&)> callback,
    redis_watch_options watch_options,
    operation_options options,
    request_io_metrics* io_metrics) {
    scoped_request_io_timer timer(io_metrics, "redis");
    const operation_deadline operation_timeout_value(options.timeout_);
    const auto base = watch_options.retry_delay_.value();
    const auto maximum = (std::max)(base, saturating_duration_cast(std::chrono::milliseconds(200)));

    for (std::uint32_t attempt = 0;; ++attempt) {
        if (options.stop_token_.stop_requested()) {
            throw redis_error(backend_error_code::cancelled, "redis watched transaction cancelled");
        }
        if (operation_timeout_value.expired()) {
            throw redis_error(backend_error_code::timeout, "redis watched transaction timed out");
        }

        watched_tx_outcome outcome = watched_tx_outcome::pending;
        {
            auto lease = accept_grant(co_await admission_.acquire(operation_timeout_value, config_.acquire_timeout_, options.stop_token_), operation_timeout_value, options.stop_token_);
            const auto slot = lease.grant_.slot();
            auto& connection = lease.connection_;

            std::exception_ptr failure;
            operation_deadline deadline_value;
            bool watch_active = false;
            bool connection_tainted = false;
            try {
                if (!connection.reusable_idle()) {
                    co_await connection.connect(operation_timeout_value, command_timeout_);
                }
                slots_.require_active(options.stop_token_.stop_requested());
                deadline_value = operation_timeout_value.constrained_by(command_timeout_);

                {
                    connection_tainted = true;
                    const auto watch_wire = watch_command.view();
                    if (watch_wire.empty()) {
                        throw std::invalid_argument("redis command must not be empty");
                    }
                    connection.write_buffer().assign(watch_wire.data(), watch_wire.size());
                    co_await connection.write_request(deadline_value);
                    auto watch_reply = connection.try_read_buffered_reply();
                    if (!watch_reply) {
                        watch_reply.emplace(co_await connection.read_reply(deadline_value));
                    }
                    check_operation(deadline_value, options.stop_token_);
                    if (watch_reply->is_error()) {
                        connection_tainted = false;
                        throw redis_server_error(watch_reply->error());
                    }
                    decode_redis_ok(std::move(*watch_reply));
                    // The callback may have side effects before its first command.
                    // Admit it only on a clean, still-connected WATCH session.
                    connection.require_idle();
                    connection_tainted = false;
                    watch_active = true;
                }

                redis_watched_session session(*this, slot, connection, deadline_value, options.stop_token_, watch_active);
                redis_watch_session tx(session);
                std::exception_ptr callback_failure;
                try {
                    co_await callback(tx);
                } catch (...) {
                    callback_failure = std::current_exception();
                }
                tx.invalidate();
                co_await session.scope().close_and_join();
                // An explicit EXEC or UNWATCH can finish before the callback.
                // A foreign stop may still be queued when the lease retires.
                connection_tainted = session.connection_tainted_ || options.stop_token_.stop_requested() || deadline_value.expired();
                if (callback_failure) {
                    std::rethrow_exception(callback_failure);
                }
                // With an override token, shutdown closes the pool without
                // stopping the caller. A settled attempt has no more I/O
                // through which it could observe that shutdown.
                if (io_tasks_.stop_requested()) {
                    throw redis_error(backend_error_code::cancelled, "redis watched transaction cancelled");
                }
                if (connection_tainted) {
                    check_operation(deadline_value, options.stop_token_);
                    throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
                }
                outcome = session.outcome_;
                if (outcome == watched_tx_outcome::pending) {
                    if (tx.queue_.empty()) {
                        if (watch_active) {
                            co_await session.execute_discard();
                        }
                        outcome = tx.settled_ ? watched_tx_outcome::discarded : watched_tx_outcome::committed;
                    } else {
                        const auto replies = co_await session.execute_exec(std::exchange(tx.queue_.commands_, {}));
                        if (replies) {
                            for (std::size_t idx = 0; idx < replies->size(); ++idx) {
                                throw_if_redis_transaction_reply_error((*replies)[idx], idx);
                            }
                        }
                        outcome = session.outcome_;
                    }
                }
            } catch (...) {
                failure = std::current_exception();
            }

            if (failure != nullptr) {
                // UNWATCH belongs to this attempt, not a new command budget.
                if (watch_active && !connection_tainted && !deadline_value.expired() && connection.reusable_idle()) {
                    try {
                        co_await unwatch(connection, deadline_value, options.stop_token_);
                        watch_active = false;
                    } catch (const std::bad_alloc&) {
                        report_unhandled_failure("cleaning up failed Redis WATCH", std::current_exception());
                    } catch (...) {
                        // WATCH is still active: discard the connection below.
                    }
                }
                if (watch_active || connection_tainted) {
                    connection.close();
                }
                std::rethrow_exception(failure);
            }
        }

        if (outcome == watched_tx_outcome::committed) {
            co_return true;
        }
        if (outcome == watched_tx_outcome::discarded || attempt >= watch_options.max_retries_) {
            co_return false;
        }

        // The slot cancellation guard has retired. Pool shutdown must still
        // wake the retry even when with_options() replaced the client token.
        if (io_tasks_.stop_requested() || options.stop_token_.stop_requested()) {
            throw redis_error(backend_error_code::cancelled, "redis watched transaction retry cancelled");
        }
        const auto jitter = transaction_retry_jitter(base, maximum, attempt, this);
        if (jitter > timeout_duration::duration_type::zero()) {
            const auto retry_at = deadline_after(jitter);
            if (const auto limit = operation_timeout_value.deadline(); limit && retry_at >= *limit) {
                throw redis_error(backend_error_code::timeout, "redis watched transaction timed out");
            }
            const linked_operation_options linked(options, io_tasks_.token());
            const auto sleep_res = co_await sleep_until(slots_.worker(), retry_at, linked.options().stop_token_);
            if (sleep_res != sleep_status::elapsed) {
                throw redis_error(backend_error_code::cancelled, "redis watched transaction retry cancelled");
            }
        }
    }
}

}  // namespace ruvia::detail
