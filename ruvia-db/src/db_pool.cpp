#include "db_pool.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "config_validation.h"
#include "db_query_cache.h"
#include "ruvia/client_tls.h"
#include "ruvia/db_executor.h"
#include "ruvia/decimal_text.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/failure_report.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/timeout_duration.h"

namespace ruvia::detail {
namespace {

void observe_batch_ddl(auto& pool, const db_pipeline_batch& batch) noexcept {
    if (std::ranges::any_of(batch.affected(), [](const auto& cmd) {
        return is_ddl_sql(cmd.sql_);
    })) {
        pool.increment_ddl_epoch();
    }
}

void append_list_separator(std::string& output) {
    if (!output.empty()) {
        output.push_back(',');
    }
}

void append_db_resolved_address(db_resolved_addresses_type& addresses, const asio::ip::address& endpoint, db_driver driver) {
    std::string address;
    try {
        address = endpoint.to_string();
    } catch (const std::system_error& error) {
        throw db_error(backend_error_code::connect_failed, driver, system_error_text(error),
            db_error_info{.kind_ = db_error_kind::connection_lost, .vendor_code_ = error.code().value()});
    }
    if (std::ranges::none_of(addresses, [&address](const std::string& existing) {
        return std::string_view(existing) == address;
    })) {
        addresses.emplace_back(address.data(), address.size());
    }
}

[[nodiscard]] const worker_ref& require_db_worker(const worker_ref& worker_value) {
    if (!worker_value.valid()) {
        throw std::invalid_argument("database pool requires a valid worker");
    }
    return worker_value;
}

[[noreturn]] void rethrow_db_wait_failure(db_driver driver, const std::exception_ptr& failure) {
    try {
        std::rethrow_exception(failure);
    } catch (const db_error&) {
        throw;
    } catch (const std::system_error& error) {
        throw db_error(backend_error_code::io_error, driver, system_error_text(error),
            db_error_info{.kind_ = db_error_kind::connection_lost, .vendor_code_ = error.code().value()});
    }
}

// Whether a slot can serve the next statement after this failure. A driver
// reports a statement the server rejected, or a result shape the caller got
// wrong, only once the command has been drained and the connection is idle
// again -- closing the slot itself when it cannot get there -- so those leave
// the connection reusable. Every other failure may have interrupted an
// exchange, and the slot is closed.
[[nodiscard]] bool db_slot_reusable_after(const std::exception_ptr& failure) noexcept {
    try {
        std::rethrow_exception(failure);
    } catch (const db_error& error) {
        return error.code() == backend_error_code::command_failed;
    } catch (const std::invalid_argument&) {
        return true;
    } catch (...) {
        return false;
    }
}

// Both views refer to static SQL literals.
struct db_transaction_start_plan final {
    db_c_str_view configure_{};
    db_c_str_view begin_{};
};

[[nodiscard]] db_transaction_start_plan make_db_transaction_start_plan(db_driver driver, db_transaction_options options) {
    const auto isolation = static_cast<unsigned>(options.isolation_);
    const auto access = static_cast<unsigned>(options.access_mode_);
    if (isolation > static_cast<unsigned>(db_transaction_isolation::serializable) || access > static_cast<unsigned>(db_transaction_access_mode::read_only)) {
        throw std::invalid_argument("unsupported transaction options");
    }
    if (driver == db_driver::postgresql) {
        static constexpr std::array<std::array<db_c_str_view, 3>, 5> commands{{
            {"BEGIN", "BEGIN READ WRITE", "BEGIN READ ONLY"},
            {"BEGIN ISOLATION LEVEL READ UNCOMMITTED", "BEGIN ISOLATION LEVEL READ UNCOMMITTED READ WRITE", "BEGIN ISOLATION LEVEL READ UNCOMMITTED READ ONLY"},
            {"BEGIN ISOLATION LEVEL READ COMMITTED", "BEGIN ISOLATION LEVEL READ COMMITTED READ WRITE", "BEGIN ISOLATION LEVEL READ COMMITTED READ ONLY"},
            {"BEGIN ISOLATION LEVEL REPEATABLE READ", "BEGIN ISOLATION LEVEL REPEATABLE READ READ WRITE", "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY"},
            {"BEGIN ISOLATION LEVEL SERIALIZABLE", "BEGIN ISOLATION LEVEL SERIALIZABLE READ WRITE", "BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY"},
        }};
        return {.begin_ = commands[isolation][access]};
    }
    if (driver == db_driver::mariadb) {
        static constexpr std::array<db_c_str_view, 5> configure{"", "SET TRANSACTION ISOLATION LEVEL READ UNCOMMITTED", "SET TRANSACTION ISOLATION LEVEL READ COMMITTED", "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ", "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE"};
        static constexpr std::array<db_c_str_view, 3> commands{"START TRANSACTION", "START TRANSACTION READ WRITE", "START TRANSACTION READ ONLY"};
        return {.configure_ = configure[isolation], .begin_ = commands[access]};
    }
    throw std::invalid_argument("transaction options require a database driver");
}
}  // namespace

bool is_ambiguous_db_commit_failure(const std::exception_ptr& failure) noexcept {
    try {
        std::rethrow_exception(failure);
    } catch (const db_error& error) {
        return error.code() != backend_error_code::command_failed;
    } catch (...) {
        return true;
    }
}

void collect_pipeline_command_writes(db_write_set& writes, const db_pipeline_command& command) {
    if (!command.has_precomputed_write_effects_) {
        writes.collect(command.sql_);
        return;
    }
    writes.wildcard_ |= command.precomputed_wildcard_write_;
    for (const auto& tag : command.precomputed_write_tags_) {
        if (std::ranges::find(writes.tables_, tag) == writes.tables_.end()) {
            writes.tables_.push_back(tag);
        }
    }
}

void db_pipeline_batch::collect_write_tags(db_write_set& writes) const {
    if (postgresql_) {
        const auto collect_range = [&](std::size_t begin, std::size_t end) {
            for (const auto& cmd : commands_.subspan(begin, end - begin)) {
                collect_pipeline_command_writes(writes, cmd);
            }
        };
        for (const auto& range : postgresql_->committed_) {
            collect_range(range.begin_, range.end_);
        }
        if (postgresql_->pending_commit_ != db_statement_commit::none) {
            collect_range(postgresql_->pending_begin_, postgresql_->pending_commit_end_);
        }
        return;
    }
    for (const auto& cmd : affected()) {
        collect_pipeline_command_writes(writes, cmd);
    }
}

void db_transaction_statement::collect_sql(std::string_view sql) {
    if (pending_ != nullptr) {
        pending_->collect(sql);
    }
}

void db_transaction_statement::collect_command(const db_pipeline_command& command) {
    if (pending_ != nullptr) {
        collect_pipeline_command_writes(*pending_, command);
    }
}

void db_transaction_statement::discard_pending() noexcept {
    if (pending_ != nullptr) {
        pending_->tables_.clear();
        pending_->wildcard_ = false;
    }
}

void db_transaction_statement::record_boundary(bool certain) {
    if (pending_ == nullptr || pending_->empty()) {
        return;
    }
    if (certain && committed_.empty()) {
        committed_ = std::exchange(*pending_, {});
        return;
    }
    committed_.wildcard_ |= pending_->wildcard_;
    for (auto& tag : pending_->tables_) {
        if (std::ranges::find(committed_.tables_, tag) == committed_.tables_.end()) {
            if (certain) {
                committed_.tables_.push_back(std::move(tag));
            } else {
                committed_.tables_.push_back(tag);
            }
        }
    }
    if (certain) {
        discard_pending();
    }
}

void db_transaction_statement::settle_batch(const db_pipeline_batch& batch, db_driver driver, bool started_outside_transaction, bool failed) {
    if (pending_ == nullptr) {
        return;
    }
    if (const auto& pg = batch.postgresql_) {
        if (pg->first_boundary_ == db_postgresql_batch::boundary::committed) {
            record_boundary(true);
        } else if (pg->first_boundary_ == db_postgresql_batch::boundary::discarded) {
            discard_pending();
        }
        for (const auto& range : pg->committed_) {
            for (const auto& cmd : batch.commands_.subspan(range.begin_, range.end_ - range.begin_)) {
                collect_pipeline_command_writes(committed_, cmd);
            }
        }
        const auto collect_pending_range = [&](std::size_t begin, std::size_t end) {
            for (const auto& cmd : batch.commands_.subspan(begin, end - begin)) {
                collect_pipeline_command_writes(*pending_, cmd);
            }
        };
        collect_pending_range(pg->pending_begin_, pg->pending_commit_end_);
        if (pg->pending_commit_ != db_statement_commit::none) {
            record_boundary(pg->pending_commit_ == db_statement_commit::confirmed);
        }
        collect_pending_range(pg->pending_commit_end_, (std::max)(pg->pending_commit_end_, batch.possibly_applied_));
        return;
    }
    const auto affected = batch.affected();
    for (const auto& cmd : affected.first(batch.committed_prefix_)) {
        collect_pipeline_command_writes(*pending_, cmd);
    }
    if (batch.committed_prefix_ != 0) {
        record_boundary(true);
    }
    bool ambiguous = started_outside_transaction || batch.committed_prefix_ != 0;
    const auto remaining = affected.subspan(batch.committed_prefix_);
    for (const auto& cmd : remaining) {
        collect_pipeline_command_writes(*pending_, cmd);
#ifdef RUVIA_ENABLE_MARIADB
        if (driver == db_driver::mariadb) {
            ambiguous |= failed && possible_maria_commit_on_error(cmd.sql_);
        }
#else
        (void)driver;
#endif
    }
    if (failed && ambiguous && !remaining.empty()) {
        record_boundary(false);
    }
}

db_resolved_addresses_type collect_db_resolved_addresses(const dns_resolve_result& results, db_driver driver) {
    db_resolved_addresses_type addresses;
    if (results.literal_) {
        addresses.reserve(1);
        append_db_resolved_address(addresses, results.literal_->address(), driver);
    } else {
        addresses.reserve(results.addresses_.size());
        for (const auto& result : results.addresses_) {
            append_db_resolved_address(addresses, result.endpoint().address(), driver);
        }
    }
    if (addresses.empty()) {
        throw db_error(backend_error_code::connect_failed, driver, "database host resolved to no addresses",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
    return addresses;
}

std::string make_mariadb_resolved_host_list(std::span<const std::string> addresses) {
    if (addresses.empty()) {
        throw std::invalid_argument("MariaDB resolved host list must not be empty");
    }
    std::size_t total_size = addresses.size() - 1U;
    const bool multiple = addresses.size() > 1;
    for (const auto& address : addresses) {
        total_size += address.size() + (multiple && address.find(':') != std::string_view::npos ? 2U : 0U);
    }
    std::string output;
    output.reserve(total_size);
    for (const auto& address : addresses) {
        append_list_separator(output);
        if (multiple && (address.find(':') != std::string_view::npos)) {
            output.push_back('[');
            output.append(address);
            output.push_back(']');
        } else {
            output.append(address);
        }
    }
    return output;
}

postgresql_resolved_host_list make_postgresql_resolved_host_list(std::string_view logical_host, std::span<const std::string> addresses) {
    if (logical_host.empty() || addresses.empty()) {
        throw std::invalid_argument("PostgreSQL resolved host list must not be empty");
    }
    std::size_t addresses_size = addresses.size() - 1U;
    for (const auto& address : addresses) {
        addresses_size += address.size();
    }
    postgresql_resolved_host_list output{std::string{}, std::string{}};
    output.hosts_.reserve(addresses.size() * (logical_host.size() + 1U) - 1U);
    output.addresses_.reserve(addresses_size);
    for (const auto& address : addresses) {
        append_list_separator(output.hosts_);
        append_list_separator(output.addresses_);
        output.hosts_.append(logical_host);
        output.addresses_.append(address);
    }
    return output;
}

std::array<char, 6> format_db_port(std::uint16_t port) {
    std::array<char, max_decimal_size> digits;
    const auto text = format_decimal(digits, port);
    std::array<char, 6> output{};
    text.copy(output.data(), text.size());
    return output;
}

template <typename driver_type>
void db_pool<driver_type>::slot_policy::throw_acquire_failure(const db_pool& pool, wait_status status) {
    switch (status) {
        case wait_status::timed_out:
            throw db_error(backend_error_code::timeout, pool.config_.driver_, "database connection pool acquire timed out",
                db_error_info{.kind_ = db_error_kind::statement_timeout});
        case wait_status::cancelled:
            throw db_error(backend_error_code::cancelled, pool.config_.driver_, "database operation cancelled",
                db_error_info{.kind_ = db_error_kind::other});
        case wait_status::closed:
        case wait_status::worker_stopping:
            throw pool.closing_error();
        case wait_status::value:
            break;
    }
    std::terminate();
}

template <typename driver_type>
void db_pool<driver_type>::slot_policy::throw_aborted(const db_pool& pool, pool_slot_abort_reason reason) {
    if (reason == pool_slot_abort_reason::cancelled) {
        throw db_error(backend_error_code::cancelled, pool.config_.driver_, "database operation cancelled",
            db_error_info{.kind_ = db_error_kind::other});
    }
    throw pool.closing_error();
}

template <typename driver_type>
void db_pool<driver_type>::slot_policy::expire_slot(db_pool& pool, std::size_t index, db_deadline_kind kind) noexcept {
    auto& slot = pool.slots_[index];
    switch (kind) {
        case db_deadline_kind::resolve:
            slot.resolver_.cancel();
            return;
        case db_deadline_kind::socket:
            slot.wait_socket_.cancel();
            return;
        case db_deadline_kind::sleep:
            if (auto continuation = std::exchange(slot.deadline_continuation_, {})) {
                (void)pool.worker_.defer_resume(continuation);
            }
            return;
    }
}

template <typename driver_type>
void db_pool<driver_type>::slot_policy::cancel_slot(db_pool& pool, std::size_t index) noexcept {
    pool.close_slot(index);
}

template <typename driver_type>
db_pool<driver_type>::contiguous_slots::contiguous_slots(std::size_t count, asio::io_context& io_context, const worker_ref& worker) :
    storage_(count == 0 ? nullptr : std::make_unique<slot_cell[]>(count)) {
    try {
        while (size_ < count) {
            std::construct_at(&storage_[size_].value_, io_context, worker);
            ++size_;
        }
    } catch (...) {
        destroy_constructed();
        throw;
    }
}

template <typename driver_type>
db_pool<driver_type>::contiguous_slots::~contiguous_slots() {
    destroy_constructed();
}

template <typename driver_type>
void db_pool<driver_type>::contiguous_slots::destroy_constructed() noexcept {
    while (size_ > 0) {
        --size_;
        std::destroy_at(&storage_[size_].value_);
    }
}

template <typename driver_type>
db_config_storage db_pool<driver_type>::validate_pool_config(db_config_storage config) {
    if (config.driver_ != driver_type::driver) {
        throw std::invalid_argument(std::string(driver_type::name).append(" pool requires its own driver"));
    }
    if (config.pool_size_per_worker_ == 0 || config.pool_size_per_worker_ > leases_type::max_slot_count) {
        throw std::invalid_argument("slot pool size must be between 1 and maximum addressable slot count");
    }
    return config;
}

template <typename driver_type>
db_pool<driver_type>::db_pool(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config) :
    io_context_(io_context),
    config_(validate_pool_config(std::move(config))),
    tls_storage_(config_.tls_),
    worker_(require_db_worker(worker_value)),
    tls_prepared_(config_.tls_.mode_ == client_tls_mode::disabled),
    slots_(config_.pool_size_per_worker_, io_context_, worker_),
    leases_(*this, config_.pool_size_per_worker_, worker_),
    state_(*this, worker_),
    maintenance_scope_(worker_) {}

template <typename driver_type>
db_pool<driver_type>::~db_pool() {
    close_now();
}

template <typename driver_type>
db_error db_pool<driver_type>::timed_out() const {
    return db_error(backend_error_code::timeout, driver_type::driver, std::string(driver_type::name).append(" operation timed out"),
        db_error_info{.kind_ = db_error_kind::statement_timeout});
}

template <typename driver_type>
db_error db_pool<driver_type>::closing_error() const {
    return db_error(backend_error_code::closing, driver_type::driver, "database client is closing",
        db_error_info{.kind_ = db_error_kind::connection_lost});
}

template <typename driver_type>
task<void> db_pool<driver_type>::connect_initial_slot(std::size_t index, operation_deadline timeout, stop_token shared_stop, stop_source& startup_cancel, std::exception_ptr& first_failure) {
    try {
        typename leases_type::cancellation_guard cancellation(leases_, index, shared_stop);
        if (timeout.expired()) {
            throw timed_out();
        }
        co_await open_slot(index, timeout);
    } catch (...) {
        leases_.reset_abort(index);
        if (first_failure == nullptr) {
            first_failure = std::current_exception();
        }
        (void)startup_cancel.request_stop();
    }
}

template <typename driver_type>
task<void> db_pool<driver_type>::connect(operation_options options) {
    const operation_deadline timeout(options.timeout_);
    if (leases_.closing()) {
        throw closing_error();
    }
    if (options.stop_token_.stop_requested()) {
        slot_policy::throw_aborted(*this, pool_slot_abort_reason::cancelled);
    }
    if (slots_.size() == 0) {
        co_return;
    }
    if (!tls_prepared_) {
        typename leases_type::cancellation_guard cancellation(leases_, 0, options.stop_token_);
        if (timeout.expired()) {
            throw timed_out();
        }
        slots_[0].startup_stop_.emplace();
        try {
            co_await ensure_tls_prepared(0, timeout.constrained_by(config_.connect_timeout_));
        } catch (...) {
            close_slot(0);
            throw;
        }
    }
    if (slots_.size() == 1) {
        typename leases_type::cancellation_guard cancellation(leases_, 0, options.stop_token_);
        if (timeout.expired()) {
            throw timed_out();
        }
        co_await open_slot(0, timeout);
        co_return;
    }

    task_group startup_scope(worker_);
    stop_source startup_cancel;
    const stop_token shared_stop = startup_cancel.token();
    stop_registration user_stop_link;
    if (options.stop_token_.stoppable()) {
        options.stop_token_.register_callback(user_stop_link, [&startup_cancel]() noexcept {
            (void)startup_cancel.request_stop();
        });
    }
    std::exception_ptr first_failure;
    try {
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            if (first_failure != nullptr || shared_stop.stop_requested()) {
                break;
            }
            startup_scope.spawn(connect_initial_slot(index, timeout, shared_stop, startup_cancel, first_failure));
        }
    } catch (...) {
        if (first_failure == nullptr) {
            first_failure = std::current_exception();
        }
        (void)startup_cancel.request_stop();
    }
    try {
        co_await startup_scope.join();
    } catch (...) {
        if (first_failure == nullptr) {
            first_failure = std::current_exception();
        }
    }
    user_stop_link.reset();
    if (options.stop_token_.stop_requested()) {
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            close_slot(index);
        }
        slot_policy::throw_aborted(*this, pool_slot_abort_reason::cancelled);
    }
    if (first_failure != nullptr) {
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            close_slot(index);
        }
        std::rethrow_exception(first_failure);
    }
    if (leases_.closing()) {
        throw closing_error();
    }
}

