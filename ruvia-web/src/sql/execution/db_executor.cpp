#include "ruvia/db_executor.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "sql/cache/db_query_cache.h"
#include "sql/execution/db_pipeline.h"
#include "sql/execution/db_pool.h"
#include "sql/query/db_query_plan.h"
#include "sql/transaction/db_transaction_state.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "postgresql/postgresql_driver_internal.h"
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

namespace {

#ifdef RUVIA_ENABLE_POSTGRESQL
task<void> discard_rows_task(task<db_rows> rows_task) {
    (void)co_await std::move(rows_task);
}
#endif

// One statement on the pool with the handle's options and the request's
// cancellation linked. Owns its inputs: the link may start it later.
template <bool exec_statement>
[[nodiscard]] auto start_db_statement(const operation_options& options, const stop_token& request_stop, detail::db_pool_ref_type client, std::string sql, std::vector<db_value> params, std::optional<db_statement_policy> policy, request_io_metrics* io_metrics, detail::db_statement_commit* commit = nullptr) {
    return start_linked_operation(options, request_stop, [client, sql = std::move(sql), params = std::move(params), policy, io_metrics, commit](const operation_options& linked) mutable {
        return detail::visit_db_pool(client, [&](auto& pool) {
            if constexpr (exec_statement) {
                return pool.execute(std::move(sql), std::move(params), linked, policy, io_metrics, commit);
            } else {
                return pool.query(std::move(sql), std::move(params), linked, policy, io_metrics, commit);
            }
        });
    });
}

template <bool exec_statement>
task<std::conditional_t<exec_statement, db_exec_result, db_rows>> complete_write(operation_options options, stop_token request_stop, detail::db_query_backend backend, std::string sql, std::vector<db_value> params, std::optional<db_statement_policy> policy, detail::db_write_set writes) {
    auto commit = detail::db_statement_commit::none;
    std::optional<std::conditional_t<exec_statement, db_exec_result, db_rows>> result;
    std::exception_ptr failure;
    try {
        result.emplace(co_await start_db_statement<exec_statement>(options, request_stop, backend.pool_, std::move(sql), std::move(params), policy, backend.io_metrics_, &commit));
    } catch (...) {
        failure = std::current_exception();
    }
    auto* cache = commit == detail::db_statement_commit::none ? nullptr : backend.cache_;
    co_await detail::settle_db_writes(cache, writes, backend.io_metrics_, std::move(failure), "invalidating cache after failed database statement");
    co_return std::move(*result);
}

template <bool exec_statement>
auto start_observed_statement(const operation_options& options, const stop_token& request_stop, detail::db_query_backend backend, detail::prepared_db_statement&& statement, std::optional<db_statement_policy> policy) {
    detail::db_write_set writes;
    if (backend.cache_ != nullptr) {
        statement.collect_writes(writes, detail::db_pool_driver(backend.pool_));
    }
    if (writes.empty()) {
        return start_db_statement<exec_statement>(options, request_stop, backend.pool_, std::move(statement.sql_), std::move(statement.params_), policy, backend.io_metrics_);
    }
    return complete_write<exec_statement>(options, request_stop, backend, std::move(statement.sql_), std::move(statement.params_), policy, std::move(writes));
}

auto start_cached_query(detail::db_query_step& step, detail::db_query_backend backend, std::optional<db_statement_policy> policy, operation_options options, const operation_deadline& deadline) {
    auto database = detail::db_cache_query(backend, std::move(step.statement_.sql_), std::move(step.statement_.params_), policy, detail::db_pool_driver(backend.pool_));
    return backend.cache_->wrap(step.cache_duration_, std::move(*step.cache_key_), std::move(step.cache_tags_), std::move(database), std::move(options), deadline, std::move(step.precomputed_read_tags_));
}

}  // namespace

