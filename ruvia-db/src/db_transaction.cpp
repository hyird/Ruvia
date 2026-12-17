#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "db_pool.h"
#include "db_query_cache.h"
#include "db_query_plan.h"
#include "db_query_storage.h"
#include "db_sql_dialect.h"
#include "ruvia/db_executor.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/failure_report.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/worker_timer.h"

// An open transaction: it owns a pooled connection until commit, rollback, or
// destruction. An uncommitted transaction dropped while its connection is clean
// and idle schedules asynchronous ROLLBACK cleanup on its pool before return.

namespace ruvia {
namespace {

// A database stream or transaction owns one pool lease. Cold guards only
// register lifetime obligations that forbid destroying their owner; they do
// not reserve the operation right. Operating is the sole state that grants
// that right. Closed and Failed are terminal states so a failed lease can
// never be reused accidentally.
template <typename payload>
class db_operation_guard;

template <typename payload>
class db_operation_state final {
public:
    struct closed_type final {};
    struct failed_type final {};

    struct active_type final {
        payload payload_;
    };

    struct operating_type final {
        payload payload_;
    };

    db_operation_state() noexcept = default;

    explicit db_operation_state(payload payload_value) noexcept :
        state_(std::in_place_type<active_type>, std::move(payload_value)) {
        static_assert(std::is_nothrow_move_constructible_v<payload>);
    }

    db_operation_state(const db_operation_state&) = delete;
    db_operation_state& operator=(const db_operation_state&) = delete;
    ~db_operation_state() {
        reset();
    }

    db_operation_state(db_operation_state&&) = delete;
    db_operation_state& operator=(db_operation_state&&) = delete;

    [[nodiscard]] bool active() const noexcept {
        return std::holds_alternative<active_type>(state_);
    }

    [[nodiscard]] bool finished() const noexcept {
        return std::holds_alternative<closed_type>(state_) || std::holds_alternative<failed_type>(state_);
    }
    // Preparation only borrows immutable connection and resource metadata. It
    // never grants the operation right, even while another task holds it.
    [[nodiscard]] const payload& preparation_payload() const {
        if (const auto* active = std::get_if<active_type>(&state_); active != nullptr) {
            return active->payload_;
        }
        if (const auto* operating = std::get_if<operating_type>(&state_); operating != nullptr) {
            return operating->payload_;
        }
        throw std::logic_error("database resource is not active");
    }

    void reset() noexcept {
        if (cold_borrows_ != 0 || std::holds_alternative<operating_type>(state_)) {
            // Destroying the database owner while any operation borrows it would
            // leave that coroutine with a dangling owner, even before start().
            std::terminate();
        }
        if (auto* active = std::get_if<active_type>(&state_); active != nullptr) {
            active->payload_.abort();
        }
        state_.template emplace<closed_type>();
    }

    [[nodiscard]] std::optional<payload> release_active() noexcept {
        if (cold_borrows_ != 0 || std::holds_alternative<operating_type>(state_)) {
            std::terminate();
        }
        if (auto* active = std::get_if<active_type>(&state_); active != nullptr) {
            std::optional<payload> extracted(std::move(active->payload_));
            state_.template emplace<closed_type>();
            return extracted;
        }
        state_.template emplace<closed_type>();
        return std::nullopt;
    }

    void register_cold_borrow() noexcept {
        ++cold_borrows_;
    }

    void release_cold_borrow() noexcept {
        if (cold_borrows_ == 0) {
            std::terminate();
        }
        --cold_borrows_;
    }

private:
    friend class db_operation_guard<payload>;

    void start() {
        auto* active = std::get_if<active_type>(&state_);
        if (active == nullptr) {
            throw std::logic_error(std::holds_alternative<operating_type>(state_) ? "database operation is already in progress" : "database resource is not active");
        }
        if (cold_borrows_ == 0) {
            std::terminate();
        }
        --cold_borrows_;
        payload payload_value(std::move(active->payload_));
        state_.template emplace<operating_type>(std::move(payload_value));
    }

    [[nodiscard]] payload& operation_payload() noexcept {
        auto* operating = std::get_if<operating_type>(&state_);
        if (operating == nullptr) {
            std::terminate();
        }
        return operating->payload_;
    }

    void finish_active() noexcept {
        if (!std::holds_alternative<operating_type>(state_)) {
            std::terminate();
        }
        auto& operating = std::get<operating_type>(state_);
        payload payload_value(std::move(operating.payload_));
        state_.template emplace<active_type>(std::move(payload_value));
    }

    void finish_closed() noexcept {
        if (!std::holds_alternative<operating_type>(state_)) {
            std::terminate();
        }
        state_.template emplace<closed_type>();
    }

    void finish_failed() noexcept {
        if (!std::holds_alternative<operating_type>(state_)) {
            std::terminate();
        }
        state_.template emplace<failed_type>();
    }

    std::variant<closed_type, active_type, operating_type, failed_type> state_{};
    std::size_t cold_borrows_{0};
};

// One operation on a db_operation_state. Construction only registers a cold
// lifetime borrow. start() acquires the exclusive lease when the coroutine
// actually begins. Dropping a cold guard unregisters only its own borrow;
// destroying a started guard without naming an ending fails the lease.
template <typename payload>
class db_operation_guard final {
public:
    using state_type = db_operation_state<payload>;

    explicit db_operation_guard(state_type& state_value) noexcept :
        state_(&state_value) {
        state_->register_cold_borrow();
    }

    [[nodiscard]] static db_operation_guard adopt_cold_borrow(state_type& state_value) noexcept {
        return db_operation_guard(adopt_tag{}, state_value);
    }

    db_operation_guard(const db_operation_guard&) = delete;
    db_operation_guard& operator=(const db_operation_guard&) = delete;
    db_operation_guard(db_operation_guard&& other) noexcept :
        state_(std::exchange(other.state_, nullptr)),
        started_(std::exchange(other.started_, false)) {}
    db_operation_guard& operator=(db_operation_guard&&) = delete;

    ~db_operation_guard() {
        if (state_ != nullptr) {
            if (started_) {
                state_->finish_failed();
            } else {
                state_->release_cold_borrow();
            }
        }
    }

    void start() {
        state_->start();
        started_ = true;
    }

    [[nodiscard]] bool finished() const noexcept {
        return state_ != nullptr && state_->finished();
    }
    [[nodiscard]] payload& lease() noexcept {
        if (state_ == nullptr || !started_) {
            std::terminate();
        }
        return state_->operation_payload();
    }

    void finish_active() noexcept {
        state_->finish_active();
        state_ = nullptr;
    }

    void finish_closed() noexcept {
        state_->finish_closed();
        state_ = nullptr;
    }

    void finish_failed() noexcept {
        state_->finish_failed();
        state_ = nullptr;
    }

private:
    struct adopt_tag final {};

