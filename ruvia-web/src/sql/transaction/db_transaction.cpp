#include "ruvia/db_transaction.h"

#include <cstddef>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/db_pipeline.h"
#include "ruvia/failure_report.h"
#include "ruvia/operation_options.h"
#include "sql/query/db_sql_dialect.h"
#include "sql/transaction/db_transaction_state.h"

namespace ruvia {

db_transaction::db_transaction(const std::shared_ptr<state_type>& state, operation_options options, db_statement_policy policy) noexcept :
    state_(state),
    options_(std::move(options)),
    statement_policy_(policy) {}

bool db_transaction::active() const noexcept {
    const auto state = state_.lock();
    return state != nullptr && state->operation_.active();
}

std::shared_ptr<detail::db_transaction_state> db_transaction::lock_state() const {
    auto state = state_.lock();
    if (!state) {
        throw std::logic_error("database transaction is not active");
    }
    state->require_active();
    return state;
}

db_driver db_transaction::driver() const {
    return lock_state()->query_driver();
}

const worker_ref& db_transaction::worker() const& {
    return lock_state()->worker();
}

db_transaction db_transaction::with_options(operation_options options) const {
    return db_transaction(lock_state(), override_operation_options(options_, std::move(options)), statement_policy_);
}

db_transaction db_transaction::with_statement_policy(db_statement_policy policy) const {
    return db_transaction(lock_state(), options_, policy);
}

db_pipeline db_transaction::pipeline() const {
    return db_pipeline(lock_state(), options_, statement_policy_);
}

task<void> db_transaction::commit(operation_options options) const {
    const auto current = lock_state();
    return current->registration_.attach(current->start_finish<true>(override_operation_options(options_, std::move(options))));
}

task<void> db_transaction::rollback(operation_options options) const {
    const auto current = lock_state();
    return current->registration_.attach(current->start_finish<false>(override_operation_options(options_, std::move(options))));
}

task<void> db_transaction::savepoint(std::string_view name, operation_options options) const {
    const auto current = lock_state();
    return current->registration_.attach(current->run_identifier_command("SAVEPOINT ", name, override_operation_options(options_, std::move(options)), state_type::savepoint_op::create));
}

task<void> db_transaction::rollback_to_savepoint(std::string_view name, operation_options options) const {
    const auto current = lock_state();
    return current->registration_.attach(current->run_identifier_command("ROLLBACK TO SAVEPOINT ", name, override_operation_options(options_, std::move(options)), state_type::savepoint_op::rollback_to));
}

task<void> db_transaction::release_savepoint(std::string_view name, operation_options options) const {
    const auto current = lock_state();
    return current->registration_.attach(current->run_identifier_command("RELEASE SAVEPOINT ", name, override_operation_options(options_, std::move(options)), state_type::savepoint_op::release));
}

db_transaction::savepoint_guard::savepoint_guard(std::shared_ptr<state_type> state) noexcept :
    state_(std::move(state)) {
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

db_transaction::savepoint_guard db_transaction::prepare_savepoint(std::string_view name) const {
    auto current = lock_state();
    const auto& policy = detail::sql_dialect_policy(current->query_driver());
    detail::validate_db_identifier(name, policy);
    return savepoint_guard(std::move(current));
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
            // An out-of-order exit invalidates the entire chain. Descendants
            // must never restore a pointer to a callback frame that has left.
            state_.active_savepoint_scope_ = overlaps() ? nullptr : frame_.parent_;
        }

        [[nodiscard]] bool overlaps() const noexcept {
            return state_.active_savepoint_scope_ != &frame_ || (!state_.operation_.active() && !state_.operation_.finished());
        }

        state_type& state_;
        state_type::savepoint_scope_options frame_;
    };

    auto owned_state = std::move(pending.state_);
    auto& state = *owned_state;
    auto borrow = state_type::operation_guard_type::adopt_cold_borrow(state.operation_);
    const operation_deadline sp_deadline(options.timeout_);
    const auto resolved_timeout = sp_deadline.timeout();
    co_await state.run_identifier_command("SAVEPOINT ", name, operation_options{.timeout_ = resolved_timeout, .stop_token_ = options.stop_token_}, state_type::savepoint_op::create, state_type::statement_context::scoped);
    std::exception_ptr failure;
    bool overlap = false;
    {
        savepoint_scope_guard scope_guard(state, resolved_timeout, std::move(options.stop_token_));
        try {
            co_await callback();
            if (scope_guard.overlaps()) {
                throw std::logic_error("database savepoint callback exited with an overlapping operation");
            }
            if (state.operation_.active()) {
                co_await state.run_identifier_command("RELEASE SAVEPOINT ", name, {}, state_type::savepoint_op::release, state_type::statement_context::scoped);
            }
            co_return;
        } catch (...) {
            failure = std::current_exception();
            overlap = scope_guard.overlaps();
        }
    }
    // Rolling back or releasing an ancestor would also invalidate the
    // descendant's savepoint. Only the current slot owner may retire it.
    if (overlap) {
        if (state.operation_.active()) {
            co_await state.retire_after_savepoint_failure(borrow, failure);
        } else if (!state.operation_.finished()) {
            state.savepoint_exit_failure_ = failure;
        }
    } else if (state.operation_.active()) {
        bool recovered = false;
        try {
            co_await state.recover_savepoint(name);
            recovered = true;
        } catch (const std::bad_alloc&) {
            report_unhandled_failure("recovering database savepoint", std::current_exception());
        } catch (...) {
            // Preserve the callback or RELEASE failure, not the recovery error.
        }
        if (!recovered && state.operation_.active()) {
            co_await state.retire_after_savepoint_failure(borrow, failure);
        }
    }
    std::rethrow_exception(failure);
}

}  // namespace ruvia
