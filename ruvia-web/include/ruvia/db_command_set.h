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
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"

namespace ruvia {

class db_cached_executor;
class db_executor;
class db_session;
class db_session_operations;
class db_transaction;
class db_transaction_operations;
class db_statement_runner;
class db_query;

namespace detail {
struct db_cache_policy;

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

// Pooled executors and option views are copyable command capabilities. A
// transaction owner or callback-scoped session admits only mutable lvalue calls.
template <typename surface_type>
concept db_copyable_surface = std::same_as<surface_type, db_executor> || std::same_as<surface_type, db_transaction_operations> || std::same_as<surface_type, db_session_operations>;

// The single SQL command surface of pooled executors, transactions, sessions
// and their borrowed operation-option views.
//
// Every entry validates the SQL and clones its parameters into the statement
// before it returns -- never inside the returned operation -- so argument
// temporaries only have to outlive the call, not the operation awaited
// afterwards.
//
// Copyable capabilities admit const references and temporary views. The
// transaction and session only admit mutable lvalues: every operation
// borrows the address-stable lease state, never the temporary command view.
template <typename surface_type>
class db_command_set {
public:
#define RUVIA_DETAIL_DB_EXPAND(...) __VA_ARGS__
#define RUVIA_DETAIL_DB_CMD(result, name, params, ...)                           \
    [[nodiscard]] RUVIA_DETAIL_DB_EXPAND result name params const&               \
        requires db_copyable_surface<surface_type>                               \
    {                                                                            \
        __VA_ARGS__                                                              \
    }                                                                            \
    [[nodiscard]] RUVIA_DETAIL_DB_EXPAND result name params& RUVIA_LIFETIMEBOUND \
        requires(!db_copyable_surface<surface_type>)                             \
    {                                                                            \
        __VA_ARGS__                                                              \
    }
#define RUVIA_DETAIL_DB_CMD_T(tparams, extra_req, result, name, params, ...)               \
    template <RUVIA_DETAIL_DB_EXPAND tparams>                                              \
        requires db_copyable_surface<surface_type> && (RUVIA_DETAIL_DB_EXPAND extra_req)   \
    [[nodiscard]] RUVIA_DETAIL_DB_EXPAND result name params const& {                       \
        __VA_ARGS__                                                                        \
    }                                                                                      \
    template <RUVIA_DETAIL_DB_EXPAND tparams>                                              \
        requires(!db_copyable_surface<surface_type>) && (RUVIA_DETAIL_DB_EXPAND extra_req) \
    [[nodiscard]] RUVIA_DETAIL_DB_EXPAND result name params& RUVIA_LIFETIMEBOUND {         \
        __VA_ARGS__                                                                        \
    }

    // Compiles and owns SQL and bound values before returning the cold task.
    RUVIA_DETAIL_DB_CMD((task<db_rows>), query, (const db_query& query), return query_compiled(surface(), query).attach();)
    RUVIA_DETAIL_DB_CMD((task<db_exec_result>), execute, (const db_query& query), return execute_query(surface(), query);)
    // The count statement returns one non-NULL uint64-compatible "count" column.
    // Both statements share the operation deadline and transaction lease.
    RUVIA_DETAIL_DB_CMD((task<std::pair<db_rows, std::uint64_t>>), query_and_count, (const db_query& query, const db_query& count), return query_and_count_compiled(surface(), query, count).attach();)

    RUVIA_DETAIL_DB_CMD((task<db_rows>), query, (std::string_view sql, std::span<const db_value> params = {}), return query_statement(surface(), sql, params);)
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) & = delete;

    RUVIA_DETAIL_DB_CMD((task<db_exec_result>), execute, (std::string_view sql, std::span<const db_value> params = {}), return execute_statement(surface(), sql, params);)
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) & = delete;

    // Bound parameters as ordinary arguments: query(sql, id, name). A caller
    // that already holds a contiguous parameter sequence passes it as a span
    // instead; a span cannot construct a db_value, so it never reaches here.
    RUVIA_DETAIL_DB_CMD_T((typename... params_type), (db_parameter_pack<params_type...>), (task<db_rows>), query, (std::string_view sql, params_type&&... params), db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...}; return query_statement(surface(), sql, std::span<db_value>(values));)
    RUVIA_DETAIL_DB_CMD_T((typename... params_type), (db_parameter_pack<params_type...>), (task<db_exec_result>), execute, (std::string_view sql, params_type&&... params), db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...}; return execute_statement(surface(), sql, std::span<db_value>(values));)

    // SQL literal checked at compile time: query<"SELECT ... WHERE id = ?">(id).
    // The placeholder count must equal the argument count. With the default
    // db_driver::unspecified the dialect follows the placeholders ('?' is
    // MariaDB, '$n' PostgreSQL) and a literal mixing both needs an explicit
    // driver. A dialect other than the connection's throws std::invalid_argument.
    RUVIA_DETAIL_DB_CMD_T((fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type), (db_parameter<params_type> && ...), (task<db_rows>), query, (params_type && ... params), detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(query_driver(surface())); return query(sql.view(), std::forward<params_type>(params)...);)
    RUVIA_DETAIL_DB_CMD_T((fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type), (db_parameter<params_type> && ...), (task<db_exec_result>), execute, (params_type && ... params), detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(query_driver(surface())); return execute(sql.view(), std::forward<params_type>(params)...);)
#undef RUVIA_DETAIL_DB_CMD_T
#undef RUVIA_DETAIL_DB_CMD
#undef RUVIA_DETAIL_DB_EXPAND

protected:
    db_command_set() noexcept = default;
    db_command_set(const db_command_set&) noexcept = default;
    db_command_set(db_command_set&&) noexcept = default;
    db_command_set& operator=(const db_command_set&) noexcept = default;
    db_command_set& operator=(db_command_set&&) noexcept = default;
    ~db_command_set() = default;

private:
    friend class db_cached_executor;
    friend class db_statement_runner;

    // A command resolves its target once. Only option views need to lock a weak
    // state reference; the operation itself always uses a lease guard.
    using surface_reference = std::conditional_t<db_copyable_surface<surface_type>, const surface_type&, surface_type&>;
    [[nodiscard]] surface_reference surface() const& noexcept
        requires db_copyable_surface<surface_type>
    {
        return static_cast<surface_reference>(*this);
    }
    [[nodiscard]] surface_reference surface() & noexcept
        requires(!db_copyable_surface<surface_type>)
    {
        return static_cast<surface_reference>(*this);
    }
    template <typename fn_type, typename... cache_args>
    static decltype(auto) dispatch(surface_reference receiver, fn_type&& fn, const cache_args&... cache);
    [[nodiscard]] static db_driver query_driver(surface_reference receiver);
    [[nodiscard]] static task<db_exec_result> attach_completed_exec(surface_reference receiver, task<db_exec_result> completed);
    [[nodiscard]] static task<db_exec_result> execute_prepared(surface_reference receiver, std::string sql);
    [[nodiscard]] static detail::db_pending_read<db_rows> query_compiled(surface_reference receiver, const db_query& query, const detail::db_cache_policy* cache = nullptr, detail::db_cache_shape shape = detail::db_cache_shape::rows);
    [[nodiscard]] static detail::db_pending_read<std::pair<db_rows, std::uint64_t>> query_and_count_compiled(surface_reference receiver, const db_query& query, const db_query& count, const detail::db_cache_policy* cache = nullptr);
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params);
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params);
    // Compiled db_query that returns no rows.
    [[nodiscard]] static task<db_exec_result> execute_query(surface_reference receiver, const db_query& query);
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
