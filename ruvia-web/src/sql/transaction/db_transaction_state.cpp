#include "sql/transaction/db_transaction_state.h"

#include <algorithm>
#include <array>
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

#include "ruvia/db_pipeline.h"
#include "ruvia/db_query.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/value_or_task.h"
#include "sql/cache/db_query_cache.h"
#include "sql/execution/db_pool.h"
#include "sql/query/db_sql_dialect.h"

namespace ruvia {

namespace {

class transaction_linked_options final {
public:
    transaction_linked_options(std::optional<operation_timeout> timeout, std::span<const stop_token> tokens) :
        group_(tokens),
        options_{.timeout_ = std::move(timeout), .stop_token_ = group_.token()} {}
    transaction_linked_options(const transaction_linked_options&) = delete;
    transaction_linked_options& operator=(const transaction_linked_options&) = delete;

    [[nodiscard]] const operation_options& options() const& noexcept RUVIA_LIFETIMEBOUND {
        return options_;
    }
    const operation_options& options() const&& = delete;

private:
    stop_group group_;
    operation_options options_;
};

template <typename savepoint_scope_type, typename guard_type>
[[nodiscard]] transaction_linked_options admit_transaction_operation(const savepoint_scope_type* savepoint_scope, guard_type& operation, operation_options overrides, bool recovering_savepoint = false) {
    const auto& base_options = operation.lease().options_;
    if (base_options.stop_token_.stop_requested() || overrides.stop_token_.stop_requested()) {
        const auto driver = detail::db_pool_driver(operation.lease().connection_.pool());
        operation.finish_active();
        throw db_error(backend_error_code::cancelled, driver, "database operation cancelled");
    }
    for (const auto* scope = savepoint_scope; scope != nullptr; scope = scope->parent_) {
        if (scope->stop_token_.stop_requested()) {
            const auto driver = detail::db_pool_driver(operation.lease().connection_.pool());
            operation.finish_active();
            throw db_error(backend_error_code::cancelled, driver, "database operation cancelled");
        }
    }
    const bool outer_lease_expired = operation_deadline(base_options.timeout_).expired();
    bool expired = (recovering_savepoint || operation.lease().session_mode_) && outer_lease_expired;
    if (!outer_lease_expired) {
        expired = overrides.timeout_.has_value() && operation_deadline(overrides.timeout_).expired();
        for (const auto* scope = savepoint_scope; !expired && scope != nullptr; scope = scope->parent_) {
            expired = scope->timeout_.has_value() && operation_deadline(scope->timeout_).expired();
        }
    }
    if (expired) {
        const auto driver = detail::db_pool_driver(operation.lease().connection_.pool());
        operation.finish_active();
        throw db_error(backend_error_code::timeout, driver, "database operation timed out");
    }
    operation_options merged{.timeout_ = base_options.timeout_};
    for (const auto* scope = savepoint_scope; scope != nullptr; scope = scope->parent_) {
        if (scope->timeout_.has_value()) {
            merged = override_operation_options(merged, operation_options{.timeout_ = scope->timeout_});
        }
    }
    if (overrides.timeout_.has_value()) {
        merged = override_operation_options(merged, operation_options{.timeout_ = overrides.timeout_});
    }
    try {
        std::array<stop_token, 8> inline_tokens{};
        std::size_t count = 0;
        std::vector<stop_token> heap_tokens;
        const auto push_token = [&](const stop_token& tok) {
            if (!tok.has_state()) {
                return;
            }
            if (heap_tokens.empty()) {
                if (count < inline_tokens.size()) {
                    inline_tokens[count++] = tok;
                    return;
                }
                heap_tokens.assign(inline_tokens.begin(), inline_tokens.end());
            }
            heap_tokens.push_back(tok);
        };
        // The lease already links request and executor cancellation. A local
        // command token must not mask either once the command is in flight.
        push_token(base_options.stop_token_);
        push_token(overrides.stop_token_);
        for (const auto* scope = savepoint_scope; scope != nullptr; scope = scope->parent_) {
            push_token(scope->stop_token_);
        }
        const auto span = heap_tokens.empty() ? std::span<const stop_token>(inline_tokens.data(), count) : std::span<const stop_token>(heap_tokens);
        return transaction_linked_options(std::move(merged.timeout_), span);
    } catch (...) {
        auto* cache = operation.lease().cache_;
        auto committed = std::move(operation.lease().committed_writes_);
        operation.finish_failed();
        if (cache != nullptr && !committed.empty()) {
            cache->schedule_invalidate_writes(std::move(committed));
        }
        throw;
    }
}

// MariaDB compares savepoint names as system identifiers, not with the
// connection collation. Since 11.5 the identifier collation preserves accents.
// Both utf8mb3 collations use UCS-2 sort weights; converting those weights
// back to UTF-8 lets their ASCII keys share the round-trip-free path below.
constexpr std::string_view maria_savepoint_key_sql =
    "SELECT CONVERT(CONVERT(COALESCE("
    "/*M!110500 WEIGHT_STRING(name COLLATE utf8mb3_general1400_as_ci), */ "
    "WEIGHT_STRING(name COLLATE utf8mb3_general_ci)) USING ucs2) USING utf8mb4) "
    "FROM (SELECT CONVERT(? USING utf8mb3) AS name) AS savepoint_name LIMIT 1";

void apply_savepoint_transition(std::vector<std::string>& savepoints, std::string name, auto sp_op, db_driver driver) {
    using op_type = decltype(sp_op);
    const bool maria = driver == db_driver::mariadb;
    if (!maria && sp_op == op_type::create) {
        savepoints.emplace_back(std::move(name));
        return;
    }
    for (std::size_t i = savepoints.size(); i > 0; --i) {
        const auto& saved = savepoints[i - 1];
        if (saved == name) {
            if (sp_op == op_type::create) {
                savepoints.erase(savepoints.begin() + static_cast<std::ptrdiff_t>(i - 1));
                break;
            }
            const auto erase_from = sp_op == op_type::rollback_to ? i : i - 1;
            savepoints.erase(savepoints.begin() + static_cast<std::ptrdiff_t>(erase_from), savepoints.end());
            return;
        }
    }
    if (sp_op == op_type::create) {
        savepoints.emplace_back(std::move(name));
    }
}

// Destroy the connection owner before starting any remote invalidation.
// Pending writes become durable only after a successful or ambiguous COMMIT.
value_or_task<void> retire_transaction(auto& operation, request_io_metrics* io_metrics, std::exception_ptr failure, const char* context = "invalidating cache after failed transaction statement", bool include_pending = false) {
    auto& lease = operation.lease();
    auto* cache = lease.cache_;
    auto committed = std::move(lease.committed_writes_);
    auto pending = include_pending ? std::move(lease.writes_) : detail::db_write_set{};
    if (failure) {
        operation.finish_failed();
    } else {
        operation.finish_closed();
    }
    if (!pending.empty()) {
        try {
            committed.merge_from(std::move(pending));
        } catch (...) {
            detail::fail_db_write_tracking(committed, failure, context);
        }
    }
    return detail::settle_db_writes(cache, committed, io_metrics, std::move(failure), context);
}

value_or_task<void> settle_transaction_statement(auto& operation, const detail::db_transaction_statement& transaction, detail::db_transaction_state& state, std::exception_ptr failure) {
    if (transaction.ended_transaction_) {
        operation.lease().savepoints_.clear();
    }
    if (state.savepoint_exit_failure_ || (failure && !transaction.retain_on_failure_)) {
        return retire_transaction(operation, state.io_metrics_, failure ? std::move(failure) : std::move(state.savepoint_exit_failure_));
    }
    operation.finish_active();
    if (failure) {
        std::rethrow_exception(failure);
    }
    return {};
}

detail::db_transaction_statement transaction_statement(detail::db_transaction_state& state, auto& lease, bool track = true) {
    const auto recovery = lease.session_mode_
        ? detail::db_transaction_recovery::session_keep_alive
        : (lease.savepoints_.empty() ? detail::db_transaction_recovery::retire_lease : detail::db_transaction_recovery::recover_at_savepoint);
    return {lease.connection_, recovery, lease.cache_ && track ? &lease.writes_ : nullptr, lease.committed_writes_, state.retry_allowed_ && track ? &state.retry_allowed_ : nullptr};
}

}  // namespace

void detail::db_transaction_state::reset() noexcept {
    if (auto active = operation_.release_active()) {
        // A foreign stop may still be queued when scope teardown disarms
        // the idle guard. Never recycle that connection via ROLLBACK.
        if (active->session_mode_ || active->options_.stop_token_.stop_requested()) {
            active->connection_.finish(db_connection_lease::outcome::discard);
            if (active->cache_ != nullptr && !active->committed_writes_.empty()) {
                active->cache_->schedule_invalidate_writes(std::move(active->committed_writes_));
            }
        } else {
            visit_db_pool(active->connection_.pool(), [&active](auto& pool) noexcept {
                pool.schedule_transaction_rollback(std::move(active->connection_), active->cache_, std::move(active->committed_writes_));
            });
        }
    }
    request_link_ = {};
    io_metrics_ = nullptr;
}

void detail::db_transaction_state::require_active() const {
    registration_.require_active();
    if (operation_.finished()) {
        throw std::logic_error("database transaction is not active");
    }
}

db_driver detail::db_transaction_state::query_driver() const {
    return db_pool_driver(operation_.preparation_payload().connection_.pool());
}

const worker_ref& detail::db_transaction_state::worker() const {
    return visit_db_pool(operation_.preparation_payload().connection_.pool(), [](const auto& client) -> const worker_ref& {
        return client.worker();
    });
}

template <bool with_count>
task<detail::db_query_result<with_count>> detail::db_transaction_state::prepare_query(const db_query& query, const db_query* count, db_statement_policy policy, operation_options options) {
    const db_query_backend backend{operation_.preparation_payload().connection_.pool(), io_metrics_};
    auto plan = db_query_plan::prepare(query, count, backend);
    return query_plan_prepared<with_count>(*this, std::move(plan), backend, operation_guard_type(operation_), std::move(options), policy);
}

task<db_rows> detail::db_transaction_state::query_task(const db_query& query, db_statement_policy policy, operation_options options) {
    return prepare_query<false>(query, nullptr, policy, std::move(options));
}

task<std::pair<db_rows, std::uint64_t>> detail::db_transaction_state::query_and_count_task(const db_query& query, const db_query& count, db_statement_policy policy, operation_options options) {
    return prepare_query<true>(query, &count, policy, std::move(options));
}

template <bool with_count>
task<detail::db_query_result<with_count>> detail::db_transaction_state::query_plan_prepared(db_transaction_state& state, detail::db_query_plan plan, detail::db_query_backend backend, operation_guard_type pending, operation_options options, db_statement_policy policy) {
    operation_guard_type operation(std::move(pending));
    operation.start();
    auto linked = admit_transaction_operation(state.active_savepoint_scope_, operation, std::move(options));
    auto transaction = transaction_statement(state, operation.lease());
    // A failed plan is terminal even if its deadline precedes the first command.
    transaction.retain_on_failure_ = false;
    std::optional<detail::db_query_result<with_count>> result;
    std::exception_ptr failure;
    try {
        result.emplace(co_await detail::execute_db_query_plan<with_count>(std::move(plan), backend, linked.options(), &transaction, policy));
    } catch (...) {
        failure = std::current_exception();
    }
    co_await settle_transaction_statement(operation, transaction, state, std::move(failure));
    co_return std::move(*result);
}

template <typename result_type, bool exec_statement>
task<result_type> detail::db_transaction_state::run_statement(detail::prepared_db_statement statement, db_statement_policy policy, operation_options options, savepoint_op sp_op, std::string savepoint_name, statement_context context) {
    return statement_task<result_type, exec_statement>(*this, std::move(statement), policy, operation_guard_type(operation_), std::move(options), sp_op, std::move(savepoint_name), context);
}

template <typename result_type, bool exec_statement>
task<result_type> detail::db_transaction_state::statement_task(db_transaction_state& state, detail::prepared_db_statement statement, db_statement_policy policy, operation_guard_type pending, operation_options options, savepoint_op sp_op, std::string savepoint_name, statement_context context) {
    auto* io_metrics = state.io_metrics_;
    scoped_request_io_timer timer(io_metrics, "db");
    operation_guard_type operation(std::move(pending));
    operation.start();
    const bool recovering_savepoint = context == statement_context::savepoint_recovery;
    const auto* savepoint_scope = recovering_savepoint ? nullptr : state.active_savepoint_scope_;
    auto linked = admit_transaction_operation(savepoint_scope, operation, std::move(options), recovering_savepoint);
    auto& lease_value = operation.lease();
    // A failed ROLLBACK TO or RELEASE during cleanup is terminal. Even an
    // idle server status cannot return this connection to the next borrower.
    auto transaction = recovering_savepoint
        ? detail::db_transaction_statement(lease_value.connection_, detail::db_transaction_recovery::discard_lease, nullptr, lease_value.committed_writes_)
        : transaction_statement(state, lease_value, sp_op == savepoint_op::none);
    std::optional<std::conditional_t<std::is_void_v<result_type>, bool, result_type>> result;
    std::exception_ptr failure;
    try {
        if constexpr (exec_statement) {
            auto driver = db_driver::unspecified;
            std::optional<operation_options> savepoint_budget;
            if (sp_op != savepoint_op::none) {
                driver = detail::db_pool_driver(lease_value.connection_.pool());
                if (driver == db_driver::mariadb && (sp_op == savepoint_op::create || !lease_value.savepoints_.empty())) {
                    if (std::ranges::any_of(savepoint_name, [](unsigned char ch) {
                        return ch >= 0x80;
                    })) {
                        const operation_deadline deadline(linked.options().timeout_);
                        std::vector<db_value> key_params;
                        key_params.emplace_back(std::string_view(savepoint_name));
                        savepoint_budget.emplace(detail::db_remaining_options(linked.options(), deadline));
                        const auto keys = co_await detail::visit_db_pool(lease_value.connection_.pool(), [&](auto& client) {
                            return client.query_on_transaction_slot(transaction, {std::string(maria_savepoint_key_sql), std::move(key_params)}, *savepoint_budget, db_statement_policy::unnamed_one_shot);
                        });
                        const auto key = detail::db_result_access::single_field(keys).raw_text();
                        if (!key) {
                            throw conversion_error(conversion_error::code_type::unexpected_null, "database savepoint sort key is NULL");
                        }
                        savepoint_name.assign(*key);
                        if (savepoint_budget->stop_token_.stop_requested()) {
                            throw db_error(backend_error_code::cancelled, driver, "database operation cancelled");
                        }
                        if (deadline.expired()) {
                            throw db_error(backend_error_code::timeout, driver, "database operation timed out");
                        }
                        savepoint_budget->timeout_ = deadline.timeout();
                    } else {
                        for (char& ch : savepoint_name) {
                            if (ch >= 'a' && ch <= 'z') {
                                ch = static_cast<char>(ch - 'a' + 'A');
                            }
                        }
                    }
                }
            }
            auto result_value = co_await detail::visit_db_pool(lease_value.connection_.pool(), [&](auto& client) {
                return client.execute_on_transaction_slot(transaction, std::move(statement), savepoint_budget ? *savepoint_budget : linked.options(), policy);
            });
            if (sp_op != savepoint_op::none) {
                apply_savepoint_transition(lease_value.savepoints_, std::move(savepoint_name), sp_op, driver);
            }
            if constexpr (!std::is_void_v<result_type>) {
                result.emplace(std::move(result_value));
            }
        } else {
            auto rows = co_await detail::visit_db_pool(lease_value.connection_.pool(), [&](auto& client) {
                return client.query_on_transaction_slot(transaction, std::move(statement), linked.options(), policy);
            });
            if constexpr (std::is_same_v<result_type, bool>) {
                result = detail::db_result_access::single_field(rows).template as<bool>();
                if (!result) {
                    throw conversion_error(conversion_error::code_type::unexpected_null, "database boolean scalar is NULL");
                }
            } else if constexpr (!std::is_void_v<result_type>) {
                result.emplace(std::move(rows));
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await settle_transaction_statement(operation, transaction, state, std::move(failure));
    if constexpr (!std::is_void_v<result_type>) {
        co_return std::move(*result);
    }
}

template <bool commit_lease>
task<void> detail::db_transaction_state::finish_task(db_transaction_state& state, operation_guard_type pending, operation_options options) {
    auto* io_metrics = state.io_metrics_;
    scoped_request_io_timer timer(io_metrics, "db");
    operation_guard_type operation(std::move(pending));
    operation.start();
    auto linked = admit_transaction_operation(state.active_savepoint_scope_, operation, std::move(options));
    auto& lease_value = operation.lease();
    std::exception_ptr failure;
    auto progress = db_statement_commit::none;
    try {
        co_await detail::visit_db_pool(lease_value.connection_.pool(), [&](auto& client) {
            return client.finish_transaction(lease_value.connection_, linked.options(), commit_lease ? &progress : nullptr);
        });
    } catch (...) {
        failure = std::current_exception();
    }
    // An expired idle lease fails before COMMIT reaches the driver. Only
    // invalidate pending writes if submission actually became possible.
    const bool include_pending = commit_lease && (!failure || (progress != db_statement_commit::none && is_ambiguous_db_commit_failure(failure)));
    if (include_pending) {
        state.retry_allowed_ = false;
    }
    // A confirmed COMMIT remains durable even if its enclosing savepoint
    // exited out of order while the acknowledgement was outstanding.
    if (!failure) {
        failure = std::move(state.savepoint_exit_failure_);
    }
    co_await retire_transaction(operation, io_metrics, std::move(failure), "invalidating cache after failed transaction finish", include_pending);
}

task<std::vector<db_pipeline_result>> db_pipeline::flush_transaction_task(std::weak_ptr<detail::db_transaction_state> transaction_state, std::vector<detail::db_pipeline_command> commands, operation_options options) {
    // A queued batch is not a lease. Resolve its original transaction only
    // when started, after any moves, commit/rollback, or owner destruction.
    const auto state = transaction_state.lock();
    if (!state) {
        throw std::logic_error("database transaction is not active");
    }
    detail::db_transaction_state::operation_guard_type operation(state->operation_);
    operation.start();
    auto linked = admit_transaction_operation(state->active_savepoint_scope_, operation, std::move(options));
    auto& lease_value = operation.lease();
    auto transaction = transaction_statement(*state, lease_value);
    detail::db_pipeline_batch batch{commands};
    std::vector<db_pipeline_result> results;
    std::exception_ptr failure;
    try {
        scoped_request_io_timer timer(commands.empty() ? nullptr : state->io_metrics_, "db");
        results = co_await detail::visit_db_pool(lease_value.connection_.pool(), [&](auto& client) {
            return client.execute_pipeline_on_transaction_slot(transaction, batch, linked.options());
        });
    } catch (...) {
        failure = std::current_exception();
    }
    auto cleanup = settle_transaction_statement(operation, transaction, *state, std::move(failure));
    commands.clear();
    co_await cleanup;
    co_return results;
}

task<db_rows> detail::db_transaction_state::start_query(detail::prepared_db_statement statement, db_statement_policy policy, operation_options options) {
    return run_statement<db_rows, false>(std::move(statement), policy, std::move(options));
}

task<db_exec_result> detail::db_transaction_state::start_execute(detail::prepared_db_statement statement, db_statement_policy policy, operation_options options) {
    return run_statement<db_exec_result, true>(std::move(statement), policy, std::move(options));
}

template <bool commit_lease>
task<void> detail::db_transaction_state::start_finish(operation_options options) {
    return finish_task<commit_lease>(*this, operation_guard_type(operation_), std::move(options));
}

void detail::db_transaction_state::fail_overlapping_savepoint(std::exception_ptr failure) noexcept {
    savepoint_exit_failure_ = std::move(failure);
    // COMMIT, ROLLBACK and error recovery can release the grant inside the
    // driver, before the outer operation gets to inspect the scope failure.
    const auto& connection = operation_.preparation_payload().connection_;
    visit_db_pool(connection.pool(), [&connection](auto& pool) noexcept {
        pool.slot(connection.slot()).discard_on_release_ = true;
    });
}

void detail::db_transaction_state::cancel_idle_session() noexcept {
    // A running command already has its own worker-bound cancellation guard.
    if (operation_.active()) {
        const auto& lease = operation_.preparation_payload();
        visit_db_pool(lease.connection_.pool(), [&lease](auto& pool) noexcept {
            pool.close_slot(lease.connection_.slot());
        });
    }
}

value_or_task<void> detail::db_transaction_state::finish_session(std::exception_ptr failure) {
    if (operation_.finished()) {
        // A terminal statement already released the slot and settled writes.
        if (failure) {
            std::rethrow_exception(failure);
        }
        return {};
    }
    operation_guard_type operation(operation_);
    operation.start();
    // Closing never commits pending writes. The driver already accounted for
    // every confirmed or ambiguous autocommit, including delivery failures.
    return retire_transaction(operation, io_metrics_, std::move(failure), "invalidating cache after database session");
}

task<void> detail::db_transaction_state::recover_savepoint(std::string_view name) {
    co_await run_identifier_command("ROLLBACK TO SAVEPOINT ", name, {}, savepoint_op::rollback_to, statement_context::savepoint_recovery);
    co_await run_identifier_command("RELEASE SAVEPOINT ", name, {}, savepoint_op::release, statement_context::savepoint_recovery);
}

value_or_task<void> detail::db_transaction_state::retire_after_savepoint_failure(operation_guard_type& operation, std::exception_ptr failure) {
    operation.start();
    return retire_transaction(operation, io_metrics_, std::move(failure));
}

task<void> detail::db_transaction_state::run_identifier_command(std::string_view prefix, std::string_view name, operation_options options, savepoint_op sp_op, statement_context context) {
    const auto& lease_value = operation_.preparation_payload();
    const auto& policy = detail::sql_dialect_policy(detail::db_pool_driver(lease_value.connection_.pool()));
    // Internal scoped commands use the owned name validated by in_savepoint().
    if (context == statement_context::direct) {
        detail::validate_db_identifier(name, policy);
    }
    std::string sql;
    sql.reserve(prefix.size() + name.size() + 2);
    sql.append(prefix);
    detail::append_db_quoted_identifier(sql, name, policy);
    auto sp_name = sp_op == savepoint_op::none ? std::string{} : std::string(name);
    return run_statement<void, true>({std::move(sql), {}}, db_statement_policy::unnamed_one_shot, std::move(options), sp_op, std::move(sp_name), context);
}

template task<void> detail::db_transaction_state::start_finish<true>(operation_options);
template task<void> detail::db_transaction_state::start_finish<false>(operation_options);

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace detail {
template task<void> db_transaction_state::run_statement<void, false>(prepared_db_statement, db_statement_policy, operation_options, db_transaction_state::savepoint_op, std::string, db_transaction_state::statement_context);
template task<bool> db_transaction_state::run_statement<bool, false>(prepared_db_statement, db_statement_policy, operation_options, db_transaction_state::savepoint_op, std::string, db_transaction_state::statement_context);
template task<void> db_transaction_state::run_statement<void, true>(prepared_db_statement, db_statement_policy, operation_options, db_transaction_state::savepoint_op, std::string, db_transaction_state::statement_context);
template task<db_rows> db_transaction_state::run_statement<db_rows, false>(prepared_db_statement, db_statement_policy, operation_options, db_transaction_state::savepoint_op, std::string, db_transaction_state::statement_context);
}  // namespace detail
#endif

}  // namespace ruvia