bool is_retryable_db_error(const db_error& error) noexcept {
    return error.kind() == db_error_kind::serialization_failure || error.kind() == db_error_kind::deadlock_detected;
}

db_executor::db_executor(detail::db_pool_ref_type client, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, db_statement_policy statement_policy) noexcept :
    cache_(cache),
    client_(client),
    io_metrics_(io_metrics),
    statement_policy_(statement_policy),
    registration_(capability_scope, *this) {}

db_executor::db_executor(const db_executor& other) noexcept :
    db_command_set<db_executor>(other),
    cache_(other.cache_),
    client_(other.client_),
    io_metrics_(other.io_metrics_),
    options_(other.options_),
    statement_policy_(other.statement_policy_),
    request_stop_(other.request_stop_),
    registration_(other.registration_, *this) {}

db_cached_executor db_executor::with_cache(db_cache_options options) const {
    registration_.require_active();
    if (!cache_) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database query cache is not configured");
    }
    return db_cached_executor(*this, options);
}

db_cached_executor::db_cached_executor(const db_executor& executor, db_cache_options options) :
    executor_(executor),
    policy_(std::make_shared<const detail::db_cache_policy>(options)) {}

db_cached_executor::db_cached_executor(db_executor executor, std::shared_ptr<const detail::db_cache_policy> policy) noexcept :
    executor_(std::move(executor)),
    policy_(std::move(policy)) {}

db_cached_executor db_cached_executor::with_options(operation_options options) const {
    return db_cached_executor(executor_.with_options(std::move(options)), policy_);
}

db_cached_executor db_cached_executor::with_statement_policy(db_statement_policy policy) const {
    return db_cached_executor(executor_.with_statement_policy(policy), policy_);
}

task<db_rows> db_cached_executor::query(const db_query& query) const {
    return db_command_set<db_executor>::query_compiled(executor_, query, policy_.get()).attach();
}

task<std::pair<db_rows, std::uint64_t>> db_cached_executor::query_and_count(const db_query& query, const db_query& count) const {
    return db_command_set<db_executor>::query_and_count_compiled(executor_, query, count, policy_.get()).attach();
}

db_query_result_cache db_executor::query_result_cache() const {
    registration_.require_active();
    if (!cache_) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database query cache is not configured");
    }
    return db_query_result_cache(*cache_, registration_.scope(), io_metrics_, options_, request_stop_);
}

db_executor db_executor::with_options(operation_options options) const {
    registration_.require_active();
    db_executor copy(*this);
    copy.options_ = override_operation_options(options_, std::move(options));
    return copy;
}

db_executor db_executor::with_statement_policy(db_statement_policy policy) const {
    registration_.require_active();
    db_executor copy(*this);
    copy.statement_policy_ = policy;
    return copy;
}

db_pipeline db_executor::pipeline() const {
    registration_.require_active();
    return db_pipeline(
        client_,
        registration_.scope(),
        io_metrics_,
        cache_,
        options_,
        request_stop_,
        query_driver(),
        statement_policy_);
}

const worker_ref& db_executor::worker() const& {
    registration_.require_active();
    return detail::visit_db_pool(client_, [](const auto& client) -> const worker_ref& {
        return client.worker();
    });
}

void db_executor::expire_capability() noexcept {
    cache_ = nullptr;
    client_ = detail::db_pool_ref_type{};
    io_metrics_ = nullptr;
    options_ = {};
    request_stop_ = {};
}

db_driver db_executor::query_driver() const {
    registration_.require_active();
    return detail::db_pool_driver(client_);
}

detail::db_query_backend db_executor::query_backend() const {
    return detail::db_query_backend{client_, io_metrics_, cache_};
}

