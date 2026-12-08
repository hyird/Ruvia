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
#include "ruvia/db_executor.h"
#include "ruvia/decimal_text.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/event_loop.h"
#include "ruvia/failure_report.h"
#include "ruvia/stop_token.h"

namespace ruvia::detail {
namespace {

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
        throw db_error(backend_error_code::connect_failed, driver, system_error_text(error), error.code().value());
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
        throw db_error(backend_error_code::io_error, driver, system_error_text(error), error.code().value());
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

// Both views refer to static SQL literals. The default transaction path keeps
// the same single control operation and allocations as an unconfigured BEGIN.
struct db_transaction_start_plan final {
    std::string_view configure_{};
    std::string_view begin_{};
};

[[nodiscard]] db_transaction_start_plan make_db_transaction_start_plan(db_driver driver, db_transaction_options options) {
    const auto isolation = static_cast<unsigned>(options.isolation_);
    const auto access = static_cast<unsigned>(options.access_mode_);
    if (isolation > static_cast<unsigned>(db_transaction_isolation::serializable) || access > static_cast<unsigned>(db_transaction_access_mode::read_only)) {
        throw std::invalid_argument("unsupported transaction options");
    }
    if (driver == db_driver::postgresql) {
        static constexpr std::array<std::array<std::string_view, 3>, 5> commands{{
            {"BEGIN", "BEGIN READ WRITE", "BEGIN READ ONLY"},
            {"BEGIN ISOLATION LEVEL READ UNCOMMITTED", "BEGIN ISOLATION LEVEL READ UNCOMMITTED READ WRITE", "BEGIN ISOLATION LEVEL READ UNCOMMITTED READ ONLY"},
            {"BEGIN ISOLATION LEVEL READ COMMITTED", "BEGIN ISOLATION LEVEL READ COMMITTED READ WRITE", "BEGIN ISOLATION LEVEL READ COMMITTED READ ONLY"},
            {"BEGIN ISOLATION LEVEL REPEATABLE READ", "BEGIN ISOLATION LEVEL REPEATABLE READ READ WRITE", "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY"},
            {"BEGIN ISOLATION LEVEL SERIALIZABLE", "BEGIN ISOLATION LEVEL SERIALIZABLE READ WRITE", "BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY"},
        }};
        return {.begin_ = commands[isolation][access]};
    }
    if (driver == db_driver::mariadb) {
        static constexpr std::array<std::string_view, 5> configure{"", "SET TRANSACTION ISOLATION LEVEL READ UNCOMMITTED", "SET TRANSACTION ISOLATION LEVEL READ COMMITTED", "SET TRANSACTION ISOLATION LEVEL REPEATABLE READ", "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE"};
        static constexpr std::array<std::string_view, 3> commands{"START TRANSACTION", "START TRANSACTION READ WRITE", "START TRANSACTION READ ONLY"};
        return {.configure_ = configure[isolation], .begin_ = commands[access]};
    }
    throw std::invalid_argument("transaction options require a database driver");
}

}  // namespace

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
        throw db_error(backend_error_code::connect_failed, driver, "database host resolved to no addresses");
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
    // Zero initialization NUL-terminates the at most five port digits.
    std::array<char, 6> output{};
    text.copy(output.data(), text.size());
    return output;
}

template <typename driver_type>
void db_pool<driver_type>::slot_policy::throw_acquire_failure(const db_pool& pool, wait_status status) {
    switch (status) {
        case wait_status::timed_out:
            throw db_error(backend_error_code::timeout, pool.config_.driver_, "database connection pool acquire timed out");
        case wait_status::cancelled:
            throw db_error(backend_error_code::cancelled, pool.config_.driver_, "database operation cancelled");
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
        throw db_error(backend_error_code::cancelled, pool.config_.driver_, "database operation cancelled");
    }
    throw pool.closing_error();
}