template <typename driver_type>
void db_pool<driver_type>::close_now() noexcept {
    (void)leases_.close();
    state_.close();
    (void)shutdown_stop_.request_stop();
    maintenance_scope_.request_stop();
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        close_slot(index);
    }
    wake_tls_waiters();
}

template <typename driver_type>
task<void> db_pool<driver_type>::join() & {
    close_now();
    if (joined_) {
        co_return;
    }
    joined_ = true;
    co_await maintenance_scope_.join();
}

template <typename driver_type>
void db_pool<driver_type>::wake_tls_waiters() noexcept {
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        auto& s = slots_[index];
        if (std::exchange(s.tls_waiting_, false)) {
            if (auto continuation = std::exchange(s.deadline_continuation_, {})) {
                (void)worker_.defer_resume(continuation);
            }
        }
    }
}

template <typename driver_type>
task<void> db_pool<driver_type>::ensure_tls_prepared(std::size_t index, const operation_deadline& deadline) {
    while (!tls_prepared_) {
        require_connecting(index, deadline);
        if (config_.tls_.mode_ == client_tls_mode::disabled) {
            tls_prepared_ = true;
            co_return;
        }
        if (tls_preparing_) {
            slot(index).tls_waiting_ = true;
            try {
                (void)co_await sleep(index, deadline.deadline(), deadline);
            } catch (...) {
                slot(index).tls_waiting_ = false;
                throw;
            }
            slot(index).tls_waiting_ = false;
            require_connecting(index, deadline);
            continue;
        }

        tls_preparing_ = true;
        try {
            operation_options tls_options;
            tls_options.timeout_ = deadline.timeout();
            tls_options.stop_token_ = slot(index).startup_stop_ ? slot(index).startup_stop_->token() : shutdown_stop_.token();
            auto prepared = co_await prepare_client_tls_config(worker_, config_.tls_, tls_options);
            tls_storage_ = std::move(prepared);
            tls_prepared_ = true;
            tls_preparing_ = false;
            wake_tls_waiters();
            require_connecting(index, deadline);
            co_return;
        } catch (const db_error&) {
            tls_preparing_ = false;
            wake_tls_waiters();
            throw;
        } catch (const std::exception& error) {
            tls_preparing_ = false;
            wake_tls_waiters();
            require_connecting(index, deadline);
            throw db_error(backend_error_code::connect_failed, driver_type::driver, error.what(),
                db_error_info{.kind_ = db_error_kind::connection_lost});
        } catch (...) {
            tls_preparing_ = false;
            wake_tls_waiters();
            throw;
        }
    }
}

