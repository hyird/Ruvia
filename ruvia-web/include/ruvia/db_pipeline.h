#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/capability_scope.h"
#include "ruvia/db_command_set.h"
#include "ruvia/db_config.h"
#include "ruvia/db_result.h"
#include "ruvia/detail/db_sql_literal.h"
#include "ruvia/fixed_string.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"

namespace ruvia {

class request_io_metrics;

namespace detail {
struct db_pipeline_command;
class db_query_cache_state;
class db_transaction_state;
}  // namespace detail

class db_pipeline_result final {
public:
    explicit db_pipeline_result(db_rows rows) noexcept :
        value_(std::move(rows)) {}
    explicit db_pipeline_result(db_exec_result exec) noexcept :
        value_(exec) {}

    [[nodiscard]] bool has_rows() const noexcept {
        return std::holds_alternative<db_rows>(value_);
    }

    [[nodiscard]] bool is_exec() const noexcept {
        return std::holds_alternative<db_exec_result>(value_);
    }

    [[nodiscard]] const db_rows& rows() const& RUVIA_LIFETIMEBOUND {
        return std::get<db_rows>(value_);
    }
    const db_rows& rows() const&& = delete;

    [[nodiscard]] db_rows take_rows() && {
        return std::get<db_rows>(std::move(value_));
    }

    [[nodiscard]] const db_exec_result& exec() const& RUVIA_LIFETIMEBOUND {
        return std::get<db_exec_result>(value_);
    }
    const db_exec_result& exec() const&& = delete;

private:
    std::variant<db_rows, db_exec_result> value_;
};

class db_pipeline final {
public:
    db_pipeline(const db_pipeline&) = delete;
    db_pipeline& operator=(const db_pipeline&) = delete;
    db_pipeline(db_pipeline&& other) noexcept;
    db_pipeline& operator=(db_pipeline&&) = delete;
    ~db_pipeline();

    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;
    void clear() noexcept;

#define RUVIA_DETAIL_DB_PIPELINE_CMD(name, returns_rows)                                                                                               \
    db_pipeline& name(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {                                             \
        return add_command(sql, params, returns_rows, statement_policy_);                                                                              \
    }                                                                                                                                                  \
    [[nodiscard]] db_pipeline&& name(std::string_view sql, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND {                             \
        return std::move(name(sql, params));                                                                                                           \
    }                                                                                                                                                  \
    db_pipeline& name(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {                 \
        return add_command(sql, params, returns_rows, policy);                                                                                         \
    }                                                                                                                                                  \
    [[nodiscard]] db_pipeline&& name(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND { \
        return std::move(name(sql, policy, params));                                                                                                   \
    }                                                                                                                                                  \
    db_pipeline& name(std::string_view sql, std::initializer_list<db_value> params) & = delete;                                                        \
    db_pipeline&& name(std::string_view sql, std::initializer_list<db_value> params) && = delete;                                                      \
    db_pipeline& name(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;                            \
    db_pipeline&& name(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) && = delete;                          \
    db_pipeline& name(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) & RUVIA_LIFETIMEBOUND;                              \
    [[nodiscard]] db_pipeline&& name(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) && RUVIA_LIFETIMEBOUND {             \
        return std::move(name(q, policy));                                                                                                             \
    }                                                                                                                                                  \
    template <typename... params_type>                                                                                                                 \
        requires db_parameter_pack<params_type...>                                                                                                     \
    db_pipeline& name(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND {                                                           \
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};                                                  \
        return add_command_owned(sql, std::span<db_value>(values), returns_rows, statement_policy_);                                                   \
    }                                                                                                                                                  \
    template <typename... params_type>                                                                                                                 \
        requires db_parameter_pack<params_type...>                                                                                                     \
    [[nodiscard]] db_pipeline&& name(std::string_view sql, params_type&&... params) && RUVIA_LIFETIMEBOUND {                                           \
        return std::move(name(sql, std::forward<params_type>(params)...));                                                                             \
    }                                                                                                                                                  \
    template <typename... params_type>                                                                                                                 \
        requires db_parameter_pack<params_type...>                                                                                                     \
    db_pipeline& name(std::string_view sql, db_statement_policy policy, params_type&&... params) & RUVIA_LIFETIMEBOUND {                               \
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};                                                  \
        return add_command_owned(sql, std::span<db_value>(values), returns_rows, policy);                                                              \
    }                                                                                                                                                  \
    template <typename... params_type>                                                                                                                 \
        requires db_parameter_pack<params_type...>                                                                                                     \
    [[nodiscard]] db_pipeline&& name(std::string_view sql, db_statement_policy policy, params_type&&... params) && RUVIA_LIFETIMEBOUND {               \
        return std::move(name(sql, policy, std::forward<params_type>(params)...));                                                                     \
    }                                                                                                                                                  \
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>                                                    \
        requires(db_parameter<params_type> && ...)                                                                                                     \
    db_pipeline& name(params_type&&... params) & RUVIA_LIFETIMEBOUND {                                                                                 \
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(driver_);                                                                 \
        return name(sql.view(), std::forward<params_type>(params)...);                                                                                 \
    }                                                                                                                                                  \
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>                                                    \
        requires(db_parameter<params_type> && ...)                                                                                                     \
    [[nodiscard]] db_pipeline&& name(params_type&&... params) && RUVIA_LIFETIMEBOUND {                                                                 \
        return std::move(name<sql, driver>(std::forward<params_type>(params)...));                                                                     \
    }
    RUVIA_DETAIL_DB_PIPELINE_CMD(query, true)
    RUVIA_DETAIL_DB_PIPELINE_CMD(execute, false)
#undef RUVIA_DETAIL_DB_PIPELINE_CMD

    [[nodiscard]] task<std::vector<db_pipeline_result>> flush(operation_options options = {}) &;
    [[nodiscard]] task<std::vector<db_pipeline_result>> flush(operation_options options = {}) &&;

private:
    friend class db_executor;
    friend class db_session;
    friend class db_session_operations;
    friend class db_transaction;
    friend class db_transaction_operations;

    db_pipeline(detail::db_pool_ref_type client, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, operation_options options, stop_token request_stop, db_driver driver, db_statement_policy statement_policy) noexcept;
    db_pipeline(const std::shared_ptr<detail::db_transaction_state>& transaction, operation_options options, db_statement_policy statement_policy);

    db_pipeline& add_command(std::string_view sql, std::span<const db_value> params, bool returns_rows, db_statement_policy policy);
    db_pipeline& add_command_owned(std::string_view sql, std::span<db_value> params, bool returns_rows, db_statement_policy policy);
    void expire_capability() noexcept;
    static task<std::vector<db_pipeline_result>> flush_pooled_task(detail::db_pool_ref_type client, detail::db_query_cache_state* cache, request_io_metrics* io_metrics, operation_options options, stop_token request_stop, std::vector<detail::db_pipeline_command> commands);

    static task<std::vector<db_pipeline_result>> flush_transaction_task(std::weak_ptr<detail::db_transaction_state> transaction, std::vector<detail::db_pipeline_command> commands, operation_options options);

    std::vector<detail::db_pipeline_command> commands_;
    std::variant<detail::db_pool_ref_type, std::weak_ptr<detail::db_transaction_state>> target_{};
    detail::db_query_cache_state* cache_{nullptr};
    request_io_metrics* io_metrics_{nullptr};
    operation_options options_{};
    stop_token request_stop_{};
    db_driver driver_{db_driver::unspecified};
    db_statement_policy statement_policy_{db_statement_policy::cached};
    ::ruvia::capability_registration<&db_pipeline::expire_capability> registration_{};
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
