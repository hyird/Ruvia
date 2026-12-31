#include "ruvia/db_stream_result.h"

#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "sql/cache/db_query_cache.h"
#include "sql/execution/db_pool.h"
#include "sql/query/db_query_storage.h"
#include "sql/transaction/db_operation_state.h"

namespace ruvia {

namespace {

// A stopped read or close never touches the connection.
template <typename guard_type>
[[nodiscard]] linked_operation_options admit_stream_operation(guard_type& operation, operation_options overrides, const stop_token& request_stop = {}) {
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

}  // namespace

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

    using operation_state_type = detail::db_operation_state<lease_type>;
    using operation_guard_type = detail::db_operation_guard<lease_type>;

    state_type(lease_type lease, std::vector<std::string> column_names) :
        column_names_(column_names),
        row_storage_(),
        operation_(std::move(lease)) {
        row_storage_.column_names_ = std::move(column_names);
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

    static task<std::optional<db_row>> read_task(request_io_metrics* io_metrics, state_type& state, operation_guard_type pending, operation_options operation_value, stop_token request_stop);
    static task<void> close_task(request_io_metrics* io_metrics, state_type& state, operation_guard_type pending, operation_options operation_value, stop_token request_stop);

    std::vector<std::string> column_names_;
    detail::db_rows_storage row_storage_;
    detail::db_query_cache_state* cache_{nullptr};
    detail::db_write_set writes_{};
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
    return registration_.attach(state_type::read_task(io_metrics_, *state_, state_type::operation_guard_type(state_->operation_), std::move(operation), request_stop_));
}

task<std::optional<db_row>> db_stream_result::state_type::read_task(request_io_metrics* io_metrics, state_type& state, operation_guard_type pending, operation_options operation_value, stop_token request_stop) {
    scoped_request_io_timer timer(io_metrics, "db");
    auto& row_storage = state.row_storage_;
    operation_guard_type operation(std::move(pending));
    operation.start();
    auto effective = admit_stream_operation(operation, std::move(operation_value), request_stop);
    auto& lease_value = operation.lease();
    auto read_op = [&] {
        try {
            return detail::visit_db_pool(lease_value.client_, [&](auto& client) {
                return client.read_stream_row(lease_value.slot_, row_storage, effective.options());
            });
        } catch (...) {
            row_storage = {};
            lease_value.abort();
            state.schedule_pending_writes();
            throw;
        }
    }();
    std::optional<db_row> row;
    std::exception_ptr failure;
    try {
        row = co_await std::move(read_op);
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure != nullptr) {
        auto* cache = state.cache_;
        auto writes = std::exchange(state.writes_, {});
        row_storage = {};
        operation.finish_failed();
        if (auto cleanup = detail::settle_db_writes(cache, writes, io_metrics, std::move(failure), "invalidating cache after failed streaming database read")) {
            co_await std::move(*cleanup);
        }
        co_return std::nullopt;
    }
    if (row) {
        operation.finish_active();
    } else {
        auto* cache = state.cache_;
        auto writes = std::exchange(state.writes_, {});
        row_storage = {};
        operation.finish_closed();
        if (auto cleanup = detail::settle_db_writes(cache, writes, io_metrics, nullptr, "invalidating cache after streaming database query")) {
            co_await std::move(*cleanup);
        }
    }
    co_return row;
}

task<void> db_stream_result::close(operation_options operation) & {
    registration_.require_active();
    return registration_.attach(state_type::close_task(io_metrics_, *state_, state_type::operation_guard_type(state_->operation_), std::move(operation), request_stop_));
}

task<void> db_stream_result::state_type::close_task(request_io_metrics* io_metrics, state_type& state, operation_guard_type pending, operation_options operation_value, stop_token request_stop) {
    scoped_request_io_timer timer(io_metrics, "db");
    auto& row_storage = state.row_storage_;
    operation_guard_type operation(std::move(pending));
    if (operation.finished()) {
        row_storage = {};
        co_return;
    }
    operation.start();
    auto effective = admit_stream_operation(operation, std::move(operation_value), request_stop);
    auto& lease_value = operation.lease();
    auto close_op = [&] {
        try {
            return detail::visit_db_pool(lease_value.client_, [&](auto& client) {
                return client.close_stream(lease_value.slot_, effective.options());
            });
        } catch (...) {
            row_storage = {};
            lease_value.abort();
            state.schedule_pending_writes();
            throw;
        }
    }();
    std::exception_ptr failure;
    try {
        co_await std::move(close_op);
    } catch (...) {
        failure = std::current_exception();
    }
    auto* cache = state.cache_;
    auto writes = std::exchange(state.writes_, {});
    row_storage = {};
    if (failure != nullptr) {
        operation.finish_failed();
    } else {
        operation.finish_closed();
    }
    if (auto cleanup = detail::settle_db_writes(cache, writes, io_metrics, std::move(failure), "invalidating cache after closing streaming database query")) {
        co_await std::move(*cleanup);
    }
}

void db_stream_result::reset() noexcept {
    if (state_ != nullptr) {
        state_->operation_.reset();
        state_->schedule_pending_writes();
        state_->row_storage_ = {};
    }
    request_stop_ = {};
}

}  // namespace ruvia
