#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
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

#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/db_config.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_result.h"
#include "ruvia/db_sql_literal.h"
#include "ruvia/entity_storage.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/fixed_string.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class application;
class router;
class test_app;
class request_io_metrics;
class pg_executor;
class pg_transaction;
class db_executor;
class db_transaction;
class db_transaction_operations;
class db_pipeline;
class db_pipeline_result;
class db_statement_runner;
class db_query;
template <typename entity_type>
class db_repository;
template <typename entity_type>
class db_query_builder;
template <typename entity_type>
class db_write_query_builder;
#ifdef RUVIA_ENABLE_REDIS
class redis_executor;
#endif

namespace detail {
struct mariadb_driver;
struct postgresql_driver;
template <typename driver_type>
class db_pool;
class db_registry;
class db_migration_runner;
class db_client_state;
class db_query_cache_state;
struct db_query_backend;
struct db_query_plan;
class db_query_builder_core;
class db_write_builder_core;

// Closed, allocation-free reference to one concrete database pool. Database
// operations cross exactly one explicit branch; there is no virtual dispatch,
// shared ownership, or request-path allocation.
using db_pool_ref_type = std::variant<std::monostate, db_pool<mariadb_driver>*, db_pool<postgresql_driver>*>;

// Table generations touched by SQL, independent of the statement's result shape.
struct db_write_set final {
    std::vector<std::string> tables_;
    bool wildcard_{false};
    [[nodiscard]] bool empty() const noexcept {
        return tables_.empty() && !wildcard_;
    }
    void collect(std::string_view sql, db_driver dialect = db_driver::unspecified);
    void merge_from(db_write_set&& other);
};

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

private:
    friend class db_operation_guard<payload>;

    void register_cold_borrow() noexcept {
        ++cold_borrows_;
    }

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

    void release_cold_borrow() noexcept {
        if (cold_borrows_ == 0) {
            std::terminate();
        }
        --cold_borrows_;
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
    state_type* state_;
    bool started_{false};
};

[[nodiscard]] db_executor db_from_services(ruvia::const_worker_services services);
[[nodiscard]] db_executor db_from_services(ruvia::const_worker_services services, std::string_view alias);

template <bool with_count>
using db_query_result = std::conditional_t<with_count, std::pair<db_rows, std::uint64_t>, db_rows>;

// The outer scoped operation owns both the driver task and the mapped result.
// Decoding finishes before db_rows releases its backend storage. Scalar and
// column decoders enforce db_mapped_value and construct owning fields in the
// same operation memory domain; raw mappers transfer db_rows itself.
template <typename result_type, typename mapper_type>
task<result_type> map_db_query(task<db_rows> query, mapper_type mapper) {
    auto rows = co_await std::move(query);
    co_return mapper(std::move(rows));
}

inline std::uint64_t db_count_value(const db_rows& rows) {
    if (rows.size() != 1) {
        throw conversion_error(conversion_error::code_type::unexpected_row_count, "database count did not return exactly one row");
    }
    const auto count = rows.front().at("count").as<std::uint64_t>();
    if (!count) {
        throw conversion_error(conversion_error::code_type::unexpected_null, "database count column is NULL");
    }
    return *count;
}

template <typename result_type, typename mapper_type>
task<std::pair<result_type, std::uint64_t>> map_db_query_and_count(task<std::pair<db_rows, std::uint64_t>> query, mapper_type mapper) {
    auto rows = co_await std::move(query);
    co_return std::pair{mapper(std::move(rows.first)), rows.second};
}

template <typename t_type>
struct db_task_result_traits {
    static constexpr bool is_task = false;
};

template <typename result_type>
struct db_task_result_traits<task<result_type>> {
    static constexpr bool is_task = true;
    using value_type = result_type;
};

}  // namespace detail

class db_stream_result final {
public:
    db_stream_result(const db_stream_result&) = delete;
    db_stream_result& operator=(const db_stream_result&) = delete;
    // Operations borrow the address-stable state owned by this object, so a
    // move transfers the state without invalidating a cold or running frame.
    db_stream_result(db_stream_result&& other) noexcept;
    db_stream_result& operator=(db_stream_result&&) = delete;
    ~db_stream_result();

    [[nodiscard]] bool active() const noexcept;
    // Available when query_stream() completes, including empty row sets.
    // Names remain valid through reads, EOF and close, until this state dies.
    [[nodiscard]] std::span<const std::string> column_names() const& RUVIA_LIFETIMEBOUND;
    std::span<const std::string> column_names() const&& = delete;
    // Each read returns a lightweight view valid until the next read() or close().
    [[nodiscard]] task<std::optional<db_row>> read(operation_options operation = {}) & RUVIA_LIFETIMEBOUND;
    task<std::optional<db_row>> read(operation_options = {}) && = delete;
    [[nodiscard]] task<void> close(operation_options operation = {}) & RUVIA_LIFETIMEBOUND;
    task<void> close(operation_options = {}) && = delete;

private:
    friend class db_executor;
    template <typename driver_type>
    friend class detail::db_pool;

    // The driver's result handle lives in the pool slot, so the pool alone
    // frees it, including when the stream's deadline expires between reads.
    struct lease_type final {
        lease_type(detail::db_pool_ref_type client, std::size_t slot, operation_options options) noexcept;
        void abort() noexcept;

        detail::db_pool_ref_type client_;
        std::size_t slot_;
        operation_options options_;
    };

    using operation_state_type = detail::db_operation_state<lease_type>;
    using operation_guard_type = detail::db_operation_guard<lease_type>;

    struct state_type final {
        state_type(lease_type lease, std::vector<std::string> column_names);
        std::vector<std::string> column_names_;
        detail::db_rows_storage row_storage_;
        operation_state_type operation_;
    };
    using state_owner_type = std::unique_ptr<state_type>;

