#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/capability_scope.h"
#include "ruvia/db_command_set.h"
#include "ruvia/db_config.h"
#include "ruvia/db_pipeline.h"
#include "ruvia/db_query_result_cache.h"
#include "ruvia/db_result.h"
#include "ruvia/db_sql_literal.h"
#include "ruvia/db_stream_result.h"
#include "ruvia/db_transaction.h"
#include "ruvia/fixed_string.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

namespace detail {
struct db_executor_access;
class db_registry;
struct db_cache_policy;
struct db_query_backend;
struct prepared_db_statement;
}  // namespace detail

class db_cached_executor;

class db_executor final : public db_command_set<db_executor> {
public:
    db_executor(const db_executor& other) noexcept;
    db_executor& operator=(const db_executor&) = delete;

    // Inherits an empty token; a supplied state replaces user cancellation.
    // Timeout can only tighten. Accumulate with linked_operation_options. A
    // request-bound handle links the request's cancellation into every
    // operation; with_options() cannot replace it.
    [[nodiscard]] db_executor with_options(operation_options options) const;
    [[nodiscard]] db_executor with_statement_policy(db_statement_policy policy) const;
    [[nodiscard]] db_statement_policy statement_policy() const noexcept {
        return statement_policy_;
    }
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] db_cached_executor with_cache(db_cache_options options = {}) const;
    [[nodiscard]] db_query_result_cache query_result_cache() const;
    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) const;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, std::span<const db_value> params = {}) const;
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) const;
    task<db_stream_result> query_stream(std::string_view sql, std::initializer_list<db_value> params) const = delete;
    task<db_stream_result> query_stream(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) const = delete;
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
        return query_stream_owned(sql, statement_policy_, std::span<db_value>(values));
    }

    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, db_statement_policy policy, params_type&&... params) const {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_stream_owned(sql, policy, std::span<db_value>(values));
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

    template <db_transaction_callback fn_type>
    [[nodiscard]] task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, db_transaction_options tx_options, operation_options options) const {
        return with_options(std::move(options)).in_transaction(std::move(fn), std::move(tx_options));
    }

    template <db_transaction_callback fn_type>
    [[nodiscard]] task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, operation_options options) const {
        return with_options(std::move(options)).in_transaction(std::move(fn), db_transaction_options{});
    }

private:
    static void validate_transaction_options(const db_transaction_options& tx_options);
    [[nodiscard]] task<db_stream_result> query_stream_owned(std::string_view sql, db_statement_policy policy, std::span<db_value> params) const;
    [[nodiscard]] task<db_transaction> begin_transaction(db_transaction_options options = {}) const;

    template <typename fn_type, typename result_type>
    static task<void> invoke_transaction_callback(fn_type& fn, std::optional<result_type>& out, db_transaction& tx) {
        out.reset();
        out.emplace(co_await std::invoke(fn, tx));
    }

    template <typename fn_type, typename result_type>
    struct transaction_callback_invoker final {
        fn_type& fn_;
        std::optional<result_type>& out_;

        [[nodiscard]] task<void> operator()(db_transaction& tx) const {
            return invoke_transaction_callback<fn_type, result_type>(fn_, out_, tx);
        }
    };

    template <typename fn_type>
    struct void_transaction_callback_invoker final {
        fn_type& fn_;

        [[nodiscard]] task<void> operator()(db_transaction& tx) const {
            return std::invoke(fn_, tx);
        }
    };

    static task<void> execute_in_transaction(
        const db_executor& executor,
        function_ref<task<void>(db_transaction&)> callback,
        db_transaction_options tx_options);

    template <typename fn_type, typename result_type>
    static task<result_type> run_in_transaction(db_executor executor, fn_type fn, db_transaction_options tx_options) {
        if constexpr (std::is_void_v<result_type>) {
            void_transaction_callback_invoker<fn_type> invoker{.fn_ = fn};
            co_await execute_in_transaction(executor, function_ref<task<void>(db_transaction&)>(invoker), std::move(tx_options));
        } else {
            std::optional<result_type> result;
            transaction_callback_invoker<fn_type, result_type> invoker{.fn_ = fn, .out_ = result};
            co_await execute_in_transaction(executor, function_ref<task<void>(db_transaction&)>(invoker), std::move(tx_options));
            co_return std::move(*result);
        }
    }
    friend struct detail::db_executor_access;
    friend class detail::db_registry;
    friend class db_command_set<db_executor>;
    friend class db_pipeline;
    friend class db_cached_executor;
    friend class db_statement_runner;
    friend class pg_executor;

    [[nodiscard]] db_driver query_driver() const;
    [[nodiscard]] task<db_rows> start_query(detail::prepared_db_statement statement, db_statement_policy policy) const;
    [[nodiscard]] task<db_exec_result> start_execute(detail::prepared_db_statement statement, db_statement_policy policy) const;
    [[nodiscard]] task<db_rows> query_task(const db_query& query, db_statement_policy policy, const detail::db_cache_policy* cache = nullptr, detail::db_cache_shape shape = detail::db_cache_shape::rows) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count, db_statement_policy policy, const detail::db_cache_policy* cache = nullptr) const;

    // An unconfigured alias has no cache. io_metrics is null outside a request.
    db_executor(detail::db_pool_ref_type client, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, db_statement_policy statement_policy = db_statement_policy::cached) noexcept;
    [[nodiscard]] detail::db_query_backend query_backend() const;
    static task<db_stream_result> query_stream_prepared(detail::db_pool_ref_type client, std::string sql, std::vector<db_value> params, db_statement_policy policy, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    static task<db_transaction> begin_transaction_prepared(detail::db_query_backend backend, ::ruvia::capability_scope& capability_scope, operation_options operation_options, stop_token request_stop, db_transaction_options transaction_options, db_statement_policy statement_policy);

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
    [[nodiscard]] task<db_rows> query(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const;
    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type, db_cached_executor> repository() const;

private:
    friend class db_executor;
    friend class db_statement_runner;
    db_cached_executor(const db_executor& executor, db_cache_options options);
    db_executor executor_;
    std::shared_ptr<const detail::db_cache_policy> policy_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
