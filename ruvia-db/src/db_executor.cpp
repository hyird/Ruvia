// The per-request database handle: it borrows a registry entry for the
// operation's lifetime and hands each call to the pool.

#include "ruvia/db_executor.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "db_compiled_plan.h"
#include "db_pipeline.h"
#include "db_pool.h"
#include "db_query_cache.h"
#include "db_query_plan.h"
#include "db_query_storage.h"
#include "db_registry.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/failure_report.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"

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
    if (commit != detail::db_statement_commit::none) {
        try {
            co_await backend.cache_->invalidate_committed_writes(writes, backend.io_metrics_);
        } catch (...) {
            if (!failure) {
                throw;
            }
            report_unhandled_failure("invalidating cache after failed database statement", std::current_exception());
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    co_return std::move(*result);
}

template <bool exec_statement>
auto start_precomputed_statement(const operation_options& options, const stop_token& request_stop, detail::db_query_backend backend, std::string sql, std::vector<db_value> params, std::optional<db_statement_policy> policy, detail::db_write_set writes) {
    if (backend.cache_ == nullptr || writes.empty()) {
        return start_db_statement<exec_statement>(options, request_stop, backend.pool_, std::move(sql), std::move(params), policy, backend.io_metrics_);
    }
    return complete_write<exec_statement>(options, request_stop, backend, std::move(sql), std::move(params), policy, std::move(writes));
}

template <bool exec_statement>
auto start_observed_statement(const operation_options& options, const stop_token& request_stop, detail::db_query_backend backend, std::string sql, std::vector<db_value> params, std::optional<db_statement_policy> policy) {
    detail::db_write_set writes;
    if (backend.cache_) {
        writes.collect(sql);
    }
    return start_precomputed_statement<exec_statement>(options, request_stop, backend, std::move(sql), std::move(params), policy, std::move(writes));
}

// Calls `fn` with the runner's target; a borrowed transaction is dereferenced.
template <typename variant_type, typename fn_type>
decltype(auto) visit_runner_target(const variant_type& target, fn_type&& fn) {
    return std::visit(
        [&](const auto& value) -> decltype(auto) {
        if constexpr (std::is_pointer_v<std::remove_cvref_t<decltype(value)>>) {
            return fn(*value);
        } else {
            return fn(value);
        }
    },
        target);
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

db_pipeline db_executor::pipeline(operation_options options) const {
    registration_.require_active();
    return db_pipeline(
        client_,
        registration_.scope(),
        io_metrics_,
        cache_,
        override_operation_options(options_, std::move(options)),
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

task<db_rows> db_executor::query_task(const db_query& query, std::optional<db_statement_policy> policy) const {
    registration_.require_active();
    const auto effective_policy = policy.value_or(statement_policy_);
    const auto backend = query_backend();
    auto plan = detail::db_query_plan::prepare(query, nullptr, backend);
    if (backend.cache_ != nullptr && plan.first_.cache_key_.has_value()) {
        return start_linked_operation(options_, request_stop_, [step = std::move(plan.first_), backend, effective_policy](const operation_options& options) mutable {
            const operation_deadline deadline_value(options.timeout_);
            auto step_options = detail::db_remaining_options(options, deadline_value);
            auto precomputed_reads = step.has_precomputed_plan_tags_
                ? std::optional<std::vector<std::string>>(std::move(step.precomputed_read_tags_))
                : std::nullopt;
            return backend.cache_->wrap(step.cache_duration_, std::move(*step.cache_key_), std::move(step.cache_tags_), detail::db_cache_query(backend, std::move(step.sql_), std::move(step.params_), effective_policy), std::move(step_options), deadline_value, std::move(precomputed_reads));
        });
    }
    if (plan.first_.has_precomputed_plan_tags_) {
        return start_precomputed_statement<false>(options_, request_stop_, backend, std::move(plan.first_.sql_), std::move(plan.first_.params_), effective_policy, std::move(plan.first_.precomputed_writes_));
    }
    return start_observed_statement<false>(options_, request_stop_, backend, std::move(plan.first_.sql_), std::move(plan.first_.params_), effective_policy);
}

task<std::pair<db_rows, std::uint64_t>> db_executor::query_and_count_task(const db_query& query, const db_query& count) const {
    registration_.require_active();
    const auto backend = query_backend();
    auto plan = detail::db_query_plan::prepare(query, &count, backend);
    return start_linked_operation(options_, request_stop_, [plan = std::move(plan), backend, policy = statement_policy_](const operation_options& options) mutable {
        return detail::execute_db_query_plan<true>(std::move(plan), backend, options, nullptr, policy);
    });
}

task<db_rows> db_executor::start_query(std::string sql, std::vector<db_value> params, db_statement_policy policy) const {
    return registration_.attach(start_observed_statement<false>(options_, request_stop_, query_backend(), std::move(sql), std::move(params), policy));
}

task<db_exec_result> db_executor::start_execute(std::string sql, std::vector<db_value> params, db_statement_policy policy) const {
    return registration_.attach(start_observed_statement<true>(options_, request_stop_, query_backend(), std::move(sql), std::move(params), policy));
}

task<db_stream_result> db_executor::query_stream(std::string_view sql, std::span<const db_value> params) const {
    return query_stream(sql, statement_policy_, params);
}

task<db_stream_result> db_executor::query_stream(std::string_view sql, db_statement_policy policy, std::span<const db_value> params) const {
    registration_.require_active();
    auto statement = detail::prepare_db_statement(sql, params);
    auto& scope = registration_.scope();
    return registration_.attach(query_stream_prepared(client_, std::move(statement.sql_), std::move(statement.params_), policy, scope, io_metrics_, options_, request_stop_));
}

task<db_stream_result> db_executor::query_stream_owned(std::string_view sql, db_statement_policy policy, std::span<db_value> params) const {
    registration_.require_active();
    auto statement = detail::prepare_db_statement(sql, params);
    auto& scope = registration_.scope();
    return registration_.attach(query_stream_prepared(client_, std::move(statement.sql_), std::move(statement.params_), policy, scope, io_metrics_, options_, request_stop_));
}

task<db_stream_result> db_executor::query_stream_prepared(detail::db_pool_ref_type client, std::string sql, std::vector<db_value> params, db_statement_policy policy, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    scoped_request_io_timer timer(io_metrics, "db");
    // The stream outlives this call, so it owns the link its reads use.
    auto request_link = make_operation_link(options, request_stop);
    auto stream_options = request_link ? request_link->options() : bound_operation_options(options, request_stop);
    auto result_value = co_await detail::visit_db_pool(client, [&](auto& pool) {
        return pool.stream(std::move(sql), std::move(params), std::move(stream_options), policy);
    });
    result_value.bind_capability_scope(capability_scope, io_metrics, std::move(request_link), std::move(request_stop));
    co_return result_value;
}

task<db_transaction> db_executor::begin_transaction(db_transaction_options options) const {
    registration_.require_active();
    auto& scope = registration_.scope();
    return begin_transaction_prepared(query_backend(), scope, options_, request_stop_, std::move(options), statement_policy_);
}

task<db_transaction> db_executor::begin_transaction_prepared(detail::db_query_backend backend, ::ruvia::capability_scope& capability_scope, operation_options operation_options_value, stop_token request_stop, db_transaction_options transaction_options, db_statement_policy statement_policy) {
    scoped_request_io_timer timer(backend.io_metrics_, "db");
    // The transaction outlives this call, so it owns the link its statements use.
    auto request_link = make_operation_link(operation_options_value, request_stop);
    auto transaction_operation_options = request_link ? request_link->options() : bound_operation_options(operation_options_value, request_stop);
    auto transaction = co_await detail::visit_db_pool(backend.pool_, [&](auto& pool) {
        return pool.begin_transaction(std::move(transaction_operation_options), std::move(transaction_options), backend.cache_, statement_policy);
    });
    transaction.bind_capability_scope(capability_scope, backend.io_metrics_, std::move(request_link), std::move(request_stop));
    co_return transaction;
}

#ifdef RUVIA_ENABLE_POSTGRESQL
pg_executor::pg_executor(db_executor executor) :
    executor_(std::move(executor)) {
    if (executor_.query_driver() != db_driver::postgresql) {
        throw std::invalid_argument("pg_executor requires PostgreSQL");
    }
}

task<void> pg_executor::notify(std::string_view channel, std::string_view payload, operation_options options) const {
    executor_.registration_.require_active();
    if (executor_.query_driver() != db_driver::postgresql) {
        throw std::invalid_argument("database notify requires PostgreSQL");
    }
    auto statement = detail::prepare_db_notify(channel, payload);
    auto effective = override_operation_options(executor_.options_, std::move(options));
    return executor_.registration_.attach(discard_rows_task(start_db_statement<false>(effective, executor_.request_stop_, executor_.client_, std::move(statement.sql_), std::move(statement.params_), executor_.statement_policy_, executor_.io_metrics_)));
}
#endif

db_executor db_executor::bind_caller_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) && {
    registration_.require_active();
    db_executor bound(client_, scope, io_metrics, cache_, statement_policy_);
    bound.request_stop_ = stop_token_value;
    bound.options_ = std::move(options_);
    return bound;
}

db_executor detail::db_executor_access::make_scoped(
    db_pool_ref_type client,
    ::ruvia::capability_scope& capability_scope,
    request_io_metrics* io_metrics,
    db_query_cache_state* cache,
    db_statement_policy statement_policy,
    const stop_token& request_stop) noexcept {
    db_executor scoped(client, capability_scope, io_metrics, cache, statement_policy);
    scoped.request_stop_ = request_stop;
    return scoped;
}

// Explicit batch pipeline handle.

db_pipeline::db_pipeline(detail::db_pool_ref_type client, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, operation_options options, stop_token request_stop, db_driver driver, db_statement_policy statement_policy) noexcept :
    target_(client),
    cache_(cache),
    io_metrics_(io_metrics),
    options_(std::move(options)),
    request_stop_(std::move(request_stop)),
    driver_(driver),
    statement_policy_(statement_policy),
    registration_(scope, *this) {}

db_pipeline::db_pipeline(db_transaction& transaction, operation_options options, db_statement_policy statement_policy) noexcept :
    target_(std::weak_ptr(transaction.state_)),
    options_(std::move(options)),
    driver_(transaction.query_driver()),
    statement_policy_(statement_policy),
    registration_(transaction.registration_.scope(), *this) {}

db_pipeline::db_pipeline(db_pipeline&& other) noexcept :
    commands_(std::move(other.commands_)),
    target_(std::move(other.target_)),
    cache_(other.cache_),
    io_metrics_(other.io_metrics_),
    options_(std::move(other.options_)),
    request_stop_(std::move(other.request_stop_)),
    driver_(other.driver_),
    statement_policy_(other.statement_policy_),
    registration_(std::move(other.registration_), *this) {
    other.cache_ = nullptr;
    other.io_metrics_ = nullptr;
}

db_pipeline::~db_pipeline() = default;

void db_pipeline::expire_capability() noexcept {
    target_ = detail::db_pool_ref_type{};
    cache_ = nullptr;
    io_metrics_ = nullptr;
    options_ = {};
    request_stop_ = {};
}

db_pipeline& db_pipeline::add_command(std::string_view sql, std::span<const db_value> params, bool returns_rows, db_statement_policy policy) {
    registration_.require_active();
    auto prepared = detail::prepare_db_statement(sql, params);
    commands_.push_back(detail::db_pipeline_command{std::move(prepared.sql_), std::move(prepared.params_), returns_rows, policy});
    return *this;
}

db_pipeline& db_pipeline::add_command_owned(std::string_view sql, std::span<db_value> params, bool returns_rows, db_statement_policy policy) {
    registration_.require_active();
    auto prepared = detail::prepare_db_statement(sql, params);
    commands_.push_back(detail::db_pipeline_command{std::move(prepared.sql_), std::move(prepared.params_), returns_rows, policy});
    return *this;
}

db_pipeline& db_pipeline::query(const db_query& q, std::optional<db_statement_policy> policy) & RUVIA_LIFETIMEBOUND {
    registration_.require_active();
    if (q.cache_enabled().value_or(false)) {
        throw std::logic_error(std::holds_alternative<std::weak_ptr<db_transaction::state_type>>(target_) ? "database query cache cannot be used inside a transaction" : "database query cache cannot be used in a pipeline");
    }
    auto compiled = detail::compile_db_query_plan(q, driver_);
    if (!compiled.statement_.returns_rows()) {
        throw std::invalid_argument("pipeline query requires a statement that returns rows");
    }
    const bool precomputed = !compiled.has_opaque_sql_;
    const bool wildcard = precomputed && (compiled.effect_ == detail::db_statement_effect::ddl || compiled.effect_ == detail::db_statement_effect::transaction_control);
    commands_.push_back(detail::db_pipeline_command{
        .sql_ = std::move(compiled.statement_).take_sql(),
        .params_ = std::move(compiled.statement_).take_params(),
        .returns_rows_ = true,
        .policy_ = policy.value_or(statement_policy_),
        .precomputed_write_tags_ = precomputed ? std::move(compiled.write_tables_) : std::vector<std::string>{},
        .has_precomputed_write_effects_ = precomputed,
        .precomputed_wildcard_write_ = wildcard,
    });
    return *this;
}

db_pipeline& db_pipeline::execute(const db_query& q, std::optional<db_statement_policy> policy) & RUVIA_LIFETIMEBOUND {
    registration_.require_active();
    auto compiled = detail::compile_db_query_plan(q, driver_);
    if (compiled.statement_.returns_rows()) {
        throw std::invalid_argument("pipeline execute requires a statement without returned rows");
    }
    const bool precomputed = !compiled.has_opaque_sql_;
    const bool wildcard = precomputed && (compiled.effect_ == detail::db_statement_effect::ddl || compiled.effect_ == detail::db_statement_effect::transaction_control);
    commands_.push_back(detail::db_pipeline_command{
        .sql_ = std::move(compiled.statement_).take_sql(),
        .params_ = std::move(compiled.statement_).take_params(),
        .returns_rows_ = false,
        .policy_ = policy.value_or(statement_policy_),
        .precomputed_write_tags_ = precomputed ? std::move(compiled.write_tables_) : std::vector<std::string>{},
        .has_precomputed_write_effects_ = precomputed,
        .precomputed_wildcard_write_ = wildcard,
    });
    return *this;
}

task<std::vector<db_pipeline_result>> db_pipeline::flush(operation_options options) & {
    registration_.require_active();
    auto cmds = std::move(commands_);
    commands_.clear();
    auto effective = override_operation_options(options_, std::move(options));
    if (const auto* transaction = std::get_if<std::weak_ptr<db_transaction::state_type>>(&target_)) {
        return registration_.attach(db_transaction::pipeline_task(*transaction, std::move(cmds), std::move(effective)));
    }
    return registration_.attach(flush_pooled_task(std::get<detail::db_pool_ref_type>(target_), cache_, io_metrics_, std::move(effective), request_stop_, std::move(cmds)));
}

task<std::vector<db_pipeline_result>> db_pipeline::flush(operation_options options) && {
    return flush(std::move(options));
}

void detail::db_write_set::collect(std::string_view sql) {
    if (ascii_iequals_token(leading_sql_keyword(sql), "SELECT") && sql.find(';') == sql.npos && sql.find("/*!") == sql.npos && sql.find("/*M!") == sql.npos) {
        return;
    }
    bool wildcard = false;
    extract_sql_write_tags(sql, tables_, wildcard);
    wildcard_ |= wildcard;
}

void detail::db_write_set::merge_from(db_write_set&& other) {
    wildcard_ |= other.wildcard_;
    for (auto& tag : other.tables_) {
        if (std::ranges::find(tables_, tag) == tables_.end()) {
            tables_.push_back(std::move(tag));
        }
    }
    other.tables_.clear();
    other.wildcard_ = false;
}

task<std::vector<db_pipeline_result>> db_pipeline::flush_pooled_task(detail::db_pool_ref_type client, detail::db_query_cache_state* cache, request_io_metrics* io_metrics, operation_options options, stop_token request_stop, std::vector<detail::db_pipeline_command> commands) {
    scoped_request_io_timer timer(io_metrics, "db");
    if (commands.empty()) {
        co_return std::vector<db_pipeline_result>{};
    }
    detail::db_pipeline_batch batch{.commands_ = commands, .track_cache_writes_ = cache != nullptr};
    std::vector<db_pipeline_result> results;
    std::exception_ptr failure;
    try {
        results = co_await start_linked_operation(options, request_stop, [client, &batch, io_metrics](const operation_options& linked) {
            return detail::visit_db_pool(client, [&](auto& pool) {
                return pool.execute_pipeline(batch, linked, io_metrics);
            });
        });
    } catch (...) {
        failure = std::current_exception();
    }
    if (cache != nullptr) {
        try {
            detail::db_write_set writes;
            batch.collect_write_tags(writes);
            commands.clear();  // Release SQL and bound values before waiting on the cache.
            if (!writes.empty()) {
                co_await cache->invalidate_committed_writes(writes, io_metrics);
            }
        } catch (...) {
            if (!failure) {
                throw;
            }
            report_unhandled_failure("invalidating cache after failed database pipeline", std::current_exception());
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    co_return results;
}

// The command surface shared by db_executor and db_transaction.

template <typename surface_type>
task<db_rows> db_command_set<surface_type>::query_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params, db_statement_policy policy) {
    receiver.registration_.require_active();
    auto statement = detail::prepare_db_statement(sql, params);
    return receiver.start_query(std::move(statement.sql_), std::move(statement.params_), policy);
}

template <typename surface_type>
task<db_rows> db_command_set<surface_type>::query_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params, db_statement_policy policy) {
    receiver.registration_.require_active();
    auto statement = detail::prepare_db_statement(sql, params);
    return receiver.start_query(std::move(statement.sql_), std::move(statement.params_), policy);
}

template <typename surface_type>
task<db_exec_result> db_command_set<surface_type>::execute_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params, db_statement_policy policy) {
    receiver.registration_.require_active();
    auto statement = detail::prepare_db_statement(sql, params);
    return receiver.start_execute(std::move(statement.sql_), std::move(statement.params_), policy);
}

template <typename surface_type>
task<db_exec_result> db_command_set<surface_type>::execute_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params, db_statement_policy policy) {
    receiver.registration_.require_active();
    auto statement = detail::prepare_db_statement(sql, params);
    return receiver.start_execute(std::move(statement.sql_), std::move(statement.params_), policy);
}

template <typename surface_type>
task<db_exec_result> db_command_set<surface_type>::execute_query(surface_reference receiver, const db_query& query, std::optional<db_statement_policy> policy) {
    auto compiled = detail::compile_db_query_plan(query, receiver.query_driver());
    if (compiled.statement_.returns_rows()) {
        throw std::invalid_argument("execute requires a statement without returned rows");
    }
    const auto effective_policy = policy.value_or(receiver.statement_policy_);
    if constexpr (std::is_same_v<surface_type, db_executor>) {
        if (!compiled.has_opaque_sql_) {
            detail::db_write_set writes;
            if (receiver.cache_ != nullptr) {
                writes.tables_ = std::move(compiled.write_tables_);
                writes.wildcard_ = compiled.effect_ == detail::db_statement_effect::ddl ||
                    compiled.effect_ == detail::db_statement_effect::transaction_control;
            }
            return receiver.registration_.attach(start_precomputed_statement<true>(
                receiver.options_,
                receiver.request_stop_,
                receiver.query_backend(),
                std::move(compiled.statement_).take_sql(),
                std::move(compiled.statement_).take_params(),
                effective_policy,
                std::move(writes)));
        }
    }
    return receiver.start_execute(std::move(compiled.statement_).take_sql(), std::move(compiled.statement_).take_params(), effective_policy);
}

template class db_command_set<db_executor>;
template class db_command_set<db_transaction>;
template class db_command_set<db_transaction_operations>;

db_statement_runner::db_statement_runner(const db_executor& executor) noexcept :
    target_(std::in_place_type<db_executor>, executor) {}

db_statement_runner::db_statement_runner(db_transaction& transaction) noexcept :
    target_(std::in_place_type<db_transaction*>, &transaction) {}

db_statement_runner::db_statement_runner(const db_transaction_operations& transaction) noexcept :
    target_(std::in_place_type<db_transaction_operations>, transaction) {}

db_driver db_statement_runner::query_driver() const {
    return visit_runner_target(target_, [](auto& target) {
        return target.query_driver();
    });
}

void db_statement_runner::require_active() const {
    (void)query_driver();
}

task<db_rows> db_statement_runner::query(const db_query& query) const {
    return visit_runner_target(target_, [&](auto& target) {
        return target.query(query);
    });
}

task<db_exec_result> db_statement_runner::execute(const db_query& query) const {
    return visit_runner_target(target_, [&](auto& target) {
        return target.execute(query);
    });
}

task<db_exec_result> db_statement_runner::execute_prepared(std::string sql) const {
    return visit_runner_target(target_, [&](auto& target) {
        target.registration_.require_active();
        return target.start_execute(std::move(sql), {}, target.statement_policy_);
    });
}

task<std::pair<db_rows, std::uint64_t>> db_statement_runner::query_and_count(const db_query& query, const db_query& count) const {
    return visit_runner_target(target_, [&](auto& target) {
        return target.query_and_count(query, count);
    });
}

void db_statement_runner::require_streamable() const {
    const auto* executor = std::get_if<db_executor>(&target_);
    if (executor == nullptr) {
        throw std::logic_error("query streaming requires a pooled database executor");
    }
    executor->registration_.require_active();
}

task<db_stream_result> db_statement_runner::query_stream_prepared(std::string sql, std::vector<db_value> params) const {
    require_streamable();
    const auto& executor = std::get<db_executor>(target_);
    auto& scope = executor.registration_.scope();
    return executor.registration_.attach(db_executor::query_stream_prepared(executor.client_, std::move(sql), std::move(params), executor.statement_policy_, scope, executor.io_metrics_, executor.options_, executor.request_stop_));
}

task<db_rows> db_statement_runner::start_query_task(const db_query& query) const {
    return visit_runner_target(target_, [&](auto& target) {
        return target.query_task(query);
    });
}

task<std::pair<db_rows, std::uint64_t>> db_statement_runner::start_query_and_count_task(const db_query& query, const db_query& count) const {
    return visit_runner_target(target_, [&](auto& target) {
        return target.query_and_count_task(query, count);
    });
}

::ruvia::capability_scope& db_statement_runner::capability_scope() const {
    return visit_runner_target(target_, [](auto& target) -> ::ruvia::capability_scope& {
        return target.registration_.scope();
    });
}

namespace detail {

void validate_db_sql_text(std::string_view sql) {
    if (std::ranges::all_of(sql, is_sql_whitespace)) {
        throw std::invalid_argument("SQL must not be empty");
    }
    if (sql.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("SQL must not contain NUL bytes");
    }
}

prepared_db_statement prepare_db_statement(std::string_view sql, std::span<const db_value> params) {
    validate_db_sql_text(sql);
    return prepared_db_statement{std::string(sql), clone_db_values(params)};
}

prepared_db_statement prepare_db_statement(std::string_view sql, std::span<db_value> params) {
    validate_db_sql_text(sql);
    std::vector<db_value> owned;
    owned.reserve(params.size());
    for (auto& value : params) {
        owned.push_back(db_value_access::own(std::move(value)));
    }
    return prepared_db_statement{std::string(sql), std::move(owned)};
}

prepared_db_statement prepare_db_notify(std::string_view channel, std::string_view payload) {
    if (channel.empty()) {
        throw std::invalid_argument("database notify channel must not be empty");
    }
    const std::array<db_value, 2> params{db_value(channel), db_value(payload)};
    return prepared_db_statement{"SELECT \"pg_notify\"($1::text, $2::text)", clone_db_values(params)};
}

namespace {

[[noreturn]] void throw_db_plan_timeout(db_driver driver) {
    throw db_error(backend_error_code::timeout, driver, "database query timed out");
}

}  // namespace

db_query_plan db_query_plan::prepare(const db_query& query, const db_query* count, const db_query_backend& backend) {
    const auto driver = db_pool_driver(backend.pool_);
    const auto prepare_step = [&](const db_query& input) {
        auto compiled = compile_db_query_plan(input, driver);
        if (!compiled.statement_.returns_rows()) {
            throw std::invalid_argument(count ? "query and count require statements that return rows" : "query requires a statement that returns rows");
        }
        std::optional<std::string> key;
        if (backend.cache_ != nullptr) {
            key = backend.cache_->key(input, compiled.statement_, driver);
        }
        const bool precomputed = !compiled.has_opaque_sql_;
        auto tags = key ? input.cache_tags() : std::vector<std::string>{};
        std::vector<std::string> precomputed_reads;
        db_write_set precomputed_writes;
        if (precomputed && backend.cache_ != nullptr) {
            if (key.has_value()) {
                precomputed_reads = std::move(compiled.read_tables_);
            } else {
                precomputed_writes.tables_ = std::move(compiled.write_tables_);
                precomputed_writes.wildcard_ = compiled.effect_ == db_statement_effect::ddl ||
                    compiled.effect_ == db_statement_effect::transaction_control;
            }
        }
        return db_query_step{
            .sql_ = std::move(compiled.statement_).take_sql(),
            .params_ = std::move(compiled.statement_).take_params(),
            .cache_key_ = std::move(key),
            .cache_duration_ = input.cache_duration(),
            .cache_tags_ = std::move(tags),
            .precomputed_read_tags_ = std::move(precomputed_reads),
            .precomputed_writes_ = std::move(precomputed_writes),
            .has_precomputed_plan_tags_ = precomputed,
        };
    };
    db_query_plan plan{prepare_step(query), std::nullopt};
    if (count != nullptr) {
        plan.second_.emplace(prepare_step(*count));
    }
    return plan;
}

task<db_rows> query_db_backend(const db_query_backend& backend, std::string sql, std::vector<db_value> params, operation_options& options, db_transaction_statement* transaction, std::optional<db_statement_policy> policy) {
    return visit_db_pool(backend.pool_, [&](auto& pool) {
        if (transaction != nullptr) {
            return pool.query_on_transaction_slot(*transaction, std::move(sql), std::move(params), options, policy);
        }
        return pool.query(std::move(sql), std::move(params), std::move(options), policy, backend.io_metrics_);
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
        if (backend.cache_ != nullptr && step.cache_key_.has_value()) {
            auto precomputed_reads = step.has_precomputed_plan_tags_
                ? std::optional<std::vector<std::string>>(std::move(step.precomputed_read_tags_))
                : std::nullopt;
            results[index].emplace(co_await backend.cache_->wrap(step.cache_duration_, std::move(*step.cache_key_), std::move(step.cache_tags_), db_cache_query(backend, std::move(step.sql_), std::move(step.params_), policy), std::move(step_options), deadline_value, std::move(precomputed_reads)));
        } else if (backend.cache_ != nullptr && transaction == nullptr) {
            if (step.has_precomputed_plan_tags_) {
                results[index].emplace(co_await start_precomputed_statement<false>(step_options, {}, backend, std::move(step.sql_), std::move(step.params_), policy, std::move(step.precomputed_writes_)));
            } else {
                results[index].emplace(co_await start_observed_statement<false>(step_options, {}, backend, std::move(step.sql_), std::move(step.params_), policy));
            }
        } else {
            scoped_request_io_timer timer(transaction != nullptr ? backend.io_metrics_ : nullptr, "db");
            results[index].emplace(co_await query_db_backend(backend, std::move(step.sql_), std::move(step.params_), step_options, transaction, policy));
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
