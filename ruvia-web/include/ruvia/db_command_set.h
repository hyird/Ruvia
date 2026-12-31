#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/capability_scope.h"
#include "ruvia/db_config.h"
#include "ruvia/db_result.h"
#include "ruvia/detail/db_sql_literal.h"
#include "ruvia/fixed_string.h"
#include "ruvia/task.h"

namespace ruvia {

class db_cached_executor;
class db_connection;
class db_executor;
class db_query;
class db_transaction;

namespace detail {
struct db_cache_policy;
class db_statement_runner;

// Resolved synchronously, consumed before the public entry returns. A mapper
// or preload may replace the source task; only the outermost task is attached.
template <typename result_type>
struct db_pending_read final {
    capability_scope& scope_;
    task<result_type> source_;

    [[nodiscard]] task<result_type> attach() && {
        return scope_.attach(std::move(source_));
    }
};

struct mariadb_driver;
struct postgresql_driver;
template <typename driver_type>
class db_pool;

// Closed, allocation-free reference to one concrete database pool. Database
// operations cross exactly one explicit branch; there is no virtual dispatch,
// shared ownership, or request-path allocation.
using db_pool_ref_type = std::variant<std::monostate, db_pool<mariadb_driver>*, db_pool<postgresql_driver>*>;
}  // namespace detail

// The single SQL command surface shared by the three uniform copyable handles:
// db_executor, db_transaction, and db_connection.
//
// Every entry validates the SQL and clones its parameters into the statement
// before it returns -- never inside the returned operation -- so argument
// temporaries only have to outlive the call, not the operation awaited
// afterwards.
template <typename surface_type>
class db_command_set {
public:
    // Compiles and owns SQL and bound values before returning the cold task.
    [[nodiscard]] task<db_rows> query(const db_query& query) const {
        return query_compiled(surface(), query).attach();
    }
    [[nodiscard]] task<db_exec_result> execute(const db_query& query) const {
        return execute_query(surface(), query);
    }
    // The count statement returns one non-NULL uint64-compatible "count" column.
    // Both statements share the operation deadline and transaction lease.
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const {
        return query_and_count_compiled(surface(), query, count).attach();
    }

    [[nodiscard]] task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) const {
        return query_statement(surface(), sql, params);
    }
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) const = delete;

    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) const {
        return execute_statement(surface(), sql, params);
    }
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) const = delete;

    // Bound parameters as ordinary arguments: query(sql, id, name). A caller
    // that already holds a contiguous parameter sequence passes it as a span
    // instead; a span cannot construct a db_value, so it never reaches here.
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, params_type&&... params) const {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values));
    }

    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, params_type&&... params) const {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values));
    }

    // SQL literal checked at compile time: query<"SELECT ... WHERE id = ?">(id).
    // The placeholder count must equal the argument count. With the default
    // db_driver::unspecified the dialect follows the placeholders ('?' is
    // MariaDB, '$n' PostgreSQL) and a literal mixing both needs an explicit
    // driver. A dialect other than the connection's throws std::invalid_argument.
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    [[nodiscard]] task<db_rows> query(params_type&&... params) const {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(query_driver(surface()));
        return query(sql.view(), std::forward<params_type>(params)...);
    }

    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    [[nodiscard]] task<db_exec_result> execute(params_type&&... params) const {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(query_driver(surface()));
        return execute(sql.view(), std::forward<params_type>(params)...);
    }

protected:
    db_command_set() noexcept = default;
    db_command_set(const db_command_set&) noexcept = default;
    db_command_set(db_command_set&&) noexcept = default;
    db_command_set& operator=(const db_command_set&) noexcept = default;
    db_command_set& operator=(db_command_set&&) noexcept = default;
    ~db_command_set() = default;

private:
    friend class db_cached_executor;
    friend class detail::db_statement_runner;

    [[nodiscard]] const surface_type& surface() const noexcept {
        return static_cast<const surface_type&>(*this);
    }
    template <typename fn_type, typename... cache_args>
    static decltype(auto) dispatch(const surface_type& receiver, fn_type&& fn, const cache_args&... cache);
    [[nodiscard]] static db_driver query_driver(const surface_type& receiver);
    [[nodiscard]] static task<db_exec_result> attach_completed_exec(const surface_type& receiver, task<db_exec_result> completed);
    [[nodiscard]] static task<db_exec_result> execute_prepared(const surface_type& receiver, std::string sql);
    [[nodiscard]] static detail::db_pending_read<db_rows> query_compiled(const surface_type& receiver, const db_query& query, const detail::db_cache_policy* cache = nullptr, detail::db_cache_shape shape = detail::db_cache_shape::rows);
    [[nodiscard]] static detail::db_pending_read<std::pair<db_rows, std::uint64_t>> query_and_count_compiled(const surface_type& receiver, const db_query& query, const db_query& count, const detail::db_cache_policy* cache = nullptr);
    [[nodiscard]] static task<db_rows> query_statement(const surface_type& receiver, std::string_view sql, std::span<const db_value> params);
    [[nodiscard]] static task<db_rows> query_statement(const surface_type& receiver, std::string_view sql, std::span<db_value> params);
    [[nodiscard]] static task<db_exec_result> execute_statement(const surface_type& receiver, std::string_view sql, std::span<const db_value> params);
    [[nodiscard]] static task<db_exec_result> execute_statement(const surface_type& receiver, std::string_view sql, std::span<db_value> params);
    // Compiled db_query that returns no rows.
    [[nodiscard]] static task<db_exec_result> execute_query(const surface_type& receiver, const db_query& query);
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