    db_stream_result() noexcept = default;
    db_stream_result(detail::db_pool_ref_type client, std::size_t slot, std::vector<std::string> column_names, operation_options options);
    void reset() noexcept;
    void bind_capability_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop);
    void expire_capability() noexcept;
    static task<std::optional<db_row>> read_task(request_io_metrics* io_metrics, detail::db_rows_storage& row_storage, operation_guard_type operation, operation_options operation_value, stop_token request_stop);
    static task<void> close_task(request_io_metrics* io_metrics, detail::db_rows_storage& row_storage, operation_guard_type operation, operation_options operation_value, stop_token request_stop);

    // Declared before state_: the lease token links through it until state_ dies.
    std::unique_ptr<const linked_operation_options> request_link_;
    stop_token request_stop_{};
    state_owner_type state_;
    request_io_metrics* io_metrics_{nullptr};
    ::ruvia::capability_registration<&db_stream_result::expire_capability> registration_;
};

// Pooled executors and option views are copyable command capabilities. A
// transaction itself owns the lease and only admits mutable lvalue calls.
template <typename surface_type>
concept db_copyable_surface = std::same_as<surface_type, db_executor> || std::same_as<surface_type, db_transaction_operations>;

template <typename fn_type>
concept db_savepoint_callback =
    std::move_constructible<fn_type> &&
    std::invocable<fn_type&> &&
    detail::db_task_result_traits<std::invoke_result_t<fn_type&>>::is_task;

template <db_savepoint_callback fn_type>
using db_savepoint_result_t = typename detail::db_task_result_traits<std::invoke_result_t<fn_type&>>::value_type;

template <typename fn_type>
concept db_transaction_callback =
    std::move_constructible<fn_type> &&
    std::invocable<fn_type&, db_transaction&> &&
    detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_transaction&>>::is_task;

template <db_transaction_callback fn_type>
using db_transaction_result_t = typename detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_transaction&>>::value_type;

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
    // Compiles and owns SQL and bound values before returning the cold task.
    // Pooled reads honor query cache policy; transactions reject cached queries.
    [[nodiscard]] task<db_rows> query(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) const&
        requires db_copyable_surface<surface_type>
    {
        return surface().registration_.attach(surface().query_task(query, policy));
    }
    [[nodiscard]] task<db_rows> query(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return surface().registration_.attach(surface().query_task(query, {}, policy));
    }
    task<db_rows> query(const db_query&, std::optional<db_statement_policy> = std::nullopt) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    [[nodiscard]] task<db_exec_result> execute(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) const&
        requires db_copyable_surface<surface_type>
    {
        return execute_query(surface(), query, policy);
    }
    [[nodiscard]] task<db_exec_result> execute(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return execute_query(surface(), query, policy);
    }
    task<db_exec_result> execute(const db_query&, std::optional<db_statement_policy> = std::nullopt) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    // The count statement returns one non-NULL uint64-compatible "count" column.
    // Both statements share the operation deadline and transaction lease.
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const&
        requires db_copyable_surface<surface_type>
    {
        return surface().registration_.attach(surface().query_and_count_task(query, count));
    }
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return surface().registration_.attach(surface().query_and_count_task(query, count));
    }
    task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query&, const db_query&) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;

    [[nodiscard]] task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) const&
        requires db_copyable_surface<surface_type>
    {
        return query_statement(surface(), sql, params, surface().statement_policy_);
    }
    [[nodiscard]] task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return query_statement(surface(), sql, params, surface().statement_policy_);
    }
    task<db_rows> query(std::string_view, std::span<const db_value> = {}) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    [[nodiscard]] task<db_rows> query(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) const&
        requires db_copyable_surface<surface_type>
    {
        return query_statement(surface(), sql, params, policy);
    }
    [[nodiscard]] task<db_rows> query(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return query_statement(surface(), sql, params, policy);
    }
    task<db_rows> query(std::string_view, db_statement_policy, std::span<const db_value> = {}) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    task<db_rows> query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) const& = delete;
    task<db_rows> query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;

    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) const&
        requires db_copyable_surface<surface_type>
    {
        return execute_statement(surface(), sql, params, surface().statement_policy_);
    }
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return execute_statement(surface(), sql, params, surface().statement_policy_);
    }
    task<db_exec_result> execute(std::string_view, std::span<const db_value> = {}) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) const&
        requires db_copyable_surface<surface_type>
    {
        return execute_statement(surface(), sql, params, policy);
    }
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return execute_statement(surface(), sql, params, policy);
    }
    task<db_exec_result> execute(std::string_view, db_statement_policy, std::span<const db_value> = {}) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) const& = delete;
    task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;

    // Bound parameters as ordinary arguments: query(sql, id, name). A caller
    // that already holds a contiguous parameter sequence passes it as a span
    // instead; a span cannot construct a db_value, so it never reaches here.
    template <typename... params_type>
        requires db_copyable_surface<surface_type> && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    task<db_rows> query(std::string_view, params_type&&...) && = delete;
    template <typename... params_type>
        requires db_copyable_surface<surface_type> && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, db_statement_policy policy, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values), policy);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, db_statement_policy policy, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values), policy);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    task<db_rows> query(std::string_view, db_statement_policy, params_type&&...) && = delete;

    template <typename... params_type>
        requires db_copyable_surface<surface_type> && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    task<db_exec_result> execute(std::string_view, params_type&&...) && = delete;
    template <typename... params_type>
        requires db_copyable_surface<surface_type> && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values), policy);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values), policy);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    task<db_exec_result> execute(std::string_view, db_statement_policy, params_type&&...) && = delete;

    // SQL literal checked at compile time: query<"SELECT ... WHERE id = ?">(id).
    // The placeholder count must equal the argument count. With the default
    // db_driver::unspecified the dialect follows the placeholders ('?' is
    // MariaDB, '$n' PostgreSQL) and a literal mixing both needs an explicit
    // driver. A dialect other than the connection's throws std::invalid_argument.
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires db_copyable_surface<surface_type> && (db_parameter<params_type> && ...)
    [[nodiscard]] task<db_rows> query(params_type&&... params) const& {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return query(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!db_copyable_surface<surface_type>) && (db_parameter<params_type> && ...)
    [[nodiscard]] task<db_rows> query(params_type&&... params) & RUVIA_LIFETIMEBOUND {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return query(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!db_copyable_surface<surface_type>) && (db_parameter<params_type> && ...)
    task<db_rows> query(params_type&&...) && = delete;

    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires db_copyable_surface<surface_type> && (db_parameter<params_type> && ...)
    [[nodiscard]] task<db_exec_result> execute(params_type&&... params) const& {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return execute(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!db_copyable_surface<surface_type>) && (db_parameter<params_type> && ...)
    [[nodiscard]] task<db_exec_result> execute(params_type&&... params) & RUVIA_LIFETIMEBOUND {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return execute(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!db_copyable_surface<surface_type>) && (db_parameter<params_type> && ...)
    task<db_exec_result> execute(params_type&&...) && = delete;

protected:
    db_command_set() noexcept = default;
    db_command_set(const db_command_set&) noexcept = default;
    db_command_set(db_command_set&&) noexcept = default;
    db_command_set& operator=(const db_command_set&) noexcept = default;
    db_command_set& operator=(db_command_set&&) noexcept = default;
    ~db_command_set() = default;

private:
    friend class db_statement_runner;

    // Copyable capabilities are read through const; only their transaction
    // target claims the single-operation state and connection. Each supplies
    // query_driver(), start_query(), start_execute(), query_task(),
    // query_and_count_task() and its capability registration.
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
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params, db_statement_policy policy);
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params, db_statement_policy policy);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params, db_statement_policy policy);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params, db_statement_policy policy);
    // Compiled db_query that returns no rows.
    [[nodiscard]] static task<db_exec_result> execute_query(surface_reference receiver, const db_query& query, std::optional<db_statement_policy> policy);
};