template <typename driver_type>
void db_pool<driver_type>::slot_policy::expire_slot(db_pool& pool, std::size_t index, db_deadline_kind kind) noexcept {
    auto& slot = *pool.slots_[index];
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
db_pool<driver_type>::db_pool(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config) :
    io_context_(io_context),
    config_(std::move(config)),
    worker_(require_db_worker(worker_value)),
    slots_(),
    leases_(*this, config_.pool_size_per_worker_, worker_),
    state_(*this, worker_) {
    if (config_.driver_ != driver_type::driver) {
        throw std::invalid_argument(std::string(driver_type::name).append(" pool requires its own driver"));
    }
    slots_.reserve(config_.pool_size_per_worker_);
    for (std::size_t index = 0; index < config_.pool_size_per_worker_; ++index) {
        slots_.push_back(std::make_unique<slot_type>(io_context_, worker_));
    }
}

template <typename driver_type>
db_pool<driver_type>::~db_pool() {
    close_now();
}

template <typename driver_type>
db_error db_pool<driver_type>::timed_out() const {
    return db_error(backend_error_code::timeout, driver_type::driver, std::string(driver_type::name).append(" operation timed out"));
}

template <typename driver_type>
db_error db_pool<driver_type>::closing_error() const {
    return db_error(backend_error_code::closing, driver_type::driver, "database client is closing");
}

template <typename driver_type>
task<void> db_pool<driver_type>::connect(operation_options options) {
    const operation_deadline timeout(options.timeout_);
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
        if (timeout.expired()) {
            throw timed_out();
        }
        co_await open_slot(index, timeout);
    }
}

template <typename driver_type>
void db_pool<driver_type>::close_now() noexcept {
    (void)leases_.close();
    state_.close();
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        close_slot(index);
    }
}

template <typename driver_type>
void db_pool<driver_type>::release_slot(std::size_t index) noexcept {
    auto& released = slot(index);
    // Every path that ends a stream has freed or discarded its result by now.
    released.lease_timer_.cancel();
    released.lease_timeout_ = operation_deadline();
    released.lease_busy_ = false;
    released.stream_result_ = nullptr;
    // A drained command can still leave a transaction open or autocommit off,
    // including a rejected stream and COMMIT/ROLLBACK with chaining enabled.
    // Apply the same isolation boundary before either scheduler reassigns it.
    if (released.connected_ && !driver_type::reusable_connection(*released.connection_)) {
        close_slot(index);
    }
    if (!state_.take_released_slot(index)) {
        leases_.release(index);
    }
}

