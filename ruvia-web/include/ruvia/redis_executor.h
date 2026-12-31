#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/capability_scope.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/redis_pipeline.h"
#include "ruvia/redis_value.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

class redis_subscription;
struct redis_repository_options;

template <typename entity_type>
class redis_repository;

// A request- or client-scoped view of the Redis pools that runs commands, in
// the sense of sqlx's Executor. Typed commands come from redis_command_set and
// await their decoded reply; handle factories and accessors are const.
class redis_executor final : public redis_command_set<redis_executor> {
public:
    redis_executor(const redis_executor& other) noexcept;
    redis_executor& operator=(const redis_executor&) = delete;

    // Returns a request-scoped view whose policy is applied to every typed
    // command and inherited by pipelines and transactions created from it.
    // Empty tokens inherit; supplied states replace user cancellation. Timeout
    // can only tighten. Accumulate with linked_operation_options.
    // Every request-bound operation inherits the handler's absolute deadline
    // and request cancellation, even with a supplied token.
    [[nodiscard]] redis_executor with_options(operation_options options) const;

    // Borrows the owning worker; an expired capability cannot expose it.
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

    // 单次租约没有可依赖的前序写入历史；WAIT/WAITAOF 在此同步拒绝。
    // 将写入与屏障合并到同一非事务 pipeline，参见 pipeline()。
    // 在 STREAMS 前接受 COUNT、MAXCOUNT、MAXSIZE、BLOCK，以及 XREADGROUP 的 GROUP、CLAIM、NOACK；
    // 含 BLOCK 时走阻塞池，其他选项同步抛出 std::invalid_argument。
    // 当显式指定非 redis_value 的结果类型时，直接流式解包，不构造中间 redis_value 树。
    template <typename result_type = redis_value>
        requires(std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>)
    [[nodiscard]] task<result_type> command(argument_list<std::string_view> args) const {
        const auto span = args.span();
        if constexpr (std::same_as<result_type, redis_value>) {
            return command_raw(span);
        } else {
            registration_.require_active();
            const auto admission = detail::classify_redis_pooled_command(span);
            if (admission == detail::redis_pooled_admission_kind::blocking_pool) {
                detail::require_bounded_redis_wait(operation_options_, request_stop_, "raw blocking redis command requires a stop_token or finite operation timeout");
            }
            return registration_.attach(detail::run_direct_redis_command<result_type>(
                admission == detail::redis_pooled_admission_kind::blocking_pool ? blocking_pool() : pool(),
                detail::make_owned_redis_command(span),
                operation_options_,
                request_stop_,
                io_metrics_));
        }
    }

    // Encodes synchronously before the returned cold task can suspend.
    template <typename result_type = redis_value>
        requires(std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>)
    [[nodiscard]] task<result_type> command(const redis_compiled_command& compiled) const {
        registration_.require_active();
        const auto args = compiled.arguments();
        if (args.empty()) {
            throw std::invalid_argument("Redis compiled command has been consumed");
        }
        auto owned = detail::make_owned_redis_command(args);
        if constexpr (std::same_as<result_type, redis_value>) {
            return registration_.attach(command_owned(std::move(owned)));
        } else {
            return registration_.attach(detail::run_direct_redis_command<result_type>(
                pool(),
                std::move(owned),
                operation_options_,
                request_stop_,
                io_metrics_));
        }
    }

    // EVALSHA, falling back to EVAL only for NOSCRIPT, under one deadline.
    // Owns the script and all keys/arguments before returning the cold task.
    // When `result_type` is not `redis_value`, unpacks directly without
    // building an intermediate `redis_value` tree (matching `command<T>()`).
    template <typename result_type = redis_value>
        requires(std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>)
    [[nodiscard]] task<result_type> eval_script(const redis_script& script, argument_list<std::string_view> keys = {}, argument_list<std::string_view> args = {}) const {
        registration_.require_active();
        if (script.empty()) {
            throw std::logic_error("redis script has been moved from");
        }
        auto call = detail::make_redis_encoded_script_call(script.sha1(), keys.span(), args.span());
        if constexpr (std::same_as<result_type, redis_value>) {
            return registration_.attach(execute_script(script, std::move(call)));
        } else {
            return registration_.attach(detail::run_direct_redis_script<result_type>(
                pool(),
                script,
                std::move(call),
                operation_options_,
                request_stop_,
                io_metrics_));
        }
    }

    // Every command owns its arguments before this call returns.
    template <typename result_type = redis_value, typename... args_type>
        requires((std::same_as<result_type, redis_value> || redis_direct_unpackable<result_type>) && redis_argument_pack<args_type...>)
    [[nodiscard]] task<result_type> command(args_type&&... args) const {
        const std::string_view views[]{std::string_view(args)...};
        return command<result_type>(std::span<const std::string_view>(views));
    }