namespace detail {
struct db_executor_access;
// A cold operation owns the SQL, parameters and compiler's write set together.
// An empty set is a known read; only raw or opaque SQL lacks a set.
struct prepared_db_statement final {
    std::string sql_;
    std::vector<db_value> params_;
    std::optional<db_write_set> precomputed_writes_{};

    void collect_writes(db_write_set& writes, db_driver dialect = db_driver::unspecified);
};

struct db_pipeline_command final {
    prepared_db_statement statement_;
    bool returns_rows_{false};
    db_statement_policy policy_{db_statement_policy::cached};
};
}  // namespace detail

// Statement and completion operations are lazy. Inputs are owned before the
// entry returns, so cold operations may be prepared while a statement runs.
// Only starting overlapping operations throws std::logic_error; that rejected
// operation does not abort the statement already holding the transaction.
//
// The transaction holds its connection under db_config::transaction_timeout_,
// counted from in_transaction() holding the connection, including the time
// between operations. Each operation runs under the earlier of its own
// deadline and the remaining transaction time. Once that has passed while no
// operation runs, the connection is closed, so the server rolls back and
// releases the transaction's locks; the next operation (commit() and
// rollback() included) fails with backend_error_code::timeout and ends the
// transaction.
//
// Because an open transaction exclusively pins a Worker-local DB pool slot,
// transaction callbacks MUST NOT await external remote network I/O (HTTP,
// Redis, RPC) or re-enter the same-alias outer db_executor; cached queries
// (.cache(...) / db_find_options::cache_) are rejected with std::logic_error,
// and query-cache invalidation for writes (including implicit MariaDB DDL
// commits) runs only after the DB pool slot has been released or closed.
class db_transaction final : public db_command_set<db_transaction> {
public:
    db_transaction(const db_transaction&) = delete;
    db_transaction& operator=(const db_transaction&) = delete;
    // Operations borrow the address-stable state owned by this object, so a
    // move transfers the state without invalidating a cold or running frame.
    db_transaction(db_transaction&& other) noexcept;
    db_transaction& operator=(db_transaction&&) = delete;
    ~db_transaction();

    [[nodiscard]] bool active() const noexcept;

    // 仅借用事务；视图、repository 和冷任务都不得超过此对象的生命周期。
    [[nodiscard]] db_transaction_operations with_options(operation_options options) & RUVIA_LIFETIMEBOUND;
    db_transaction_operations with_options(operation_options) && = delete;

    [[nodiscard]] db_transaction_operations with_statement_policy(db_statement_policy policy) & RUVIA_LIFETIMEBOUND;
    db_transaction_operations with_statement_policy(db_statement_policy) && = delete;

    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    db_pipeline pipeline(operation_options = {}) && = delete;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() & RUVIA_LIFETIMEBOUND;
    template <typename entity_type>
    db_repository<entity_type> repository() && = delete;

