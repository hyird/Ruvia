#include <cstddef>
#include <exception>
#include <optional>
#include <utility>

#include "redis/command/redis_codec.h"
#include "redis/connection/redis_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"

namespace ruvia::detail {

class redis_watched_session final {
public:
    redis_watched_session(std::size_t slot, redis_connection& connection, const operation_deadline& deadline, redis_pool::slot_pool_type& slots) :
        slot_(slot),
        connection_(connection),
        deadline_(deadline),
        slots_(slots),
        scope_(slots.worker()) {}

    [[nodiscard]] capability_scope& scope() noexcept {
        return scope_;
    }

    [[nodiscard]] task<redis_value> execute_raw(redis_owned_command command) {
        auto lane = acquire_lane(command_active_, "redis watched transaction already has a command in flight");
        if (connection_tainted_) {
            throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
        }
        try {
            slots_.throw_if_aborted(slot_);
            redis_pool::prepare_write_buffer(connection_.write_buffer(), command);
            co_await connection_.write_request(deadline_);
            redis_value reply;
            if (auto buffered = connection_.try_read_buffered_reply()) {
                reply = std::move(*buffered);
            } else {
                reply = co_await connection_.read_reply(deadline_);
            }
            slots_.throw_if_aborted(slot_);
            co_return reply;
        } catch (...) {
            connection_tainted_ = true;
            connection_.close();
            throw;
        }
    }

    [[nodiscard]] task<void> execute_direct(redis_owned_command command, redis_direct_sink& sink) {
        auto lane = acquire_lane(command_active_, "redis watched transaction already has a command in flight");
        if (connection_tainted_) {
            throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
        }
        std::exception_ptr sink_failure;
        try {
            slots_.throw_if_aborted(slot_);
            redis_pool::prepare_write_buffer(connection_.write_buffer(), command);
            co_await connection_.write_request(deadline_);
            if (!connection_.try_read_buffered_reply_direct(&sink, sink_failure)) {
                co_await connection_.finish_direct_reply(deadline_, sink_failure);
            }
            slots_.throw_if_aborted(slot_);
        } catch (...) {
            connection_tainted_ = true;
            connection_.close();
            throw;
        }
        if (sink_failure != nullptr) {
            std::rethrow_exception(sink_failure);
        }
    }