    // Runs an optimistic lock transaction on one exclusive pooled connection:
    // executes WATCH <keys...>, runs `fn(tx)`, then commits via explicit
    // `tx.exec*()` or automatic MULTI ... EXEC on return. Retries up to
    // `options.max_retries_` times on WATCH conflict (EXEC returning nil),
    // returning std::nullopt (or false for void callbacks) if aborted or
    // discarded; returns UNWATCHed connections cleanly or evicts unhealthy ones.
    template <redis_argument key_type, redis_watched_callback fn_type>
    [[nodiscard]] task<redis_watched_result_t<fn_type>> in_watched_transaction(key_type&& key, fn_type fn, redis_watch_options options = {}) const {
        registration_.require_active();
        detail::validate_redis_watch_options(options);
        const std::string_view keys[]{std::string_view(key)};
        return registration_.attach(detail::run_watched_transaction(
            pool(),
            operation_options_,
            request_stop_,
            io_metrics_,
            detail::make_redis_watch_command(std::span<const std::string_view>(keys)),
            std::move(options),
            std::move(fn)));
    }

    template <redis_watched_callback fn_type>
    [[nodiscard]] task<redis_watched_result_t<fn_type>> in_watched_transaction(argument_list<std::string_view> keys, fn_type fn, redis_watch_options options = {}) const {
        registration_.require_active();
        detail::validate_redis_watch_options(options);
        return registration_.attach(detail::run_watched_transaction(
            pool(),
            operation_options_,
            request_stop_,
            io_metrics_,
            detail::make_redis_watch_command(keys.span()),
            std::move(options),
            std::move(fn)));
    }

    template <redis_watched_callback fn_type>
    [[nodiscard]] task<redis_watched_result_t<fn_type>> in_watched_transaction(std::span<const std::string> keys, fn_type fn, redis_watch_options options = {}) const {
        registration_.require_active();
        detail::validate_redis_watch_options(options);
        return registration_.attach(detail::run_watched_transaction(
            pool(),
            operation_options_,
            request_stop_,
            io_metrics_,
            detail::make_redis_watch_command(keys),
            std::move(options),
            std::move(fn)));
    }

    // Blocking reads run on the blocking pool and never join a batch.
    template <redis_argument key_type>
    [[nodiscard]] task<std::optional<redis_key_value>> blpop(key_type&& key, redis_block_wait wait) const {
        const std::string_view keys[]{std::string_view(key)};
        return blpop(argument_list<std::string_view>(std::span<const std::string_view>(keys)), wait);
    }
    [[nodiscard]] task<std::optional<redis_key_value>> blpop(argument_list<std::string_view> keys, redis_block_wait wait) const;
    template <redis_argument key_type>
    [[nodiscard]] task<std::optional<redis_key_value>> brpop(key_type&& key, redis_block_wait wait) const {
        const std::string_view keys[]{std::string_view(key)};
        return brpop(argument_list<std::string_view>(std::span<const std::string_view>(keys)), wait);
    }
    [[nodiscard]] task<std::optional<redis_key_value>> brpop(argument_list<std::string_view> keys, redis_block_wait wait) const;
    // std::nullopt is the server's nil reply: no stream returned an entry.
    // With options.block_ set, runs on the blocking pool (requiring a stop_token
    // or finite timeout); without block_, runs on the regular pool.
    [[nodiscard]] task<std::optional<std::vector<redis_stream_read_result>>> xread(argument_list<redis_stream_read_view> streams, redis_xread_options options = {}) const;
    // std::nullopt is the server's nil reply: no stream returned an entry.
    [[nodiscard]] task<std::optional<std::vector<redis_stream_read_result>>> xread_group(std::string_view group, std::string_view consumer, argument_list<redis_stream_read_view> streams, redis_xread_group_options options = {}) const;

    // 每批命令共享一次租约及同一连接，WAIT/WAITAOF 只保护该批中位于
    // 屏障之前的写入，不保护此前通过独立 executor 调用完成的写入。
    // 迁移示例（不能写成先 co_await set()，再独立 command("WAIT", ...)）：
    //   auto batch = redis.with_options({.timeout_ = std::chrono::seconds(2)}).pipeline();
    //   batch.set("key", "value").command("WAIT", "1", "1000");
    //   auto replies = co_await std::move(batch).exec();
    // 检查每条写入回复是否为 error，再检查 replies[1].integer() >= 1；
    // WAITAOF 使用 command("WAITAOF", "1", "1", "1000")，检查返回数组的
    // 本地与副本 fsync 数量。服务端超时仍返回计数，不代表已达到目标。
    // 整批继承 operation_options 的总超时/取消；普通池 command_timeout_
    // 仍限制整批写入与全部回复，不因屏障而停用或逐条重启。
    // 屏障必须有 operation timeout 或可取消 token；timeout=0 的 Redis
    // 参数不绕过客户端限制。取消/传输失败关闭连接，已完成写入不回滚。
    // WAIT/WAITAOF 不赋予 Redis 强一致性；事务内不阻塞，故 transaction 拒绝。
    // Redis 的 current connection 契约：
    // https://redis.io/docs/latest/commands/wait/
    // https://redis.io/docs/latest/commands/waitaof/
    [[nodiscard]] redis_pipeline pipeline() const;
    [[nodiscard]] redis_transaction multi() const;