    [[nodiscard]] task<void> commit(operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> commit(operation_options = {}) && = delete;
    [[nodiscard]] task<void> rollback(operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> rollback(operation_options = {}) && = delete;
    [[nodiscard]] task<void> savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> savepoint(std::string_view, operation_options = {}) && = delete;
    [[nodiscard]] task<void> rollback_to_savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> rollback_to_savepoint(std::string_view, operation_options = {}) && = delete;
    [[nodiscard]] task<void> release_savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> release_savepoint(std::string_view, operation_options = {}) && = delete;

    // Runs `fn()` inside a named savepoint under a single deadline resolved at
    // entry. On failure, if the connection remains active, rollback and release
    // use the outer transaction's remaining budget and stop token, not any
    // enclosing savepoint's local options. The original failure is rethrown.
    template <db_savepoint_callback fn_type>
    [[nodiscard]] task<db_savepoint_result_t<fn_type>> in_savepoint(std::string_view name, fn_type fn, operation_options options = {}) & RUVIA_LIFETIMEBOUND {
        validate_savepoint_entry(name);
        return registration_.attach(run_in_savepoint<fn_type, db_savepoint_result_t<fn_type>>(*state_, operation_guard_type(state_->operation_), std::string(name), std::move(fn), std::move(options)));
    }
    template <db_savepoint_callback fn_type>
    task<db_savepoint_result_t<fn_type>> in_savepoint(std::string_view, fn_type, operation_options = {}) && = delete;

private:
    friend class db_executor;
    friend class db_command_set<db_transaction>;
    friend class db_transaction_operations;
    friend class db_pipeline;
    friend class db_statement_runner;
    friend class pg_transaction;

    [[nodiscard]] db_driver query_driver() const;
    [[nodiscard]] task<db_rows> start_query(detail::prepared_db_statement statement, db_statement_policy policy, operation_options options = {});
    [[nodiscard]] task<db_exec_result> start_execute(detail::prepared_db_statement statement, db_statement_policy policy, operation_options options = {});
    [[nodiscard]] task<db_rows> query_task(const db_query& query, operation_options options = {}, std::optional<db_statement_policy> policy = std::nullopt);
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count, operation_options options = {}, std::optional<db_statement_policy> policy = std::nullopt);
    template <typename driver_type>
    friend class detail::db_pool;

    struct lease_type final {
        lease_type(detail::db_pool_ref_type client, std::size_t slot, operation_options options, detail::db_query_cache_state* cache = nullptr) noexcept;
        void abort() noexcept;
        void schedule_rollback_cleanup() noexcept;

        detail::db_pool_ref_type client_;
        std::size_t slot_;
        operation_options options_;
        std::vector<std::string> savepoints_{};
        detail::db_write_set writes_;
        detail::db_write_set committed_writes_{};
        detail::db_query_cache_state* cache_{nullptr};
    };

    using operation_state_type = detail::db_operation_state<lease_type>;
    using operation_guard_type = detail::db_operation_guard<lease_type>;

    struct savepoint_scope_options final {
        const savepoint_scope_options* parent_{nullptr};
        std::optional<operation_timeout> timeout_{};
        stop_token stop_token_{};
    };

    struct state_type final {
        state_type(db_transaction& owner, lease_type lease) noexcept :
            owner_(&owner),
            operation_(std::move(lease)) {}

        db_transaction* owner_;
        operation_state_type operation_;
        const savepoint_scope_options* active_savepoint_scope_{nullptr};
    };

    using state_owner_type = std::shared_ptr<state_type>;

    enum class savepoint_op : std::uint8_t {
        none,
        create,
        rollback_to,
        release,
    };

    enum class statement_context : std::uint8_t {
        attached,
        scoped,
        savepoint_recovery,
    };

    db_transaction(detail::db_pool_ref_type client, std::size_t slot, operation_options options, detail::db_query_cache_state* cache, db_statement_policy default_policy = db_statement_policy::cached);
    [[nodiscard]] task<void> commit_in_scope(operation_options options = {});
    [[nodiscard]] task<void> rollback_in_scope(operation_options options = {});
    [[nodiscard]] task<void> savepoint_in_scope(std::string_view name, operation_options options = {});
    [[nodiscard]] task<void> release_savepoint_in_scope(std::string_view name);
    [[nodiscard]] static task<void> recover_savepoint(state_type& state, std::string_view name);
    [[nodiscard]] static std::optional<task<void>> retire_after_savepoint_failure(state_type& state, operation_guard_type& operation, std::exception_ptr failure);
    void validate_savepoint_entry(std::string_view name) const;
    template <bool commit_lease>
    [[nodiscard]] task<void> start_finish(operation_options options, bool attach_to_scope);
    template <typename result_type, bool exec_statement>
    task<result_type> run_statement(detail::prepared_db_statement statement, db_statement_policy policy, operation_options options = {}, savepoint_op sp_op = savepoint_op::none, std::string savepoint_name = {}, statement_context context = statement_context::attached);
    // `io_metrics` is the request's counter block, or null outside a request.
    template <typename result_type, bool exec_statement>
    static task<result_type> statement_task(state_type& state, detail::prepared_db_statement statement, db_statement_policy policy, request_io_metrics* io_metrics, operation_guard_type operation, operation_options options, stop_token request_stop, savepoint_op sp_op, std::string savepoint_name, statement_context context);
    template <bool commit_lease>
    static task<void> finish_task(state_type& state, request_io_metrics* io_metrics, operation_guard_type operation, operation_options options, stop_token request_stop);
    static task<std::vector<db_pipeline_result>> pipeline_task(std::weak_ptr<state_type> transaction, std::vector<detail::db_pipeline_command> commands, operation_options options);
    // A command naming one identifier: SAVEPOINT, RELEASE, CLOSE and the like.
    task<void> run_identifier_command(std::string_view prefix, std::string_view name, operation_options options, savepoint_op sp_op = savepoint_op::none, statement_context context = statement_context::attached);
    template <typename fn_type, typename result_type>
    static task<void> invoke_savepoint_callback(fn_type& fn, std::optional<result_type>& out) {
        out.emplace(co_await std::invoke(fn));
    }

    template <typename fn_type, typename result_type>
    struct savepoint_callback_invoker final {
        fn_type& fn_;
        std::optional<result_type>& out_;

        [[nodiscard]] task<void> operator()() const {
            return invoke_savepoint_callback<fn_type, result_type>(fn_, out_);
        }
    };

    template <typename fn_type>
    struct void_savepoint_callback_invoker final {
        fn_type& fn_;

        [[nodiscard]] task<void> operator()() const {
            return std::invoke(fn_);
        }
    };

    static task<void> execute_in_savepoint(
        state_type& state,
        operation_guard_type pending,
        std::string name,
        function_ref<task<void>()> callback,
        operation_options options);

    template <typename fn_type, typename result_type>
    static task<result_type> run_in_savepoint(state_type& state, operation_guard_type pending, std::string name, fn_type fn, operation_options options) {
        if constexpr (std::is_void_v<result_type>) {
            void_savepoint_callback_invoker<fn_type> invoker{.fn_ = fn};
            co_await execute_in_savepoint(state, std::move(pending), std::move(name), function_ref<task<void>()>(invoker), std::move(options));
        } else {
            std::optional<result_type> result;
            savepoint_callback_invoker<fn_type, result_type> invoker{.fn_ = fn, .out_ = result};
            co_await execute_in_savepoint(state, std::move(pending), std::move(name), function_ref<task<void>()>(invoker), std::move(options));
            co_return std::move(*result);
        }
    }
    void require_postgresql_transaction(std::string_view feature) const;
    template <typename result_type>
    task<result_type> run_advisory_lock(std::string_view sql, std::span<const db_value> params, operation_options options);
    void reset() noexcept;
    void bind_capability_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop);
    void expire_capability() noexcept;

