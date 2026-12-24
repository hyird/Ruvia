#include "ruvia/db_session.h"

#include <memory>
#include <stdexcept>
#include <utility>

#include "ruvia/db_pipeline.h"
#include "ruvia/operation_options.h"
#include "sql/transaction/db_transaction_state.h"

namespace ruvia {

db_session::db_session(const std::shared_ptr<state_type>& state, db_statement_policy policy) noexcept :
    state_(state),
    statement_policy_(policy) {}

bool db_session::active() const noexcept {
    return state_->operation_.active();
}

db_session::state_type& db_session::state() const {
    state_->require_active();
    return *state_;
}

db_session_operations db_session::with_options(operation_options options) & {
    (void)state();
    return db_session_operations(state_, std::move(options), statement_policy_);
}

db_session_operations db_session::with_statement_policy(db_statement_policy policy) & {
    (void)state();
    return db_session_operations(state_, {}, policy);
}

db_pipeline db_session::pipeline(operation_options options) & {
    (void)state();
    return db_pipeline(state_, std::move(options), statement_policy_);
}

db_session_operations::db_session_operations(const std::shared_ptr<detail::db_transaction_state>& state, operation_options options, db_statement_policy policy) noexcept :
    state_(state),
    options_(std::move(options)),
    statement_policy_(policy) {}

std::shared_ptr<detail::db_transaction_state> db_session_operations::lock_state() const {
    auto state = state_.lock();
    if (!state) {
        throw std::logic_error("database session is not active");
    }
    state->require_active();
    return state;
}

db_session_operations db_session_operations::with_options(operation_options options) const {
    return db_session_operations(lock_state(), override_operation_options(options_, std::move(options)), statement_policy_);
}

db_session_operations db_session_operations::with_statement_policy(db_statement_policy policy) const {
    return db_session_operations(lock_state(), options_, policy);
}

db_pipeline db_session_operations::pipeline(operation_options options) const {
    return db_pipeline(lock_state(), override_operation_options(options_, std::move(options)), statement_policy_);
}

}  // namespace ruvia
