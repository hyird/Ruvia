#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/db_config.h"
#include "ruvia/db_pg_query.h"
#include "ruvia/db_query.h"
#include "ruvia/db_result.h"
#include "ruvia/operation_options.h"
#include "sql/query/db_query_plan.h"
#include "sql/query/db_query_storage.h"
#include "sql/query/db_sql_dialect.h"
#include "sql/transaction/db_transaction_state.h"

namespace ruvia {

pg_transaction::pg_transaction(db_transaction& transaction) :
    pg_transaction(transaction.with_options({})) {}

pg_transaction::pg_transaction(const db_transaction_operations& operations) :
    operations_(operations) {
    if (operations_.lock_state()->query_driver() != db_driver::postgresql) {
        throw std::invalid_argument("pg_transaction requires PostgreSQL");
    }
}

pg_transaction pg_transaction::with_options(operation_options options) const {
    return pg_transaction(operations_.with_options(std::move(options)));
}

pg_transaction pg_transaction::with_statement_policy(db_statement_policy policy) const {
    return pg_transaction(operations_.with_statement_policy(policy));
}

task<void> pg_transaction::notify(std::string_view channel, std::string_view payload, operation_options options) const {
    const auto state = operations_.lock_state();
    return state->registration_.attach(state->run_statement<void, false>(detail::prepare_db_notify(channel, payload), operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_transaction::advisory_lock(std::int64_t key, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<void, false>({"SELECT \"pg_advisory_xact_lock\"($1::bigint)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_transaction::advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<void, false>({"SELECT \"pg_advisory_xact_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_transaction::advisory_lock(std::string_view key, std::int64_t seed, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<void, false>({"SELECT \"pg_advisory_xact_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<bool> pg_transaction::try_advisory_lock(std::int64_t key, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<bool, false>({"SELECT \"pg_try_advisory_xact_lock\"($1::bigint)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<bool> pg_transaction::try_advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<bool, false>({"SELECT \"pg_try_advisory_xact_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<bool> pg_transaction::try_advisory_lock(std::string_view key, std::int64_t seed, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<bool, false>({"SELECT \"pg_try_advisory_xact_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_transaction::declare_cursor(std::string_view name, std::string_view sql, std::span<const db_value> params, pg_cursor_scroll scroll, operation_options options) const {
    const auto state = operations_.lock_state();
    if (scroll != pg_cursor_scroll::no_scroll && scroll != pg_cursor_scroll::scroll) {
        throw std::invalid_argument("unknown PostgreSQL cursor scroll mode");
    }
    detail::validate_db_sql_text(sql);
    constexpr const auto& policy = detail::postgresql_dialect_policy;
    detail::validate_db_identifier(name, policy);
    const std::string_view mode = scroll == pg_cursor_scroll::scroll ? " SCROLL CURSOR FOR " : " NO SCROLL CURSOR FOR ";
    std::string command;
    command.reserve(8 + name.size() + 2 + mode.size() + sql.size());
    command.append("DECLARE ");
    detail::append_db_quoted_identifier(command, name, policy);
    command.append(mode);
    command.append(sql);
    auto owned_params = detail::clone_db_values(params);
    return state->registration_.attach(state->run_statement<void, true>({std::move(command), std::move(owned_params)}, db_statement_policy::unnamed_one_shot, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_transaction::declare_cursor(std::string_view name, const db_query& query, pg_cursor_scroll scroll, operation_options options) const {
    const auto compiled = query.compile(db_driver::postgresql);
    if (!compiled.returns_rows()) {
        throw std::invalid_argument("PostgreSQL cursor requires a row-returning query");
    }
    return declare_cursor(name, compiled.sql(), compiled.params(), scroll, std::move(options));
}

task<db_rows> pg_transaction::fetch_cursor(std::string_view name, pg_cursor_count count, operation_options options) const {
    const auto state = operations_.lock_state();
    constexpr const auto& policy = detail::postgresql_dialect_policy;
    detail::validate_db_identifier(name, policy);
    std::string sql;
    sql.reserve(14 + 20 + 6 + name.size() + 2);
    sql.append("FETCH FORWARD ");
    detail::append_db_number(sql, static_cast<std::uint64_t>(count.value()));
    sql.append(" FROM ");
    detail::append_db_quoted_identifier(sql, name, policy);
    return state->registration_.attach(state->run_statement<db_rows, false>({std::move(sql), {}}, db_statement_policy::unnamed_one_shot, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_transaction::close_cursor(std::string_view name, operation_options options) const {
    const auto state = operations_.lock_state();
    return state->registration_.attach(state->run_identifier_command("CLOSE ", name, override_operation_options(operations_.options_, std::move(options))));
}

pg_session::pg_session(db_session& session) :
    pg_session(session.with_options({})) {}

pg_session::pg_session(const db_session_operations& operations) :
    operations_(operations) {
    if (operations_.lock_state()->query_driver() != db_driver::postgresql) {
        throw std::invalid_argument("pg_session requires PostgreSQL");
    }
}

pg_session pg_session::with_options(operation_options options) const {
    return pg_session(operations_.with_options(std::move(options)));
}

pg_session pg_session::with_statement_policy(db_statement_policy policy) const {
    return pg_session(operations_.with_statement_policy(policy));
}

task<void> pg_session::notify(std::string_view channel, std::string_view payload, operation_options options) const {
    const auto state = operations_.lock_state();
    return state->registration_.attach(state->run_statement<void, false>(detail::prepare_db_notify(channel, payload), operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_session::advisory_lock(std::int64_t key, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<void, false>({"SELECT \"pg_advisory_lock\"($1::bigint)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_session::advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<void, false>({"SELECT \"pg_advisory_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_session::advisory_lock(std::string_view key, std::int64_t seed, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<void, false>({"SELECT \"pg_advisory_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<bool> pg_session::try_advisory_lock(std::int64_t key, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<bool, false>({"SELECT \"pg_try_advisory_lock\"($1::bigint)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<bool> pg_session::try_advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<bool, false>({"SELECT \"pg_try_advisory_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<bool> pg_session::try_advisory_lock(std::string_view key, std::int64_t seed, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<bool, false>({"SELECT \"pg_try_advisory_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<bool> pg_session::advisory_unlock(std::int64_t key, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<bool, false>({"SELECT \"pg_advisory_unlock\"($1::bigint)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<bool> pg_session::advisory_unlock(std::int32_t class_id, std::int32_t object_id, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<bool, false>({"SELECT \"pg_advisory_unlock\"($1::integer, $2::integer)", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<bool> pg_session::advisory_unlock(std::string_view key, std::int64_t seed, operation_options options) const {
    const auto state = operations_.lock_state();
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<bool, false>({"SELECT \"pg_advisory_unlock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

task<void> pg_session::advisory_unlock_all(operation_options options) const {
    const auto state = operations_.lock_state();
    return state->registration_.attach(state->run_statement<void, false>({"SELECT \"pg_advisory_unlock_all\"()", {}}, operations_.statement_policy_, override_operation_options(operations_.options_, std::move(options))));
}

}  // namespace ruvia