    [[nodiscard]] detail::db_query_backend query_backend(const lease_type& lease) const;
    template <bool with_count>
    static task<detail::db_query_result<with_count>> query_plan_prepared(state_type& state, detail::db_query_plan plan, detail::db_query_backend backend, operation_guard_type operation, operation_options options, stop_token request_stop, db_statement_policy policy);
    // Declared before state_: the lease token links through it until state_ dies.
    std::unique_ptr<const linked_operation_options> request_link_;
    state_owner_type state_;
    request_io_metrics* io_metrics_{nullptr};
    stop_token request_stop_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
    std::size_t option_borrows_{0};
    ::ruvia::capability_registration<&db_transaction::expire_capability> registration_;
};

// 复制只登记借用并复制选项，不复制连接租约。视图存活时不可移动或销毁事务；
// repository/builder 按值保存视图，返回的冷任务只借用事务而不借用视图。
class db_transaction_operations final : public db_command_set<db_transaction_operations> {
public:
    db_transaction_operations(const db_transaction_operations& other) noexcept :
        transaction_(other.transaction_),
        options_(other.options_),
        statement_policy_(other.statement_policy_),
        registration_(other.registration_) {
        ++transaction_->option_borrows_;
    }
    db_transaction_operations& operator=(const db_transaction_operations&) = delete;
    ~db_transaction_operations() {
        --transaction_->option_borrows_;
    }
    [[nodiscard]] db_transaction_operations with_options(operation_options options) const {
        registration_.require_active();
        return db_transaction_operations(*transaction_, override_operation_options(options_, std::move(options)), statement_policy_);
    }
    [[nodiscard]] db_transaction_operations with_statement_policy(db_statement_policy policy) const {
        registration_.require_active();
        return db_transaction_operations(*transaction_, options_, policy);
    }
    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) const;
    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

private:
    friend class db_transaction;
    friend class db_command_set<db_transaction_operations>;
    friend class db_statement_runner;
    friend class pg_transaction;

    db_transaction_operations(db_transaction& transaction, operation_options options, db_statement_policy policy) noexcept :
        transaction_(&transaction),
        options_(std::move(options)),
        statement_policy_(policy),
        registration_(transaction.registration_) {
        ++transaction_->option_borrows_;
    }
    [[nodiscard]] db_driver query_driver() const {
        return transaction_->query_driver();
    }
    [[nodiscard]] task<db_rows> start_query(detail::prepared_db_statement statement, db_statement_policy policy) const {
        return transaction_->start_query(std::move(statement), policy, options_);
    }
    [[nodiscard]] task<db_exec_result> start_execute(detail::prepared_db_statement statement, db_statement_policy policy) const {
        return transaction_->start_execute(std::move(statement), policy, options_);
    }
    [[nodiscard]] task<db_rows> query_task(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) const {
        return transaction_->query_task(query, options_, policy.value_or(statement_policy_));
    }
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count) const {
        return transaction_->query_and_count_task(query, count, options_, statement_policy_);
    }

    db_transaction* transaction_;
    operation_options options_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
    ::ruvia::capability_registration<&db_transaction::expire_capability>& registration_;
};

class db_query_result_cache final {
public:
    db_query_result_cache(const db_query_result_cache& other) noexcept;
    db_query_result_cache& operator=(const db_query_result_cache&) = delete;
    // Removes the entries cached under each id passed to cache(), including the
    // get_first/get_exists/get_count results a repository builder derived from it.
    // Both ids and tags are consumed before returning the cold task.
    [[nodiscard]] task<void> remove(std::span<const std::string_view> ids) const;
    template <typename... ids_type>
        requires(sizeof...(ids_type) > 0 && (std::convertible_to<ids_type&&, std::string_view> && ...))
    [[nodiscard]] task<void> remove(ids_type&&... ids) const {
        const std::string_view views[]{std::string_view(ids)...};
        return remove(std::span<const std::string_view>(views));
    }
    task<void> remove(std::initializer_list<std::string_view>) const = delete;
    [[nodiscard]] task<void> invalidate_tags(std::span<const std::string_view> tags) const;
    template <typename... tags_type>
        requires(sizeof...(tags_type) > 0 && (std::convertible_to<tags_type&&, std::string_view> && ...))
    [[nodiscard]] task<void> invalidate_tags(tags_type&&... tags) const {
        const std::string_view views[]{std::string_view(tags)...};
        return invalidate_tags(std::span<const std::string_view>(views));
    }
    task<void> invalidate_tags(std::initializer_list<std::string_view>) const = delete;
    [[nodiscard]] task<void> clear() const;

private:
    friend class db_executor;
    db_query_result_cache(detail::db_query_cache_state& state_value, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) noexcept;
    void expire_capability() noexcept;
    detail::db_query_cache_state* state_;
    request_io_metrics* io_metrics_;
    operation_options options_;
    stop_token request_stop_;
    ::ruvia::capability_registration<&db_query_result_cache::expire_capability> registration_;
};

class db_executor final : public db_command_set<db_executor> {
public:
    db_executor(const db_executor& other) noexcept;
    db_executor& operator=(const db_executor&) = delete;