task<db_rows> db_executor::query_task(const db_query& query, db_statement_policy policy, const detail::db_cache_policy* cache, detail::db_cache_shape shape) const {
    const auto backend = query_backend();
    auto plan = detail::db_query_plan::prepare(query, nullptr, backend, cache, shape);
    if (plan.first_.cache_key_.has_value()) {
        return start_linked_operation(options_, request_stop_, [plan = std::move(plan), backend, policy](const operation_options& options) mutable {
            return detail::execute_db_query_plan<false>(std::move(plan), backend, options, nullptr, policy);
        });
    }
    return start_observed_statement<false>(options_, request_stop_, backend, std::move(plan.first_.statement_), policy);
}

task<std::pair<db_rows, std::uint64_t>> db_executor::query_and_count_task(const db_query& query, const db_query& count, db_statement_policy policy, const detail::db_cache_policy* cache) const {
    const auto backend = query_backend();
    auto plan = detail::db_query_plan::prepare(query, &count, backend, cache);
    return start_linked_operation(options_, request_stop_, [plan = std::move(plan), backend, policy](const operation_options& options) mutable {
        return detail::execute_db_query_plan<true>(std::move(plan), backend, options, nullptr, policy);
    });
}

task<db_rows> db_executor::start_query(detail::prepared_db_statement statement, db_statement_policy policy) const {
    return start_observed_statement<false>(options_, request_stop_, query_backend(), std::move(statement), policy);
}

task<db_exec_result> db_executor::start_execute(detail::prepared_db_statement statement, db_statement_policy policy) const {
    return start_observed_statement<true>(options_, request_stop_, query_backend(), std::move(statement), policy);
}

task<db_stream_result> db_executor::query_stream(std::string_view sql, std::span<const db_value> params) const {
    registration_.require_active();
    auto statement = detail::prepare_db_statement(sql, params);
    return start_stream(std::move(statement.sql_), std::move(statement.params_));
}

task<db_stream_result> db_executor::query_stream_owned(std::string_view sql, std::span<db_value> params) const {
    registration_.require_active();
    auto statement = detail::prepare_db_statement(sql, params);
    return start_stream(std::move(statement.sql_), std::move(statement.params_));
}

task<db_stream_result> db_executor::start_stream(std::string&& sql, std::vector<db_value>&& params) const {
    auto& scope = registration_.scope();
    return scope.attach(query_stream_prepared(client_, cache_, std::move(sql), std::move(params), statement_policy_, scope, io_metrics_, options_, request_stop_));
}

task<db_stream_result> db_executor::query_stream_prepared(detail::db_pool_ref_type client, detail::db_query_cache_state* cache, std::string sql, std::vector<db_value> params, db_statement_policy policy, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    scoped_request_io_timer timer(io_metrics, "db");
    detail::db_write_set writes;
    if (cache != nullptr) {
        writes.collect(sql, detail::db_pool_driver(client));
    }
    // The stream outlives this call, so it owns the link its reads use.
    optional_operation_link request_link(options, request_stop);
    auto stream_options = request_link.options();
    std::exception_ptr failure;
    try {
        auto stream = co_await detail::visit_db_pool(client, [&](auto& pool) {
            return pool.stream(std::move(sql), std::move(params), std::move(stream_options), policy);
        });
        // A seal lets this operation finish but cannot register a new lease.
        // Unwind the stream before invalidating any writes from the statement.
        if (!capability_scope.active()) {
            throw db_error(backend_error_code::closing, detail::db_pool_driver(client), "database stream scope is closing");
        }
        stream.bind_capability_scope(capability_scope, io_metrics, std::move(request_link), std::move(request_stop));
        stream.attach_write_invalidation(cache, std::move(writes));
        co_return stream;
    } catch (...) {
        failure = std::current_exception();
    }
    co_await detail::settle_db_writes(cache, writes, io_metrics, std::move(failure), "invalidating cache after failed streaming database statement");
    std::terminate();  // unreachable: settle_db_writes rethrows non-null failure
}

