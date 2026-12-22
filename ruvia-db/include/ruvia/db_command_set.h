#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/db_config.h"
#include "ruvia/db_result.h"
#include "ruvia/db_sql_literal.h"
#include "ruvia/fixed_string.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"

namespace ruvia {

class capability_scope;
class db_executor;
class db_transaction;
class db_transaction_operations;
class db_statement_runner;
class db_query;

namespace detail {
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
// transaction itself owns the lease and only admits mutable lvalue calls.
template <typename surface_type>
concept db_copyable_surface = std::same_as<surface_type, db_executor> || std::same_as<surface_type, db_transaction_operations>;

// The single SQL command surface of pooled executors, owned transactions and
// their borrowed operation-option views.
//
// Every entry validates the SQL and clones its parameters into the statement
// before it returns -- never inside the returned operation -- so argument
// temporaries only have to outlive the call, not the operation awaited
// afterwards.
//
// Copyable capabilities admit const references and temporary views. The
// transaction owner itself only admits mutable lvalues: every operation
// borrows its address-stable state, never the temporary command view.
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
    // Pooled reads honor query cache policy; transactions reject cached queries.
    RUVIA_DETAIL_DB_CMD((task<db_rows>), query, (const db_query& query, std::optional<db_statement_policy> policy = std::nullopt), return query_compiled(surface(), query, policy);)
    RUVIA_DETAIL_DB_CMD((task<db_exec_result>), execute, (const db_query& query, std::optional<db_statement_policy> policy = std::nullopt), return execute_query(surface(), query, policy);)
    // The count statement returns one non-NULL uint64-compatible "count" column.
    // Both statements share the operation deadline and transaction lease.
    RUVIA_DETAIL_DB_CMD((task<std::pair<db_rows, std::uint64_t>>), query_and_count, (const db_query& query, const db_query& count), return query_and_count_compiled(surface(), query, count);)

    RUVIA_DETAIL_DB_CMD((task<db_rows>), query, (std::string_view sql, std::span<const db_value> params = {}), return query_statement(surface(), sql, params, surface().statement_policy_);)
    RUVIA_DETAIL_DB_CMD((task<db_rows>), query, (std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}), return query_statement(surface(), sql, params, policy);)
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    task<db_rows> query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) const& = delete;
    task<db_rows> query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;

    RUVIA_DETAIL_DB_CMD((task<db_exec_result>), execute, (std::string_view sql, std::span<const db_value> params = {}), return execute_statement(surface(), sql, params, surface().statement_policy_);)
    RUVIA_DETAIL_DB_CMD((task<db_exec_result>), execute, (std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}), return execute_statement(surface(), sql, params, policy);)
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) const& = delete;
    task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;

    // Bound parameters as ordinary arguments: query(sql, id, name). A caller
    // that already holds a contiguous parameter sequence passes it as a span
    // instead; a span cannot construct a db_value, so it never reaches here.
    RUVIA_DETAIL_DB_CMD_T((typename... params_type), (db_parameter_pack<params_type...>), (task<db_rows>), query, (std::string_view sql, params_type&&... params), db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...}; return query_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);)
    RUVIA_DETAIL_DB_CMD_T((typename... params_type), (db_parameter_pack<params_type...>), (task<db_rows>), query, (std::string_view sql, db_statement_policy policy, params_type&&... params), db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...}; return query_statement(surface(), sql, std::span<db_value>(values), policy);)
    RUVIA_DETAIL_DB_CMD_T((typename... params_type), (db_parameter_pack<params_type...>), (task<db_exec_result>), execute, (std::string_view sql, params_type&&... params), db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...}; return execute_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);)
    RUVIA_DETAIL_DB_CMD_T((typename... params_type), (db_parameter_pack<params_type...>), (task<db_exec_result>), execute, (std::string_view sql, db_statement_policy policy, params_type&&... params), db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...}; return execute_statement(surface(), sql, std::span<db_value>(values), policy);)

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
    template <typename fn_type>
    static decltype(auto) dispatch(surface_reference receiver, fn_type&& fn);
    [[nodiscard]] static db_driver query_driver(surface_reference receiver);
    [[nodiscard]] static capability_scope& scope(surface_reference receiver);
    [[nodiscard]] static task<db_exec_result> execute_prepared(surface_reference receiver, std::string sql);
    [[nodiscard]] static task<db_rows> query_compiled(surface_reference receiver, const db_query& query, std::optional<db_statement_policy> policy, bool attach = true);
    [[nodiscard]] static task<std::pair<db_rows, std::uint64_t>> query_and_count_compiled(surface_reference receiver, const db_query& query, const db_query& count, bool attach = true);
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params, db_statement_policy policy);
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params, db_statement_policy policy);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params, db_statement_policy policy);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params, db_statement_policy policy);
    // Compiled db_query that returns no rows.
    [[nodiscard]] static task<db_exec_result> execute_query(surface_reference receiver, const db_query& query, std::optional<db_statement_policy> policy);
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