    db_operation_guard(adopt_tag, state_type& state_value) noexcept :
        state_(&state_value) {}

    state_type* state_;
    bool started_{false};
};

class transaction_linked_options final {
public:
    transaction_linked_options(std::optional<operation_timeout> timeout, std::span<const stop_token> tokens) :
        group_(tokens),
        options_{.timeout_ = std::move(timeout), .stop_token_ = group_.token()} {}
    transaction_linked_options(const transaction_linked_options&) = delete;
    transaction_linked_options& operator=(const transaction_linked_options&) = delete;

    [[nodiscard]] const operation_options& options() const& noexcept RUVIA_LIFETIMEBOUND {
        return options_;
    }
    const operation_options& options() const&& = delete;

private:
    stop_group group_;
    operation_options options_;
};

// 事务与流共用逐次准入：预算只能收紧，已停止的用户token不触及连接。
template <typename guard_type>
[[nodiscard]] linked_operation_options admit_db_operation(guard_type& operation, operation_options overrides, const stop_token& request_stop = {}) {
    const bool replaces_user_stop = overrides.stop_token_.has_state();
    auto effective = override_operation_options(operation.lease().options_, std::move(overrides));
    if (effective.stop_token_.stop_requested() || (replaces_user_stop && request_stop.stop_requested())) {
        const auto driver = detail::db_pool_driver(operation.lease().client_);
        operation.finish_active();
        throw db_error(backend_error_code::cancelled, driver, "database operation cancelled");
    }
    try {
        // 未替换用户token时，继承token已包含请求stop，不能重复分配链接。
        return linked_operation_options(effective, replaces_user_stop ? request_stop : stop_token{});
    } catch (...) {
        operation.lease().abort();
        throw;
    }
}

template <typename savepoint_scope_type, typename guard_type>
[[nodiscard]] transaction_linked_options admit_transaction_operation(const savepoint_scope_type* savepoint_scope, guard_type& operation, operation_options overrides, const stop_token& request_stop, bool recovering_savepoint = false) {
    const auto& base_options = operation.lease().options_;
    if (base_options.stop_token_.stop_requested() || request_stop.stop_requested() || overrides.stop_token_.stop_requested()) {
        const auto driver = detail::db_pool_driver(operation.lease().client_);
        operation.finish_active();
        throw db_error(backend_error_code::cancelled, driver, "database operation cancelled");
    }
    for (const auto* scope = savepoint_scope; scope != nullptr; scope = scope->parent_) {
        if (scope->stop_token_.stop_requested()) {
            const auto driver = detail::db_pool_driver(operation.lease().client_);
            operation.finish_active();
            throw db_error(backend_error_code::cancelled, driver, "database operation cancelled");
        }
    }
    const bool outer_lease_expired = operation_deadline(base_options.timeout_).expired();
    bool expired = recovering_savepoint && outer_lease_expired;
    if (!outer_lease_expired) {
        expired = overrides.timeout_.has_value() && operation_deadline(overrides.timeout_).expired();
        for (const auto* scope = savepoint_scope; !expired && scope != nullptr; scope = scope->parent_) {
            expired = scope->timeout_.has_value() && operation_deadline(scope->timeout_).expired();
        }
    }
    if (expired) {
        const auto driver = detail::db_pool_driver(operation.lease().client_);
        operation.finish_active();
        throw db_error(backend_error_code::timeout, driver, "database operation timed out");
    }
    operation_options merged{.timeout_ = base_options.timeout_};
    for (const auto* scope = savepoint_scope; scope != nullptr; scope = scope->parent_) {
        if (scope->timeout_.has_value()) {
            merged = override_operation_options(merged, operation_options{.timeout_ = scope->timeout_});
        }
    }
    if (overrides.timeout_.has_value()) {
        merged = override_operation_options(merged, operation_options{.timeout_ = overrides.timeout_});
    }
    try {
        std::array<stop_token, 8> inline_tokens{};
        std::size_t count = 0;
        std::vector<stop_token> heap_tokens;
        const auto push_token = [&](const stop_token& tok) {
            if (!tok.has_state()) {
                return;
            }
            if (heap_tokens.empty()) {
                if (count < inline_tokens.size()) {
                    inline_tokens[count++] = tok;
                    return;
                }
                heap_tokens.assign(inline_tokens.begin(), inline_tokens.end());
            }
            heap_tokens.push_back(tok);
        };
        if (overrides.stop_token_.has_state()) {
            push_token(overrides.stop_token_);
            push_token(request_stop);
        } else {
            push_token(base_options.stop_token_);
        }
        for (const auto* scope = savepoint_scope; scope != nullptr; scope = scope->parent_) {
            push_token(scope->stop_token_);
        }
        const auto span = heap_tokens.empty() ? std::span<const stop_token>(inline_tokens.data(), count) : std::span<const stop_token>(heap_tokens);
        return transaction_linked_options(std::move(merged.timeout_), span);
    } catch (...) {
        auto* cache = operation.lease().cache_;
        auto committed = std::move(operation.lease().committed_writes_);
        operation.lease().abort();
        operation.finish_failed();
        if (cache != nullptr && !committed.empty()) {
            cache->schedule_invalidate_writes(std::move(committed));
        }
        throw;
    }
}

// MariaDB compares savepoint names as system identifiers, not with the
// connection collation. Since 11.5 the identifier collation preserves accents.
// Both utf8mb3 collations use UCS-2 sort weights; converting those weights
// back to UTF-8 lets their ASCII keys share the round-trip-free path below.
constexpr std::string_view maria_savepoint_key_sql =
    "SELECT CONVERT(CONVERT(COALESCE("
    "/*M!110500 WEIGHT_STRING(name COLLATE utf8mb3_general1400_as_ci), */ "
    "WEIGHT_STRING(name COLLATE utf8mb3_general_ci)) USING ucs2) USING utf8mb4) "
    "FROM (SELECT CONVERT(? USING utf8mb3) AS name) AS savepoint_name LIMIT 1";

void apply_savepoint_transition(std::vector<std::string>& savepoints, std::string name, auto sp_op, db_driver driver) {
    using op_type = decltype(sp_op);
    const bool maria = driver == db_driver::mariadb;
    if (!maria && sp_op == op_type::create) {
        savepoints.emplace_back(std::move(name));
        return;
    }
    for (std::size_t i = savepoints.size(); i > 0; --i) {
        const auto& saved = savepoints[i - 1];
        if (saved == name) {
            if (sp_op == op_type::create) {
                savepoints.erase(savepoints.begin() + static_cast<std::ptrdiff_t>(i - 1));
                break;
            }
            const auto erase_from = sp_op == op_type::rollback_to ? i : i - 1;
            savepoints.erase(savepoints.begin() + static_cast<std::ptrdiff_t>(erase_from), savepoints.end());
            return;
        }
    }
    if (sp_op == op_type::create) {
        savepoints.emplace_back(std::move(name));
    }
}

enum class unclaimed_failure_settlement : bool {
    keep_active,
    retire_lease,
};

task<void> invalidate_after_failure(task<void> cleanup, std::exception_ptr failure, const char* context) {
    try {
        co_await std::move(cleanup);
    } catch (...) {
        report_unhandled_failure(context, std::current_exception());
    }
    std::rethrow_exception(failure);
}

std::optional<task<void>> settle_failed_transaction(auto& operation, request_io_metrics* io_metrics, std::exception_ptr failure, const char* context = "invalidating cache after failed transaction statement") {
    auto* cache = operation.lease().cache_;
    auto committed = std::move(operation.lease().committed_writes_);
    operation.finish_failed();
    if (cache != nullptr && !committed.empty()) {
        try {
            return invalidate_after_failure(cache->invalidate_committed_writes(committed, io_metrics), failure, context);
        } catch (...) {
            report_unhandled_failure(context, std::current_exception());
        }
    }
    std::rethrow_exception(failure);
}

std::optional<task<void>> settle_transaction_statement(
    auto& operation,
    const detail::db_transaction_statement& transaction,
    request_io_metrics* io_metrics,
    std::exception_ptr failure,
    unclaimed_failure_settlement on_unclaimed = unclaimed_failure_settlement::keep_active) {
    if (!failure) {
        operation.finish_active();
        return std::nullopt;
    }
    using lease_state = detail::db_transaction_statement::lease_state;
    switch (transaction.state()) {
        case lease_state::unclaimed:
            if (on_unclaimed == unclaimed_failure_settlement::keep_active) {
                operation.finish_active();
                std::rethrow_exception(failure);
            }
            operation.lease().abort();
            break;
        case lease_state::retained:
            operation.finish_active();
            std::rethrow_exception(failure);
        case lease_state::delivered:
            // The server succeeded, but local result processing failed.
            operation.lease().abort();
            break;
        case lease_state::returned:
            break;
        case lease_state::in_pool:
            std::terminate();
    }
    return settle_failed_transaction(operation, io_metrics, std::move(failure));
}

detail::db_transaction_statement transaction_statement(auto& lease, bool track = true) {
    return {lease.slot_, lease.savepoints_.empty() ? detail::db_transaction_recovery::retire_lease : detail::db_transaction_recovery::recover_at_savepoint, lease.cache_ && track ? &lease.writes_ : nullptr, lease.committed_writes_};
}

}  // namespace

struct db_transaction::state_type final {
    struct lease_type final {
        lease_type(detail::db_pool_ref_type client, std::size_t slot, operation_options options, detail::db_query_cache_state* cache = nullptr) noexcept :
            client_(client),
            slot_(slot),
            options_(std::move(options)),
            cache_(cache) {}

