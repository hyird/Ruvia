#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <utility>
#include <vector>

#include "redis/command/redis_codec.h"
#include "redis/connection/redis_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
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

class redis_watched_session final {
public:
    redis_watched_session(redis_pool& pool, std::size_t slot, redis_connection& connection, const operation_deadline& deadline, redis_pool::slot_pool_type& slots, bool& watch_active) :
        pool_(pool),
        slot_(slot),
        connection_(connection),
        deadline_(deadline),
        slots_(slots),
        watch_active_(watch_active),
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

    [[nodiscard]] task<std::optional<std::vector<redis_value>>> execute_exec(redis_batch_wire commands) {
        auto lane = acquire_lane(command_active_, "redis watched transaction already has a command in flight");
        if (connection_tainted_) {
            throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
        }
        const auto queued_count = commands.size();
        redis_pool::transaction_reply reply{};
        connection_tainted_ = true;
        try {
            slots_.throw_if_aborted(slot_);
            reply = co_await pool_.execute_transaction(slot_, commands, deadline_);
            connection_tainted_ = false;
        } catch (...) {
            connection_.close();
            throw;
        }
        // A rejected MULTI leaves WATCH active; EXEC always clears it.
        watch_active_ = reply.index_ == 0;
        if (!watch_active_ && reply.index_ <= queued_count) {
            throw_if_redis_transaction_reply_error(reply.value_, reply.index_ - 1);
        }
        if (reply.value_.is_null()) {
            outcome_ = watched_tx_outcome::aborted_conflict;
            co_return std::nullopt;
        }
        if (reply.value_.is_error()) {
            throw redis_error(backend_error_code::command_failed, reply.value_.error());
        }
        if (!reply.value_.is_array()) {
            connection_tainted_ = true;
            connection_.close();
            throw redis_error(backend_error_code::protocol_error, "unexpected redis transaction EXEC reply");
        }
        outcome_ = watched_tx_outcome::committed;
        co_return std::move(reply.value_).take_array();
    }

    [[nodiscard]] task<void> execute_discard() {
        auto lane = acquire_lane(command_active_, "redis watched transaction already has a command in flight");
        if (connection_tainted_) {
            throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
        }
        connection_tainted_ = true;
        try {
            slots_.throw_if_aborted(slot_);
            connection_.write_buffer().assign("*1\r\n$7\r\nUNWATCH\r\n");
            co_await connection_.write_request(deadline_);
            auto unwatch_reply = connection_.try_read_buffered_reply();
            if (!unwatch_reply) {
                unwatch_reply.emplace(co_await connection_.read_reply(deadline_));
            }
            slots_.throw_if_aborted(slot_);
            if (unwatch_reply->is_error()) {
                throw redis_error(backend_error_code::command_failed, unwatch_reply->error());
            }
            if (!unwatch_reply->is_string() || !http_ascii_equals_ignore_case(unwatch_reply->string(), "OK")) {
                throw redis_error(backend_error_code::protocol_error, "unexpected redis UNWATCH reply");
            }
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
    redis_pool& pool_;
    std::size_t slot_;
    redis_connection& connection_;
    operation_deadline deadline_;
    redis_pool::slot_pool_type& slots_;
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
    redis_watch_options watch_options,
    operation_options options,
    request_io_metrics* io_metrics) {
    scoped_request_io_timer timer(io_metrics, "redis");
    const operation_deadline operation_timeout_value(options.timeout_);
    const auto base_ticks = static_cast<std::uint64_t>(watch_options.retry_delay_.value().count());
    const auto default_max_ticks = static_cast<std::uint64_t>(saturating_duration_cast(std::chrono::milliseconds(200)).count());
    const auto max_ticks = (std::max)(base_ticks, default_max_ticks);

    for (std::uint32_t attempt = 0;; ++attempt) {
        if (options.stop_token_.stop_requested()) {
            throw redis_error(backend_error_code::cancelled, "redis watched transaction cancelled");
        }
        if (operation_timeout_value.expired()) {
            throw redis_error(backend_error_code::timeout, "redis watched transaction timed out");
        }

        watched_tx_outcome outcome = watched_tx_outcome::pending;
        {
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
                bool tx_settled = false;
                {
                    redis_watched_session session(*this, slot, connection, deadline_value, slots_, watch_active);
                    redis_watch_session tx(session);
                    std::exception_ptr callback_failure;
                    try {
                        co_await callback(tx);
                        if (session.connection_tainted_) {
                            connection_tainted = true;
                            throw redis_error(backend_error_code::io_error, "watched transaction connection was tainted by an earlier failure");
                        }
                        tx_settled = tx.settled_;
                        queued = std::exchange(tx.queue_.commands_, {});
                    } catch (...) {
                        callback_failure = std::current_exception();
                    }
                    tx.invalidate();
                    co_await session.scope().close_and_join();
                    connection_tainted = connection_tainted || session.connection_tainted_;
                    outcome = session.outcome_;
                    if (callback_failure != nullptr) {
                        std::rethrow_exception(callback_failure);
                    }
                }

                if (outcome == watched_tx_outcome::pending) {
                    const auto queued_count = queued.size();
                    if (queued_count == 0) {
                        if (watch_active) {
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
                        }
                        outcome = tx_settled ? watched_tx_outcome::discarded : watched_tx_outcome::committed;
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
                            outcome = watched_tx_outcome::aborted_conflict;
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
                            outcome = watched_tx_outcome::committed;
                        }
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
        }

        if (outcome == watched_tx_outcome::committed) {
            co_return true;
        }
        if (outcome == watched_tx_outcome::discarded || attempt >= watch_options.max_retries_) {
            co_return false;
        }

        if (base_ticks > 0) {
            std::uint64_t cap_ticks = max_ticks;
            if (attempt < 62U) {
                const std::uint64_t factor = std::uint64_t{1} << attempt;
                if (base_ticks <= max_ticks / factor) {
                    cap_ticks = (std::min)(max_ticks, base_ticks * factor);
                }
            }
            auto seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
                (static_cast<std::uint64_t>(attempt) * 0x9e3779b97f4a7c15ULL) ^
                reinterpret_cast<std::uintptr_t>(this);
            seed += 0x9e3779b97f4a7c15ULL;
            seed = (seed ^ (seed >> 30)) * 0xbf58476d1ce4e5b9ULL;
            seed = (seed ^ (seed >> 27)) * 0x94d049bb133111ebULL;
            seed ^= (seed >> 31);
            const auto jitter = timeout_duration::duration_type(static_cast<timeout_duration::duration_type::rep>(seed % (cap_ticks + 1ULL)));
            if (jitter > timeout_duration::duration_type::zero()) {
                const auto remaining = operation_timeout_value.remaining();
                if (remaining && *remaining <= jitter) {
                    throw redis_error(backend_error_code::timeout, "redis watched transaction timed out");
                }
                const auto sleep_res = co_await sleep_for(slots_.worker(), jitter, options.stop_token_);
                if (sleep_res != sleep_status::elapsed) {
                    throw redis_error(backend_error_code::cancelled, "redis watched transaction retry cancelled");
                }
            }
        }
    }
}

}  // namespace ruvia::detail
