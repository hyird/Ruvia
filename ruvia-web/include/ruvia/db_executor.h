#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/capability_scope.h"
#include "ruvia/db_command_set.h"
#include "ruvia/db_config.h"
#include "ruvia/db_connection.h"
#include "ruvia/db_pipeline.h"
#include "ruvia/db_query_result_cache.h"
#include "ruvia/db_result.h"
#include "ruvia/db_stream_result.h"
#include "ruvia/db_transaction.h"
#include "ruvia/detail/db_sql_literal.h"
#include "ruvia/fixed_string.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

namespace detail {
class db_client_runtime;
class db_registry;
struct db_executor_access;
struct db_query_backend;
class db_statement_runner;
struct pg_executor_access;
struct prepared_db_statement;
}  // namespace detail

class db_cached_executor;

class db_executor final : public db_command_set<db_executor> {
public:
    db_executor(const db_executor& other) noexcept;
    db_executor& operator=(const db_executor&) = delete;

    // Inherits an empty token; a supplied state replaces user cancellation.
    // Timeout can only tighten. Accumulate with linked_operation_options.
    // Every request-bound operation inherits the handler's absolute deadline
    // and request cancellation, even with a supplied token.
    [[nodiscard]] db_executor with_options(operation_options options) const;
    // Select before with_cache(); streams and new transactions inherit it too.
    [[nodiscard]] db_executor with_statement_policy(db_statement_policy policy) const;
    [[nodiscard]] db_statement_policy statement_policy() const noexcept {
        return statement_policy_;
    }
    [[nodiscard]] db_driver driver() const {
        return query_driver();
    }
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] db_cached_executor with_cache(db_cache_options options = {}) const;
    [[nodiscard]] db_query_result_cache query_result_cache() const;
    [[nodiscard]] db_pipeline pipeline() const;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, std::span<const db_value> params = {}) const;
    task<db_stream_result> query_stream(std::string_view sql, std::initializer_list<db_value> params) const = delete;
    // The variadic and compile-time-checked forms of db_command_set, for a
    // streamed result.
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    [[nodiscard]] task<db_stream_result> query_stream(params_type&&... params) const {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(query_driver());
        return query_stream(sql.view(), std::forward<params_type>(params)...);
    }

    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, params_type&&... params) const {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_stream_owned(sql, std::span<db_value>(values));
    }

    // Single transaction entrypoint. Runs `fn(tx)` inside a newly opened
    // transaction, committing automatically if `tx` remains active when `fn`
    // returns, rolling back if `fn` throws, and optionally retrying with
    // Full-Jitter exponential backoff on `db_error_kind::serialization_failure`
    // or `db_error_kind::deadlock_detected`.
    //
    // `fn(tx)` holds a Worker-local DB pool slot for the transaction's duration
    // and MUST NOT await external remote network I/O (HTTP, Redis, RPC) or
    // re-enter the same-alias outer `db_executor`.
    template <db_transaction_callback fn_type>
    [[nodiscard]] task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, db_transaction_options options = {}) const {
        registration_.require_active();
        validate_transaction_options(options);
        return registration_.attach(run_in_transaction<fn_type, db_transaction_result_t<fn_type>>(*this, std::move(fn), std::move(options)));
    }

    // Dedicated non-transactional SQL connection. Pins one Worker-local DB pool
    // slot without starting a transaction, runs `fn(conn)`, and
    // unconditionally closes and retires the physical connection on exit,
    // error, timeout, or cancellation so session-scoped state never leaks back
    // to the pool.
    //
    // All copies of `conn` and any unstarted operations expire on callback
    // exit. Acquisition and the entire callback share one deadline; retirement
    // and write invalidation do not use that budget.
    // Do not await external remote I/O or re-enter the same-alias executor.
    template <db_connection_callback fn_type>
    [[nodiscard]] task<db_connection_result_t<fn_type>> in_connection(fn_type fn, operation_options options = {}) const {
        registration_.require_active();
        return registration_.attach(run_in_connection<fn_type, db_connection_result_t<fn_type>>(*this, std::move(fn), std::move(options)));
    }

