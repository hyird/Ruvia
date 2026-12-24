#include "ruvia/db_transaction.h"

#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/db_pipeline.h"
#include "ruvia/operation_options.h"
#include "sql/query/db_sql_dialect.h"
#include "sql/transaction/db_transaction_state.h"

namespace ruvia {

db_transaction::db_transaction(detail::db_pool_ref_type client, std::size_t slot, operation_options options, detail::db_query_cache_state* cache, db_statement_policy default_policy) :
    state_(std::make_shared<state_type>(state_type::lease_type{client, slot, std::move(options), cache})),
    statement_policy_(default_policy) {}

db_transaction::db_transaction(db_transaction&& other) noexcept = default;

db_transaction::~db_transaction() {
    reset();
}

void db_transaction::reset() noexcept {
    if (state_) {
        // Do not rely on shared_ptr destruction: an executing pipeline may
        // temporarily own a lock. The lease itself is never shared.
        state_->reset();
    }
}

bool db_transaction::active() const noexcept {
    return state_ != nullptr && state_->operation_.active();
}

db_transaction::state_type& db_transaction::state() const {
    if (!state_) {
        throw std::logic_error("database transaction is not active");
    }
    state_->require_active();
    return *state_;
}

void db_transaction::bind_capability_scope(capability_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop) {
    state_->request_link_ = std::move(request_link);
    state_->io_metrics_ = io_metrics;
    state_->request_stop_ = std::move(request_stop);
    state_->registration_.bind(scope, *state_);
}

db_transaction_operations db_transaction::with_options(operation_options options) & {
    (void)state();
    return db_transaction_operations(state_, std::move(options), statement_policy_);
}

db_transaction_operations db_transaction::with_statement_policy(db_statement_policy policy) & {
    (void)state();
    return db_transaction_operations(state_, {}, policy);
}

db_pipeline db_transaction::pipeline(operation_options options) & {
    (void)state();
    return db_pipeline(state_, std::move(options), statement_policy_);
}

db_transaction_operations::db_transaction_operations(const std::shared_ptr<detail::db_transaction_state>& state, operation_options options, db_statement_policy policy) noexcept :
    state_(state),
    options_(std::move(options)),
    statement_policy_(policy) {}

std::shared_ptr<detail::db_transaction_state> db_transaction_operations::lock_state() const {
    auto state = state_.lock();
    if (!state) {
        throw std::logic_error("database transaction is not active");
    }
    state->require_active();
    return state;
}

db_transaction_operations db_transaction_operations::with_options(operation_options options) const {
    return db_transaction_operations(lock_state(), override_operation_options(options_, std::move(options)), statement_policy_);
}

db_transaction_operations db_transaction_operations::with_statement_policy(db_statement_policy policy) const {
    return db_transaction_operations(lock_state(), options_, policy);
}

db_pipeline db_transaction_operations::pipeline(operation_options options) const {
    return db_pipeline(lock_state(), override_operation_options(options_, std::move(options)), statement_policy_);
}

task<void> db_transaction::commit(operation_options options) & {
    auto& current = state();
    return current.registration_.attach(current.start_finish<true>(std::move(options)));
}

task<void> db_transaction::rollback(operation_options options) & {
    auto& current = state();
    return current.registration_.attach(current.start_finish<false>(std::move(options)));
}

task<void> db_transaction::savepoint(std::string_view name, operation_options options) & {
    auto& current = state();
    return current.registration_.attach(current.run_identifier_command("SAVEPOINT ", name, std::move(options), state_type::savepoint_op::create));
}

task<void> db_transaction::rollback_to_savepoint(std::string_view name, operation_options options) & {
    auto& current = state();
    return current.registration_.attach(current.run_identifier_command("ROLLBACK TO SAVEPOINT ", name, std::move(options), state_type::savepoint_op::rollback_to));
}

task<void> db_transaction::release_savepoint(std::string_view name, operation_options options) & {
    auto& current = state();
    return current.registration_.attach(current.run_identifier_command("RELEASE SAVEPOINT ", name, std::move(options), state_type::savepoint_op::release));
}

db_transaction::savepoint_guard::savepoint_guard(state_type& state) noexcept :
    state_(&state) {
    state_->operation_.register_cold_borrow();
}

db_transaction::savepoint_guard::~savepoint_guard() {
    if (state_ != nullptr) {
        state_->operation_.release_cold_borrow();
    }
}

capability_scope& db_transaction::savepoint_guard::scope() const {
    return state_->registration_.scope();
}

db_transaction::savepoint_guard db_transaction::prepare_savepoint(std::string_view name) {
    const auto& policy = detail::sql_dialect_policy(state().query_driver());
    detail::validate_db_identifier(name, policy);
    return savepoint_guard(*state_);
}

task<void> db_transaction::execute_in_savepoint(
    savepoint_guard pending,
    std::string name,
    function_ref<task<void>()> callback,
    operation_options options) {
    struct savepoint_scope_guard final {
        savepoint_scope_guard(state_type& target, std::optional<operation_timeout> timeout, stop_token stop) noexcept :
            state_(target),
            frame_{.parent_ = target.active_savepoint_scope_, .timeout_ = std::move(timeout), .stop_token_ = std::move(stop)} {
            state_.active_savepoint_scope_ = &frame_;
        }
        savepoint_scope_guard(const savepoint_scope_guard&) = delete;
        savepoint_scope_guard& operator=(const savepoint_scope_guard&) = delete;
        ~savepoint_scope_guard() {
            state_.active_savepoint_scope_ = frame_.parent_;
        }

        state_type& state_;
        state_type::savepoint_scope_options frame_;
    };

    // Keep the state borrowed across the callback without taking its
    // operation right: the callback can move the owner and run statements.
    auto& state = *std::exchange(pending.state_, nullptr);
    auto borrow = state_type::operation_guard_type::adopt_cold_borrow(state.operation_);
    const operation_deadline sp_deadline(options.timeout_);
    const auto resolved_timeout = sp_deadline.timeout();
    co_await state.run_identifier_command("SAVEPOINT ", name, operation_options{.timeout_ = resolved_timeout, .stop_token_ = options.stop_token_}, state_type::savepoint_op::create, state_type::statement_context::scoped);
    std::exception_ptr failure;
    {
        savepoint_scope_guard scope_guard(state, resolved_timeout, std::move(options.stop_token_));
        try {
            co_await callback();
            if (state.operation_.active()) {
                co_await state.run_identifier_command("RELEASE SAVEPOINT ", name, {}, state_type::savepoint_op::release, state_type::statement_context::scoped);
            }
            co_return;
        } catch (...) {
            failure = std::current_exception();
        }
    }
    if (state.operation_.active()) {
        bool recovered = false;
        try {
            co_await state.recover_savepoint(name);
            recovered = true;
        } catch (...) {
            // Preserve the callback or RELEASE failure, not the recovery error.
        }
        if (!recovered && state.operation_.active()) {
            if (auto cleanup = state.retire_after_savepoint_failure(borrow, failure)) {
                co_await std::move(*cleanup);
            }
        }
    }
    std::rethrow_exception(failure);
}

}  // namespace ruvia