template <typename driver_type>
void db_pool<driver_type>::start_lease(std::size_t index) {
    auto& leased = slot(index);
    leased.lease_busy_ = true;
    leased.lease_timeout_ = operation_deadline(config_.transaction_timeout_);
    if (const auto deadline = leased.lease_timeout_.deadline(); deadline.has_value()) {
        // A stopping worker schedules nothing; its shutdown closes the pool,
        // and every operation stays bounded by the lease deadline meanwhile.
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
    // The lease timer may not have run yet; the caller's failure path closes
    // the connection either way.
    if (leased.lease_timeout_.expired()) {
        throw lease_timed_out();
    }
    leased.lease_busy_ = true;
}

template <typename driver_type>
void db_pool<driver_type>::enter_transaction_operation(std::size_t index) {
    enter_lease_operation(index);
    // A different connection cannot recover the transaction's server state.
    if (!slot(index).connected_) {
        throw db_error(backend_error_code::io_error, driver_type::driver, "database transaction connection is closed");
    }
}

template <typename driver_type>
void db_pool<driver_type>::leave_lease_operation(std::size_t index) {
    auto& leased = slot(index);
    leased.lease_busy_ = false;
    // The operation finished after its lease timer fired and left it alone:
    // fail it now, as no timer will close the idle connection later.
    if (leased.lease_timeout_.expired()) {
        throw lease_timed_out();
    }
}

template <typename driver_type>
operation_deadline db_pool<driver_type>::lease_operation_timeout(std::size_t index, const operation_deadline& timeout) const noexcept {
    const auto& lease = slots_[index]->lease_timeout_;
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
    return db_error(backend_error_code::timeout, driver_type::driver, std::string(driver_type::name).append(" transaction or stream exceeded transaction_timeout"));
}

// Nothing has been sent on a fresh lease, so replacing the connection is
// always safe; a pool that does not reconnect then reports the ended session
// from connect_slot() before any statement.
template <typename driver_type>
void db_pool<driver_type>::retire_dead_idle_connection(std::size_t index) noexcept {
    auto& leased = slot(index);
    if (leased.connected_ && !driver_type::idle_connection_alive(*leased.connection_)) {
        close_slot(index);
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
void db_pool<driver_type>::close_slot(std::size_t index) noexcept {
    auto& slot = *slots_[index];
    slot.close_requested_ = true;
    if (slot.startup_stop_) {
        slot.startup_stop_->request_stop();
    }
    slot.resolver_.cancel();
    if (slot.wait_active_) {
        const auto* kind = leases_.deadline_kind(index);
        if (kind != nullptr && *kind == db_deadline_kind::sleep) {
            if (auto continuation = std::exchange(slot.deadline_continuation_, {})) {
                (void)worker_.defer_resume(continuation);
            }
        } else {
            // The wait handlers borrow the wrapper and the driver connection.
            // Cancellation wakes the waiting coroutine, which completes the
            // close once its operation unwinds.
            slot.wait_socket_.cancel();
        }
        return;
    }

    // An idle stream has no driver call borrowing its result. Retire it before
    // closing the session, including on shutdown; an active stream unwinds
    // through fail_stream instead.
    if (!slot.lease_busy_ && slot.stream_result_ != nullptr) {
        driver_type::discard_stream(std::exchange(slot.stream_result_, nullptr));
    }
    (void)leases_.clear_deadline(index);
    slot.deadline_continuation_ = {};
    // Closing the duplicate first leaves the driver's handle as the last
    // reference, so the driver's close still ends the connection.
    slot.wait_socket_.close();
    if (slot.connection_ != nullptr) {
        driver_type::close_connection(*slot.connection_);
        slot.connection_ = nullptr;
    }
    slot.connected_ = false;
    slot.close_requested_ = false;
}

template <typename driver_type>
task<void> db_pool<driver_type>::connect_slot(std::size_t index, const operation_deadline& timeout) {
    if (!config_.reconnect_ && !slot(index).connected_ && !leases_.closing()) {
        throw db_error(backend_error_code::io_error, driver_type::driver, std::string(driver_type::name).append(" session ended, and this pool does not reconnect"));
    }
    return open_slot(index, timeout);
}

template <typename driver_type>
task<void> db_pool<driver_type>::open_slot(std::size_t index, const operation_deadline& timeout) {
    if (leases_.closing()) {
        throw closing_error();
    }
    auto& slot = *slots_[index];
    if (slot.connected_) {
        co_return;
    }
    leases_.throw_if_aborted(index);
    const operation_deadline deadline_value = timeout.constrained_by(config_.connect_timeout_);
    slot.startup_stop_.emplace();
    try {
        co_await driver_type::connect(*this, index, deadline_value);
        leases_.throw_if_aborted(index);
        if (deadline_value.expired()) {
            throw timed_out();
        }
        slot.connected_ = true;
    } catch (...) {
        close_slot(index);
        throw;
    }
}

// Resolving runs under the operation deadline with the slot's resolve deadline
// armed around it. A system query already running cannot be interrupted, but
// cancellation retires this slot's waiter immediately and discards its late
// result. The deadline is checked once before arming and once after resuming,
// because the timer may have fired while this coroutine was suspended.
template <typename driver_type>
task<db_resolved_addresses_type> db_pool<driver_type>::resolve_host(std::size_t index, const operation_deadline& deadline_value) {
    const auto resolve_timed_out = [] {
        return db_error(backend_error_code::timeout, driver_type::driver, std::string(driver_type::name).append(" host resolve timed out"));
    };

    leases_.throw_if_aborted(index);
    if (!leases_.arm_deadline(index, deadline_value.deadline(), db_deadline_kind::resolve)) {
        throw resolve_timed_out();
    }
    auto& slot = *slots_[index];
    try {
        db_slot_active_wait_guard active_resolve(slot);
        dns_resolve_result completion;
        {
            auto pending = slot.resolver_.resolve(config_.host_, config_.port_, deadline_value);
            if (auto* immediate = std::get_if<dns_resolve_result>(&pending)) {
                completion = std::move(*immediate);
            } else {
                completion = co_await std::move(std::get<task<dns_resolve_result>>(pending));
            }
        }
        const auto resolve_error = completion.error_;
        const bool deadline_expired = leases_.clear_deadline(index) || deadline_value.expired();
        leases_.throw_if_aborted(index);
        if (slot.close_requested_) {
            throw closing_error();
        }
        if (deadline_expired) {
            throw resolve_timed_out();
        }
        if (resolve_error) {
            throw db_error(backend_error_code::connect_failed, driver_type::driver, std::string("resolving ").append(driver_type::name).append(" host failed: ").append(error_code_text(resolve_error)), resolve_error.value());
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
    socket_wait_(pool.slots_[index]->wait_socket_.wait(wanted)) {}

template <typename driver_type>
db_pool<driver_type>::slot_wait::~slot_wait() {
    if (borrowed_) {
        pool_.slots_[index_]->wait_active_ = false;
    }
}

template <typename driver_type>
bool db_pool<driver_type>::slot_wait::await_ready() {
    auto& leases = pool_.leases_;
    leases.throw_if_aborted(index_);
    auto& slot = *pool_.slots_[index_];
    if (kind_ == db_deadline_kind::socket) {
        if (const auto error = slot.wait_socket_.attach(native_); error) {
            throw db_error(backend_error_code::io_error, driver_type::driver, std::string("registering ").append(driver_type::name).append(" connection socket: ").append(error_code_text(error)), error.value());
        }
    }
    if (!leases.arm_deadline(index_, wait_deadline_, kind_)) {
        return true;
    }
    if (slot.wait_active_) {
        std::terminate();
    }
    slot.wait_active_ = true;
    borrowed_ = true;
    return kind_ == db_deadline_kind::sleep && leases.poll_deadline(index_);
}

template <typename driver_type>
bool db_pool<driver_type>::slot_wait::await_suspend(std::coroutine_handle<> continuation) noexcept {
    if (kind_ == db_deadline_kind::sleep) {
        pool_.slots_[index_]->deadline_continuation_ = continuation;
        return true;
    }
    return socket_wait_.await_suspend(continuation);
}

template <typename driver_type>
db_socket_wait_result db_pool<driver_type>::slot_wait::await_resume() {
    auto& leases = pool_.leases_;
    auto& slot = *pool_.slots_[index_];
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
        slot.wait_active_ = false;
        borrowed_ = false;
    }
    if (kind_ == db_deadline_kind::sleep) {
        slot.deadline_continuation_ = {};
        result_value.expired_ = true;
    } else {
        // While connecting, the driver may close this socket and open its next
        // attempt's socket under the same handle value, which attach() could not
        // tell apart, so the duplicate must not outlive the wait. Once connected,
        // the driver keeps its socket until it drops it on a transport failure --
        // after which it reports no socket at all -- and never reconnects, so the
        // duplicate stays registered until the slot closes.
        if (!slot.connected_) {
            slot.wait_socket_.close();
        }
        result_value.expired_ = leases.poll_deadline(index_) || (wait_deadline_.has_value() && *wait_deadline_ <= std::chrono::steady_clock::now());
    }
    (void)leases.clear_deadline(index_);
    leases.throw_if_aborted(index_);
    if (slot.close_requested_) {
        throw pool_.closing_error();
    }
    if (operation_deadline_.expired()) {
        throw pool_.timed_out();
    }
    if (wait_failure != nullptr) {
        rethrow_db_wait_failure(driver_type::driver, std::move(wait_failure));
    }
    return result_value;
}

// A failed transaction gives its slot back. When the connection is still
// usable the open transaction is rolled back first so the next caller does
// not inherit it; a rollback that fails closes the connection, which ends the
// transaction as well. The original failure is what the caller sees.
// Callers must also close and release the lease if creating this task fails.
template <typename driver_type>
task<void> db_pool<driver_type>::retire_failed_transaction_slot(std::size_t index, const operation_deadline& timeout, const std::exception_ptr& failure) {
    if (slot(index).connected_ && db_slot_reusable_after(failure)) {
        try {
            leases_.throw_if_aborted(index);
            (void)co_await driver_type::execute(*this, index, "ROLLBACK", {}, timeout.constrained_by(config_.command_timeout_));
            co_return;
        } catch (...) {
        }
    }
    close_slot(index);
}

// A statement inside an open transaction runs on the slot the transaction
// already holds, so it neither acquires nor releases one -- unless it fails:
// a transaction without an active savepoint retires and gives the slot back,
// whereas a recoverable command failure keeps the lease only when the server
// still has a transaction that ROLLBACK TO SAVEPOINT can recover.
template <typename driver_type>
template <typename result_type>
task<result_type> db_pool<driver_type>::run_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options, statement_hook_type<result_type> statement) {
    const auto index = transaction.slot_;
    require_slot_index(index);
    transaction.on_failure_ = db_transaction_failure_action::abort_lease;
    const auto timeout = lease_operation_timeout(index, operation_deadline(options.timeout_));
    typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
    std::exception_ptr failure;
    operation_deadline command_timeout;
    try {
        enter_transaction_operation(index);
        command_timeout = timeout.constrained_by(config_.command_timeout_);
        auto result_value = co_await statement(*this, index, sql, std::span<const db_value>(params), command_timeout);
        leave_lease_operation(index);
        co_return result_value;
    } catch (...) {
        failure = std::current_exception();
    }
    std::string().swap(sql);
    std::vector<db_value>().swap(params);
    if (transaction.recovery_ == db_transaction_recovery::recover_at_savepoint && slot(index).connected_ && db_slot_reusable_after(failure) && !leases_.closing() && !slot(index).close_requested_) {
        std::optional<bool> transaction_open;
        try {
            if constexpr (driver_type::driver == db_driver::mariadb) {
                // ERR packets do not report transaction status. InnoDB can
                // roll back the entire transaction on a deadlock or timeout.
                if (!command_timeout.expired()) {
                    leases_.throw_if_aborted(index);
                    const auto rows = co_await driver_type::query(*this, index, "SELECT @@in_transaction", {}, command_timeout);
                    transaction_open = db_result_access::single_field(rows).template as<bool>();
                }
            } else {
                // A result shape error can follow a successful control command
                // that ended the transaction; local savepoints then no longer exist.
                transaction_open = driver_type::transaction_open(*slot(index).connection_);
            }
            if (transaction_open.has_value()) {
                leave_lease_operation(index);
            }
        } catch (...) {
            if (transaction_open.has_value()) {
                failure = std::current_exception();
            }
            transaction_open.reset();
        }
        if (transaction_open.value_or(false)) {
            transaction.on_failure_ = db_transaction_failure_action::retain_lease;
            std::rethrow_exception(failure);
        }
        if (!transaction_open.has_value()) {
            close_slot(index);
        }
    } else {
        try {
            co_await retire_failed_transaction_slot(index, timeout, failure);
        } catch (...) {
            close_slot(index);
        }
    }
    cancellation.finish();
    release_slot(index);
    transaction.on_failure_ = db_transaction_failure_action::lease_returned;
    std::rethrow_exception(failure);
}

template <typename driver_type>
task<db_rows> db_pool<driver_type>::query(std::string sql, std::vector<db_value> params, operation_options options, request_io_metrics* io_metrics) {
    return run_pipelined<typename driver_type::pipeline_io_type, db_rows>(*this, std::move(sql), std::move(params), std::move(options), io_metrics);
}

template <typename driver_type>
task<db_exec_result> db_pool<driver_type>::execute(std::string sql, std::vector<db_value> params, operation_options options, request_io_metrics* io_metrics) {
    return run_pipelined<typename driver_type::pipeline_io_type, db_exec_result>(*this, std::move(sql), std::move(params), std::move(options), io_metrics);
}

template <typename driver_type>
task<db_rows> db_pool<driver_type>::query_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options) {
    return run_on_transaction_slot<db_rows>(transaction, std::move(sql), std::move(params), options, &driver_type::query);
}

template <typename driver_type>
task<db_exec_result> db_pool<driver_type>::execute_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options) {
    return run_on_transaction_slot<db_exec_result>(transaction, std::move(sql), std::move(params), options, &driver_type::execute);
}

// Starting a transaction transfers the acquired lease to the transaction
// object; any failure before that closes the connection and gives it back.
// The lease deadline starts once the lease is held, so it bounds connecting
// and BEGIN but not the wait for a free connection.
template <typename driver_type>
task<db_transaction> db_pool<driver_type>::begin_transaction(operation_options operation_options_value, db_transaction_options transaction_options) {
    const auto plan = make_db_transaction_start_plan(driver_type::driver, transaction_options);
    const operation_deadline timeout(operation_options_value.timeout_);
    const auto index = co_await lease_acquire(*this, timeout, operation_options_value.stop_token_);
    typename leases_type::cancellation_guard cancellation(leases_, index, operation_options_value.stop_token_);
    try {
        start_lease(index);
        const auto start_timeout = lease_operation_timeout(index, timeout);
        leases_.throw_if_aborted(index);
        if (!slot(index).connected_) {
            co_await connect_slot(index, start_timeout);
        }
        const auto command_timeout = start_timeout.constrained_by(config_.command_timeout_);
        if (!plan.configure_.empty()) {
            (void)co_await driver_type::execute(*this, index, plan.configure_, {}, command_timeout);
        }
        (void)co_await driver_type::execute(*this, index, plan.begin_, {}, command_timeout);
        leave_lease_operation(index);
        co_return db_transaction(db_pool_ref_type{this}, index, std::move(operation_options_value));
    } catch (...) {
        close_slot(index);
        cancellation.finish();
        release_slot(index);
        throw;
    }
}

// Ending a transaction runs the control statement on the slot the transaction
// holds and releases that slot exactly once. A COMMIT the server rejected has
// rolled the transaction back on a connection that is still usable; it is
// retired like a failed statement so the slot is clean for the next caller.
// After the lease deadline passed, nothing is sent: the connection is (or is
// now) closed, which already ended the transaction on the server.
template <typename driver_type>
template <bool commit>
task<void> db_pool<driver_type>::finish_transaction(std::size_t index, const operation_options& options) {
    require_slot_index(index);
    const auto timeout = lease_operation_timeout(index, operation_deadline(options.timeout_));
    typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
    std::exception_ptr failure;
    try {
        enter_transaction_operation(index);
        const auto command_timeout = timeout.constrained_by(config_.command_timeout_);
        if constexpr (commit && driver_type::driver == db_driver::postgresql) {
            (void)co_await driver_type::commit(*this, index, command_timeout);
        } else {
            (void)co_await driver_type::execute(*this, index, commit ? "COMMIT" : "ROLLBACK", {}, command_timeout);
        }
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure != nullptr) {
        try {
            co_await retire_failed_transaction_slot(index, timeout, failure);
        } catch (...) {
            close_slot(index);
        }
    }
    cancellation.finish();
    release_slot(index);
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

template <typename driver_type>
task<void> db_pool<driver_type>::commit_transaction(std::size_t slot, const operation_options& options) {
    return finish_transaction<true>(slot, options);
}

template <typename driver_type>
task<void> db_pool<driver_type>::rollback_transaction(std::size_t slot, const operation_options& options) {
    return finish_transaction<false>(slot, options);
}

template <typename driver_type>
void db_pool<driver_type>::abort_transaction(std::size_t slot) noexcept {
    require_slot_index(slot);
    close_slot(slot);
    release_slot(slot);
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

// An unbuffered statement holds its slot until the stream result ends. A
// statement without a row set is refused after the driver has read its
// status, so its slot is clean and goes back without closing. The lease
// deadline starts once the lease is held.
template <typename driver_type>
task<db_stream_result> db_pool<driver_type>::stream(std::string sql, std::vector<db_value> params, operation_options options) {
    const operation_deadline timeout(options.timeout_);
    const auto index = co_await lease_acquire(*this, timeout, options.stop_token_);
    typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
    bool released = false;
    try {
        leases_.throw_if_aborted(index);
        start_lease(index);
        const auto start_timeout = lease_operation_timeout(index, timeout);
        if (!slot(index).connected_) {
            co_await connect_slot(index, start_timeout);
        }
        auto start = co_await driver_type::start_stream(*this, index, sql, std::span<const db_value>(params), start_timeout.constrained_by(config_.command_timeout_));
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
        if (!released) {
            fail_stream(index, cancellation);
        }
        throw;
    }
}

// Each read runs under its own deadline, like any statement, bounded by the
// stream's lease deadline. The slot goes back exactly once: when the rows run
// out, or after a failure, which closes the connection with whatever it was
// still reading.
template <typename driver_type>
task<std::optional<db_row>> db_pool<driver_type>::read_stream_row(std::size_t index, std::vector<db_field>& fields, std::vector<std::string>& column_names, const operation_options& options) {
    require_slot_index(index);
    const auto timeout = lease_operation_timeout(index, operation_deadline(options.timeout_));
    typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
    std::optional<db_stream_step> step;
    try {
        enter_lease_operation(index);
        step.emplace(co_await driver_type::read_stream_row(*this, index, slot(index).stream_result_, fields, column_names, timeout.constrained_by(config_.command_timeout_)));
        if (std::holds_alternative<db_row>(*step)) {
            leave_lease_operation(index);
        }
    } catch (const db_error& error) {
        // PostgreSQL reports command_failed here only after consuming Sync
        // and exiting pipeline mode. An uncertain protocol state still closes.
        const auto retirement = driver_type::driver == db_driver::postgresql && error.code() == backend_error_code::command_failed
            ? stream_retirement::drained_server_error
            : stream_retirement::close_connection;
        fail_stream(index, cancellation, retirement);
        throw;
    } catch (...) {
        fail_stream(index, cancellation);
        throw;
    }
    if (auto* row = std::get_if<db_row>(&*step)) {
        co_return std::move(*row);
    }
    cancellation.finish();
    release_slot(index);
    if (std::get<db_stream_end>(*step) == db_stream_end::no_row_set) {
        throw std::invalid_argument("query_stream() requires row-producing SQL");
    }
    co_return std::nullopt;
}

template <typename driver_type>
task<void> db_pool<driver_type>::close_stream(std::size_t index, const operation_options& options) {
    require_slot_index(index);
    const auto timeout = lease_operation_timeout(index, operation_deadline(options.timeout_));
    typename leases_type::cancellation_guard cancellation(leases_, index, options.stop_token_);
    try {
        enter_lease_operation(index);
        if constexpr (driver_type::driver == db_driver::postgresql) {
            driver_type::close_stream(*this, index, slot(index).stream_result_);
        } else {
            co_await driver_type::close_stream(*this, index, slot(index).stream_result_, timeout.constrained_by(config_.command_timeout_));
        }
    } catch (...) {
        fail_stream(index, cancellation);
        throw;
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