        void abort() noexcept {
            detail::visit_db_pool<detail::db_pool_missing::ignore>(client_, [&](auto& client) noexcept {
                client.abort_transaction(slot_);
            });
        }

        void schedule_rollback_cleanup() noexcept {
            detail::visit_db_pool<detail::db_pool_missing::ignore>(client_, [&](auto& client) noexcept {
                client.schedule_transaction_rollback(slot_, cache_, std::move(committed_writes_));
            });
        }

        detail::db_pool_ref_type client_;
        std::size_t slot_;
        operation_options options_;
        std::vector<std::string> savepoints_{};
        detail::db_write_set writes_;
        detail::db_write_set committed_writes_{};
        detail::db_query_cache_state* cache_{nullptr};
    };

    using operation_state_type = db_operation_state<lease_type>;
    using operation_guard_type = db_operation_guard<lease_type>;

    struct savepoint_scope_options final {
        const savepoint_scope_options* parent_{nullptr};
        std::optional<operation_timeout> timeout_{};
        stop_token stop_token_{};
    };

    state_type(db_transaction& owner, lease_type lease) noexcept :
        owner_(&owner),
        operation_(std::move(lease)) {}

    // A transaction never uses the shared query cache: its reads may include its
    // own uncommitted writes, which must neither be published nor be replaced by
    // rows cached outside the transaction.
    [[nodiscard]] detail::db_query_backend query_backend(const lease_type& lease) const noexcept {
        return detail::db_query_backend{lease.client_, owner_->io_metrics_};
    }

    template <bool with_count>
    static task<detail::db_query_result<with_count>> query_plan_prepared(state_type& state, detail::db_query_plan plan, detail::db_query_backend backend, operation_guard_type pending, operation_options options, stop_token request_stop, db_statement_policy policy);
    // `io_metrics` is the request's counter block, or null outside a request.
    template <typename result_type, bool exec_statement>
    static task<result_type> statement_task(state_type& state, detail::prepared_db_statement statement, db_statement_policy policy, request_io_metrics* io_metrics, operation_guard_type pending, operation_options options, stop_token request_stop, savepoint_op sp_op, std::string savepoint_name, statement_context context);
    template <bool commit_lease>
    static task<void> finish_task(state_type& state, request_io_metrics* io_metrics, operation_guard_type pending, operation_options options, stop_token request_stop);
    [[nodiscard]] static task<void> recover_savepoint(state_type& state, std::string_view name);
    [[nodiscard]] static std::optional<task<void>> retire_after_savepoint_failure(state_type& state, operation_guard_type& operation, std::exception_ptr failure);

    db_transaction* owner_;
    operation_state_type operation_;
    const savepoint_scope_options* active_savepoint_scope_{nullptr};
};

db_transaction::savepoint_guard::savepoint_guard(state_type& state) noexcept :
    state_(&state) {
    state_->operation_.register_cold_borrow();
}

db_transaction::savepoint_guard::~savepoint_guard() {
    if (state_ != nullptr) {
        state_->operation_.release_cold_borrow();
    }
}

db_transaction::db_transaction(detail::db_pool_ref_type client, std::size_t slot, operation_options options, detail::db_query_cache_state* cache, db_statement_policy default_policy) :
    state_(std::make_shared<state_type>(*this, state_type::lease_type{client, slot, std::move(options), cache})),
    statement_policy_(default_policy) {}

db_transaction::db_transaction(db_transaction&& other) noexcept :
    request_link_(std::move(other.request_link_)),
    state_(std::move(other.state_)),
    io_metrics_(other.io_metrics_),
    request_stop_(std::move(other.request_stop_)),
    statement_policy_(other.statement_policy_),
    registration_(std::move(other.registration_), *this) {
    if (other.option_borrows_ != 0) {
        std::terminate();
    }
    if (state_ != nullptr) {
        state_->owner_ = this;
    }
}

db_transaction::~db_transaction() {
    if (option_borrows_ != 0) {
        std::terminate();
    }
    reset();
}

db_transaction_operations db_transaction::with_options(operation_options options) & {
    registration_.require_active();
    return db_transaction_operations(*this, std::move(options), statement_policy_);
}

db_transaction_operations db_transaction::with_statement_policy(db_statement_policy policy) & {
    registration_.require_active();
    return db_transaction_operations(*this, operation_options{}, policy);
}

db_pipeline db_transaction::pipeline(operation_options options) & {
    registration_.require_active();
    if (!active()) {
        throw std::logic_error("database transaction is not active");
    }
    return db_pipeline(*this, std::move(options), statement_policy_);
}

db_pipeline db_transaction_operations::pipeline(operation_options options) const {
    registration_.require_active();
    if (!transaction_->active()) {
        throw std::logic_error("database transaction is not active");
    }
    return db_pipeline(*transaction_, override_operation_options(options_, std::move(options)), statement_policy_);
}

bool db_transaction::active() const noexcept {
    return state_ != nullptr && state_->operation_.active();
}

void db_transaction::bind_capability_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop) {
    request_link_ = std::move(request_link);
    io_metrics_ = io_metrics;
    request_stop_ = std::move(request_stop);
    registration_.bind(scope, *this);
}

