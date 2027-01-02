#include "ruvia/db_pipeline.h"

#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/db_query.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "sql/cache/db_query_cache.h"
#include "sql/execution/db_pool.h"
#include "sql/query/db_compiled_plan.h"
#include "sql/query/db_query_plan.h"
#include "sql/transaction/db_transaction_state.h"

namespace ruvia {

db_pipeline::db_pipeline(detail::db_pool_ref_type client, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, operation_options options, stop_token request_stop, db_driver driver, db_statement_policy statement_policy) noexcept :
    target_(client),
    cache_(cache),
    io_metrics_(io_metrics),
    options_(std::move(options)),
    request_stop_(std::move(request_stop)),
    driver_(driver),
    statement_policy_(statement_policy),
    registration_(scope, *this) {}

db_pipeline::db_pipeline(const std::shared_ptr<detail::db_transaction_state>& transaction, operation_options options, db_statement_policy statement_policy) :
    target_(std::weak_ptr(transaction)),
    options_(std::move(options)),
    driver_(transaction->query_driver()),
    statement_policy_(statement_policy),
    registration_(transaction->registration_.scope(), *this) {}

db_pipeline::db_pipeline(db_pipeline&& other) noexcept :
    commands_(std::move(other.commands_)),
    target_(std::move(other.target_)),
    cache_(other.cache_),
    io_metrics_(other.io_metrics_),
    options_(std::move(other.options_)),
    request_stop_(std::move(other.request_stop_)),
    driver_(other.driver_),
    statement_policy_(other.statement_policy_),
    registration_(std::move(other.registration_), *this) {
    other.cache_ = nullptr;
    other.io_metrics_ = nullptr;
}

db_pipeline::~db_pipeline() = default;

std::size_t db_pipeline::size() const noexcept {
    return commands_.size();
}

bool db_pipeline::empty() const noexcept {
    return commands_.empty();
}

void db_pipeline::clear() noexcept {
    commands_.clear();
}

void db_pipeline::expire_capability() noexcept {
    // An escaped builder can no longer flush its SQL or bound values.
    commands_ = decltype(commands_){};
    target_ = detail::db_pool_ref_type{};
    cache_ = nullptr;
    io_metrics_ = nullptr;
    options_ = {};
    request_stop_ = {};
}

db_pipeline& db_pipeline::add_command(std::string_view sql, std::span<const db_value> params, bool returns_rows, db_statement_policy policy) {
    registration_.require_active();
    commands_.push_back(detail::db_pipeline_command{detail::prepare_db_statement(sql, params), returns_rows, policy});
    return *this;
}

db_pipeline& db_pipeline::add_command_owned(std::string_view sql, std::span<db_value> params, bool returns_rows, db_statement_policy policy) {
    registration_.require_active();
    commands_.push_back(detail::db_pipeline_command{detail::prepare_db_statement(sql, params), returns_rows, policy});
    return *this;
}

db_pipeline& db_pipeline::query(const db_query& q, std::optional<db_statement_policy> policy) & RUVIA_LIFETIMEBOUND {
    registration_.require_active();
    auto compiled = detail::compile_db_query_plan(q, driver_);
    if (!compiled.statement_.returns_rows()) {
        throw std::invalid_argument("pipeline query requires a statement that returns rows");
    }
    commands_.push_back(detail::db_pipeline_command{detail::prepare_compiled_statement(std::move(compiled)), true, policy.value_or(statement_policy_)});
    return *this;
}

db_pipeline& db_pipeline::execute(const db_query& q, std::optional<db_statement_policy> policy) & RUVIA_LIFETIMEBOUND {
    registration_.require_active();
    auto compiled = detail::compile_db_query_plan(q, driver_);
    if (compiled.statement_.returns_rows()) {
        throw std::invalid_argument("pipeline execute requires a statement without returned rows");
    }
    commands_.push_back(detail::db_pipeline_command{detail::prepare_compiled_statement(std::move(compiled)), false, policy.value_or(statement_policy_)});
    return *this;
}

task<std::vector<db_pipeline_result>> db_pipeline::flush() & {
    registration_.require_active();
    auto cmds = std::move(commands_);
    commands_.clear();
    if (const auto* transaction = std::get_if<std::weak_ptr<detail::db_transaction_state>>(&target_)) {
        return registration_.attach(flush_transaction_task(*transaction, std::move(cmds), options_));
    }
    return registration_.attach(flush_pooled_task(std::get<detail::db_pool_ref_type>(target_), cache_, io_metrics_, options_, request_stop_, std::move(cmds)));
}

task<std::vector<db_pipeline_result>> db_pipeline::flush() && {
    return flush();
}

task<std::vector<db_pipeline_result>> db_pipeline::flush_pooled_task(detail::db_pool_ref_type client, detail::db_query_cache_state* cache, request_io_metrics* io_metrics, operation_options options, stop_token request_stop, std::vector<detail::db_pipeline_command> commands) {
    if (commands.empty()) {
        // No lease acquisition will check the caller or request bounds.
        detail::visit_db_pool(client, [&](const auto& pool) {
            if (pool.closing()) {
                throw pool.closing_error();
            }
            if (options.stop_token_.stop_requested() || request_stop.stop_requested()) {
                throw db_error(backend_error_code::cancelled, pool.config().driver_, "database pipeline cancelled");
            }
            if (operation_deadline(options.timeout_).expired()) {
                throw pool.timed_out();
            }
        });
        co_return std::vector<db_pipeline_result>{};
    }
    detail::db_pipeline_batch batch{.commands_ = commands, .track_cache_writes_ = cache != nullptr};
    std::vector<db_pipeline_result> results;
    std::exception_ptr failure;
    try {
        results = co_await start_linked_operation(options, request_stop, [client, &batch, io_metrics](const operation_options& linked) {
            return detail::visit_db_pool(client, [&](auto& pool) {
                return pool.execute_pipeline(batch, linked, io_metrics);
            });
        });
    } catch (...) {
        failure = std::current_exception();
    }
    detail::db_write_set writes;
    if (cache) {
        try {
            batch.collect_write_tags(writes, detail::db_pool_driver(client));
        } catch (...) {
            detail::fail_db_write_tracking(writes, failure, "collecting writes after failed database pipeline");
        }
        commands.clear();  // Release SQL and bound values before waiting on the cache.
    }
    co_await detail::settle_db_writes(cache, writes, io_metrics, std::move(failure), "invalidating cache after failed database pipeline");
    co_return results;
}

}  // namespace ruvia
