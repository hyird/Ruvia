#pragma once

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ssl/context.hpp>

#include "data/db_shared_admission.h"
#include "data/slot_pool.h"
#include "redis/command/redis_codec.h"
#include "redis/connection/redis_config_storage.h"
#include "redis/connection/redis_connection.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/function_ref.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/redis_executor.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "transport/tcp/client_tcp_transport.h"

namespace ruvia::detail {

using redis_request_wire = std::variant<std::string, borrowed_text>;
using redis_reply_target = std::variant<std::reference_wrapper<redis_value>, redis_direct_sink>;

class redis_pool final {
public:
    static constexpr std::size_t pipeline_depth = 32;

    // `tls_context` is borrowed from the owning runtime and shared by every
    // pool of the alias; it is configured only when TLS is enabled.
    redis_pool(asio::io_context& io_context, const redis_config_storage& config, asio::ssl::context& tls_context, std::optional<timeout_duration> command_timeout, std::size_t pool_size, worker_ref worker_value, bool allow_sharing = false);
    redis_pool(asio::io_context&, redis_config_storage&&, asio::ssl::context&, std::optional<timeout_duration>, std::size_t, worker_ref, bool = false) = delete;
    redis_pool(asio::io_context&, const redis_config_storage&&, asio::ssl::context&, std::optional<timeout_duration>, std::size_t, worker_ref, bool = false) = delete;
    ~redis_pool();

    redis_pool(const redis_pool&) = delete;
    redis_pool& operator=(const redis_pool&) = delete;

    task<void> connect(operation_options options = {});
    void disconnect_all() noexcept;
    void retain_dns_during_shutdown() noexcept;
    void close_now() noexcept;
    task<void> join();
    // `reply_timeout` starts when the command is written, so a server-side
    // block window is not consumed by slot acquisition or a lazy connect.
    // `io_metrics` is the request's counter block, or null outside a request.
    template <typename result_type, typename source_type, typename decoder_type>
    [[nodiscard]] task<result_type> execute_decoded(source_type source, decoder_type decoder, operation_options options = {}, std::optional<timeout_duration> reply_timeout = std::nullopt, request_io_metrics* io_metrics = nullptr);
    task<redis_value> execute(redis_owned_command command, operation_options options = {}, std::optional<timeout_duration> reply_timeout = std::nullopt, request_io_metrics* io_metrics = nullptr);
    task<redis_value> execute(std::vector<std::string> args, operation_options options = {}, std::optional<timeout_duration> reply_timeout = std::nullopt, request_io_metrics* io_metrics = nullptr);
    // The caller owns the reply destination and any borrowed command bytes
    // until completion. Transport writes borrow only pool-owned buffers.
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return slots_.worker();
    }

    // The caller owns the logical command's deadline. Shared admission
    // tightens it after connect so NOSCRIPT fallback uses the same budget.
    task<void> execute_wire(redis_request_wire wire, redis_reply_target target, operation_deadline& deadline, stop_token stop, std::optional<timeout_duration> reply_timeout = std::nullopt, retained_io_token retained_io = {});
    task<void> execute_direct(redis_owned_command command, redis_direct_sink& sink, operation_options options, request_io_metrics* io_metrics);
    task<bool> execute_watched_transaction(redis_owned_command watch_command, function_ref<task<void>(redis_watch_session&)> callback, redis_watch_options watch_options, operation_options options, request_io_metrics* io_metrics);
    task<std::vector<redis_value>> execute_pipeline(redis_batch_wire commands, operation_options options, request_io_metrics* io_metrics, redis_batch_mode mode);
    static void prepare_write_buffer(std::string& write_buffer, redis_owned_command& source);

private:
    friend class slot_pool;

    enum class shared_phase : std::uint8_t {
        admitting,
        in_flight,
        settled,
    };
    enum class shared_event : std::uint8_t {
        none,
        completed,
        failed,
        command_timed_out,
        cancelled,
        closing,
    };
    enum class shared_write_start : std::uint8_t {
        immediate,
        scheduled,
    };

    struct slot_policy final {
        [[noreturn]] static void throw_acquire_timeout(const redis_pool& pool);
        [[noreturn]] static void throw_aborted(const redis_pool& pool, pool_slot_abort_reason reason);
        static void cancel_slot(redis_pool& pool, std::size_t slot) noexcept;
    };
    using connection_owner_type = std::unique_ptr<redis_connection>;

    // A complete reply can still leave unsolicited input or a half-closed
    // transport. Retire it before releasing the grant, also on server errors.
    struct exclusive_lease final {
        exclusive_lease(redis_pool& pool, pool_lease grant, const stop_token& stop);
        ~exclusive_lease();
        exclusive_lease(const exclusive_lease&) = delete;
        exclusive_lease& operator=(const exclusive_lease&) = delete;