namespace {

task<std::shared_ptr<detail::db_transaction_state>> begin_db_lease(detail::db_query_backend backend, capability_scope& scope, operation_options options, stop_token request_stop, std::optional<db_transaction_options> transaction) {
    scoped_request_io_timer timer(backend.io_metrics_, "db");
    optional_operation_link request_link(options, request_stop);
    auto state = co_await detail::visit_db_pool(backend.pool_, [&](auto& pool) {
        return pool.begin_lease(request_link.options(), std::move(transaction), backend.cache_);
    });
    state->request_link_ = std::move(request_link);
    state->io_metrics_ = backend.io_metrics_;
    state->registration_.bind(scope, *state);
    co_return state;
}

}  // namespace

task<void> db_executor::execute_in_connection(
    const db_executor& executor,
    function_ref<task<void>(db_connection&)> callback,
    operation_options connection_options) {
    const auto driver = executor.query_driver();
    auto options = override_operation_options(executor.options_, std::move(connection_options));
    options.timeout_ = operation_deadline(options.timeout_).timeout();

    // Destroy escaped cold operations before their lease, even on unwind.
    std::shared_ptr<detail::db_transaction_state> state;
    capability_scope scope(executor.worker());
    state = co_await begin_db_lease(executor.query_backend(), scope, std::move(options), executor.request_stop_, std::nullopt);
    const operation_deadline deadline(state->operation_.preparation_payload().options_.timeout_);
    const auto require_live = [&] {
        if (state->request_link_.options().stop_token_.stop_requested()) {
            throw db_error(backend_error_code::cancelled, driver, "database connection cancelled");
        }
        if (deadline.expired()) {
            throw db_error(backend_error_code::timeout, driver, "database connection timed out");
        }
    };
    std::exception_ptr failure;
    try {
        auto idle_stop = detail::visit_db_pool(executor.client_, [&](auto& pool) {
            return pool.watch_session_stop(*state);
        });
        require_live();
        db_connection connection(state, {}, executor.statement_policy_);
        co_await callback(connection);
        require_live();
    } catch (...) {
        failure = std::current_exception();
    }
    auto cleanup = state->finish_session(std::move(failure));
    scope.close();
    state.reset();
    co_await cleanup;
}

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace detail {
struct pg_executor_access final {
    [[nodiscard]] static task<void> notify(const db_executor& executor, std::string_view channel, std::string_view payload) {
        executor.registration_.require_active();
        if (executor.query_driver() != db_driver::postgresql) {
            throw std::invalid_argument("pg_notify requires PostgreSQL");
        }
        auto statement = detail::prepare_db_notify(channel, payload);
        return executor.registration_.attach(discard_rows_task(start_db_statement<false>(executor.options_, executor.request_stop_, executor.client_, std::move(statement.sql_), std::move(statement.params_), executor.statement_policy_, executor.io_metrics_)));
    }

    [[nodiscard]] static pg_listener_binding listener_binding(const db_executor& executor, operation_options options) {
        executor.registration_.require_active();
        if (executor.query_driver() != db_driver::postgresql) {
            throw std::invalid_argument("pg_listen requires PostgreSQL");
        }
        auto effective = override_operation_options(executor.options_, std::move(options));
        if (!effective.stop_token_.stoppable() && !executor.request_stop_.stoppable() && !effective.timeout_.has_value()) {
            throw std::invalid_argument("pg_listen requires a stop_token or finite operation timeout");
        }
        const auto* pg_pool = std::get<postgresql_pool*>(executor.client_);
        return pg_listener_binding{
            .worker_ = executor.worker(),
            .config_ = pg_pool->config(),
            .scope_ = &executor.registration_.scope(),
            .options_ = std::move(effective),
            .request_stop_ = executor.request_stop_,
        };
    }
};

pg_listener_binding make_pg_listener_binding(const db_executor& executor, operation_options options) {
    return pg_executor_access::listener_binding(executor, std::move(options));
}
}  // namespace detail