    // A dedicated Pub/Sub connection bound to this executor's scope, stop token
    // and operation timeout. Like an infinite blocking wait, it requires a
    // stoppable token or a finite timeout (std::invalid_argument otherwise).
    [[nodiscard]] redis_subscription subscription() const;

    // A copyable repository whose RediSearch schema is derived at compile time
    // from `entity_type`'s `RUVIA_MODEL` options (`RUVIA_REDIS_PREFIX`,
    // `RUVIA_REDIS_INDEX`, `RUVIA_REDIS_TAG`/`TEXT`/`NUMERIC`/`SORTABLE`/`FIELD`).
    template <typename entity_type>
    [[nodiscard]] redis_repository<entity_type> repository() const;
    template <typename entity_type>
    [[nodiscard]] redis_repository<entity_type> repository(redis_repository_options options) const;

private:
    friend struct detail::redis_executor_access;
    friend class detail::redis_client_runtime;
    friend class redis_command_set<redis_executor>;
    template <typename entity_type>
    friend class redis_repository;
    friend task<std::int64_t> redis_incr_with_expire(const redis_executor& redis, std::string_view key, timeout_duration ttl, std::int64_t delta);

    // ORM commands are compiled straight into owned standard containers or RESP
    // wire buffers and moved into the operation; they are never stateful or blocking.
    [[nodiscard]] task<redis_value> command_raw(std::span<const std::string_view> args) const;
    [[nodiscard]] task<redis_value> command_owned(std::vector<std::string>&& args) const;
    [[nodiscard]] task<redis_value> command_owned(detail::redis_owned_command&& command) const;
    // ORM scripts run as EVALSHA; a NOSCRIPT reply loads the body through
    // EVAL within the same operation.
    [[nodiscard]] task<redis_value> execute_script(redis_script script, detail::redis_encoded_script_call&& call, detail::retained_io_token retained_io = {}) const;

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> command_mapped(std::vector<std::string>&& args, mapper_type mapper) const {
        registration_.require_active();
        return registration_.attach(detail::map_redis_command<result_type>(command_owned(std::move(args)), std::move(mapper)));
    }

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> command_mapped(detail::redis_owned_command&& command, mapper_type mapper) const {
        registration_.require_active();
        return registration_.attach(detail::map_redis_command<result_type>(command_owned(std::move(command)), std::move(mapper)));
    }

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> script_mapped(const redis_script& script, detail::redis_encoded_script_call&& call, mapper_type mapper) const {
        registration_.require_active();
        return registration_.attach(detail::map_redis_command<result_type>(execute_script(script, std::move(call)), std::move(mapper)));
    }

    // `io_metrics` is the request's counter block, or null outside a request.
    redis_executor(detail::redis_client_runtime& runtime, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics) noexcept;
    // A standalone client handle: no request, so no request I/O metrics.
    redis_executor(detail::redis_client_runtime& runtime, ::ruvia::capability_scope& capability_scope, operation_options options) noexcept;

    // `reply_timeout` starts when the command is written (see redis_pool).
    [[nodiscard]] task<redis_value> execute(detail::redis_pool& pool, detail::redis_owned_command&& command, std::optional<timeout_duration> reply_timeout = std::nullopt) const;

    // One scoped pooled command whose decoder runs inside the pool task frame.
    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> execute_mapped(detail::redis_pool& pool, detail::redis_owned_command&& command, mapper_type mapper, std::optional<timeout_duration> reply_timeout = std::nullopt) const;

    // A typed command from redis_command_set: trusted, neither blocking nor
    // connection-stateful, so it runs on the ordinary pool.
    template <typename result_type>
    [[nodiscard]] task<result_type> issue(detail::redis_owned_command&& command, detail::redis_typed_decoder<result_type> decoder) const;

    void expire_capability() noexcept;
    [[nodiscard]] detail::redis_pool& pool() const noexcept;
    [[nodiscard]] detail::redis_pool& blocking_pool() const;
    detail::redis_client_runtime* runtime_;
    request_io_metrics* io_metrics_{nullptr};
    operation_options operation_options_;
    // The caller request's cancellation, linked into every operation; empty
    // outside a request.
    stop_token request_stop_;
    ::ruvia::capability_registration<&redis_executor::expire_capability> registration_;
};

// Atomically increments `key` by `delta`, setting `ttl` only when the key
// has no active expiry. Returns the exact signed 64-bit value after INCRBY.
[[nodiscard]] task<std::int64_t> redis_incr_with_expire(const redis_executor& redis, std::string_view key, timeout_duration ttl, std::int64_t delta = 1);

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
