#include "ruvia/db_connection.h"

#include <memory>
#include <stdexcept>
#include <utility>

#include "ruvia/db_pipeline.h"
#include "ruvia/operation_options.h"
#include "sql/transaction/db_transaction_state.h"

namespace ruvia {

db_connection::db_connection(const std::shared_ptr<state_type>& state, operation_options options, db_statement_policy policy) noexcept :
    state_(state),
    options_(std::move(options)),
    statement_policy_(policy) {}

bool db_connection::active() const noexcept {
    const auto state = state_.lock();
    return state != nullptr && state->operation_.active();
}

std::shared_ptr<detail::db_transaction_state> db_connection::lock_state() const {
    auto state = state_.lock();
    if (!state) {
        throw std::logic_error("database connection is not active");
    }
    state->require_active();
    return state;
}

db_driver db_connection::driver() const {
    return lock_state()->query_driver();
}

const worker_ref& db_connection::worker() const& {
    return lock_state()->worker();
}

db_connection db_connection::with_options(operation_options options) const {
    return db_connection(lock_state(), override_operation_options(options_, std::move(options)), statement_policy_);
}

db_connection db_connection::with_statement_policy(db_statement_policy policy) const {
    return db_connection(lock_state(), options_, policy);
}

db_pipeline db_connection::pipeline() const {
    return db_pipeline(lock_state(), options_, statement_policy_);
}

}  // namespace ruvia
