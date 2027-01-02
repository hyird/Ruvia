#include "ruvia/db_stream_result.h"

#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "sql/cache/db_query_cache.h"
#include "sql/execution/db_connection_lease.h"
#include "sql/execution/db_pool.h"
#include "sql/query/db_query_storage.h"
#include "sql/transaction/db_operation_state.h"

namespace ruvia {

struct db_stream_result::state_type final {
    struct lease_type final {
        detail::db_connection_lease connection_;
        operation_options options_;
    };

    using operation_state_type = detail::db_operation_state<lease_type>;
    using operation_guard_type = detail::db_operation_guard<lease_type>;

    state_type(lease_type lease, std::vector<std::string> column_names) :
        row_storage_{.column_names_ = std::move(column_names)},
        operation_(std::move(lease)) {
        detail::db_result_access::finalize_columns(row_storage_);
    }

    ~state_type() {
        operation_.reset();
        schedule_pending_writes();
    }

    void schedule_pending_writes() noexcept {
        if (cache_ != nullptr && !writes_.empty()) {
            auto pending = std::exchange(writes_, {});
            cache_->schedule_invalidate_writes(std::move(pending));
        }
    }

    template <bool reading>
    static task<std::conditional_t<reading, std::optional<db_row>, void>> run(request_io_metrics* io_metrics, std::weak_ptr<state_type> pending, operation_options overrides, stop_token request_stop);

    void release_rows() noexcept {
        // Keep outstanding column_names() spans valid through EOF and close.
        row_storage_ = {.column_names_ = std::move(row_storage_.column_names_)};
    }

    detail::db_rows_storage row_storage_;
    detail::db_query_cache_state* cache_{nullptr};
    detail::db_write_set writes_{};
    operation_state_type operation_;
};

db_stream_result::db_stream_result() noexcept = default;

db_stream_result::db_stream_result(detail::db_connection_lease connection, std::vector<std::string> column_names, operation_options options) :
    state_(std::make_shared<state_type>(state_type::lease_type{std::move(connection), std::move(options)}, std::move(column_names))) {}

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
    return state_ != nullptr ? std::span<const std::string>(state_->row_storage_.column_names_) : std::span<const std::string>{};
}

void db_stream_result::bind_capability_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, optional_operation_link request_link, stop_token request_stop) {
    request_link_ = std::move(request_link);
    request_stop_ = std::move(request_stop);
    io_metrics_ = io_metrics;
    registration_.bind(scope, *this);
}

void db_stream_result::attach_write_invalidation(detail::db_query_cache_state* cache, detail::db_write_set&& writes) noexcept {
    if (state_ != nullptr && cache != nullptr && !writes.empty()) {
        state_->cache_ = cache;
        state_->writes_ = std::move(writes);
    }
}

void db_stream_result::expire_capability() noexcept {
    reset();
}

task<std::optional<db_row>> db_stream_result::read(operation_options operation) & {
    registration_.require_active();
    return registration_.attach(state_type::run<true>(io_metrics_, state_, std::move(operation), request_stop_));
}

task<void> db_stream_result::close(operation_options operation) & {
    registration_.require_active();
    return registration_.attach(state_type::run<false>(io_metrics_, state_, std::move(operation), request_stop_));
}

template <bool reading>
task<std::conditional_t<reading, std::optional<db_row>, void>> db_stream_result::state_type::run(request_io_metrics* io_metrics, std::weak_ptr<state_type> pending, operation_options overrides, stop_token request_stop) {
    auto owner = pending.lock();
    if (!owner) {
        throw std::logic_error("database stream is no longer active");
    }
    auto& state = *owner;
    operation_guard_type operation(state.operation_);
    if constexpr (!reading) {
        if (operation.finished()) {
            co_return;
        }
    }
    operation.start();
    // From here the worker-local operation guard enforces the running borrow.
    // The frame must not keep the lease alive past its stream owner.
    owner.reset();
    auto& lease = operation.lease();
    const bool replaces_user_stop = overrides.stop_token_.has_state();
    auto effective = override_operation_options(lease.options_, std::move(overrides));
    if (effective.stop_token_.stop_requested() || (replaces_user_stop && request_stop.stop_requested())) {
        // A pre-cancelled read or close never touches the connection.
        const auto driver = detail::db_pool_driver(lease.connection_.pool());
        operation.finish_active();
        throw db_error(backend_error_code::cancelled, driver, "database operation cancelled");
    }
    std::exception_ptr failure;
    try {
        scoped_request_io_timer timer(io_metrics, "db");
        // The inherited token already includes request cancellation.
        linked_operation_options linked(effective, replaces_user_stop ? request_stop : stop_token{});
        auto& connection = lease.connection_;
        auto row = co_await detail::visit_db_pool(connection.pool(), [&](auto& client) {
            return client.advance_stream(connection, reading ? &state.row_storage_ : nullptr, linked.options(), state.writes_);
        });
        if constexpr (reading) {
            if (row) {
                operation.finish_active();
                co_return row;
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }

    // EOF, close and every failure (including cold task allocation) retire
    // the same connection owner before cache invalidation can suspend.
    auto* cache = state.cache_;
    auto writes = std::exchange(state.writes_, {});
    state.release_rows();
    if (failure) {
        operation.finish_failed();
    } else {
        operation.finish_closed();
    }
    co_await detail::settle_db_writes(cache, writes, io_metrics, std::move(failure), "invalidating cache after streaming database query");
    if constexpr (reading) {
        co_return std::nullopt;
    }
}

void db_stream_result::reset() noexcept {
    if (state_ != nullptr) {
        state_->operation_.reset();
        state_->schedule_pending_writes();
        state_->release_rows();
    }
    request_stop_ = {};
}

}  // namespace ruvia