template <typename driver_type>
void db_pool<driver_type>::release_slot(std::size_t index) noexcept {
    auto& released = slot(index);
    released.lease_timer_.cancel();
    released.lease_timeout_ = operation_deadline();
    released.lease_busy_ = false;
    released.stream_result_ = nullptr;
    if (released.connected_ && !driver_type::reusable_connection(*released.connection_)) {
        close_slot(index);
    }
    if (!state_.take_released_slot(index)) {
        leases_.release(index);
    }
}

template <typename driver_type>
std::optional<std::uint64_t> db_pool<driver_type>::oldest_exclusive_arrival() const noexcept {
    for (const auto* waiting = exclusive_waits_.front(); waiting != nullptr; waiting = waiting->next_) {
        if (!waiting->stop_.stop_requested()) {
            return waiting->arrival_;
        }
    }
    return std::nullopt;
}

// Stamped before its acquire is queued: the lease scheduler serves its waiters
// in the same order, and leave() unlinks immediately upon resolution.
template <typename driver_type>
db_pool<driver_type>::exclusive_wait::exclusive_wait(db_pool& pool, const stop_token& stop) noexcept :
    pool_(pool),
    stop_(stop),
    arrival_(pool.next_arrival()) {}

template <typename driver_type>
void db_pool<driver_type>::exclusive_wait::enter() noexcept {
    if (!queued_) {
        pool_.exclusive_waits_.push_back(*this);
    }
}