task<void> pg_notify(const db_executor& executor, std::string_view channel, std::string_view payload) {
    return detail::pg_executor_access::notify(executor, channel, payload);
}
#endif

void db_executor::validate_transaction_options(const db_transaction_options& tx_options) {
    if (tx_options.retry_base_delay_.value() <= timeout_duration::duration_type::zero() ||
        tx_options.retry_max_delay_.value() < tx_options.retry_base_delay_.value()) {
        throw std::invalid_argument("database transaction retry backoff delays must be positive and non-decreasing");
    }
}

task<void> db_executor::execute_in_transaction(
    const db_executor& executor,
    function_ref<task<void>(db_transaction&)> callback,
    db_transaction_options tx_options) {
    const auto driver = executor.query_driver();
    const auto base_ticks = static_cast<std::uint64_t>(tx_options.retry_base_delay_.value().count());
    const auto max_ticks = static_cast<std::uint64_t>(tx_options.retry_max_delay_.value().count());
    std::optional<operation_deadline> overall_deadline;
    if (executor.options_.timeout_) {
        overall_deadline.emplace(executor.options_.timeout_->deadline_from(std::chrono::steady_clock::now()));
    }

    for (std::uint32_t attempt = 0;; ++attempt) {
        if (executor.options_.stop_token_.stop_requested() || executor.request_stop_.stop_requested()) {
            throw db_error(backend_error_code::cancelled, driver, "database transaction cancelled");
        }
        if (overall_deadline && overall_deadline->expired()) {
            throw db_error(backend_error_code::timeout, driver, "database transaction timed out");
        }

        auto options = executor.options_;
        if (overall_deadline) {
            options.timeout_ = overall_deadline->timeout();
        }
        std::exception_ptr failure;
        bool retryable_failure = false;
        {
            // Each attempt retires its cold operations before the scope resets
            // the lease, including on unwind and before any retry backoff.
            std::shared_ptr<detail::db_transaction_state> state;
            capability_scope scope(executor.worker());
            state = co_await begin_db_lease(executor.query_backend(), scope, std::move(options), executor.request_stop_, tx_options);
            state->retry_allowed_ = attempt < tx_options.max_retries_;
            try {
                db_transaction tx(state, {}, executor.statement_policy_);
                co_await callback(tx);
                if (state->operation_.active()) {
                    co_await state->start_finish<true>({});
                }
                co_return;
            } catch (const db_error& error) {
                retryable_failure = state->retry_allowed_ && is_retryable_db_error(error);
                failure = std::current_exception();
            } catch (...) {
                failure = std::current_exception();
            }

            if (state->operation_.active()) {
                try {
                    co_await state->start_finish<false>({});
                } catch (const std::bad_alloc&) {
                    throw;
                } catch (...) {
                    // Preserve the original failure; scope teardown retires the lease.
                }
            }
        }

        if (!retryable_failure) {
            std::rethrow_exception(failure);
        }

        // No slot is held during backoff. A caller token may have replaced
        // the client's default, so pool shutdown must also interrupt this wait.
        const auto shutdown = detail::visit_db_pool(executor.client_, [](const auto& pool) {
            return pool.shutdown_stop_token();
        });
        if (shutdown.stop_requested() || executor.options_.stop_token_.stop_requested() || executor.request_stop_.stop_requested()) {
            throw db_error(backend_error_code::cancelled, driver, "database transaction retry cancelled");
        }
        std::uint64_t cap_ticks = max_ticks;
        if (attempt < 62U) {
            const std::uint64_t factor = std::uint64_t{1} << attempt;
            if (base_ticks <= max_ticks / factor) {
                cap_ticks = (std::min)(max_ticks, base_ticks * factor);
            }
        }
        if (cap_ticks > 0) {
            auto seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
                (static_cast<std::uint64_t>(attempt) * 0x9e3779b97f4a7c15ULL) ^
                reinterpret_cast<std::uintptr_t>(&executor);
            seed += 0x9e3779b97f4a7c15ULL;
            seed = (seed ^ (seed >> 30)) * 0xbf58476d1ce4e5b9ULL;
            seed = (seed ^ (seed >> 27)) * 0x94d049bb133111ebULL;
            seed ^= (seed >> 31);
            const auto jitter = timeout_duration::duration_type(static_cast<timeout_duration::duration_type::rep>(seed % (cap_ticks + 1ULL)));
            if (jitter > timeout_duration::duration_type::zero()) {
                if (overall_deadline) {
                    const auto remaining = overall_deadline->remaining();
                    if (!remaining || *remaining <= jitter) {
                        throw db_error(backend_error_code::timeout, driver, "database transaction timed out");
                    }
                }
                const linked_operation_options linked(executor.options_, executor.request_stop_, shutdown);
                const auto sleep_res = co_await sleep_for(executor.worker(), jitter, linked.options().stop_token_);
                if (sleep_res != sleep_status::elapsed) {
                    throw db_error(backend_error_code::cancelled, driver, "database transaction retry cancelled");
                }
            }
        }
    }
}

