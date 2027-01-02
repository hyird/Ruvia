#include <cstdint>
#include <initializer_list>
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

struct pg_operation final {
    std::shared_ptr<db_transaction_state> state;
    const operation_options& options;
    db_statement_policy policy;

    pg_operation(std::shared_ptr<db_transaction_state> locked, const operation_options& opts, db_statement_policy statement_policy, const char* name) :
        state(std::move(locked)),
        options(opts),
        policy(statement_policy) {
        if (state->query_driver() != db_driver::postgresql) {
            throw std::invalid_argument(std::string(name).append(" requires PostgreSQL"));
        }
    }

    template <typename result_type>
    task<result_type> run(prepared_db_statement statement) const {
        return state->registration_.attach(state->run_statement<result_type, false>(std::move(statement), policy, options));
    }

    template <typename result_type>
    task<result_type> advisory(const char* sql, std::initializer_list<db_value> params) const {
        return run<result_type>({sql, clone_db_values(params)});
    }
};

struct pg_transaction_access final {
    static pg_operation require(const db_transaction& tx, const char* name) {
        return {tx.lock_state(), tx.options_, tx.statement_policy(), name};
    }
};

struct pg_connection_access final {
    static pg_operation require(const db_connection& conn, const char* name) {
        return {conn.lock_state(), conn.options_, conn.statement_policy(), name};
    }
};

}  // namespace detail

task<void> pg_notify(const db_transaction& tx, std::string_view channel, std::string_view payload) {
    return detail::pg_transaction_access::require(tx, __func__).run<void>(detail::prepare_db_notify(channel, payload));
}

task<void> pg_notify(const db_connection& conn, std::string_view channel, std::string_view payload) {
    return detail::pg_connection_access::require(conn, __func__).run<void>(detail::prepare_db_notify(channel, payload));
}

task<void> pg_advisory_xact_lock(const db_transaction& tx, std::int64_t key) {
    return detail::pg_transaction_access::require(tx, __func__).advisory<void>("SELECT \"pg_advisory_xact_lock\"($1::bigint)", {key});
}

task<void> pg_advisory_xact_lock(const db_transaction& tx, std::int32_t class_id, std::int32_t object_id) {
    return detail::pg_transaction_access::require(tx, __func__).advisory<void>("SELECT \"pg_advisory_xact_lock\"($1::integer, $2::integer)", {class_id, object_id});
}

task<void> pg_advisory_xact_lock(const db_transaction& tx, std::string_view key, std::int64_t seed) {
    return detail::pg_transaction_access::require(tx, __func__).advisory<void>("SELECT \"pg_advisory_xact_lock\"(\"hashtextextended\"($1::text, $2::bigint))", {key, seed});
}

task<bool> pg_try_advisory_xact_lock(const db_transaction& tx, std::int64_t key) {
    return detail::pg_transaction_access::require(tx, __func__).advisory<bool>("SELECT \"pg_try_advisory_xact_lock\"($1::bigint)", {key});
}

task<bool> pg_try_advisory_xact_lock(const db_transaction& tx, std::int32_t class_id, std::int32_t object_id) {
    return detail::pg_transaction_access::require(tx, __func__).advisory<bool>("SELECT \"pg_try_advisory_xact_lock\"($1::integer, $2::integer)", {class_id, object_id});
}

task<bool> pg_try_advisory_xact_lock(const db_transaction& tx, std::string_view key, std::int64_t seed) {
    return detail::pg_transaction_access::require(tx, __func__).advisory<bool>("SELECT \"pg_try_advisory_xact_lock\"(\"hashtextextended\"($1::text, $2::bigint))", {key, seed});
}

task<void> pg_declare_cursor(const db_transaction& tx, std::string_view name, std::string_view sql, std::span<const db_value> params, pg_cursor_scroll scroll) {
    const auto op = detail::pg_transaction_access::require(tx, __func__);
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
    return op.state->registration_.attach(op.state->run_statement<void, true>(
        {std::move(command), std::move(owned_params)},
        db_statement_policy::unnamed_one_shot,
        op.options));
}

