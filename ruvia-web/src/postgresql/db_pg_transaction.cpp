#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/db_config.h"
#include "ruvia/db_connection.h"
#include "ruvia/db_pg_query.h"
#include "ruvia/db_query.h"
#include "ruvia/db_result.h"
#include "ruvia/db_transaction.h"
#include "ruvia/operation_options.h"
#include "sql/query/db_query_plan.h"
#include "sql/query/db_query_storage.h"
#include "sql/query/db_sql_dialect.h"
#include "sql/transaction/db_transaction_state.h"

namespace ruvia {

namespace detail {

struct pg_transaction_access final {
    [[nodiscard]] static std::shared_ptr<db_transaction_state> require_pg_state(const db_transaction& tx, const char* op_name) {
        auto state = tx.lock_state();
        if (state->query_driver() != db_driver::postgresql) {
            throw std::invalid_argument(std::string(op_name).append(" requires PostgreSQL"));
        }
        return state;
    }
    [[nodiscard]] static const operation_options& options(const db_transaction& tx) noexcept {
        return tx.options_;
    }
    [[nodiscard]] static db_statement_policy policy(const db_transaction& tx) noexcept {
        return tx.statement_policy_;
    }
};

struct pg_connection_access final {
    [[nodiscard]] static std::shared_ptr<db_transaction_state> require_pg_state(const db_connection& conn, const char* op_name) {
        auto state = conn.lock_state();
        if (state->query_driver() != db_driver::postgresql) {
            throw std::invalid_argument(std::string(op_name).append(" requires PostgreSQL"));
        }
        return state;
    }
    [[nodiscard]] static const operation_options& options(const db_connection& conn) noexcept {
        return conn.options_;
    }
    [[nodiscard]] static db_statement_policy policy(const db_connection& conn) noexcept {
        return conn.statement_policy_;
    }
};

}  // namespace detail

task<void> pg_notify(const db_transaction& tx, std::string_view channel, std::string_view payload) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_notify");
    return state->registration_.attach(state->run_statement<void, false>(
        detail::prepare_db_notify(channel, payload),
        detail::pg_transaction_access::policy(tx),
        detail::pg_transaction_access::options(tx)));
}

task<void> pg_notify(const db_connection& conn, std::string_view channel, std::string_view payload) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_notify");
    return state->registration_.attach(state->run_statement<void, false>(
        detail::prepare_db_notify(channel, payload),
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<void> pg_advisory_xact_lock(const db_transaction& tx, std::int64_t key) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_advisory_xact_lock");
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<void, false>(
        {"SELECT \"pg_advisory_xact_lock\"($1::bigint)", detail::clone_db_values(params)},
        detail::pg_transaction_access::policy(tx),
        detail::pg_transaction_access::options(tx)));
}

task<void> pg_advisory_xact_lock(const db_transaction& tx, std::int32_t class_id, std::int32_t object_id) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_advisory_xact_lock");
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<void, false>(
        {"SELECT \"pg_advisory_xact_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)},
        detail::pg_transaction_access::policy(tx),
        detail::pg_transaction_access::options(tx)));
}

task<void> pg_advisory_xact_lock(const db_transaction& tx, std::string_view key, std::int64_t seed) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_advisory_xact_lock");
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<void, false>(
        {"SELECT \"pg_advisory_xact_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)},
        detail::pg_transaction_access::policy(tx),
        detail::pg_transaction_access::options(tx)));
}

task<bool> pg_try_advisory_xact_lock(const db_transaction& tx, std::int64_t key) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_try_advisory_xact_lock");
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<bool, false>(
        {"SELECT \"pg_try_advisory_xact_lock\"($1::bigint)", detail::clone_db_values(params)},
        detail::pg_transaction_access::policy(tx),
        detail::pg_transaction_access::options(tx)));
}

task<bool> pg_try_advisory_xact_lock(const db_transaction& tx, std::int32_t class_id, std::int32_t object_id) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_try_advisory_xact_lock");
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<bool, false>(
        {"SELECT \"pg_try_advisory_xact_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)},
        detail::pg_transaction_access::policy(tx),
        detail::pg_transaction_access::options(tx)));
}

task<bool> pg_try_advisory_xact_lock(const db_transaction& tx, std::string_view key, std::int64_t seed) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_try_advisory_xact_lock");
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<bool, false>(
        {"SELECT \"pg_try_advisory_xact_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)},
        detail::pg_transaction_access::policy(tx),
        detail::pg_transaction_access::options(tx)));
}