template <typename driver_type>
void db_pool<driver_type>::exclusive_wait::leave() noexcept {
    if (pool_.exclusive_waits_.remove(*this)) {
        pool_.state_.exclusive_waiter_left();
    }
}

template <typename driver_type>
db_pool<driver_type>::exclusive_wait::~exclusive_wait() {
    leave();
}

template <typename driver_type>
void db_pool<driver_type>::start_lease(std::size_t index) {
    auto& leased = slot(index);
    leased.lease_busy_ = true;
    leased.lease_timeout_ = operation_deadline(config_.transaction_timeout_);
    if (const auto deadline = leased.lease_timeout_.deadline(); deadline.has_value()) {
        (void)leased.lease_timer_.schedule(worker_, *deadline, [this, index](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                expire_idle_lease(index);
            }
        });
    }
}

template <typename driver_type>
void db_pool<driver_type>::enter_lease_operation(std::size_t index) {
    leases_.throw_if_aborted(index);
    auto& leased = slot(index);
    if (leased.lease_timeout_.expired()) {
        throw lease_timed_out();
    }
    leased.lease_busy_ = true;
}

template <typename driver_type>
void db_pool<driver_type>::enter_transaction_operation(std::size_t index) {
    enter_lease_operation(index);
    if (!slot(index).connected_) {
        throw db_error(backend_error_code::io_error, driver_type::driver, "database transaction connection is closed",
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
}

template <typename driver_type>
void db_pool<driver_type>::leave_lease_operation(std::size_t index) {
    auto& leased = slot(index);
    leased.lease_busy_ = false;
    if (leased.lease_timeout_.expired()) {
        throw lease_timed_out();
    }
}

template <typename driver_type>
operation_deadline db_pool<driver_type>::lease_operation_timeout(std::size_t index, const operation_deadline& timeout) const noexcept {
    const auto& lease = slots_[index].lease_timeout_;
    const auto lease_deadline = lease.deadline();
    const auto own_deadline = timeout.deadline();
    if (lease_deadline.has_value() && (!own_deadline.has_value() || *lease_deadline < *own_deadline)) {
        return lease;
    }
    return timeout;
}

template <typename driver_type>
void db_pool<driver_type>::expire_idle_lease(std::size_t index) noexcept {
    auto& leased = slot(index);
    if (leased.lease_busy_) {
        return;
    }
    close_slot(index);
}

template <typename driver_type>
db_error db_pool<driver_type>::lease_timed_out() const {
    return db_error(backend_error_code::timeout, driver_type::driver, std::string(driver_type::name).append(" transaction or stream exceeded transaction_timeout"),
        db_error_info{.kind_ = db_error_kind::statement_timeout});
}

template <typename driver_type>
void db_pool<driver_type>::retire_dead_idle_connection(std::size_t index) noexcept {
    auto& leased = slot(index);
    if (leased.connected_ && !driver_type::idle_connection_alive(*leased.connection_)) {
        close_slot(index);
    }
}

template <typename driver_type>
void db_pool<driver_type>::close_slot(std::size_t index) noexcept {
    auto& slot_ref = slots_[index];
    slot_ref.close_requested_ = true;
    state_.sync_slot_connectivity(index);
    slot_ref.tls_waiting_ = false;
    if (slot_ref.startup_stop_) {
        slot_ref.startup_stop_->request_stop();
    }
    slot_ref.resolver_.cancel();
    if (slot_ref.wait_active_) {
        const auto* kind = leases_.deadline_kind(index);
        if (kind != nullptr && *kind == db_deadline_kind::sleep) {
            if (auto continuation = std::exchange(slot_ref.deadline_continuation_, {})) {
                (void)worker_.defer_resume(continuation);
            }
        } else {
            slot_ref.wait_socket_.cancel();
        }
        return;
    }

    if (!slot_ref.lease_busy_ && slot_ref.stream_result_ != nullptr) {
        driver_type::discard_stream(std::exchange(slot_ref.stream_result_, nullptr));
    }
    (void)leases_.clear_deadline(index);
    slot_ref.deadline_continuation_ = {};
    slot_ref.wait_socket_.close();
    if (slot_ref.connection_ != nullptr) {
        driver_type::close_connection(*slot_ref.connection_);
        slot_ref.connection_ = nullptr;
    }
    slot_ref.connected_ = false;
    slot_ref.close_requested_ = false;
    state_.sync_slot_connectivity(index);
}

template <typename driver_type>
task<void> db_pool<driver_type>::connect_slot(std::size_t index, const operation_deadline& timeout) {
    if (!config_.reconnect_ && !slot(index).connected_ && !leases_.closing()) {
        throw db_error(backend_error_code::io_error, driver_type::driver, std::string(driver_type::name).append(" session ended, and this pool does not reconnect"),
            db_error_info{.kind_ = db_error_kind::connection_lost});
    }
    return open_slot(index, timeout);
}

template <typename driver_type>
task<void> db_pool<driver_type>::open_slot(std::size_t index, const operation_deadline& timeout) {
    if (leases_.closing()) {
        throw closing_error();
    }
    auto& slot_ref = slots_[index];
    if (slot_ref.connected_) {
        co_return;
    }
    leases_.throw_if_aborted(index);
    const operation_deadline deadline_value = timeout.constrained_by(config_.connect_timeout_);
    slot_ref.startup_stop_.emplace();
    try {
        co_await ensure_tls_prepared(index, deadline_value);
        require_connecting(index, deadline_value);
        co_await driver_type::connect(*this, index, deadline_value);
        leases_.throw_if_aborted(index);
        if (deadline_value.expired()) {
            throw timed_out();
        }
        slot_ref.connected_ = true;
        state_.sync_slot_connectivity(index);
    } catch (...) {
        close_slot(index);
        throw;
    }
}

template <typename driver_type>
task<db_resolved_addresses_type> db_pool<driver_type>::resolve_host(std::size_t index, const operation_deadline& deadline_value) {
    const auto resolve_timed_out = [] {
        return db_error(backend_error_code::timeout, driver_type::driver, std::string(driver_type::name).append(" host resolve timed out"),
            db_error_info{.kind_ = db_error_kind::statement_timeout});
    };

    leases_.throw_if_aborted(index);
    if (!leases_.arm_deadline(index, deadline_value.deadline(), db_deadline_kind::resolve)) {
        throw resolve_timed_out();
    }
    auto& slot_ref = slots_[index];
    try {
        db_slot_active_wait_guard active_resolve(slot_ref);
        dns_resolve_result completion;
        {
            auto pending = slot_ref.resolver_.resolve(config_.host_, port_number(config_.port_), deadline_value);
            if (auto* immediate = std::get_if<dns_resolve_result>(&pending)) {
                completion = std::move(*immediate);
            } else {
                completion = co_await std::move(std::get<task<dns_resolve_result>>(pending));
            }
        }
        const auto resolve_error = completion.error_;
        const bool deadline_expired = leases_.clear_deadline(index) || deadline_value.expired();
        leases_.throw_if_aborted(index);
        if (slot_ref.close_requested_) {
            throw closing_error();
        }
        if (deadline_expired) {
            throw resolve_timed_out();
        }
        if (resolve_error) {
            throw db_error(backend_error_code::connect_failed, driver_type::driver, std::string("resolving ").append(driver_type::name).append(" host failed: ").append(error_code_text(resolve_error)),
                db_error_info{.kind_ = db_error_kind::connection_lost, .vendor_code_ = resolve_error.value()});
        }
        co_return collect_db_resolved_addresses(completion, driver_type::driver);
    } catch (...) {
        (void)leases_.clear_deadline(index);
        throw;
    }
}

template <typename driver_type>
db_pool<driver_type>::slot_wait::slot_wait(db_pool& pool, std::size_t index, db_deadline_kind kind, db_slot_socket::native_socket_type native, db_socket_readiness wanted, std::optional<std::chrono::steady_clock::time_point> wait_deadline, const operation_deadline& operation_deadline_value) noexcept :
    pool_(pool),
    index_(index),
    kind_(kind),
    native_(native),
    wait_deadline_(wait_deadline),
    operation_deadline_(operation_deadline_value),
    socket_wait_(pool.slots_[index].wait_socket_.wait(wanted)) {}

template <typename driver_type>
db_pool<driver_type>::slot_wait::~slot_wait() {
    if (borrowed_) {
        pool_.slots_[index_].wait_active_ = false;
    }
}

template <typename driver_type>
bool db_pool<driver_type>::slot_wait::await_ready() {
    auto& leases = pool_.leases_;
    leases.throw_if_aborted(index_);
    auto& slot_ref = pool_.slots_[index_];
    if (kind_ == db_deadline_kind::socket) {
        if (const auto error = slot_ref.wait_socket_.attach(native_); error) {
            throw db_error(backend_error_code::io_error, driver_type::driver, std::string("registering ").append(driver_type::name).append(" connection socket: ").append(error_code_text(error)),
                db_error_info{.kind_ = db_error_kind::connection_lost, .vendor_code_ = error.value()});
        }
    }
    if (!leases.arm_deadline(index_, wait_deadline_, kind_)) {
        return true;
    }
    if (slot_ref.wait_active_) {
        std::terminate();
    }
    slot_ref.wait_active_ = true;
    borrowed_ = true;
    return kind_ == db_deadline_kind::sleep && leases.poll_deadline(index_);
}

template <typename driver_type>
bool db_pool<driver_type>::slot_wait::await_suspend(std::coroutine_handle<> continuation) noexcept {
    if (kind_ == db_deadline_kind::sleep) {
        pool_.slots_[index_].deadline_continuation_ = continuation;
        return true;
    }
    return socket_wait_.await_suspend(continuation);
}

template <typename driver_type>
db_socket_wait_result db_pool<driver_type>::slot_wait::await_resume() {
    auto& leases = pool_.leases_;
    auto& slot_ref = pool_.slots_[index_];
    db_socket_wait_result result_value;
    std::exception_ptr wait_failure;
    if (borrowed_) {
        if (kind_ == db_deadline_kind::socket) {
            try {
                result_value = socket_wait_.await_resume();
            } catch (...) {
                wait_failure = std::current_exception();
            }
        }
        slot_ref.wait_active_ = false;
        borrowed_ = false;
    }
    const bool timer_expired = leases.clear_deadline(index_);
    const bool check_wait_deadline = kind_ != db_deadline_kind::sleep && !timer_expired && wait_deadline_.has_value() &&
        result_value.ready_ == db_socket_readiness::none;
    const auto op_deadline = operation_deadline_.deadline();
    std::optional<std::chrono::steady_clock::time_point> now;
    if (check_wait_deadline || op_deadline.has_value()) {
        now = std::chrono::steady_clock::now();
    }
    if (kind_ == db_deadline_kind::sleep) {
        slot_ref.deadline_continuation_ = {};
        result_value.expired_ = true;
    } else {
        if (!slot_ref.connected_) {
            slot_ref.wait_socket_.close();
        }
        result_value.expired_ = timer_expired || (check_wait_deadline && *wait_deadline_ <= *now);
    }
    leases.throw_if_aborted(index_);
    if (slot_ref.close_requested_) {
        throw pool_.closing_error();
    }
    if (op_deadline.has_value() && *op_deadline <= *now) {
        throw pool_.timed_out();
    }
    if (wait_failure != nullptr) {
        rethrow_db_wait_failure(driver_type::driver, std::move(wait_failure));
    }
    return result_value;
}

template <typename driver_type>
task<db_rows> db_pool<driver_type>::query(std::string sql, std::vector<db_value> params, operation_options options, std::optional<db_statement_policy> policy, request_io_metrics* io_metrics, db_statement_commit* commit) {
    return run_pipelined<typename driver_type::pipeline_io_type, db_rows>(*this, std::move(sql), std::move(params), std::move(options), resolve_statement_policy(policy), io_metrics, commit);
}

template <typename driver_type>
task<db_exec_result> db_pool<driver_type>::execute(std::string sql, std::vector<db_value> params, operation_options options, std::optional<db_statement_policy> policy, request_io_metrics* io_metrics, db_statement_commit* commit) {
    return run_pipelined<typename driver_type::pipeline_io_type, db_exec_result>(*this, std::move(sql), std::move(params), std::move(options), resolve_statement_policy(policy), io_metrics, commit);
}

template <typename driver_type>
task<std::vector<db_pipeline_result>> db_pool<driver_type>::execute_pipeline(db_pipeline_batch& batch, operation_options options, request_io_metrics* io_metrics) {
    if (batch.commands_.empty()) {
        co_return std::vector<db_pipeline_result>{};
    }
    scoped_request_io_timer timer(io_metrics, "db");
    const operation_deadline timeout(options.timeout_);
    const auto index = co_await lease_acquire(*this, timeout, options.stop_token_);
    typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
    std::exception_ptr failure;
    try {
        leases_.throw_if_aborted(index);
        if (!slot(index).connected_) {
            co_await connect_slot(index, timeout);
        }
        const auto command_timeout = timeout.constrained_by(config_.command_timeout_);
        auto results = co_await driver_type::execute_pipeline(*this, index, batch, command_timeout);
        observe_batch_ddl(*this, batch);
        if (!slot(index).connected_ || !driver_type::reusable_connection(*slot(index).connection_)) {
            close_slot(index);
        }
        cancellation.finish();
        release_slot(index);
        co_return results;
    } catch (...) {
        failure = std::current_exception();
    }
    observe_batch_ddl(*this, batch);
    const bool reusable = db_slot_reusable_after(failure) && slot(index).connected_ && !leases_.closing() && !slot(index).close_requested_ &&
        driver_type::reusable_connection(*slot(index).connection_);
    if (!reusable) {
        close_slot(index);
    }
    cancellation.finish();
    release_slot(index);
    std::rethrow_exception(failure);
}

template <typename driver_type>
task<void> db_pool<driver_type>::retire_failed_transaction_slot(std::size_t index, const operation_deadline& timeout, const std::exception_ptr& failure) {
    if (slot(index).connected_ && db_slot_reusable_after(failure) && !leases_.closing() && !slot(index).close_requested_) {
        try {
            leases_.throw_if_aborted(index);
            (void)co_await driver_type::execute(*this, index, "ROLLBACK", {}, timeout.constrained_by(config_.command_timeout_), config_.statement_policy_);
            if (slot(index).connected_ && driver_type::reusable_connection(*slot(index).connection_)) {
                co_return;
            }
        } catch (...) {
        }
    }
    close_slot(index);
}

// Claim before registering cancellation. Any unwind before delivery or a
// conclusive recovery (including failure to allocate the recovery task)
// disconnects and returns the lease here, never in the transaction caller.
template <typename driver_type>
class db_pool<driver_type>::transaction_operation final {
    using lease_state = db_transaction_statement::lease_state;

public:
    transaction_operation(db_pool& pool, db_transaction_statement& statement) noexcept :
        pool_(pool),
        statement_(statement) {
        pool_.require_slot_index(statement_.slot_);
        statement_.state_ = lease_state::in_pool;
    }
    transaction_operation(const transaction_operation&) = delete;
    transaction_operation& operator=(const transaction_operation&) = delete;

    ~transaction_operation() {
        if (statement_.state_ == lease_state::in_pool) {
            pool_.close_slot(statement_.slot_);
            release();
        }
    }

    [[nodiscard]] const operation_deadline& start(const operation_options& options) {
        const auto index = statement_.slot_;
        timeout_ = pool_.lease_operation_timeout(index, operation_deadline(options.timeout_));
        cancellation_.emplace(pool_.leases_, index, options.stop_token_);
        pool_.enter_transaction_operation(index);
        command_timeout_ = timeout_.constrained_by(pool_.config_.command_timeout_);
        return command_timeout_;
    }

    void deliver() {
        pool_.leave_lease_operation(statement_.slot_);
        statement_.state_ = lease_state::delivered;
    }

    task<void> recover(std::exception_ptr& failure) {
        const auto index = statement_.slot_;
        if (statement_.recovery_ == db_transaction_recovery::retire_lease) {
            co_await pool_.retire_failed_transaction_slot(index, timeout_, failure);
            release();
            co_return;
        }
        auto& slot = pool_.slot(index);
        if (!slot.connected_ || !db_slot_reusable_after(failure) || pool_.leases_.closing() || slot.close_requested_) {
            co_return;
        }
        std::optional<bool> open;
        try {
            if constexpr (driver_type::driver == db_driver::mariadb) {
                // A failed command's status flags are stale. Do not give the
                // probe a fresh command budget.
                if (!command_timeout_.expired()) {
                    pool_.leases_.throw_if_aborted(index);
                    const auto rows = co_await driver_type::query(pool_, index, "SELECT @@in_transaction", {}, command_timeout_, db_statement_policy::unnamed_one_shot);
                    open = db_result_access::single_field(rows).template as<bool>();
                }
            } else {
                open = driver_type::transaction_open(*slot.connection_);
            }
            if (open.has_value()) {
                pool_.leave_lease_operation(index);
            }
        } catch (...) {
            // The original error survives a failed probe. A known outcome
            // followed by lease expiry is instead a transaction timeout.
            if (open.has_value()) {
                failure = std::current_exception();
            }
            co_return;
        }
        if (open.value_or(false)) {
            statement_.state_ = lease_state::retained;
        } else if (open.has_value()) {
            release();
        }
    }

    void release() noexcept {
        cancellation_.reset();
        statement_.state_ = lease_state::returned;
        pool_.release_slot(statement_.slot_);
    }

private:
    db_pool& pool_;
    db_transaction_statement& statement_;
    operation_deadline timeout_;
    operation_deadline command_timeout_;
    std::optional<typename leases_type::cancellation_guard> cancellation_;
};

template <typename driver_type>
template <typename result_type, bool exec_statement>
task<result_type> db_pool<driver_type>::run_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options, db_statement_policy policy) {
    transaction_operation operation(*this, transaction);
    const auto index = transaction.slot_;
    const auto& command_timeout = operation.start(options);
    std::exception_ptr failure;
    auto commit = db_statement_commit::none;
    bool started_outside_transaction = false;
    auto pg_boundary = postgresql_single_boundary::none;
    try {
        if (transaction.tracks_writes()) {
            if constexpr (driver_type::driver == db_driver::postgresql) {
                pg_boundary = driver_type::classify_transaction_boundary(sql);
            }
            transaction.collect_sql(sql);
            if constexpr (driver_type::driver == db_driver::mariadb) {
                started_outside_transaction = !driver_type::transaction_open(*slot(index).connection_);
            }
        }
        auto result_value = co_await [&] {
            if constexpr (driver_type::driver == db_driver::mariadb) {
                auto* progress = transaction.tracks_writes() && !transaction.pending_->empty() ? &commit : nullptr;
                if constexpr (exec_statement) {
                    return driver_type::execute(*this, index, sql, params, command_timeout, policy, progress);
                } else {
                    return driver_type::query(*this, index, sql, params, command_timeout, policy, progress);
                }
            } else if constexpr (exec_statement) {
                return driver_type::execute(*this, index, sql, params, command_timeout, policy);
            } else {
                return driver_type::query(*this, index, sql, params, command_timeout, policy);
            }
        }();
        if constexpr (driver_type::driver == db_driver::mariadb) {
            if (commit == db_statement_commit::confirmed) {
                transaction.record_boundary(true);
            }
        } else if (transaction.tracks_writes()) {
            if (pg_boundary == postgresql_single_boundary::commit) {
                transaction.record_boundary(true);
            } else if (pg_boundary == postgresql_single_boundary::rollback) {
                transaction.discard_pending();
            }
        }
        if (is_ddl_sql(sql)) {
            increment_ddl_epoch();
        }
        operation.deliver();
        co_return result_value;
    } catch (...) {
        failure = std::current_exception();
    }
    try {
        if constexpr (driver_type::driver == db_driver::mariadb) {
            if (commit == db_statement_commit::confirmed) {
                transaction.record_boundary(true);
            } else if (commit == db_statement_commit::possible && (started_outside_transaction || possible_maria_commit_on_error(sql))) {
                transaction.record_boundary(false);
            }
        } else if (transaction.tracks_writes() && pg_boundary == postgresql_single_boundary::commit && is_ambiguous_db_commit_failure(failure)) {
            transaction.record_boundary(false);
        }
        std::string().swap(sql);
        std::vector<db_value>().swap(params);
        co_await operation.recover(failure);
    } catch (...) {
        report_unhandled_failure("recovering failed transaction statement", std::current_exception());
    }
    std::rethrow_exception(failure);
}

template <typename driver_type>
task<db_rows> db_pool<driver_type>::query_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options, std::optional<db_statement_policy> policy) {
    return run_on_transaction_slot<db_rows, false>(transaction, std::move(sql), std::move(params), options, resolve_statement_policy(policy));
}