private:
    static void validate_transaction_options(const db_transaction_options& tx_options);
    [[nodiscard]] task<db_stream_result> query_stream_owned(std::string_view sql, std::span<db_value> params) const;
    [[nodiscard]] task<db_stream_result> start_stream(std::string&& sql, std::vector<db_value>&& params) const;

    static task<void> execute_in_transaction(
        const db_executor& executor,
        function_ref<task<void>(db_transaction&)> callback,
        db_transaction_options tx_options);

    static task<void> execute_in_connection(
        const db_executor& executor,
        function_ref<task<void>(db_connection&)> callback,
        operation_options connection_options);

    template <typename fn_type, typename result_type>
    static task<result_type> run_in_transaction(db_executor executor, fn_type fn, db_transaction_options tx_options) {
        detail::db_callback_result<result_type, fn_type, db_transaction> callback{fn};
        co_await execute_in_transaction(executor, callback, std::move(tx_options));
        if constexpr (!std::is_void_v<result_type>) {
            co_return std::move(*callback.result_);
        }
    }

    template <typename fn_type, typename result_type>
    static task<result_type> run_in_connection(db_executor executor, fn_type fn, operation_options connection_options) {
        detail::db_callback_result<result_type, fn_type, db_connection> callback{fn};
        co_await execute_in_connection(executor, callback, std::move(connection_options));
        if constexpr (!std::is_void_v<result_type>) {
            co_return std::move(*callback.result_);
        }
    }
    friend class detail::db_client_runtime;
    friend class detail::db_registry;
    friend struct detail::db_executor_access;
    friend class db_command_set<db_executor>;
    friend class db_pipeline;
    friend class db_cached_executor;
    friend class detail::db_statement_runner;
    friend struct detail::pg_executor_access;

    [[nodiscard]] db_driver query_driver() const;
    [[nodiscard]] task<db_rows> start_query(detail::prepared_db_statement statement, db_statement_policy policy) const;
    [[nodiscard]] task<db_exec_result> start_execute(detail::prepared_db_statement statement, db_statement_policy policy) const;
    [[nodiscard]] task<db_rows> query_task(const db_query& query, db_statement_policy policy, const detail::db_cache_policy* cache = nullptr, detail::db_cache_shape shape = detail::db_cache_shape::rows) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count, db_statement_policy policy, const detail::db_cache_policy* cache = nullptr) const;

    // An unconfigured alias has no cache. io_metrics is null outside a request.
    db_executor(detail::db_pool_ref_type client, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, db_statement_policy statement_policy = db_statement_policy::cached) noexcept;
    [[nodiscard]] detail::db_query_backend query_backend() const;
    static task<db_stream_result> query_stream_prepared(detail::db_pool_ref_type client, detail::db_query_cache_state* cache, std::string sql, std::vector<db_value> params, db_statement_policy policy, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);

    detail::db_query_cache_state* cache_{nullptr};
    detail::db_pool_ref_type client_;
    request_io_metrics* io_metrics_{nullptr};
    operation_options options_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
    // The caller request's cancellation, linked into every operation; empty
    // outside a request.
    stop_token request_stop_;
    void expire_capability() noexcept;
    ::ruvia::capability_registration<&db_executor::expire_capability> registration_;
};

// A result-cache policy applies only to buffered AST reads, never to raw SQL,
// streams, pipelines or transactions. Copies share the immutable input snapshot.
class db_cached_executor final {
public:
    db_cached_executor(const db_cached_executor&) noexcept = default;
    db_cached_executor& operator=(const db_cached_executor&) = delete;
    [[nodiscard]] db_cached_executor with_options(operation_options options) const;
    [[nodiscard]] db_cached_executor with_statement_policy(db_statement_policy policy) const;
    [[nodiscard]] db_statement_policy statement_policy() const noexcept {
        return executor_.statement_policy();
    }
    [[nodiscard]] db_driver driver() const {
        return executor_.driver();
    }
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND {
        return executor_.worker();
    }
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] task<db_rows> query(const db_query& query) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const;
    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

private:
    friend class db_executor;
    friend class detail::db_statement_runner;
    db_cached_executor(const db_executor& executor, db_cache_options options);
    db_cached_executor(db_executor executor, std::shared_ptr<const detail::db_cache_policy> policy) noexcept;
    db_executor executor_;
    std::shared_ptr<const detail::db_cache_policy> policy_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
