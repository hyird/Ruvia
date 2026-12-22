#include "ruvia/db_command_set.h"

#include <concepts>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/capability_scope.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/db_transaction.h"
#include "sql/query/db_compiled_plan.h"
#include "sql/query/db_query_plan.h"
#include "sql/transaction/db_transaction_state.h"

namespace ruvia {

template <typename surface_type>
template <typename fn_type>
decltype(auto) db_command_set<surface_type>::dispatch(surface_reference receiver, fn_type&& fn) {
    if constexpr (std::same_as<surface_type, db_executor>) {
        receiver.registration_.require_active();
        return fn(receiver);
    } else if constexpr (std::same_as<surface_type, db_transaction>) {
        return fn(receiver.state());
    } else {
        // The strong reference is temporary. It covers synchronous preparation
        // only; the returned task registers a cold borrow on the original lease.
        return fn(*receiver.lock_state(), receiver.options_);
    }
}

template <typename surface_type>
db_driver db_command_set<surface_type>::query_driver(surface_reference receiver) {
    return dispatch(receiver, [](auto& target, const auto&...) {
        return target.query_driver();
    });
}

template <typename surface_type>
task<db_rows> db_command_set<surface_type>::query_compiled(surface_reference receiver, const db_query& query, std::optional<db_statement_policy> policy, bool attach) {
    return dispatch(receiver, [&](auto& target, const auto&... options) {
        auto prepared = target.query_task(query, policy.value_or(receiver.statement_policy_), options...);
        return attach ? target.registration_.attach(std::move(prepared)) : std::move(prepared);
    });
}

template <typename surface_type>
task<std::pair<db_rows, std::uint64_t>> db_command_set<surface_type>::query_and_count_compiled(surface_reference receiver, const db_query& query, const db_query& count, bool attach) {
    return dispatch(receiver, [&](auto& target, const auto&... options) {
        auto prepared = target.query_and_count_task(query, count, receiver.statement_policy_, options...);
        return attach ? target.registration_.attach(std::move(prepared)) : std::move(prepared);
    });
}

template <typename surface_type>
task<db_exec_result> db_command_set<surface_type>::execute_prepared(surface_reference receiver, std::string sql) {
    return dispatch(receiver, [&](auto& target, const auto&... options) {
        return target.start_execute({std::move(sql), {}}, receiver.statement_policy_, options...);
    });
}

template <typename surface_type>
capability_scope& db_command_set<surface_type>::scope(surface_reference receiver) {
    return dispatch(receiver, [](auto& target, const auto&...) -> capability_scope& {
        return target.registration_.scope();
    });
}

#define RUVIA_DETAIL_DB_COMMAND_STATEMENT(ret, method, start_fn, param_type)                                                                                     \
    template <typename surface_type>                                                                                                                             \
    task<ret> db_command_set<surface_type>::method(surface_reference receiver, std::string_view sql, std::span<param_type> params, db_statement_policy policy) { \
        return dispatch(receiver, [&](auto& target, const auto&... options) {                                                                                    \
            return target.start_fn(detail::prepare_db_statement(sql, params), policy, options...);                                                               \
        });                                                                                                                                                      \
    }
RUVIA_DETAIL_DB_COMMAND_STATEMENT(db_rows, query_statement, start_query, const db_value)
RUVIA_DETAIL_DB_COMMAND_STATEMENT(db_rows, query_statement, start_query, db_value)
RUVIA_DETAIL_DB_COMMAND_STATEMENT(db_exec_result, execute_statement, start_execute, const db_value)
RUVIA_DETAIL_DB_COMMAND_STATEMENT(db_exec_result, execute_statement, start_execute, db_value)
#undef RUVIA_DETAIL_DB_COMMAND_STATEMENT

template <typename surface_type>
task<db_exec_result> db_command_set<surface_type>::execute_query(surface_reference receiver, const db_query& query, std::optional<db_statement_policy> policy) {
    return dispatch(receiver, [&](auto& target, const auto&... options) {
        auto compiled = detail::compile_db_query_plan(query, target.query_driver());
        if (compiled.statement_.returns_rows()) {
            throw std::invalid_argument("execute requires a statement without returned rows");
        }
        return target.start_execute(detail::prepare_compiled_statement(std::move(compiled)), policy.value_or(receiver.statement_policy_), options...);
    });
}

template class db_command_set<db_executor>;
template class db_command_set<db_transaction>;
template class db_command_set<db_transaction_operations>;

}  // namespace ruvia