template <typename driver_type>
task<db_exec_result> db_pool<driver_type>::execute_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options, std::optional<db_statement_policy> policy) {
    return run_on_transaction_slot<db_exec_result, true>(transaction, std::move(sql), std::move(params), options, resolve_statement_policy(policy));
}

template <typename driver_type>
task<std::vector<db_pipeline_result>> db_pool<driver_type>::execute_pipeline_on_transaction_slot(db_transaction_statement& transaction, db_pipeline_batch& batch, const operation_options& options) {
    if (batch.commands_.empty()) {
        co_return std::vector<db_pipeline_result>{};
    }
    transaction_operation operation(*this, transaction);
    const auto index = transaction.slot_;
    const auto& command_timeout = operation.start(options);
    std::exception_ptr failure;
    bool started_outside_transaction = false;
    batch.track_cache_writes_ = transaction.tracks_writes();
    if constexpr (driver_type::driver == db_driver::mariadb) {
        started_outside_transaction = transaction.tracks_writes() && !driver_type::transaction_open(*slot(index).connection_);
    }
    std::vector<db_pipeline_result> results;
    try {
        results = co_await driver_type::execute_pipeline(*this, index, batch, command_timeout);
    } catch (...) {
        failure = std::current_exception();
    }
    observe_batch_ddl(*this, batch);
    if (!failure) {
        transaction.settle_batch(batch, driver_type::driver, started_outside_transaction, false);
        operation.deliver();
        co_return results;
    }
    try {
        transaction.settle_batch(batch, driver_type::driver, started_outside_transaction, true);
        co_await operation.recover(failure);
    } catch (...) {
        report_unhandled_failure("recovering failed transaction pipeline", std::current_exception());
    }
    std::rethrow_exception(failure);
}