namespace detail {

namespace {

[[noreturn]] void throw_db_plan_timeout(db_driver driver) {
    throw db_error(backend_error_code::timeout, driver, "database query timed out");
}

}  // namespace

task<db_rows> query_db_backend(const db_query_backend& backend, prepared_db_statement statement, operation_options& options, db_transaction_statement* transaction, std::optional<db_statement_policy> policy) {
    return visit_db_pool(backend.pool_, [&](auto& pool) {
        if (transaction != nullptr) {
            return pool.query_on_transaction_slot(*transaction, std::move(statement), options, policy);
        }
        return pool.query(std::move(statement.sql_), std::move(statement.params_), std::move(options), policy, backend.io_metrics_);
    });
}

template <bool with_count>
task<db_query_result<with_count>> execute_db_query_plan(db_query_plan plan, db_query_backend backend, operation_options options, db_transaction_statement* transaction, std::optional<db_statement_policy> policy) {
    const auto driver = db_pool_driver(backend.pool_);
    const operation_deadline deadline_value(options.timeout_);
    std::array<std::optional<db_rows>, with_count ? 2 : 1> results;
    for (std::size_t index = 0; index < results.size(); ++index) {
        auto& step = index == 0 ? plan.first_ : plan.second_.value();
        if (deadline_value.expired()) {
            throw_db_plan_timeout(driver);
        }
        auto step_options = db_remaining_options(options, deadline_value);
        if (step.cache_key_.has_value()) {
            results[index].emplace(co_await start_cached_query(step, backend, policy, std::move(step_options), deadline_value));
        } else if (backend.cache_ != nullptr && transaction == nullptr) {
            results[index].emplace(co_await start_observed_statement<false>(step_options, {}, backend, std::move(step.statement_), policy));
        } else {
            scoped_request_io_timer timer(transaction != nullptr ? backend.io_metrics_ : nullptr, "db");
            results[index].emplace(co_await query_db_backend(backend, std::move(step.statement_), step_options, transaction, policy));
        }
        if (deadline_value.expired()) {
            throw_db_plan_timeout(driver);
        }
    }
    if constexpr (with_count) {
        const auto count_value = db_count_value(*results[1]);
        co_return std::pair{std::move(*results[0]), count_value};
    } else {
        co_return std::move(*results[0]);
    }
}

template task<db_query_result<false>> execute_db_query_plan<false>(db_query_plan plan, db_query_backend backend, operation_options options, db_transaction_statement* transaction, std::optional<db_statement_policy> policy);
template task<db_query_result<true>> execute_db_query_plan<true>(db_query_plan plan, db_query_backend backend, operation_options options, db_transaction_statement* transaction, std::optional<db_statement_policy> policy);

}  // namespace detail

}  // namespace ruvia