    // Inherits an empty token; a supplied state replaces user cancellation.
    // Timeout can only tighten. Accumulate with linked_operation_options. A
    // request-bound handle links the request's cancellation into every
    // operation; with_options() cannot replace it.
    [[nodiscard]] db_executor with_options(operation_options options) const;
    [[nodiscard]] db_executor with_statement_policy(db_statement_policy policy) const;
    [[nodiscard]] db_statement_policy statement_policy() const noexcept {
        return statement_policy_;
    }
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] db_query_result_cache query_result_cache() const;
    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) const;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, std::span<const db_value> params = {}) const;
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) const;
    task<db_stream_result> query_stream(std::string_view sql, std::initializer_list<db_value> params) const = delete;
    task<db_stream_result> query_stream(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) const = delete;
    // The variadic and compile-time-checked forms of db_command_set, for a
    // streamed result.
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    [[nodiscard]] task<db_stream_result> query_stream(params_type&&... params) const {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(query_driver());
        return query_stream(sql.view(), std::forward<params_type>(params)...);
    }

    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, params_type&&... params) const {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_stream_owned(sql, statement_policy_, std::span<db_value>(values));
    }

    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, db_statement_policy policy, params_type&&... params) const {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_stream_owned(sql, policy, std::span<db_value>(values));
    }

    // Single transaction entrypoint. Runs `fn(tx)` inside a newly opened
    // transaction, committing automatically if `tx` remains active when `fn`
    // returns, rolling back if `fn` throws, and optionally retrying with
    // Full-Jitter exponential backoff on `db_error_kind::serialization_failure`
    // or `db_error_kind::deadlock_detected`.
    //
    // `fn(tx)` holds a Worker-local DB pool slot for the transaction's duration
    // and MUST NOT await external remote network I/O (HTTP, Redis, RPC) or
    // re-enter the same-alias outer `db_executor`.
    template <db_transaction_callback fn_type>
    [[nodiscard]] task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, db_transaction_options options = {}) const {
        registration_.require_active();
        validate_transaction_options(options);
        return registration_.attach(run_in_transaction<fn_type, db_transaction_result_t<fn_type>>(*this, std::move(fn), std::move(options)));
    }

    template <db_transaction_callback fn_type>
    [[nodiscard]] task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, db_transaction_options tx_options, operation_options options) const {
        return with_options(std::move(options)).in_transaction(std::move(fn), std::move(tx_options));
    }

    template <db_transaction_callback fn_type>
    [[nodiscard]] task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, operation_options options) const {
        return with_options(std::move(options)).in_transaction(std::move(fn), db_transaction_options{});
    }