template <typename driver_type>
task<db_transaction> db_pool<driver_type>::begin_transaction(operation_options operation_options_value, db_transaction_options transaction_options, db_query_cache_state* cache, db_statement_policy statement_policy) {
    const auto plan = make_db_transaction_start_plan(driver_type::driver, transaction_options);
    const operation_deadline timeout(operation_options_value.timeout_);
    const auto index = co_await lease_acquire(*this, timeout, operation_options_value.stop_token_);
    typename leases_type::cancellation_guard cancellation(leases_, index, operation_options_value.stop_token_);
    std::exception_ptr failure;
    try {
        start_lease(index);
        const auto start_timeout = lease_operation_timeout(index, timeout);
        leases_.throw_if_aborted(index);
        if (!slot(index).connected_) {
            co_await connect_slot(index, start_timeout);
        }
        const auto command_timeout = start_timeout.constrained_by(config_.command_timeout_);
        if (!plan.configure_.empty()) {
            (void)co_await driver_type::execute(*this, index, plan.configure_, {}, command_timeout, config_.statement_policy_);
        }
        (void)co_await driver_type::execute(*this, index, plan.begin_, {}, command_timeout, config_.statement_policy_);
        leave_lease_operation(index);
        co_return db_transaction(db_pool_ref_type{this}, index, std::move(operation_options_value), cache, statement_policy);
    } catch (...) {
        failure = std::current_exception();
    }
    close_slot(index);
    cancellation.finish();
    release_slot(index);
    std::rethrow_exception(failure);
}