void db_transaction::expire_capability() noexcept {
    reset();
}

db_driver db_transaction::query_driver() const {
    registration_.require_active();
    return detail::db_pool_driver(state_->operation_.preparation_payload().client_);
}

task<db_rows> db_transaction::query_task(const db_query& query, operation_options options, std::optional<db_statement_policy> policy) {
    registration_.require_active();
    if (query.cache_enabled().value_or(false)) {
        throw std::logic_error("database query cache cannot be used inside a transaction");
    }
    const auto backend = state_->query_backend(state_->operation_.preparation_payload());
    auto plan = detail::db_query_plan::prepare(query, nullptr, backend);
    state_type::operation_guard_type operation(state_->operation_);
    return state_type::query_plan_prepared<false>(*state_, std::move(plan), backend, std::move(operation), std::move(options), request_stop_, policy.value_or(statement_policy_));
}

task<std::pair<db_rows, std::uint64_t>> db_transaction::query_and_count_task(const db_query& query, const db_query& count, operation_options options, std::optional<db_statement_policy> policy) {
    registration_.require_active();
    if (query.cache_enabled().value_or(false) || count.cache_enabled().value_or(false)) {
        throw std::logic_error("database query cache cannot be used inside a transaction");
    }
    const auto backend = state_->query_backend(state_->operation_.preparation_payload());
    auto plan = detail::db_query_plan::prepare(query, &count, backend);
    state_type::operation_guard_type operation(state_->operation_);
    return state_type::query_plan_prepared<true>(*state_, std::move(plan), backend, std::move(operation), std::move(options), request_stop_, policy.value_or(statement_policy_));
}

template <bool with_count>
task<detail::db_query_result<with_count>> db_transaction::state_type::query_plan_prepared(state_type& state, detail::db_query_plan plan, detail::db_query_backend backend, operation_guard_type pending, operation_options options, stop_token request_stop, db_statement_policy policy) {
    operation_guard_type operation(std::move(pending));
    operation.start();
    auto linked = admit_transaction_operation(state.active_savepoint_scope_, operation, std::move(options), request_stop);
    auto transaction = transaction_statement(operation.lease());
    std::optional<detail::db_query_result<with_count>> result;
    std::exception_ptr failure;
    try {
        result.emplace(co_await detail::execute_db_query_plan<with_count>(std::move(plan), backend, linked.options(), &transaction, policy));
    } catch (...) {
        failure = std::current_exception();
    }
    if (auto cleanup = settle_transaction_statement(operation, transaction, backend.io_metrics_, failure, unclaimed_failure_settlement::retire_lease)) {
        co_await std::move(*cleanup);
    }
    co_return std::move(*result);
}

template <typename result_type, bool exec_statement>
task<result_type> db_transaction::run_statement(detail::prepared_db_statement statement, db_statement_policy policy, operation_options options, savepoint_op sp_op, std::string savepoint_name, statement_context context) {
    state_type::operation_guard_type operation(state_->operation_);
    auto task_value = state_type::statement_task<result_type, exec_statement>(*state_, std::move(statement), policy, io_metrics_, std::move(operation), std::move(options), request_stop_, sp_op, std::move(savepoint_name), context);
    return context == statement_context::attached ? registration_.attach(std::move(task_value)) : std::move(task_value);
}