task<void> pg_declare_cursor(const db_transaction& tx, std::string_view name, const db_query& query, pg_cursor_scroll scroll) {
    const auto compiled = query.compile(db_driver::postgresql);
    if (!compiled.returns_rows()) {
        throw std::invalid_argument("PostgreSQL cursor requires a row-returning query");
    }
    return pg_declare_cursor(tx, name, compiled.sql(), compiled.params(), scroll);
}

task<db_rows> pg_fetch_cursor(const db_transaction& tx, std::string_view name, pg_cursor_count count) {
    const auto op = detail::pg_transaction_access::require(tx, __func__);
    constexpr const auto& policy = detail::postgresql_dialect_policy;
    detail::validate_db_identifier(name, policy);
    std::string sql;
    sql.reserve(14 + 20 + 6 + name.size() + 2);
    sql.append("FETCH FORWARD ");
    detail::append_db_number(sql, static_cast<std::uint64_t>(count.value()));
    sql.append(" FROM ");
    detail::append_db_quoted_identifier(sql, name, policy);
    return op.state->registration_.attach(op.state->run_statement<db_rows, false>(
        {std::move(sql), {}},
        db_statement_policy::unnamed_one_shot,
        op.options));
}

task<void> pg_close_cursor(const db_transaction& tx, std::string_view name) {
    const auto op = detail::pg_transaction_access::require(tx, __func__);
    return op.state->registration_.attach(op.state->run_identifier_command("CLOSE ", name, op.options));
}

task<void> pg_advisory_lock(const db_connection& conn, std::int64_t key) {
    return detail::pg_connection_access::require(conn, __func__).advisory<void>("SELECT \"pg_advisory_lock\"($1::bigint)", {key});
}

task<void> pg_advisory_lock(const db_connection& conn, std::int32_t class_id, std::int32_t object_id) {
    return detail::pg_connection_access::require(conn, __func__).advisory<void>("SELECT \"pg_advisory_lock\"($1::integer, $2::integer)", {class_id, object_id});
}

task<void> pg_advisory_lock(const db_connection& conn, std::string_view key, std::int64_t seed) {
    return detail::pg_connection_access::require(conn, __func__).advisory<void>("SELECT \"pg_advisory_lock\"(\"hashtextextended\"($1::text, $2::bigint))", {key, seed});
}

task<bool> pg_try_advisory_lock(const db_connection& conn, std::int64_t key) {
    return detail::pg_connection_access::require(conn, __func__).advisory<bool>("SELECT \"pg_try_advisory_lock\"($1::bigint)", {key});
}

task<bool> pg_try_advisory_lock(const db_connection& conn, std::int32_t class_id, std::int32_t object_id) {
    return detail::pg_connection_access::require(conn, __func__).advisory<bool>("SELECT \"pg_try_advisory_lock\"($1::integer, $2::integer)", {class_id, object_id});
}

task<bool> pg_try_advisory_lock(const db_connection& conn, std::string_view key, std::int64_t seed) {
    return detail::pg_connection_access::require(conn, __func__).advisory<bool>("SELECT \"pg_try_advisory_lock\"(\"hashtextextended\"($1::text, $2::bigint))", {key, seed});
}

task<bool> pg_advisory_unlock(const db_connection& conn, std::int64_t key) {
    return detail::pg_connection_access::require(conn, __func__).advisory<bool>("SELECT \"pg_advisory_unlock\"($1::bigint)", {key});
}

task<bool> pg_advisory_unlock(const db_connection& conn, std::int32_t class_id, std::int32_t object_id) {
    return detail::pg_connection_access::require(conn, __func__).advisory<bool>("SELECT \"pg_advisory_unlock\"($1::integer, $2::integer)", {class_id, object_id});
}

task<bool> pg_advisory_unlock(const db_connection& conn, std::string_view key, std::int64_t seed) {
    return detail::pg_connection_access::require(conn, __func__).advisory<bool>("SELECT \"pg_advisory_unlock\"(\"hashtextextended\"($1::text, $2::bigint))", {key, seed});
}

task<void> pg_advisory_unlock_all(const db_connection& conn) {
    return detail::pg_connection_access::require(conn, __func__).advisory<void>("SELECT \"pg_advisory_unlock_all\"()", {});
}

}  // namespace ruvia