task<void> pg_declare_cursor(const db_transaction& tx, std::string_view name, std::string_view sql, std::span<const db_value> params, pg_cursor_scroll scroll) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_declare_cursor");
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
    return state->registration_.attach(state->run_statement<void, true>(
        {std::move(command), std::move(owned_params)},
        db_statement_policy::unnamed_one_shot,
        detail::pg_transaction_access::options(tx)));
}

task<void> pg_declare_cursor(const db_transaction& tx, std::string_view name, const db_query& query, pg_cursor_scroll scroll) {
    const auto compiled = query.compile(db_driver::postgresql);
    if (!compiled.returns_rows()) {
        throw std::invalid_argument("PostgreSQL cursor requires a row-returning query");
    }
    return pg_declare_cursor(tx, name, compiled.sql(), compiled.params(), scroll);
}

task<db_rows> pg_fetch_cursor(const db_transaction& tx, std::string_view name, pg_cursor_count count) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_fetch_cursor");
    constexpr const auto& policy = detail::postgresql_dialect_policy;
    detail::validate_db_identifier(name, policy);
    std::string sql;
    sql.reserve(14 + 20 + 6 + name.size() + 2);
    sql.append("FETCH FORWARD ");
    detail::append_db_number(sql, static_cast<std::uint64_t>(count.value()));
    sql.append(" FROM ");
    detail::append_db_quoted_identifier(sql, name, policy);
    return state->registration_.attach(state->run_statement<db_rows, false>(
        {std::move(sql), {}},
        db_statement_policy::unnamed_one_shot,
        detail::pg_transaction_access::options(tx)));
}

task<void> pg_close_cursor(const db_transaction& tx, std::string_view name) {
    const auto state = detail::pg_transaction_access::require_pg_state(tx, "pg_close_cursor");
    return state->registration_.attach(state->run_identifier_command("CLOSE ", name, detail::pg_transaction_access::options(tx)));
}

task<void> pg_advisory_lock(const db_connection& conn, std::int64_t key) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_advisory_lock");
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<void, false>(
        {"SELECT \"pg_advisory_lock\"($1::bigint)", detail::clone_db_values(params)},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<void> pg_advisory_lock(const db_connection& conn, std::int32_t class_id, std::int32_t object_id) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_advisory_lock");
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<void, false>(
        {"SELECT \"pg_advisory_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<void> pg_advisory_lock(const db_connection& conn, std::string_view key, std::int64_t seed) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_advisory_lock");
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<void, false>(
        {"SELECT \"pg_advisory_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<bool> pg_try_advisory_lock(const db_connection& conn, std::int64_t key) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_try_advisory_lock");
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<bool, false>(
        {"SELECT \"pg_try_advisory_lock\"($1::bigint)", detail::clone_db_values(params)},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<bool> pg_try_advisory_lock(const db_connection& conn, std::int32_t class_id, std::int32_t object_id) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_try_advisory_lock");
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<bool, false>(
        {"SELECT \"pg_try_advisory_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<bool> pg_try_advisory_lock(const db_connection& conn, std::string_view key, std::int64_t seed) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_try_advisory_lock");
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<bool, false>(
        {"SELECT \"pg_try_advisory_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<bool> pg_advisory_unlock(const db_connection& conn, std::int64_t key) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_advisory_unlock");
    const std::array<db_value, 1> params{db_value(key)};
    return state->registration_.attach(state->run_statement<bool, false>(
        {"SELECT \"pg_advisory_unlock\"($1::bigint)", detail::clone_db_values(params)},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<bool> pg_advisory_unlock(const db_connection& conn, std::int32_t class_id, std::int32_t object_id) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_advisory_unlock");
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return state->registration_.attach(state->run_statement<bool, false>(
        {"SELECT \"pg_advisory_unlock\"($1::integer, $2::integer)", detail::clone_db_values(params)},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<bool> pg_advisory_unlock(const db_connection& conn, std::string_view key, std::int64_t seed) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_advisory_unlock");
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return state->registration_.attach(state->run_statement<bool, false>(
        {"SELECT \"pg_advisory_unlock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

task<void> pg_advisory_unlock_all(const db_connection& conn) {
    const auto state = detail::pg_connection_access::require_pg_state(conn, "pg_advisory_unlock_all");
    return state->registration_.attach(state->run_statement<void, false>(
        {"SELECT \"pg_advisory_unlock_all\"()", {}},
        detail::pg_connection_access::policy(conn),
        detail::pg_connection_access::options(conn)));
}

}  // namespace ruvia