template <typename driver_type>
template <bool commit>
task<void> db_pool<driver_type>::finish_transaction(std::size_t index, const operation_options& options) {
    db_write_set unused_committed;
    db_transaction_statement statement(index, db_transaction_recovery::retire_lease, nullptr, unused_committed);
    transaction_operation operation(*this, statement);
    std::exception_ptr failure;
    try {
        const auto& command_timeout = operation.start(options);
        if constexpr (commit && driver_type::driver == db_driver::postgresql) {
            (void)co_await driver_type::commit(*this, index, command_timeout);
        } else {
            (void)co_await driver_type::execute(*this, index, commit ? "COMMIT" : "ROLLBACK", {}, command_timeout, config_.statement_policy_);
        }
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure != nullptr) {
        try {
            co_await operation.recover(failure);
        } catch (...) {
            close_slot(index);
            operation.release();
        }
        std::rethrow_exception(failure);
    }
    operation.release();
}

template <typename driver_type>
task<void> db_pool<driver_type>::commit_transaction(std::size_t slot_index, const operation_options& options) {
    return finish_transaction<true>(slot_index, options);
}

template <typename driver_type>
task<void> db_pool<driver_type>::rollback_transaction(std::size_t slot_index, const operation_options& options) {
    return finish_transaction<false>(slot_index, options);
}

template <typename driver_type>
task<void> db_pool<driver_type>::rollback_cleanup_task(std::size_t index, db_query_cache_state* cache, db_write_set& pending_invalidation) {
    auto committed_writes = std::move(pending_invalidation);
    bool handed_off = false;
    try {
        if (!leases_.closing() && !shutdown_stop_.stop_requested() && !maintenance_scope_.stop_requested() && slot(index).connected_ && !slot(index).close_requested_) {
            operation_options cleanup_options;
            cleanup_options.stop_token_ = shutdown_stop_.token();
            auto cleanup = finish_transaction<false>(index, cleanup_options);
            handed_off = true;
            co_await std::move(cleanup);
        }
    } catch (...) {
        // Once started, finish_transaction returns the slot even on failure.
    }
    if (!handed_off) {
        abort_transaction(index);
    }
    if (cache != nullptr) {
        cache->schedule_invalidate_writes(std::move(committed_writes));
    }
}