        pool_lease grant_;
        redis_connection& connection_;
        slot_pool::cancellation_guard cancellation_;
    };

    void check_operation(const operation_deadline& deadline, const stop_token& stop) const;
    [[nodiscard]] exclusive_lease accept_grant(pool_lease grant, const operation_deadline& deadline, const stop_token& stop);

    struct shared_slot_group;
    struct shared_member;
    using admission_type = pipeline_admission<shared_member, shared_event, pipeline_depth>;

    struct shared_member final : admission_type::request {
        shared_member(redis_pool& pool, redis_request_wire wire, redis_reply_target target, operation_deadline& operation_timeout_value, stop_token stop_token_value);
        ~shared_member();

        shared_member(const shared_member&) = delete;
        shared_member& operator=(const shared_member&) = delete;

        void join() noexcept;
        void cancel_active() noexcept;
        bool interrupt_if_needed() noexcept;
        void arm_command_timer();

        redis_pool& pool_;
        redis_request_wire wire_;
        operation_deadline& operation_timeout_;
        redis_reply_target target_;
        std::size_t record_index_{0};
        shared_phase phase_{shared_phase::admitting};
    };

    // Borrows inline bytes from the caller's frame, or transfers heap storage.
    [[nodiscard]] static redis_request_wire wire_for_send(redis_owned_command& source) noexcept;
    [[nodiscard]] static redis_request_wire wire_for_send(std::vector<std::string>& source);

    friend class redis_watched_session;

    // First error or the EXEC result. Wire positions: MULTI = 0,
    // queued commands = 1..N, EXEC = N + 1.
    struct transaction_reply final {
        void throw_if_error(std::size_t command_count) const;
        std::size_t index_;
        redis_value value_;
    };
    task<void> unwatch(redis_connection& connection, const operation_deadline& deadline, const stop_token& stop);
    task<transaction_reply> execute_transaction(std::size_t slot, redis_batch_wire& commands, const operation_deadline& deadline, const stop_token& stop);
    task<void> execute_exclusive_wire(redis_request_wire wire, redis_reply_target target, operation_deadline operation_timeout_value, std::optional<timeout_duration> reply_timeout, stop_token stop_token_value);
    task<void> execute_shared_wire(redis_request_wire wire, redis_reply_target target, operation_deadline& operation_timeout_value, stop_token stop_token_value, retained_io_token retained_io);

    void join_shared_slot(shared_member& member, std::optional<pool_lease> lease);
    void sync_shared_slot_load(std::size_t slot) noexcept;
    void abandon_shared_member(shared_member& member, client_abort_reason abort_if_empty) noexcept;
    void fail_shared_group(std::size_t slot, const std::exception_ptr& failure) noexcept;
    task<void> flush_shared_writes(std::size_t slot, shared_write_start start);
    task<void> run_shared_slot(std::size_t slot);

    const redis_config_storage& config_;
    std::optional<timeout_duration> command_timeout_;
    bool allow_sharing_{false};
    bool joined_{false};
    client_wire_counters wire_counters_;
    slot_pool slots_;
    // Declared after the slot pool, whose worker every transport borrows.
    std::vector<connection_owner_type> connections_;
    std::vector<std::unique_ptr<shared_slot_group>> shared_groups_;
    admission_type admission_;
    task_group io_tasks_;
};

template <typename result_type, typename source_type, typename decoder_type>
task<result_type> redis_pool::execute_decoded(source_type source, decoder_type decoder, operation_options options, std::optional<timeout_duration> reply_timeout, request_io_metrics* io_metrics) {
    scoped_request_io_timer timer(io_metrics, "redis");
    operation_deadline deadline(options.timeout_);
    redis_value reply;
    co_await execute_wire(wire_for_send(source), std::ref(reply), deadline, std::move(options.stop_token_), reply_timeout);
    if constexpr (std::is_void_v<result_type>) {
        decoder(std::move(reply));
    } else {
        co_return decoder(std::move(reply));
    }
}

// Pre-encoded EVALSHA call plus its trailing argument offset (see
// redis_encoded_script_call). `io_metrics` is null outside a request.
[[nodiscard]] task<redis_value> execute_redis_script(redis_pool& pool, redis_script script, redis_encoded_script_call call, request_io_metrics* io_metrics, operation_options options, retained_io_token retained_io = {});
[[nodiscard]] task<void> execute_redis_script_direct(redis_pool& pool, redis_script script, redis_encoded_script_call call, redis_direct_sink& sink, request_io_metrics* io_metrics, operation_options options);
}  // namespace ruvia::detail
