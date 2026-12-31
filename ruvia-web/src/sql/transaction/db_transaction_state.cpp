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
#include "ruvia/failure_report.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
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
[[nodiscard]] transaction_linked_options admit_transaction_operation(const savepoint_scope_type* savepoint_scope, guard_type& operation, operation_options overrides, const stop_token& request_stop, bool recovering_savepoint = false) {
    const auto& base_options = operation.lease().options_;
    if (base_options.stop_token_.stop_requested() || request_stop.stop_requested() || overrides.stop_token_.stop_requested()) {
        const auto driver = detail::db_pool_driver(operation.lease().client_);
        operation.finish_active();
        throw db_error(backend_error_code::cancelled, driver, "database operation cancelled");
    }
    for (const auto* scope = savepoint_scope; scope != nullptr; scope = scope->parent_) {
        if (scope->stop_token_.stop_requested()) {
            const auto driver = detail::db_pool_driver(operation.lease().client_);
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
        const auto driver = detail::db_pool_driver(operation.lease().client_);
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
        if (overrides.stop_token_.has_state()) {
            push_token(overrides.stop_token_);
            push_token(request_stop);
        } else {
            push_token(base_options.stop_token_);
        }
        for (const auto* scope = savepoint_scope; scope != nullptr; scope = scope->parent_) {
            push_token(scope->stop_token_);
        }
        const auto span = heap_tokens.empty() ? std::span<const stop_token>(inline_tokens.data(), count) : std::span<const stop_token>(heap_tokens);
        return transaction_linked_options(std::move(merged.timeout_), span);
    } catch (...) {
        auto* cache = operation.lease().cache_;
        auto committed = std::move(operation.lease().committed_writes_);
        operation.lease().abort();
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

enum class unclaimed_failure_settlement : bool {
    keep_active,
    retire_lease,
};

// No I/O or lease mutation during classification. A retained lease cannot
// publish even earlier implicit commits until it is eventually retired.
enum class lease_action : std::uint8_t { retain,
    abort,
    returned };
struct transaction_settlement final {
    lease_action lease_;
    bool include_pending_{false};
};

[[nodiscard]] constexpr transaction_settlement statement_settlement(detail::db_transaction_statement::lease_state state, bool failed, unclaimed_failure_settlement on_unclaimed) noexcept {
    if (!failed) {
        return {lease_action::retain};
    }
    using lease_state = detail::db_transaction_statement::lease_state;
    switch (state) {
        case lease_state::unclaimed:
            return {on_unclaimed == unclaimed_failure_settlement::keep_active ? lease_action::retain : lease_action::abort};
        case lease_state::retained:
            return {lease_action::retain};
        case lease_state::delivered:
            // The server succeeded, but local result processing failed.
            return {lease_action::abort};
        case lease_state::returned:
            return {lease_action::returned};
        case lease_state::in_pool:
            break;
    }
    std::terminate();
}

[[nodiscard]] transaction_settlement finish_settlement(bool commit, bool started, const std::exception_ptr& failure) noexcept {
    // Once started, the pool owns release on every exit. Only a successful
    // or indeterminate COMMIT can have made the still-pending writes durable.
    if (!started) {
        return {lease_action::abort};
    }
    return {lease_action::returned, commit && (!failure || detail::is_ambiguous_db_commit_failure(failure))};
}

std::optional<task<void>> apply_settlement(auto& operation, transaction_settlement decision, request_io_metrics* io_metrics, std::exception_ptr failure, const char* context = "invalidating cache after failed transaction statement") {
    if (decision.lease_ == lease_action::retain) {
        operation.finish_active();
        if (failure) {
            std::rethrow_exception(failure);
        }
        return std::nullopt;
    }
    auto& lease = operation.lease();
    if (decision.lease_ == lease_action::abort) {
        lease.abort();
    }
    auto* cache = lease.cache_;
    auto committed = std::move(lease.committed_writes_);
    auto pending = decision.include_pending_ ? std::move(lease.writes_) : detail::db_write_set{};
    if (failure) {
        operation.finish_failed();
    } else {
        operation.finish_closed();
    }
    if (!pending.empty()) {
        try {
            committed.merge_from(std::move(pending));
        } catch (...) {
            if (!failure) {
                throw;
            }
            report_unhandled_failure(context, std::current_exception());
            committed.wildcard_ = true;
        }
    }
    return detail::settle_db_writes(cache, committed, io_metrics, std::move(failure), context);
}

std::optional<task<void>> settle_transaction_statement(
    auto& operation,
    const detail::db_transaction_statement& transaction,
    request_io_metrics* io_metrics,
    std::exception_ptr failure,
    unclaimed_failure_settlement on_unclaimed = unclaimed_failure_settlement::keep_active) {
    const auto decision = statement_settlement(transaction.state(), failure != nullptr, on_unclaimed);
    return apply_settlement(operation, decision, io_metrics, std::move(failure));
}

detail::db_transaction_statement transaction_statement(auto& lease, bool track = true) {
    const auto recovery = lease.session_mode_
        ? detail::db_transaction_recovery::session_keep_alive
        : (lease.savepoints_.empty() ? detail::db_transaction_recovery::retire_lease : detail::db_transaction_recovery::recover_at_savepoint);
    return {lease.slot_, recovery, lease.cache_ && track ? &lease.writes_ : nullptr, lease.committed_writes_};
}

}  // namespace

void detail::db_transaction_state::lease_type::abort() noexcept {
    visit_db_pool<db_pool_missing::ignore>(client_, [&](auto& client) noexcept {
        client.abort_transaction(slot_);
    });
}

void detail::db_transaction_state::lease_type::schedule_rollback_cleanup() noexcept {
    visit_db_pool<db_pool_missing::ignore>(client_, [&](auto& client) noexcept {
        client.schedule_transaction_rollback(slot_, cache_, std::move(committed_writes_));
    });
}

void detail::db_transaction_state::reset() noexcept {
    if (auto active = operation_.release_active()) {
        if (active->session_mode_) {
            active->abort();
            if (active->cache_ != nullptr && !active->committed_writes_.empty()) {
                active->cache_->schedule_invalidate_writes(std::move(active->committed_writes_));
            }
        } else {
            active->schedule_rollback_cleanup();
        }
    }
    request_stop_ = {};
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
    return db_pool_driver(operation_.preparation_payload().client_);
}

const worker_ref& detail::db_transaction_state::worker() const {
    return visit_db_pool(operation_.preparation_payload().client_, [](const auto& client) -> const worker_ref& {
        return client.worker();
    });
}

template <bool with_count>
task<detail::db_query_result<with_count>> detail::db_transaction_state::prepare_query(const db_query& query, const db_query* count, db_statement_policy policy, operation_options options) {
    const db_query_backend backend{operation_.preparation_payload().client_, io_metrics_};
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
    auto linked = admit_transaction_operation(state.active_savepoint_scope_, operation, std::move(options), state.request_stop_);
    auto transaction = transaction_statement(operation.lease());
    std::optional<detail::db_query_result<with_count>> result;
    std::exception_ptr failure;
    try {
        result.emplace(co_await detail::execute_db_query_plan<with_count>(std::move(plan), backend, linked.options(), &transaction, policy));
    } catch (...) {
        failure = std::current_exception();
    }
    if (auto cleanup = settle_transaction_statement(operation, transaction, backend.io_metrics_, failure, unclaimed_failure_settlement::retire_lease)) {
        co_await std::move(*cleanup);
    }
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
    auto linked = admit_transaction_operation(savepoint_scope, operation, std::move(options), state.request_stop_, recovering_savepoint);
    auto& lease_value = operation.lease();
    auto transaction = transaction_statement(lease_value, sp_op == savepoint_op::none);
    std::optional<std::conditional_t<std::is_void_v<result_type>, bool, result_type>> result;
    std::exception_ptr failure;
    try {
        if constexpr (exec_statement) {
            auto driver = db_driver::unspecified;
            std::optional<operation_options> savepoint_budget;
            if (sp_op != savepoint_op::none) {
                driver = detail::db_pool_driver(lease_value.client_);
                if (driver == db_driver::mariadb && (sp_op == savepoint_op::create || transaction.recovery_ == detail::db_transaction_recovery::recover_at_savepoint)) {
                    if (std::ranges::any_of(savepoint_name, [](unsigned char ch) {
                        return ch >= 0x80;
                    })) {
                        const operation_deadline deadline(linked.options().timeout_);
                        std::vector<db_value> key_params;
                        key_params.emplace_back(std::string_view(savepoint_name));
                        savepoint_budget.emplace(detail::db_remaining_options(linked.options(), deadline));
                        const auto keys = co_await detail::visit_db_pool(lease_value.client_, [&](auto& client) {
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
            auto result_value = co_await detail::visit_db_pool(lease_value.client_, [&](auto& client) {
                return client.execute_on_transaction_slot(transaction, std::move(statement), savepoint_budget ? *savepoint_budget : linked.options(), policy);
            });
            if (sp_op != savepoint_op::none) {
                apply_savepoint_transition(lease_value.savepoints_, std::move(savepoint_name), sp_op, driver);
            }
            if constexpr (!std::is_void_v<result_type>) {
                result.emplace(std::move(result_value));
            }
        } else {
            auto rows = co_await detail::visit_db_pool(lease_value.client_, [&](auto& client) {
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
    if (auto cleanup = settle_transaction_statement(operation, transaction, io_metrics, failure)) {
        co_await std::move(*cleanup);
    }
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
    auto linked = admit_transaction_operation(state.active_savepoint_scope_, operation, std::move(options), state.request_stop_);
    auto& lease_value = operation.lease();
    std::exception_ptr failure;
    bool finish_started = false;
    try {
        auto finish = detail::visit_db_pool(lease_value.client_, [&](auto& client) {
            return commit_lease ? client.commit_transaction(lease_value.slot_, linked.options()) : client.rollback_transaction(lease_value.slot_, linked.options());
        });
        finish_started = true;
        co_await std::move(finish);
    } catch (...) {
        failure = std::current_exception();
    }
    const auto decision = finish_settlement(commit_lease, finish_started, failure);
    if (auto cleanup = apply_settlement(operation, decision, io_metrics, std::move(failure), "invalidating cache after failed transaction finish")) {
        co_await std::move(*cleanup);
    }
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
    auto* io_metrics = state->io_metrics_;
    scoped_request_io_timer timer(io_metrics, "db");
    auto linked = admit_transaction_operation(state->active_savepoint_scope_, operation, std::move(options), state->request_stop_);
    if (commands.empty()) {
        operation.finish_active();
        co_return std::vector<db_pipeline_result>{};
    }
    auto& lease_value = operation.lease();
    auto transaction = transaction_statement(lease_value);
    detail::db_pipeline_batch batch{commands};
    std::vector<db_pipeline_result> results;
    std::exception_ptr failure;
    try {
        results = co_await detail::visit_db_pool(lease_value.client_, [&](auto& client) {
            return client.execute_pipeline_on_transaction_slot(transaction, batch, linked.options());
        });
    } catch (...) {
        failure = std::current_exception();
    }
    if (auto cleanup = settle_transaction_statement(operation, transaction, io_metrics, failure)) {
        commands.clear();
        co_await std::move(*cleanup);
    }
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

void detail::db_transaction_state::cancel_idle_session() noexcept {
    // A running command already has its own worker-bound cancellation guard.
    if (operation_.active()) {
        const auto& lease = operation_.preparation_payload();
        visit_db_pool<db_pool_missing::ignore>(lease.client_, [&](auto& pool) noexcept {
            pool.close_slot(lease.slot_);
        });
    }
}

std::optional<task<void>> detail::db_transaction_state::finish_session(std::exception_ptr failure) {
    if (operation_.finished()) {
        // A terminal statement already released the slot and settled writes.
        if (failure) {
            std::rethrow_exception(failure);
        }
        return std::nullopt;
    }
    operation_guard_type operation(operation_);
    operation.start();
    // Closing never commits pending writes. The driver already accounted for
    // every confirmed or ambiguous autocommit, including delivery failures.
    return apply_settlement(operation, {lease_action::abort}, io_metrics_, std::move(failure), "invalidating cache after database session");
}

task<void> detail::db_transaction_state::recover_savepoint(std::string_view name) {
    co_await run_identifier_command("ROLLBACK TO SAVEPOINT ", name, {}, savepoint_op::rollback_to, statement_context::savepoint_recovery);
    co_await run_identifier_command("RELEASE SAVEPOINT ", name, {}, savepoint_op::release, statement_context::savepoint_recovery);
}

std::optional<task<void>> detail::db_transaction_state::retire_after_savepoint_failure(operation_guard_type& operation, std::exception_ptr failure) {
    operation.start();
    return apply_settlement(operation, {lease_action::abort}, io_metrics_, std::move(failure));
}

task<void> detail::db_transaction_state::run_identifier_command(std::string_view prefix, std::string_view name, operation_options options, savepoint_op sp_op, statement_context context) {
    const auto& lease_value = operation_.preparation_payload();
    const auto& policy = detail::sql_dialect_policy(detail::db_pool_driver(lease_value.client_));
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