template <typename driver_type>
void db_pool<driver_type>::schedule_transaction_rollback(std::size_t slot_index, db_query_cache_state* cache, db_write_set committed_writes) noexcept {
    require_slot_index(slot_index);
    auto& slot_ref = slot(slot_index);
    if (!leases_.closing() && !joined_ && !shutdown_stop_.stop_requested() && !maintenance_scope_.stop_requested() &&
        slot_ref.connected_ && !slot_ref.close_requested_ && !slot_ref.lease_busy_ && !slot_ref.lease_timeout_.expired() &&
        !leases_.aborted(slot_index) && driver_type::can_rollback_on_drop(*slot_ref.connection_)) {
        slot_ref.lease_timer_.cancel();
        slot_ref.lease_busy_ = true;
        try {
            // spawn starts the coroutine inline. Transfer the writes at entry
            // so they are still available here if frame allocation or spawn fails.
            maintenance_scope_.spawn(rollback_cleanup_task(slot_index, cache, committed_writes));
            return;
        } catch (...) {
            // Close the connection instead if no cleanup coroutine took it.
        }
    }
    abort_transaction(slot_index);
    if (cache != nullptr) {
        cache->schedule_invalidate_writes(std::move(committed_writes));
    }
}

template <typename driver_type>
void db_pool<driver_type>::abort_transaction(std::size_t slot_index) noexcept {
    require_slot_index(slot_index);
    close_slot(slot_index);
    release_slot(slot_index);
}

template <typename driver_type>
void db_pool<driver_type>::require_slot_index(std::size_t index) const noexcept {
    if (index >= slots_.size()) {
        std::terminate();
    }
}

template <typename driver_type>
void db_pool<driver_type>::fail_stream(std::size_t index, typename leases_type::cancellation_guard& cancellation, stream_retirement retirement) noexcept {
    auto& failed = slot(index);
    driver_type::discard_stream(std::exchange(failed.stream_result_, nullptr));
    if (retirement == stream_retirement::close_connection || failed.close_requested_ || leases_.closing()) {
        close_slot(index);
    }
    cancellation.finish();
    release_slot(index);
}

template <typename driver_type>
task<db_stream_result> db_pool<driver_type>::stream(std::string sql, std::vector<db_value> params, operation_options options, std::optional<db_statement_policy> policy) {
    const operation_deadline timeout(options.timeout_);
    const auto index = co_await lease_acquire(*this, timeout, options.stop_token_);
    typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
    std::exception_ptr failure;
    bool released = false;
    try {
        leases_.throw_if_aborted(index);
        start_lease(index);
        const auto start_timeout = lease_operation_timeout(index, timeout);
        if (!slot(index).connected_) {
            co_await connect_slot(index, start_timeout);
        }
        auto start = co_await driver_type::start_stream(*this, index, sql, std::span<const db_value>(params), start_timeout.constrained_by(config_.command_timeout_), resolve_statement_policy(policy));
        if (!start.returns_rows_) {
            released = true;
            cancellation.finish();
            release_slot(index);
            throw std::invalid_argument("query_stream() requires row-producing SQL");
        }
        slot(index).stream_result_ = start.result_;
        leave_lease_operation(index);
        co_return db_stream_result(db_pool_ref_type{this}, index, std::move(start.column_names_), std::move(options));
    } catch (...) {
        if (released) {
            throw;
        }
        failure = std::current_exception();
    }
    std::string().swap(sql);
    std::vector<db_value>().swap(params);
    if (!db_slot_reusable_after(failure)) {
        driver_type::discard_stream(std::exchange(slot(index).stream_result_, nullptr));
        close_slot(index);
    }
    fail_stream(index, cancellation, db_slot_reusable_after(failure) ? stream_retirement::drained_server_error : stream_retirement::close_connection);
    std::rethrow_exception(failure);
}

template <typename driver_type>
task<std::optional<db_row>> db_pool<driver_type>::read_stream_row(std::size_t index, db_rows_storage& row_storage, const operation_options& options) {
    require_slot_index(index);
    const auto timeout = lease_operation_timeout(index, operation_deadline(options.timeout_));
    typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
    std::optional<db_stream_step> step;
    std::exception_ptr failure;
    stream_retirement retirement = stream_retirement::close_connection;
    try {
        enter_lease_operation(index);
        step.emplace(co_await driver_type::read_stream_row(*this, index, slot(index).stream_result_, row_storage, timeout.constrained_by(config_.command_timeout_)));
        if (*step == db_stream_step::row) {
            leave_lease_operation(index);
        }
    } catch (const db_error& error) {
        retirement = driver_type::driver == db_driver::postgresql && error.code() == backend_error_code::command_failed
            ? stream_retirement::drained_server_error
            : stream_retirement::close_connection;
        failure = std::current_exception();
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure != nullptr) {
        if (retirement == stream_retirement::close_connection) {
            driver_type::discard_stream(std::exchange(slot(index).stream_result_, nullptr));
            close_slot(index);
        }
        fail_stream(index, cancellation, retirement);
        std::rethrow_exception(failure);
    }
    if (*step == db_stream_step::row) {
        co_return db_result_access::stream_row(row_storage);
    }
    cancellation.finish();
    release_slot(index);
    if (*step == db_stream_step::no_row_set) {
        throw std::invalid_argument("query_stream() requires row-producing SQL");
    }
    co_return std::nullopt;
}

template <typename driver_type>
task<void> db_pool<driver_type>::close_stream(std::size_t index, const operation_options& options) {
    require_slot_index(index);
    const auto timeout = lease_operation_timeout(index, operation_deadline(options.timeout_));
    typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
    std::exception_ptr failure;
    try {
        enter_lease_operation(index);
        if constexpr (driver_type::driver == db_driver::postgresql) {
            driver_type::close_stream(*this, index, slot(index).stream_result_);
        } else {
            co_await driver_type::close_stream(*this, index, slot(index).stream_result_, timeout.constrained_by(config_.command_timeout_));
        }
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure != nullptr) {
        driver_type::discard_stream(std::exchange(slot(index).stream_result_, nullptr));
        close_slot(index);
        fail_stream(index, cancellation);
        std::rethrow_exception(failure);
    }
    cancellation.finish();
    release_slot(index);
    co_return;
}

template <typename driver_type>
void db_pool<driver_type>::abort_stream(std::size_t index) noexcept {
    require_slot_index(index);
    driver_type::discard_stream(std::exchange(slot(index).stream_result_, nullptr));
    close_slot(index);
    release_slot(index);
}

#ifdef RUVIA_ENABLE_MARIADB
template class db_pool<mariadb_driver>;
#endif
#ifdef RUVIA_ENABLE_POSTGRESQL
template class db_pool<postgresql_driver>;
#endif

}  // namespace ruvia::detail