    bool connection_tainted_{false};

private:
    std::size_t slot_;
    redis_connection& connection_;
    operation_deadline deadline_;
    redis_pool::slot_pool_type& slots_;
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

task<redis_pool::transaction_reply> redis_pool::execute_transaction(std::size_t slot, redis_batch_wire& commands, const operation_deadline& deadline) {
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
        slots_.throw_if_aborted(slot);
        if (reply.is_error()) {
            co_return transaction_reply{0, std::move(reply)};
        }
        if (!reply.is_string() || !http_ascii_equals_ignore_case(reply.string(), "OK")) {
            throw redis_error(backend_error_code::protocol_error, "unexpected redis MULTI reply");
        }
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
        slots_.throw_if_aborted(slot);
        if (index > count) {
            if (first_error) {
                co_return std::move(*first_error);
            }
            co_return transaction_reply{index, std::move(*reply)};
        }
        if (!first_error && reply->is_error()) {
            first_error.emplace(transaction_reply{index, std::move(*reply)});
        }
    }
}

task<bool> redis_pool::execute_watched_transaction(
    redis_owned_command watch_command,
    function_ref<task<void>(redis_watch_session&)> callback,
    operation_options options,
    request_io_metrics* io_metrics) {
    scoped_request_io_timer timer(io_metrics, "redis");
    const operation_deadline operation_timeout_value(options.timeout_);
    const auto slot = allow_sharing_
        ? co_await admission_gate_.acquire(slots_, operation_timeout_value, config_.acquire_timeout_, options.stop_token_)
        : co_await slots_.acquire(operation_timeout_value, config_.acquire_timeout_, options.stop_token_);
    struct watched_slot_guard final {
        redis_pool& pool_;
        std::size_t slot_;
        bool clean_{false};
        ~watched_slot_guard() {
            if (!clean_) {
                pool_.connections_[slot_]->close();
            }
            pool_.release_slot(slot_);
        }
    } lease{*this, slot};
    slot_pool_type::cancellation_guard cancellation(slots_, slot, options.stop_token_);
    auto& connection = *connections_[slot];

    std::exception_ptr failure;
    bool committed = false;
    bool watch_active = false;
    bool connection_tainted = false;
    try {
        slots_.throw_if_aborted(slot);
        if (!connection.reusable_idle()) {
            co_await connection.connect(&operation_timeout_value, command_timeout_);
        }
        slots_.throw_if_aborted(slot);
        const auto deadline_value = operation_timeout_value.constrained_by(command_timeout_);

        {
            connection_tainted = true;
            prepare_write_buffer(connection.write_buffer(), watch_command);
            co_await connection.write_request(deadline_value);
            auto watch_reply = connection.try_read_buffered_reply();
            if (!watch_reply) {
                watch_reply.emplace(co_await connection.read_reply(deadline_value));
            }
            slots_.throw_if_aborted(slot);
            connection_tainted = false;
            if (watch_reply->is_error()) {
                throw redis_error(backend_error_code::command_failed, watch_reply->error());
            }
            if (!watch_reply->is_string() || !http_ascii_equals_ignore_case(watch_reply->string(), "OK")) {
                connection_tainted = true;
                throw redis_error(backend_error_code::protocol_error, "unexpected redis WATCH reply");
            }
            watch_active = true;
        }

        redis_batch_wire queued;
        {
            redis_watched_session session(slot, connection, deadline_value, slots_);
            redis_watch_session tx(session);
            std::exception_ptr callback_failure;
            try {
                co_await callback(tx);
                if (session.connection_tainted_) {
                    connection_tainted = true;
                    throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
                }
                queued = std::exchange(tx.queue_.commands_, {});
            } catch (...) {
                callback_failure = std::current_exception();
            }
            tx.invalidate();
            co_await session.scope().close_and_join();
            connection_tainted = connection_tainted || session.connection_tainted_;
            if (callback_failure != nullptr) {
                std::rethrow_exception(callback_failure);
            }
        }

        const auto queued_count = queued.size();
        if (queued_count == 0) {
            connection_tainted = true;
            connection.write_buffer().assign("*1\r\n$7\r\nUNWATCH\r\n");
            co_await connection.write_request(deadline_value);
            auto unwatch_reply = connection.try_read_buffered_reply();
            if (!unwatch_reply) {
                unwatch_reply.emplace(co_await connection.read_reply(deadline_value));
            }
            slots_.throw_if_aborted(slot);
            if (unwatch_reply->is_error()) {
                throw redis_error(backend_error_code::command_failed, unwatch_reply->error());
            }
            if (!unwatch_reply->is_string() || !http_ascii_equals_ignore_case(unwatch_reply->string(), "OK")) {
                throw redis_error(backend_error_code::protocol_error, "unexpected redis UNWATCH reply");
            }
            watch_active = false;
            connection_tainted = false;
            committed = true;
        } else {
            connection_tainted = true;
            const auto reply = co_await execute_transaction(slot, queued, deadline_value);
            connection_tainted = false;
            // A rejected MULTI leaves WATCH active; EXEC always clears it.
            watch_active = reply.index_ == 0;
            if (!watch_active && reply.index_ <= queued_count) {
                throw_if_redis_transaction_reply_error(reply.value_, reply.index_ - 1);
            }
            if (reply.value_.is_null()) {
                committed = false;
            } else if (reply.value_.is_error()) {
                throw redis_error(backend_error_code::command_failed, reply.value_.error());
            } else if (!reply.value_.is_array()) {
                connection_tainted = true;
                throw redis_error(backend_error_code::protocol_error, "unexpected redis transaction EXEC reply");
            } else {
                const auto exec_items = reply.value_.array();
                for (std::size_t idx = 0; idx < exec_items.size(); ++idx) {
                    throw_if_redis_transaction_reply_error(exec_items[idx], idx);
                }
                committed = true;
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }

    if (failure != nullptr) {
        if (watch_active && !connection_tainted && connection.reusable_idle()) {
            try {
                slots_.throw_if_aborted(slot);
                const auto cleanup_deadline = operation_timeout_value.constrained_by(command_timeout_);
                connection.write_buffer().assign("*1\r\n$7\r\nUNWATCH\r\n");
                co_await connection.write_request(cleanup_deadline);
                auto unwatch_reply = connection.try_read_buffered_reply();
                if (!unwatch_reply) {
                    unwatch_reply.emplace(co_await connection.read_reply(cleanup_deadline));
                }
                slots_.throw_if_aborted(slot);
                if (!unwatch_reply->is_error() && unwatch_reply->is_string() && http_ascii_equals_ignore_case(unwatch_reply->string(), "OK")) {
                    watch_active = false;
                } else {
                    connection_tainted = true;
                }
            } catch (...) {
                connection_tainted = true;
            }
        }
        lease.clean_ = (!watch_active && !connection_tainted && connection.reusable_idle());
        if (!lease.clean_) {
            cancellation.finish();
            connection.close();
        }
        std::rethrow_exception(failure);
    }

    lease.clean_ = true;
    co_return committed;
}

}  // namespace ruvia::detail