template <typename result_type, bool exec_statement>
task<result_type> db_transaction::state_type::statement_task(state_type& state, detail::prepared_db_statement statement, db_statement_policy policy, request_io_metrics* io_metrics, operation_guard_type pending, operation_options options, stop_token request_stop, savepoint_op sp_op, std::string savepoint_name, statement_context context) {
    scoped_request_io_timer timer(io_metrics, "db");
    operation_guard_type operation(std::move(pending));
    operation.start();
    const bool recovering_savepoint = context == statement_context::savepoint_recovery;
    const auto* savepoint_scope = recovering_savepoint ? nullptr : state.active_savepoint_scope_;
    auto linked = admit_transaction_operation(savepoint_scope, operation, std::move(options), request_stop, recovering_savepoint);
    auto& lease_value = operation.lease();
    auto transaction = transaction_statement(lease_value, sp_op == savepoint_op::none);
    std::optional<std::conditional_t<std::is_void_v<result_type>, bool, result_type>> result;
    std::exception_ptr failure;
    try {
        if constexpr (exec_statement) {
            auto driver = db_driver::unspecified;
            std::optional<operation_options> savepoint_budget;
            if (sp_op != savepoint_op::none) {
                driver = detail::db_pool_driver(lease_value.client_);
                if (driver == db_driver::mariadb && (sp_op == savepoint_op::create || transaction.recovery_ == detail::db_transaction_recovery::recover_at_savepoint)) {
                    if (std::ranges::any_of(savepoint_name, [](unsigned char ch) {
                        return ch >= 0x80;
                    })) {
                        const operation_deadline deadline(linked.options().timeout_);
                        std::vector<db_value> key_params;
                        key_params.emplace_back(std::string_view(savepoint_name));
                        savepoint_budget.emplace(detail::db_remaining_options(linked.options(), deadline));
                        const auto keys = co_await detail::visit_db_pool(lease_value.client_, [&](auto& client) {
                            return client.query_on_transaction_slot(transaction, {std::string(maria_savepoint_key_sql), std::move(key_params)}, *savepoint_budget, db_statement_policy::unnamed_one_shot);
                        });
                        const auto key = detail::db_result_access::single_field(keys).raw_text();
                        if (!key) {
                            throw conversion_error(conversion_error::code_type::unexpected_null, "database savepoint sort key is NULL");
                        }
                        savepoint_name.assign(*key);
                        if (savepoint_budget->stop_token_.stop_requested()) {
                            throw db_error(backend_error_code::cancelled, driver, "database operation cancelled");
                        }
                        if (deadline.expired()) {
                            throw db_error(backend_error_code::timeout, driver, "database operation timed out");
                        }
                        savepoint_budget->timeout_ = deadline.timeout();
                    } else {
                        for (char& ch : savepoint_name) {
                            if (ch >= 'a' && ch <= 'z') {
                                ch = static_cast<char>(ch - 'a' + 'A');
                            }
                        }
                    }
                }
            }
            auto result_value = co_await detail::visit_db_pool(lease_value.client_, [&](auto& client) {
                return client.execute_on_transaction_slot(transaction, std::move(statement), savepoint_budget ? *savepoint_budget : linked.options(), policy);
            });
            if (sp_op != savepoint_op::none) {
                apply_savepoint_transition(lease_value.savepoints_, std::move(savepoint_name), sp_op, driver);
            }
            if constexpr (!std::is_void_v<result_type>) {
                result.emplace(std::move(result_value));
            }
        } else {
            auto rows = co_await detail::visit_db_pool(lease_value.client_, [&](auto& client) {
                return client.query_on_transaction_slot(transaction, std::move(statement), linked.options(), policy);
            });
            if constexpr (std::is_same_v<result_type, bool>) {
                result = detail::db_result_access::single_field(rows).template as<bool>();
                if (!result) {
                    throw conversion_error(conversion_error::code_type::unexpected_null, "database boolean scalar is NULL");
                }
            } else if constexpr (!std::is_void_v<result_type>) {
                result.emplace(std::move(rows));
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }
    if (auto cleanup = settle_transaction_statement(operation, transaction, io_metrics, failure)) {
        co_await std::move(*cleanup);
    }
    if constexpr (!std::is_void_v<result_type>) {
        co_return std::move(*result);
    }
}

template <bool commit_lease>
task<void> db_transaction::state_type::finish_task(state_type& state, request_io_metrics* io_metrics, operation_guard_type pending, operation_options options, stop_token request_stop) {
    scoped_request_io_timer timer(io_metrics, "db");
    operation_guard_type operation(std::move(pending));
    operation.start();
    auto linked = admit_transaction_operation(state.active_savepoint_scope_, operation, std::move(options), request_stop);
    auto& lease_value = operation.lease();
    auto ledger = transaction_statement(lease_value);
    std::exception_ptr failure;
    bool finish_started = false;
    try {
        auto finish = detail::visit_db_pool(lease_value.client_, [&](auto& client) {
            return commit_lease ? client.commit_transaction(lease_value.slot_, linked.options()) : client.rollback_transaction(lease_value.slot_, linked.options());
        });
        finish_started = true;
        co_await std::move(finish);
    } catch (...) {
        failure = std::current_exception();
        if (!finish_started) {
            lease_value.abort();
        }
    }
    if (failure != nullptr) {
        if constexpr (commit_lease) {
            if (finish_started && detail::is_ambiguous_db_commit_failure(failure)) {
                ledger.record_boundary(false);
            }
        } else {
            ledger.discard_pending();
        }
        if (auto cleanup = settle_failed_transaction(operation, io_metrics, failure, "invalidating cache after failed transaction finish")) {
            co_await std::move(*cleanup);
        }
        co_return;
    }
    if constexpr (commit_lease) {
        ledger.record_boundary(true);
    } else {
        ledger.discard_pending();
    }
    auto* cache = lease_value.cache_;
    auto committed_writes = std::move(lease_value.committed_writes_);
    operation.finish_closed();
    if (cache != nullptr && !committed_writes.empty()) {
        co_await cache->invalidate_committed_writes(committed_writes, io_metrics);
    }
}

task<std::vector<db_pipeline_result>> db_transaction::pipeline_task(std::weak_ptr<state_type> transaction_state, std::vector<detail::db_pipeline_command> commands, operation_options options) {
    // A queued batch is not a lease. Resolve its original transaction only
    // when started, after any moves, commit/rollback, or owner destruction.
    const auto state = transaction_state.lock();
    if (!state) {
        throw std::logic_error("database transaction is not active");
    }
    state_type::operation_guard_type operation(state->operation_);
    operation.start();
    auto* io_metrics = state->owner_->io_metrics_;
    scoped_request_io_timer timer(io_metrics, "db");
    auto linked = admit_transaction_operation(state->active_savepoint_scope_, operation, std::move(options), state->owner_->request_stop_);
    if (commands.empty()) {
        operation.finish_active();
        co_return std::vector<db_pipeline_result>{};
    }
    auto& lease_value = operation.lease();
    auto transaction = transaction_statement(lease_value);
    detail::db_pipeline_batch batch{commands};
    std::vector<db_pipeline_result> results;
    std::exception_ptr failure;
    try {
        results = co_await detail::visit_db_pool(lease_value.client_, [&](auto& client) {
            return client.execute_pipeline_on_transaction_slot(transaction, batch, linked.options());
        });
    } catch (...) {
        failure = std::current_exception();
    }
    if (auto cleanup = settle_transaction_statement(operation, transaction, io_metrics, failure)) {
        commands.clear();
        co_await std::move(*cleanup);
    }
    co_return results;
}

task<db_rows> db_transaction::start_query(detail::prepared_db_statement statement, db_statement_policy policy, operation_options options) {
    return run_statement<db_rows, false>(std::move(statement), policy, std::move(options));
}

task<db_exec_result> db_transaction::start_execute(detail::prepared_db_statement statement, db_statement_policy policy, operation_options options) {
    return run_statement<db_exec_result, true>(std::move(statement), policy, std::move(options));
}

template <bool commit_lease>
task<void> db_transaction::start_finish(operation_options options, bool attach_to_scope) {
    registration_.require_active();
    auto task_value = state_type::finish_task<commit_lease>(*state_, io_metrics_, state_type::operation_guard_type(state_->operation_), std::move(options), request_stop_);
    return attach_to_scope ? registration_.attach(std::move(task_value)) : std::move(task_value);
}

task<void> db_transaction::commit(operation_options options) & {
    return start_finish<true>(std::move(options), true);
}

task<void> db_transaction::rollback(operation_options options) & {
    return start_finish<false>(std::move(options), true);
}

task<void> db_transaction::commit_in_scope(operation_options options) {
    return start_finish<true>(std::move(options), false);
}

task<void> db_transaction::rollback_in_scope(operation_options options) {
    return start_finish<false>(std::move(options), false);
}

task<void> db_transaction::savepoint(std::string_view name, operation_options options) & {
    return run_identifier_command("SAVEPOINT ", name, std::move(options), savepoint_op::create);
}

task<void> db_transaction::rollback_to_savepoint(std::string_view name, operation_options options) & {
    return run_identifier_command("ROLLBACK TO SAVEPOINT ", name, std::move(options), savepoint_op::rollback_to);
}

task<void> db_transaction::release_savepoint(std::string_view name, operation_options options) & {
    return run_identifier_command("RELEASE SAVEPOINT ", name, std::move(options), savepoint_op::release);
}

task<void> db_transaction::savepoint_in_scope(std::string_view name, operation_options options) {
    return run_identifier_command("SAVEPOINT ", name, std::move(options), savepoint_op::create, statement_context::scoped);
}

task<void> db_transaction::release_savepoint_in_scope(std::string_view name) {
    return run_identifier_command("RELEASE SAVEPOINT ", name, {}, savepoint_op::release, statement_context::scoped);
}

task<void> db_transaction::state_type::recover_savepoint(state_type& state, std::string_view name) {
    co_await state.owner_->run_identifier_command("ROLLBACK TO SAVEPOINT ", name, {}, savepoint_op::rollback_to, statement_context::savepoint_recovery);
    co_await state.owner_->run_identifier_command("RELEASE SAVEPOINT ", name, {}, savepoint_op::release, statement_context::savepoint_recovery);
}

std::optional<task<void>> db_transaction::state_type::retire_after_savepoint_failure(state_type& state, operation_guard_type& operation, std::exception_ptr failure) {
    operation.start();
    operation.lease().abort();
    return settle_failed_transaction(operation, state.owner_->io_metrics_, std::move(failure));
}

db_transaction::savepoint_guard db_transaction::prepare_savepoint(std::string_view name) {
    registration_.require_active();
    const auto& lease_value = state_->operation_.preparation_payload();
    const auto& policy = detail::sql_dialect_policy(detail::db_pool_driver(lease_value.client_));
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
    co_await state.owner_->savepoint_in_scope(name, operation_options{.timeout_ = resolved_timeout, .stop_token_ = options.stop_token_});
    std::exception_ptr failure;
    {
        savepoint_scope_guard scope_guard(state, resolved_timeout, std::move(options.stop_token_));
        try {
            co_await callback();
            if (state.operation_.active()) {
                co_await state.owner_->release_savepoint_in_scope(name);
            }
            co_return;
        } catch (...) {
            failure = std::current_exception();
        }
    }
    if (state.operation_.active()) {
        bool recovered = false;
        try {
            co_await state_type::recover_savepoint(state, name);
            recovered = true;
        } catch (...) {
            // Preserve the callback or RELEASE failure, not the recovery error.
        }
        if (!recovered && state.operation_.active()) {
            if (auto cleanup = state_type::retire_after_savepoint_failure(state, borrow, failure)) {
                co_await std::move(*cleanup);
            }
        }
    }
    std::rethrow_exception(failure);
}

void db_executor::validate_transaction_options(const db_transaction_options& tx_options) {
    if (tx_options.retry_base_delay_.value() <= timeout_duration::duration_type::zero() ||
        tx_options.retry_max_delay_.value() < tx_options.retry_base_delay_.value()) {
        throw std::invalid_argument("database transaction retry backoff delays must be positive and non-decreasing");
    }
}

task<void> db_executor::execute_in_transaction(
    const db_executor& executor,
    function_ref<task<void>(db_transaction&)> callback,
    db_transaction_options tx_options) {
    const auto driver = executor.query_driver();
    const auto base_ticks = static_cast<std::uint64_t>(tx_options.retry_base_delay_.value().count());
    const auto max_ticks = static_cast<std::uint64_t>(tx_options.retry_max_delay_.value().count());
    std::optional<operation_deadline> overall_deadline;
    if (executor.options_.timeout_) {
        overall_deadline.emplace(executor.options_.timeout_->deadline_from(std::chrono::steady_clock::now()));
    }

    for (std::uint32_t attempt = 0;; ++attempt) {
        if (executor.options_.stop_token_.stop_requested() || executor.request_stop_.stop_requested()) {
            throw db_error(backend_error_code::cancelled, driver, "database transaction cancelled");
        }
        if (overall_deadline && overall_deadline->expired()) {
            throw db_error(backend_error_code::timeout, driver, "database transaction timed out");
        }

        auto attempt_executor = executor;
        if (overall_deadline) {
            attempt_executor.options_.timeout_ = overall_deadline->timeout();
        }

        auto tx = co_await attempt_executor.begin_transaction(tx_options);
        std::exception_ptr failure;
        bool retryable_failure = false;
        try {
            co_await callback(tx);
            if (tx.active()) {
                co_await tx.commit_in_scope();
            }
            co_return;
        } catch (const db_error& error) {
            retryable_failure = is_retryable_db_error(error);
            failure = std::current_exception();
        } catch (...) {
            failure = std::current_exception();
        }

        if (tx.active()) {
            try {
                co_await tx.rollback_in_scope();
            } catch (const std::bad_alloc&) {
                if (tx.active()) {
                    tx.reset();
                }
                throw;
            } catch (...) {
                if (tx.active()) {
                    tx.reset();
                }
            }
        }

        if (!retryable_failure || attempt >= tx_options.max_retries_) {
            std::rethrow_exception(failure);
        }

        std::uint64_t cap_ticks = max_ticks;
        if (attempt < 62U) {
            const std::uint64_t factor = std::uint64_t{1} << attempt;
            if (base_ticks <= max_ticks / factor) {
                cap_ticks = (std::min)(max_ticks, base_ticks * factor);
            }
        }
        if (cap_ticks > 0) {
            auto seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
                (static_cast<std::uint64_t>(attempt) * 0x9e3779b97f4a7c15ULL) ^
                reinterpret_cast<std::uintptr_t>(&executor);
            seed += 0x9e3779b97f4a7c15ULL;
            seed = (seed ^ (seed >> 30)) * 0xbf58476d1ce4e5b9ULL;
            seed = (seed ^ (seed >> 27)) * 0x94d049bb133111ebULL;
            seed ^= (seed >> 31);
            const auto jitter = timeout_duration::duration_type(static_cast<timeout_duration::duration_type::rep>(seed % (cap_ticks + 1ULL)));
            if (jitter > timeout_duration::duration_type::zero()) {
                if (overall_deadline) {
                    const auto remaining = overall_deadline->remaining();
                    if (!remaining || *remaining <= jitter) {
                        throw db_error(backend_error_code::timeout, driver, "database transaction timed out");
                    }
                }
                linked_operation_options linked(executor.options_, executor.request_stop_);
                const auto sleep_res = co_await sleep_for(executor.worker(), jitter, linked.options().stop_token_);
                if (sleep_res != sleep_status::elapsed) {
                    throw db_error(backend_error_code::cancelled, driver, "database transaction retry cancelled");
                }
            }
        }
    }
}

task<void> db_transaction::run_identifier_command(std::string_view prefix, std::string_view name, operation_options options, savepoint_op sp_op, statement_context context) {
    registration_.require_active();
    const auto& lease_value = state_->operation_.preparation_payload();
    const auto& policy = detail::sql_dialect_policy(detail::db_pool_driver(lease_value.client_));
    // Internal scoped commands use the owned name validated by in_savepoint().
    if (context == statement_context::attached) {
        detail::validate_db_identifier(name, policy);
    }
    std::string sql;
    sql.reserve(prefix.size() + name.size() + 2);
    sql.append(prefix);
    detail::append_db_quoted_identifier(sql, name, policy);
    auto sp_name = sp_op == savepoint_op::none ? std::string{} : std::string(name);
    return run_statement<void, true>({std::move(sql), {}}, db_statement_policy::unnamed_one_shot, std::move(options), sp_op, std::move(sp_name), context);
}

void db_transaction::require_postgresql_transaction(std::string_view feature) const {
    registration_.require_active();
    if (query_driver() != db_driver::postgresql) {
        throw std::invalid_argument(std::string(feature) + " requires PostgreSQL");
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
pg_transaction::pg_transaction(db_transaction& transaction) :
    transaction_(&transaction),
    options_(),
    statement_policy_(transaction.statement_policy_) {
    transaction_->require_postgresql_transaction("pg_transaction");
    ++transaction_->option_borrows_;
}

pg_transaction::pg_transaction(const db_transaction_operations& operations) :
    transaction_(operations.transaction_),
    options_(operations.options_),
    statement_policy_(operations.statement_policy_) {
    transaction_->require_postgresql_transaction("pg_transaction");
    ++transaction_->option_borrows_;
}

pg_transaction::pg_transaction(const pg_transaction& other) noexcept :
    transaction_(other.transaction_),
    options_(other.options_),
    statement_policy_(other.statement_policy_) {
    ++transaction_->option_borrows_;
}

pg_transaction::~pg_transaction() {
    --transaction_->option_borrows_;
}

pg_transaction pg_transaction::with_options(operation_options options) const {
    transaction_->registration_.require_active();
    return pg_transaction(*transaction_, override_operation_options(options_, std::move(options)), statement_policy_);
}

pg_transaction pg_transaction::with_statement_policy(db_statement_policy policy) const {
    transaction_->registration_.require_active();
    return pg_transaction(*transaction_, options_, policy);
}

pg_transaction::pg_transaction(db_transaction& transaction, operation_options options, db_statement_policy statement_policy) noexcept :
    transaction_(&transaction),
    options_(std::move(options)),
    statement_policy_(statement_policy) {
    ++transaction_->option_borrows_;
}

task<void> pg_transaction::notify(std::string_view channel, std::string_view payload, operation_options options) const {
    transaction_->require_postgresql_transaction("database notify");
    return transaction_->run_statement<void, false>(detail::prepare_db_notify(channel, payload), statement_policy_, override_operation_options(options_, std::move(options)));
}

task<void> pg_transaction::advisory_lock(std::int64_t key, operation_options options) const {
    transaction_->require_postgresql_transaction("advisory_lock");
    const std::array<db_value, 1> params{db_value(key)};
    return transaction_->run_statement<void, false>({"SELECT \"pg_advisory_xact_lock\"($1::bigint)", detail::clone_db_values(params)}, statement_policy_, override_operation_options(options_, std::move(options)));
}

task<void> pg_transaction::advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options) const {
    transaction_->require_postgresql_transaction("advisory_lock");
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return transaction_->run_statement<void, false>({"SELECT \"pg_advisory_xact_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)}, statement_policy_, override_operation_options(options_, std::move(options)));
}

task<void> pg_transaction::advisory_lock(std::string_view key, std::int64_t seed, operation_options options) const {
    transaction_->require_postgresql_transaction("advisory_lock");
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return transaction_->run_statement<void, false>({"SELECT \"pg_advisory_xact_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)}, statement_policy_, override_operation_options(options_, std::move(options)));
}

task<bool> pg_transaction::try_advisory_lock(std::int64_t key, operation_options options) const {
    transaction_->require_postgresql_transaction("try_advisory_lock");
    const std::array<db_value, 1> params{db_value(key)};
    return transaction_->run_statement<bool, false>({"SELECT \"pg_try_advisory_xact_lock\"($1::bigint)", detail::clone_db_values(params)}, statement_policy_, override_operation_options(options_, std::move(options)));
}

task<bool> pg_transaction::try_advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options) const {
    transaction_->require_postgresql_transaction("try_advisory_lock");
    const std::array<db_value, 2> params{db_value(class_id), db_value(object_id)};
    return transaction_->run_statement<bool, false>({"SELECT \"pg_try_advisory_xact_lock\"($1::integer, $2::integer)", detail::clone_db_values(params)}, statement_policy_, override_operation_options(options_, std::move(options)));
}

task<bool> pg_transaction::try_advisory_lock(std::string_view key, std::int64_t seed, operation_options options) const {
    transaction_->require_postgresql_transaction("try_advisory_lock");
    const std::array<db_value, 2> params{db_value(key), db_value(seed)};
    return transaction_->run_statement<bool, false>({"SELECT \"pg_try_advisory_xact_lock\"(\"hashtextextended\"($1::text, $2::bigint))", detail::clone_db_values(params)}, statement_policy_, override_operation_options(options_, std::move(options)));
}

task<void> pg_transaction::declare_cursor(std::string_view name, std::string_view sql, std::span<const db_value> params, pg_cursor_scroll scroll, operation_options options) const {
    transaction_->require_postgresql_transaction("declare_cursor");
    if (scroll != pg_cursor_scroll::no_scroll && scroll != pg_cursor_scroll::scroll) {
        throw std::invalid_argument("unknown PostgreSQL cursor scroll mode");
    }
    detail::validate_db_sql_text(sql);
    constexpr const auto& policy = detail::postgresql_dialect_policy;
    detail::validate_db_identifier(name, policy);
    const std::string_view mode = scroll == pg_cursor_scroll::scroll ? " SCROLL CURSOR FOR " : " NO SCROLL CURSOR FOR ";
    std::string command;
    command.reserve(8 + name.size() + 2 + mode.size() + sql.size());
    command.append("DECLARE ");
    detail::append_db_quoted_identifier(command, name, policy);
    command.append(mode);
    command.append(sql);
    auto owned_params = detail::clone_db_values(params);
    return transaction_->run_statement<void, true>({std::move(command), std::move(owned_params)}, db_statement_policy::unnamed_one_shot, override_operation_options(options_, std::move(options)));
}

task<void> pg_transaction::declare_cursor(std::string_view name, const db_query& query, pg_cursor_scroll scroll, operation_options options) const {
    const auto compiled = query.compile(db_driver::postgresql);
    if (!compiled.returns_rows()) {
        throw std::invalid_argument("PostgreSQL cursor requires a row-returning query");
    }
    return declare_cursor(name, compiled.sql(), compiled.params(), scroll, std::move(options));
}

task<db_rows> pg_transaction::fetch_cursor(std::string_view name, pg_cursor_count count, operation_options options) const {
    transaction_->require_postgresql_transaction("fetch_cursor");
    constexpr const auto& policy = detail::postgresql_dialect_policy;
    detail::validate_db_identifier(name, policy);
    std::string sql;
    sql.reserve(14 + 20 + 6 + name.size() + 2);
    sql.append("FETCH FORWARD ");
    detail::append_db_number(sql, static_cast<std::uint64_t>(count.value()));
    sql.append(" FROM ");
    detail::append_db_quoted_identifier(sql, name, policy);
    return transaction_->run_statement<db_rows, false>({std::move(sql), {}}, db_statement_policy::unnamed_one_shot, override_operation_options(options_, std::move(options)));
}

task<void> pg_transaction::close_cursor(std::string_view name, operation_options options) const {
    transaction_->require_postgresql_transaction("close_cursor");
    return transaction_->run_identifier_command("CLOSE ", name, override_operation_options(options_, std::move(options)));
}
#endif

void db_transaction::reset() noexcept {
    if (state_ != nullptr) {
        if (auto active = state_->operation_.release_active(); active.has_value()) {
            active->schedule_rollback_cleanup();
        }
    }
    request_stop_ = {};
}

// Streaming result implementation.

struct db_stream_result::state_type final {
    // The driver's result handle lives in the pool slot, so the pool alone
    // frees it, including when the stream's deadline expires between reads.
    struct lease_type final {
        lease_type(detail::db_pool_ref_type client, std::size_t slot, operation_options options) noexcept :
            client_(client),
            slot_(slot),
            options_(std::move(options)) {}

        void abort() noexcept {
            detail::visit_db_pool<detail::db_pool_missing::ignore>(client_, [&](auto& client) noexcept {
                client.abort_stream(slot_);
            });
        }

        detail::db_pool_ref_type client_;
        std::size_t slot_;
        operation_options options_;
    };

    using operation_state_type = db_operation_state<lease_type>;
    using operation_guard_type = db_operation_guard<lease_type>;

    state_type(lease_type lease, std::vector<std::string> column_names) :
        column_names_(column_names),
        row_storage_(),
        operation_(std::move(lease)) {
        row_storage_.column_names_ = std::move(column_names);
        detail::db_result_access::finalize_columns(row_storage_);
    }

    static task<std::optional<db_row>> read_task(request_io_metrics* io_metrics, detail::db_rows_storage& row_storage, operation_guard_type pending, operation_options operation_value, stop_token request_stop);
    static task<void> close_task(request_io_metrics* io_metrics, detail::db_rows_storage& row_storage, operation_guard_type pending, operation_options operation_value, stop_token request_stop);

    std::vector<std::string> column_names_;
    detail::db_rows_storage row_storage_;
    operation_state_type operation_;
};

db_stream_result::db_stream_result() noexcept = default;

db_stream_result::db_stream_result(detail::db_pool_ref_type client, std::size_t slot, std::vector<std::string> column_names, operation_options options) :
    state_(std::make_unique<state_type>(state_type::lease_type{client, slot, std::move(options)}, std::move(column_names))) {}

db_stream_result::db_stream_result(db_stream_result&& other) noexcept :
    request_link_(std::move(other.request_link_)),
    request_stop_(std::move(other.request_stop_)),
    state_(std::move(other.state_)),
    io_metrics_(other.io_metrics_),
    registration_(std::move(other.registration_), *this) {}

db_stream_result::~db_stream_result() = default;

bool db_stream_result::active() const noexcept {
    return state_ != nullptr && state_->operation_.active();
}

std::span<const std::string> db_stream_result::column_names() const& {
    registration_.require_active();
    return state_ != nullptr ? std::span<const std::string>(state_->column_names_) : std::span<const std::string>{};
}

void db_stream_result::bind_capability_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop) {
    request_link_ = std::move(request_link);
    request_stop_ = std::move(request_stop);
    io_metrics_ = io_metrics;
    registration_.bind(scope, *this);
}

void db_stream_result::expire_capability() noexcept {
    reset();
}

task<std::optional<db_row>> db_stream_result::read(operation_options operation) & {
    registration_.require_active();
    return registration_.attach(state_type::read_task(io_metrics_, state_->row_storage_, state_type::operation_guard_type(state_->operation_), std::move(operation), request_stop_));
}

task<std::optional<db_row>> db_stream_result::state_type::read_task(request_io_metrics* io_metrics, detail::db_rows_storage& row_storage, operation_guard_type pending, operation_options operation_value, stop_token request_stop) {
    scoped_request_io_timer timer(io_metrics, "db");
    operation_guard_type operation(std::move(pending));
    operation.start();
    auto effective = admit_db_operation(operation, std::move(operation_value), request_stop);
    auto& lease_value = operation.lease();
    auto read_op = [&] {
        try {
            return detail::visit_db_pool(lease_value.client_, [&](auto& client) {
                return client.read_stream_row(lease_value.slot_, row_storage, effective.options());
            });
        } catch (...) {
            row_storage = {};
            lease_value.abort();
            throw;
        }
    }();
    std::optional<db_row> row;
    try {
        row = co_await std::move(read_op);
    } catch (...) {
        row_storage = {};
        operation.finish_failed();
        throw;
    }
    if (row) {
        operation.finish_active();
    } else {
        row_storage = {};
        operation.finish_closed();
    }
    co_return row;
}

task<void> db_stream_result::close(operation_options operation) & {
    registration_.require_active();
    return registration_.attach(state_type::close_task(io_metrics_, state_->row_storage_, state_type::operation_guard_type(state_->operation_), std::move(operation), request_stop_));
}

task<void> db_stream_result::state_type::close_task(request_io_metrics* io_metrics, detail::db_rows_storage& row_storage, operation_guard_type pending, operation_options operation_value, stop_token request_stop) {
    scoped_request_io_timer timer(io_metrics, "db");
    operation_guard_type operation(std::move(pending));
    if (operation.finished()) {
        row_storage = {};
        co_return;
    }
    operation.start();
    auto effective = admit_db_operation(operation, std::move(operation_value), request_stop);
    auto& lease_value = operation.lease();
    auto close_op = [&] {
        try {
            return detail::visit_db_pool(lease_value.client_, [&](auto& client) {
                return client.close_stream(lease_value.slot_, effective.options());
            });
        } catch (...) {
            row_storage = {};
            lease_value.abort();
            throw;
        }
    }();
    try {
        co_await std::move(close_op);
    } catch (...) {
        row_storage = {};
        operation.finish_failed();
        throw;
    }
    row_storage = {};
    operation.finish_closed();
}

void db_stream_result::reset() noexcept {
    if (state_ != nullptr) {
        state_->operation_.reset();
        state_->row_storage_ = {};
    }
    request_stop_ = {};
}

}  // namespace ruvia