private:
    static void validate_transaction_options(const db_transaction_options& tx_options);
    [[nodiscard]] task<db_stream_result> query_stream_owned(std::string_view sql, db_statement_policy policy, std::span<db_value> params) const;
    [[nodiscard]] task<db_transaction> begin_transaction(db_transaction_options options = {}) const;

    template <typename fn_type, typename result_type>
    static task<void> invoke_transaction_callback(fn_type& fn, std::optional<result_type>& out, db_transaction& tx) {
        out.reset();
        out.emplace(co_await std::invoke(fn, tx));
    }

    template <typename fn_type, typename result_type>
    struct transaction_callback_invoker final {
        fn_type& fn_;
        std::optional<result_type>& out_;

        [[nodiscard]] task<void> operator()(db_transaction& tx) const {
            return invoke_transaction_callback<fn_type, result_type>(fn_, out_, tx);
        }
    };

    template <typename fn_type>
    struct void_transaction_callback_invoker final {
        fn_type& fn_;

        [[nodiscard]] task<void> operator()(db_transaction& tx) const {
            return std::invoke(fn_, tx);
        }
    };

    static task<void> execute_in_transaction(
        const db_executor& executor,
        function_ref<task<void>(db_transaction&)> callback,
        db_transaction_options tx_options);

    template <typename fn_type, typename result_type>
    static task<result_type> run_in_transaction(db_executor executor, fn_type fn, db_transaction_options tx_options) {
        if constexpr (std::is_void_v<result_type>) {
            void_transaction_callback_invoker<fn_type> invoker{.fn_ = fn};
            co_await execute_in_transaction(executor, function_ref<task<void>(db_transaction&)>(invoker), std::move(tx_options));
        } else {
            std::optional<result_type> result;
            transaction_callback_invoker<fn_type, result_type> invoker{.fn_ = fn, .out_ = result};
            co_await execute_in_transaction(executor, function_ref<task<void>(db_transaction&)>(invoker), std::move(tx_options));
            co_return std::move(*result);
        }
    }
    friend struct detail::db_executor_access;
    friend class detail::db_registry;
    friend class db_command_set<db_executor>;
    friend class db_pipeline;
    friend class db_statement_runner;
    friend class pg_executor;

    [[nodiscard]] db_driver query_driver() const;
    [[nodiscard]] task<db_rows> start_query(detail::prepared_db_statement statement, db_statement_policy policy) const;
    [[nodiscard]] task<db_exec_result> start_execute(detail::prepared_db_statement statement, db_statement_policy policy) const;
    [[nodiscard]] task<db_rows> query_task(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count) const;

    // cache is nullptr when the alias has no query cache; without Redis
    // support it is always nullptr. `io_metrics` is the request's counter
    // block, or null outside a request.
    db_executor(detail::db_pool_ref_type client, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, db_statement_policy statement_policy = db_statement_policy::cached) noexcept;
    [[nodiscard]] detail::db_query_backend query_backend() const;
    static task<db_stream_result> query_stream_prepared(detail::db_pool_ref_type client, std::string sql, std::vector<db_value> params, db_statement_policy policy, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    static task<db_transaction> begin_transaction_prepared(detail::db_query_backend backend, ::ruvia::capability_scope& capability_scope, operation_options operation_options, stop_token request_stop, db_transaction_options transaction_options, db_statement_policy statement_policy);

    detail::db_query_cache_state* cache_{nullptr};
    detail::db_pool_ref_type client_;
    request_io_metrics* io_metrics_{nullptr};
    operation_options options_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
    // The caller request's cancellation, linked into every operation; empty
    // outside a request.
    stop_token request_stop_;
    friend db_executor detail::db_from_services(ruvia::const_worker_services);
    friend db_executor detail::db_from_services(ruvia::const_worker_services, std::string_view);
    [[nodiscard]] db_executor bind_caller_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) &&;
    void expire_capability() noexcept;
    ::ruvia::capability_registration<&db_executor::expire_capability> registration_;
};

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

    [[nodiscard]] std::size_t size() const noexcept {
        return commands_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return commands_.empty();
    }
    void clear() noexcept {
        commands_.clear();
    }

    db_pipeline& query(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {
        return add_command(sql, params, true, statement_policy_);
    }
    [[nodiscard]] db_pipeline&& query(std::string_view sql, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(query(sql, params));
    }
    db_pipeline& query(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {
        return add_command(sql, params, true, policy);
    }
    [[nodiscard]] db_pipeline&& query(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(query(sql, policy, params));
    }
    db_pipeline& query(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    db_pipeline&& query(std::string_view sql, std::initializer_list<db_value> params) && = delete;
    db_pipeline& query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;
    db_pipeline&& query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) && = delete;
    db_pipeline& query(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] db_pipeline&& query(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) && RUVIA_LIFETIMEBOUND {
        return std::move(query(q, policy));
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    db_pipeline& query(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return add_command_owned(sql, std::span<db_value>(values), true, statement_policy_);
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] db_pipeline&& query(std::string_view sql, params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(query(sql, std::forward<params_type>(params)...));
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    db_pipeline& query(std::string_view sql, db_statement_policy policy, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return add_command_owned(sql, std::span<db_value>(values), true, policy);
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] db_pipeline&& query(std::string_view sql, db_statement_policy policy, params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(query(sql, policy, std::forward<params_type>(params)...));
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    db_pipeline& query(params_type&&... params) & RUVIA_LIFETIMEBOUND {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(driver_);
        return query(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    [[nodiscard]] db_pipeline&& query(params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(query<sql, driver>(std::forward<params_type>(params)...));
    }

    db_pipeline& execute(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {
        return add_command(sql, params, false, statement_policy_);
    }
    [[nodiscard]] db_pipeline&& execute(std::string_view sql, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(sql, params));
    }
    db_pipeline& execute(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {
        return add_command(sql, params, false, policy);
    }
    [[nodiscard]] db_pipeline&& execute(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(sql, policy, params));
    }
    db_pipeline& execute(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    db_pipeline&& execute(std::string_view sql, std::initializer_list<db_value> params) && = delete;
    db_pipeline& execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;
    db_pipeline&& execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) && = delete;
    db_pipeline& execute(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] db_pipeline&& execute(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(q, policy));
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    db_pipeline& execute(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return add_command_owned(sql, std::span<db_value>(values), false, statement_policy_);
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] db_pipeline&& execute(std::string_view sql, params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(sql, std::forward<params_type>(params)...));
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    db_pipeline& execute(std::string_view sql, db_statement_policy policy, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return add_command_owned(sql, std::span<db_value>(values), false, policy);
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] db_pipeline&& execute(std::string_view sql, db_statement_policy policy, params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(sql, policy, std::forward<params_type>(params)...));
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    db_pipeline& execute(params_type&&... params) & RUVIA_LIFETIMEBOUND {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(driver_);
        return execute(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    [[nodiscard]] db_pipeline&& execute(params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(execute<sql, driver>(std::forward<params_type>(params)...));
    }

    [[nodiscard]] task<std::vector<db_pipeline_result>> flush(operation_options options = {}) &;
    [[nodiscard]] task<std::vector<db_pipeline_result>> flush(operation_options options = {}) &&;

private:
    friend class db_executor;
    friend class db_transaction;
    friend class db_transaction_operations;

    db_pipeline(detail::db_pool_ref_type client, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, operation_options options, stop_token request_stop, db_driver driver, db_statement_policy statement_policy) noexcept;
    db_pipeline(db_transaction& transaction, operation_options options, db_statement_policy statement_policy) noexcept;

    db_pipeline& add_command(std::string_view sql, std::span<const db_value> params, bool returns_rows, db_statement_policy policy);
    db_pipeline& add_command_owned(std::string_view sql, std::span<db_value> params, bool returns_rows, db_statement_policy policy);
    void expire_capability() noexcept;
    static task<std::vector<db_pipeline_result>> flush_pooled_task(detail::db_pool_ref_type client, detail::db_query_cache_state* cache, request_io_metrics* io_metrics, operation_options options, stop_token request_stop, std::vector<detail::db_pipeline_command> commands);

    std::vector<detail::db_pipeline_command> commands_{};
    std::variant<detail::db_pool_ref_type, std::weak_ptr<db_transaction::state_type>> target_{};
    detail::db_query_cache_state* cache_{nullptr};
    request_io_metrics* io_metrics_{nullptr};
    operation_options options_{};
    stop_token request_stop_{};
    db_driver driver_{db_driver::unspecified};
    db_statement_policy statement_policy_{db_statement_policy::cached};
    ::ruvia::capability_registration<&db_pipeline::expire_capability> registration_{};
};

// Lightweight non-templated statement execution handle shared by ORM
// repositories and query builders across pooled executors, transactions and
// transaction option views.
class db_statement_runner final {
public:
    explicit db_statement_runner(const db_executor& executor) noexcept;
    explicit db_statement_runner(db_transaction& transaction RUVIA_LIFETIMEBOUND) noexcept;
    db_statement_runner(db_transaction&&) = delete;
    db_statement_runner(const db_transaction&&) = delete;
    explicit db_statement_runner(const db_transaction_operations& transaction) noexcept;
    db_statement_runner(const db_statement_runner&) noexcept = default;
    db_statement_runner& operator=(const db_statement_runner&) = delete;
    db_statement_runner(db_statement_runner&&) noexcept = default;
    db_statement_runner& operator=(db_statement_runner&&) = delete;
    ~db_statement_runner() = default;

    [[nodiscard]] db_driver query_driver() const;
    void require_active() const;
    [[nodiscard]] task<db_rows> query(const db_query& query) const;
    [[nodiscard]] task<db_exec_result> execute(const db_query& query) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const;

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> query_mapped(const db_query& query, mapper_type mapper) const {
        auto prepared = start_query_task(query);
        auto mapped = detail::map_db_query<result_type>(std::move(prepared), std::move(mapper));
        return capability_scope().attach(std::move(mapped));
    }

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<std::pair<result_type, std::uint64_t>> query_mapped_and_count(const db_query& query, const db_query& count, mapper_type mapper) const {
        auto prepared = start_query_and_count_task(query, count);
        auto mapped = detail::map_db_query_and_count<result_type>(std::move(prepared), std::move(mapper));
        return capability_scope().attach(std::move(mapped));
    }

private:
    template <typename>
    friend class db_repository;
    template <typename>
    friend class db_query_builder;
    template <typename>
    friend class db_write_query_builder;
    friend class detail::db_query_builder_core;
    friend class detail::db_write_builder_core;

    [[nodiscard]] task<db_exec_result> execute_prepared(std::string sql) const;
    void require_streamable() const;
    [[nodiscard]] task<db_stream_result> query_stream_prepared(std::string sql, std::vector<db_value> params) const;
    [[nodiscard]] task<db_rows> start_query_task(const db_query& query) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> start_query_and_count_task(const db_query& query, const db_query& count) const;
    [[nodiscard]] ::ruvia::capability_scope& capability_scope() const;

    std::variant<db_executor, db_transaction*, db_transaction_operations> target_;
};

// One database pool bound to one Ruvia event loop. It is the standalone
// counterpart of worker_services_access::db(): application-created and attached workers use
// the same worker-local backend without an HTTP application or a special context.
class db_client final {
public:
    db_client(event_loop_ref loop, const db_config& config);
    // Cache operations delegate to a caller-supplied db_query_cache_store on
    // the same worker. Shut this client down before retiring the store's dependencies.
    db_client(event_loop_ref loop, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy);
#ifdef RUVIA_ENABLE_REDIS
    // Cache operations borrow an existing Redis capability on the same worker.
    // Connect Redis first and shut this client down before its Redis owner.
    db_client(event_loop_ref loop, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy);
#endif
    ~db_client();

    db_client(const db_client&) = delete;
    db_client& operator=(const db_client&) = delete;
    db_client(db_client&&) = delete;
    db_client& operator=(db_client&&) = delete;

    // Lazy and worker-affine. Options are owned at call time; the timeout
    // starts with the task and covers DNS, connection and initialization.
    // It may only tighten configuration. Only the first starter may connect.
    [[nodiscard]] task<void> connect(operation_options options = {}) &;
    task<void> connect(operation_options = {}) && = delete;

    // Handles and operations borrow this client's open lifecycle. A temporary
    // client would begin pool shutdown at the end of the full expression.
    // Each call registers one allocation-free capability with the client
    // operation scope, so keep the returned handle for a sequence of commands
    // instead of calling executor() per command. Like db(host), the handle
    // carries no operation options; derive them with with_options().
    [[nodiscard]] db_executor executor() const& RUVIA_LIFETIMEBOUND;
    db_executor executor() const&& = delete;

    // Idempotent and callable from any thread. Pool teardown runs on the bound
    // event loop; use shutdown() when its completion must be awaited.
    void request_stop() noexcept;
    // Pending pool waiters report backend_error_code::closing, distinct from
    // user-token cancellation (backend_error_code::cancelled).
    // Requests cancellation, joins worker-owned operations, and completes on
    // the bound event loop after the client teardown is finished.
    [[nodiscard]] task<void> shutdown() &;
    task<void> shutdown() && = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

private:
    friend struct detail::db_executor_access;
    std::shared_ptr<detail::db_client_state> state_;
};

// Immediate host installer for `host.install(use_db(...))` or
// `host.install(clear_db())` to clear all registered database aliases before start.
class db_installer final {
public:
    void operator()(application& app) &&;
    void operator()(test_app& app) &&;
    void operator()(application&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;

private:
    friend db_installer use_db(db_registration_config config) noexcept;
    friend db_installer use_db(db_config config) noexcept;
    friend db_installer clear_db() noexcept;

    explicit db_installer(std::optional<db_registration_config> config) noexcept :
        config_(std::move(config)) {}

    std::optional<db_registration_config> config_;
};

// Immediate host installer for `host.install(bind_db(alias, client))`.
class borrowed_db_installer final {
public:
    void operator()(::ruvia::router& target) &&;
    void operator()(test_app& target) &&;
    void operator()(::ruvia::router&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;

private:
    friend borrowed_db_installer bind_db(borrowed_text alias, const db_client& client) noexcept;

    borrowed_db_installer(borrowed_text alias, const db_client& client) noexcept :
        alias_(alias),
        client_(&client) {}

    borrowed_text alias_;
    const db_client* client_;
};

[[nodiscard]] inline db_installer use_db(db_registration_config config) noexcept {
    return db_installer(std::move(config));
}
[[nodiscard]] inline db_installer use_db(db_config config) noexcept {
    return db_installer(db_registration_config{.config_ = std::move(config)});
}
[[nodiscard]] inline db_installer clear_db() noexcept {
    return db_installer(std::nullopt);
}
[[nodiscard]] inline borrowed_db_installer bind_db(borrowed_text alias, const db_client& client RUVIA_LIFETIMEBOUND) noexcept {
    return borrowed_db_installer(alias, client);
}
borrowed_db_installer bind_db(borrowed_text, const db_client&&) = delete;

// Resolves a worker-local database executor from context, request_stream, or
// web_worker_context.
template <typename host_type>
[[nodiscard]] db_executor db(const worker_services_access<host_type>& host) {
    return detail::db_from_services(host.worker_services());
}
template <typename host_type>
[[nodiscard]] db_executor db(const worker_services_access<host_type>& host, std::string_view alias) {
    return detail::db_from_services(host.worker_services(), alias);
}
template <typename host_type>
db_executor db(const worker_services_access<host_type>&&) = delete;
template <typename host_type>
db_executor db(const worker_services_access<host_type>&&, std::string_view) = delete;

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
