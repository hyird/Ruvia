#pragma once

#include <array>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#include "db_config_storage.h"
#include "db_pipeline.h"
#include "db_slot_socket.h"
#include "mariadb_driver.h"
#include "postgresql_driver.h"
#include "ruvia/client_tls.h"
#include "ruvia/db_executor.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/operation_options.h"
#include "ruvia/slot_pool.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia::detail {

class db_query_cache_state;

// One worker-local database pool, shared by every driver. Queries and updates
// outside transactions share connections through the driver's pipeline state;
// explicit pipeline batches, streams, and transactions acquire exclusive slots
// via slot_pool. A driver supplies its connection type, session state, pipeline
// I/O hooks, and protocol hooks driving non-blocking driver calls on this
// worker's event loop via db_slot_socket.
using db_resolved_addresses_type = std::vector<std::string>;

[[nodiscard]] db_resolved_addresses_type collect_db_resolved_addresses(const dns_resolve_result& results, db_driver driver);

// Connector/C accepts comma-separated hosts and performs failover only while
// opening the transport. IPv6 literals in a multi-host list must be bracketed
// so their colons are not parsed as a per-host port separator; a lone IPv6
// literal remains unbracketed because Connector/C only invokes that list parser
// when a comma is present.
[[nodiscard]] std::string make_mariadb_resolved_host_list(std::span<const std::string> addresses);

struct postgresql_resolved_host_list final {
    std::string hosts_;
    std::string addresses_;
};

// libpq requires host and hostaddr lists to contain the same number of items.
// Repeating the logical hostname preserves TLS/GSS/password-file identity while
// the numeric hostaddr list suppresses libpq's blocking DNS lookup.
[[nodiscard]] postgresql_resolved_host_list make_postgresql_resolved_host_list(std::string_view logical_host, std::span<const std::string> addresses);

// What a driver hook reports after starting an unbuffered statement.
struct db_stream_start final {
    db_stream_start() = default;

    // Driver-owned result handle handed to the stream (may be null).
    void* result_{nullptr};
    std::vector<std::string> column_names_;
    // False when the statement produced no row set; the slot is still clean.
    bool returns_rows_{true};
};

// One read of a stream: populated row in caller storage, EOF, or no row set.
enum class db_stream_step : std::uint8_t {
    row,
    exhausted,
    no_row_set,
};

enum class db_transaction_recovery : bool {
    retire_lease,
    recover_at_savepoint,
};

struct db_pipeline_batch;

// A plan can hand the same lease to the pool several times. Only the pool
// changes ownership. After delivery the caller owns any local decoding error.
struct db_transaction_statement final {
    enum class lease_state : std::uint8_t {
        unclaimed,
        in_pool,
        delivered,
        retained,
        returned,
    };

    db_transaction_statement(std::size_t slot, db_transaction_recovery recovery, db_write_set* pending, db_write_set& committed) noexcept :
        slot_(slot),
        recovery_(recovery),
        pending_(pending),
        committed_(committed) {}
    db_transaction_statement(const db_transaction_statement&) = delete;
    db_transaction_statement& operator=(const db_transaction_statement&) = delete;

    [[nodiscard]] lease_state state() const noexcept {
        return state_;
    }

    [[nodiscard]] bool tracks_writes() const noexcept {
        return pending_ != nullptr;
    }

    void collect_sql(std::string_view sql);
    void collect_command(const db_pipeline_command& command);
    void discard_pending() noexcept;
    // The driver confirmed a transaction boundary (or cannot exclude one).
    void record_boundary(bool certain = true);
    void settle_batch(const db_pipeline_batch& batch, db_driver driver, bool started_outside_transaction, bool failed);

    const std::size_t slot_;
    const db_transaction_recovery recovery_;
    db_write_set* const pending_;
    db_write_set& committed_;

private:
    template <typename driver_type>
    friend class db_pool;

    lease_state state_{lease_state::unclaimed};
};

[[nodiscard]] bool is_ambiguous_db_commit_failure(const std::exception_ptr& failure) noexcept;
void collect_pipeline_command_writes(db_write_set& writes, const db_pipeline_command& command);

struct db_postgresql_batch final {
    enum class boundary : std::uint8_t {
        none,
        discarded,
        committed,
    };

    struct range final {
        std::size_t begin_;
        std::size_t end_;
    };

    std::vector<range> committed_;
    std::size_t pending_begin_{0};
    std::size_t pending_commit_end_{0};
    boundary first_boundary_{boundary::none};
    db_statement_commit pending_commit_{db_statement_commit::none};
};

// The flush coroutine owns the commands. The driver records the prefix whose
// effects cannot be ruled out, even if it later rejects the batch.
struct db_pipeline_batch final {
    std::span<const db_pipeline_command> commands_;
    std::size_t possibly_applied_{0};

    // Latest acknowledged commit, independent of how the remaining commands end.
    std::size_t committed_prefix_{0};
    bool track_cache_writes_{false};
    std::optional<db_postgresql_batch> postgresql_{};
    [[nodiscard]] std::span<const db_pipeline_command> affected() const noexcept {
        return commands_.first(possibly_applied_);
    }
    void collect_write_tags(db_write_set& writes) const;
};

// The configured port as a NUL-terminated buffer, the form both asio's
// resolver and libpq take it in.
[[nodiscard]] std::array<char, 6> format_db_port(std::uint16_t port);

struct mariadb_driver final {
    using connection_type = st_mysql;
    using pool_type = db_pool<mariadb_driver>;
    using session_type = mariadb_session;
    using pipeline_io_type = mariadb_pipeline_io;
    using state_type = db_pipeline_state<pipeline_io_type>;
    static constexpr db_driver driver = db_driver::mariadb;
    static constexpr std::string_view name{"MariaDB"};

    static task<void> connect(pool_type& pool, std::size_t slot, const operation_deadline& deadline);
    static void close_connection(connection_type& connection) noexcept;
    [[nodiscard]] static bool reusable_connection(connection_type& connection) noexcept;
    [[nodiscard]] static bool can_rollback_on_drop(connection_type& connection) noexcept;
    [[nodiscard]] static bool transaction_open(connection_type& connection) noexcept;
    [[nodiscard]] static bool idle_connection_alive(connection_type& connection) noexcept;
    static task<db_rows> query(pool_type& pool, std::size_t slot, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline, db_statement_policy policy, db_statement_commit* commit = nullptr);
    static task<db_exec_result> execute(pool_type& pool, std::size_t slot, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline, db_statement_policy policy, db_statement_commit* commit = nullptr);
    static task<std::vector<db_pipeline_result>> execute_pipeline(pool_type& pool, std::size_t slot, db_pipeline_batch& batch, const operation_deadline& deadline);
    static task<db_stream_start> start_stream(pool_type& pool, std::size_t slot, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline, db_statement_policy policy);
    static task<db_stream_step> read_stream_row(pool_type& pool, std::size_t slot, void*& result, db_rows_storage& row_storage, const operation_deadline& deadline);
    // Ends a stream before its rows ran out; on return the connection is idle.
    static task<void> close_stream(pool_type& pool, std::size_t slot, void*& result, const operation_deadline& deadline);
    static void discard_stream(void* result) noexcept;
};

enum class postgresql_single_boundary : std::uint8_t {
    none,
    commit,
    rollback,
};

struct postgresql_driver final {
    using connection_type = pg_conn;
    using pool_type = db_pool<postgresql_driver>;
    using session_type = postgresql_session;
    using pipeline_io_type = postgresql_pipeline_io;
    using state_type = db_pipeline_state<pipeline_io_type>;
    static constexpr db_driver driver = db_driver::postgresql;
    static constexpr std::string_view name{"PostgreSQL"};

    static task<void> connect(pool_type& pool, std::size_t slot, const operation_deadline& deadline);
    static void close_connection(connection_type& connection) noexcept;
    [[nodiscard]] static bool reusable_connection(connection_type& connection) noexcept;
    [[nodiscard]] static bool can_rollback_on_drop(connection_type& connection) noexcept;
    // nullopt if libpq cannot attest to the session's transaction state.
    [[nodiscard]] static std::optional<bool> transaction_open(connection_type& connection) noexcept;
    [[nodiscard]] static bool idle_connection_alive(connection_type& connection) noexcept;
    [[nodiscard]] static postgresql_single_boundary classify_transaction_boundary(std::string_view sql) noexcept;
    static task<db_rows> query(pool_type& pool, std::size_t slot, db_c_str_view sql, std::span<const db_value> params, const operation_deadline& deadline, db_statement_policy policy);
    static task<db_exec_result> execute(pool_type& pool, std::size_t slot, db_c_str_view sql, std::span<const db_value> params, const operation_deadline& deadline, db_statement_policy policy);
    static task<std::vector<db_pipeline_result>> execute_pipeline(pool_type& pool, std::size_t slot, db_pipeline_batch& batch, const operation_deadline& deadline);
    static task<db_exec_result> commit(pool_type& pool, std::size_t slot, const operation_deadline& deadline);
    static task<db_stream_start> start_stream(pool_type& pool, std::size_t slot, db_c_str_view sql, std::span<const db_value> params, const operation_deadline& deadline, db_statement_policy policy);
    static task<db_stream_step> read_stream_row(pool_type& pool, std::size_t slot, void*& result, db_rows_storage& row_storage, const operation_deadline& deadline);
    // Ends a stream before its rows ran out; on return the connection is closed.
    static void close_stream(pool_type& pool, std::size_t slot, void*& result) noexcept;
    static void discard_stream(void* result) noexcept;
};

// One pooled connection. The driver owns the native socket; db_slot_socket
// waits on a Ruvia-owned duplicate of it. Pending Asio handlers and deadline
// continuations address the slot, so it never moves.
template <typename driver_type>
struct db_slot final {
    db_slot(asio::io_context& io_context, const worker_ref& worker) :
        resolver_(worker),
        wait_socket_(io_context) {}

    ~db_slot() {
        if (wait_active_) {
            std::terminate();
        }
    }

    db_slot(const db_slot&) = delete;
    db_slot& operator=(const db_slot&) = delete;

    dns_resolver resolver_;
    typename driver_type::connection_type* connection_{nullptr};
    db_slot_socket wait_socket_;
    // Driver state of the current connection.
    [[no_unique_address]] typename driver_type::session_type session_;
    // A sleep wait parks here until its deadline or a close resumes it.
    std::coroutine_handle<> deadline_continuation_{};
    // The driver result of the stream holding this slot, null otherwise. The
    // pool keeps it so an expiring lease can discard it before closing.
    void* stream_result_{nullptr};
    // Whole-lease deadline (db_config::transaction_timeout_) of the
    // transaction or stream holding this slot; unbounded for any other lease.
    operation_deadline lease_timeout_{std::nullopt};
    bool connected_{false};
    // Shutdown may request closure while an asynchronous wait still borrows
    // this slot and its socket. The transport stays alive until that wait
    // resumes and the driving coroutine performs the final close; destroying
    // it immediately would leave the queued Asio handler dangling.
    bool wait_active_{false};
    bool close_requested_{false};
    bool tls_waiting_{false};
    std::optional<stop_source> startup_stop_;
    // An operation of the transaction or stream holding this slot is running.
    // Its deadline already ends no later than lease_timeout_, so the lease
    // timer leaves it to that deadline.
    bool lease_busy_{false};
    // Fires at lease_timeout_ to close the connection of a lease its holder
    // keeps idle. Declared last so it is unregistered before anything it
    // reaches is destroyed.
    worker_timer_registration lease_timer_;
};

// Marks a slot as borrowed by a suspended wait for the wait's duration.
template <typename driver_type>
class db_slot_active_wait_guard final {
public:
    explicit db_slot_active_wait_guard(db_slot<driver_type>& slot) noexcept :
        slot_(slot) {
        if (slot_.wait_active_) {
            std::terminate();
        }
        slot_.wait_active_ = true;
    }
    db_slot_active_wait_guard(const db_slot_active_wait_guard&) = delete;
    db_slot_active_wait_guard& operator=(const db_slot_active_wait_guard&) = delete;
    ~db_slot_active_wait_guard() {
        slot_.wait_active_ = false;
    }

private:
    db_slot<driver_type>& slot_;
};

template <typename driver_type>
class db_pool final {
public:
    using slot_type = db_slot<driver_type>;

    struct slot_policy final {
        using owner_type = db_pool;
        using deadline_kind_type = db_deadline_kind;
        [[noreturn]] static void throw_acquire_failure(const db_pool& pool, wait_status status);
        [[noreturn]] static void throw_aborted(const db_pool& pool, pool_slot_abort_reason reason);
        static void expire_slot(db_pool& pool, std::size_t slot, db_deadline_kind kind) noexcept;
        static void cancel_slot(db_pool& pool, std::size_t slot) noexcept;
    };
    using leases_type = slot_pool<slot_policy>;

    db_pool(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config);
    db_pool(asio::io_context&, worker_ref&&, db_config_storage) = delete;
    ~db_pool();

    db_pool(const db_pool&) = delete;
    db_pool& operator=(const db_pool&) = delete;

    [[nodiscard]] task<void> connect(operation_options options = {});
    void close_now() noexcept;
    [[nodiscard]] task<void> join() &;

    // Pipelined statements outside transactions, explicit pipeline batches on
    // exclusive slots, streams, and transactions.
    task<db_rows> query(std::string sql, std::vector<db_value> params, operation_options options, std::optional<db_statement_policy> policy = std::nullopt, request_io_metrics* io_metrics = nullptr, db_statement_commit* commit = nullptr);
    task<db_exec_result> execute(std::string sql, std::vector<db_value> params, operation_options options, std::optional<db_statement_policy> policy = std::nullopt, request_io_metrics* io_metrics = nullptr, db_statement_commit* commit = nullptr);
    task<std::vector<db_pipeline_result>> execute_pipeline(db_pipeline_batch& batch, operation_options options, request_io_metrics* io_metrics = nullptr);
    task<db_stream_result> stream(std::string sql, std::vector<db_value> params, operation_options options, std::optional<db_statement_policy> policy = std::nullopt);
    task<std::optional<db_row>> read_stream_row(std::size_t slot, db_rows_storage& row_storage, const operation_options& options);
    task<void> close_stream(std::size_t slot, const operation_options& options);
    void abort_stream(std::size_t slot) noexcept;
    task<db_rows> query_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options, std::optional<db_statement_policy> policy = std::nullopt);
    task<db_exec_result> execute_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options, std::optional<db_statement_policy> policy = std::nullopt);
    task<std::vector<db_pipeline_result>> execute_pipeline_on_transaction_slot(db_transaction_statement& transaction, db_pipeline_batch& batch, const operation_options& options);
    task<db_transaction> begin_transaction(operation_options operation_options_value, db_transaction_options transaction_options, db_query_cache_state* cache = nullptr, db_statement_policy statement_policy = db_statement_policy::cached);
    task<void> commit_transaction(std::size_t slot, const operation_options& options);
    task<void> rollback_transaction(std::size_t slot, const operation_options& options);
    void schedule_transaction_rollback(std::size_t slot, db_query_cache_state* cache, db_write_set committed_writes) noexcept;
    void abort_transaction(std::size_t slot) noexcept;

    // Services for driver hooks.
    [[nodiscard]] asio::io_context& io_context() noexcept {
        return io_context_;
    }
    [[nodiscard]] const db_config_storage& config() const noexcept {
        return config_;
    }
    [[nodiscard]] const client_tls_config_storage& tls_storage() const& noexcept RUVIA_LIFETIMEBOUND {
        return tls_storage_;
    }
    const client_tls_config_storage& tls_storage() const&& = delete;
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    [[nodiscard]] slot_type& slot(std::size_t index) noexcept {
        return slots_[index];
    }
    [[nodiscard]] std::uint64_t ddl_epoch() const noexcept {
        return ddl_epoch_;
    }
    void increment_ddl_epoch() noexcept {
        ++ddl_epoch_;
    }
    [[nodiscard]] bool closing() const noexcept {
        return leases_.closing();
    }
    [[nodiscard]] stop_token shutdown_stop_token() const& {
        return shutdown_stop_.token();
    }
    void throw_if_aborted(std::size_t index) const {
        leases_.throw_if_aborted(index);
    }
    void reset_abort(std::size_t index) noexcept {
        leases_.reset_abort(index);
    }
    // Leases a free slot without waiting; nullopt while every slot is leased
    // or the pool is closing.
    [[nodiscard]] std::optional<std::size_t> try_lease() noexcept {
        return leases_.try_acquire();
    }
    [[nodiscard]] typename driver_type::state_type& state() noexcept {
        return state_;
    }
    // Arrival order shared by every caller that waits for a connection: a
    // driver stamps its own waiters with it to keep their order against the
    // callers waiting for a lease.
    [[nodiscard]] std::uint64_t next_arrival() noexcept {
        return ++arrivals_;
    }
    // The arrival of the oldest caller still waiting for a lease, if any. One
    // whose stop was requested no longer counts: the lease scheduler drops it
    // at once, while the resumption that unlists it may come a turn later.
    [[nodiscard]] std::optional<std::uint64_t> oldest_exclusive_arrival() const noexcept;
    // Gives a lease back after auditing session cleanliness, unless the driver
    // state keeps it for a caller of its own.
    void release_slot(std::size_t index) noexcept;
    void retire_dead_idle_connection(std::size_t index) noexcept;
    task<void> connect_slot(std::size_t index, const operation_deadline& timeout);
    void close_slot(std::size_t index) noexcept;
    task<db_resolved_addresses_type> resolve_host(std::size_t index, const operation_deadline& deadline);
    void require_connecting(std::size_t index, const operation_deadline& deadline) {
        leases_.throw_if_aborted(index);
        if (leases_.closing() || slot(index).close_requested_) {
            throw closing_error();
        }
        if (deadline.expired()) {
            throw timed_out();
        }
    }

    // One wait on a leased slot: readiness of the driver's current socket, or
    // a timed pause without a socket (MariaDB connect), under an optional
    // per-wait timeout.
    class slot_wait final {
    public:
        slot_wait(db_pool& pool, std::size_t index, db_deadline_kind kind, db_slot_socket::native_socket_type native, db_socket_readiness wanted, std::optional<std::chrono::steady_clock::time_point> wait_deadline, const operation_deadline& operation_deadline_value) noexcept;
        ~slot_wait();

        slot_wait(const slot_wait&) = delete;
        slot_wait& operator=(const slot_wait&) = delete;

        [[nodiscard]] bool await_ready();
        void operator&() const = delete;
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept;
        [[nodiscard]] db_socket_wait_result await_resume();

    private:
        db_pool& pool_;
        std::size_t index_;
        db_deadline_kind kind_;
        db_slot_socket::native_socket_type native_;
        std::optional<std::chrono::steady_clock::time_point> wait_deadline_;
        const operation_deadline& operation_deadline_;
        db_slot_socket::readiness_awaiter socket_wait_;
        bool borrowed_{false};
    };

    [[nodiscard]] slot_wait wait_socket(std::size_t index, db_slot_socket::native_socket_type native, db_socket_readiness wanted, std::optional<std::chrono::steady_clock::time_point> wait_deadline, const operation_deadline& operation_deadline_value) & noexcept {
        return slot_wait(*this, index, db_deadline_kind::socket, native, wanted, wait_deadline, operation_deadline_value);
    }
    slot_wait wait_socket(std::size_t, db_slot_socket::native_socket_type, db_socket_readiness, std::optional<std::chrono::steady_clock::time_point>, const operation_deadline&) && = delete;
    [[nodiscard]] slot_wait sleep(std::size_t index, std::optional<std::chrono::steady_clock::time_point> wait_deadline, const operation_deadline& operation_deadline_value) & noexcept {
        return slot_wait(*this, index, db_deadline_kind::sleep, db_slot_socket::invalid_socket, db_socket_readiness::none, wait_deadline, operation_deadline_value);
    }
    slot_wait sleep(std::size_t, std::optional<std::chrono::steady_clock::time_point>, const operation_deadline&) && = delete;
    [[nodiscard]] db_error timed_out() const;
    [[nodiscard]] db_error closing_error() const;

private:
    // A caller waiting for a lease, listed in arrival order while queued in
    // the lease scheduler and unlinked immediately upon resolution.
    class exclusive_wait final {
    public:
        exclusive_wait(db_pool& pool, const stop_token& stop) noexcept;
        exclusive_wait(const exclusive_wait&) = delete;
        exclusive_wait& operator=(const exclusive_wait&) = delete;
        ~exclusive_wait();

        void enter() noexcept;
        void leave() noexcept;

    private:
        friend class db_pool;
        friend class intrusive_waiter_fifo<exclusive_wait>;

        db_pool& pool_;
        const stop_token& stop_;
        std::uint64_t arrival_;
        exclusive_wait* previous_{nullptr};
        exclusive_wait* next_{nullptr};
        bool queued_{false};
    };

    class lease_acquire final {
    public:
        lease_acquire(db_pool& pool, const operation_deadline& timeout, const stop_token& stop) :
            pool_(pool),
            waiting_(pool, stop),
            acquire_(pool.leases_.acquire(timeout, pool.config_.acquire_timeout_, stop)) {}
        lease_acquire(const lease_acquire&) = delete;
        lease_acquire& operator=(const lease_acquire&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready() {
            return acquire_.await_ready();
        }
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            waiting_.enter();
            acquire_.template set_on_leave<&exclusive_wait::leave>(waiting_);
            try {
                if (!acquire_.await_suspend(continuation)) {
                    waiting_.leave();
                    return false;
                }
                return true;
            } catch (...) {
                waiting_.leave();
                throw;
            }
        }
        [[nodiscard]] std::size_t await_resume() {
            const auto index = acquire_.await_resume();
            pool_.retire_dead_idle_connection(index);
            return index;
        }

    private:
        db_pool& pool_;
        exclusive_wait waiting_;
        typename leases_type::acquire_awaiter acquire_;
    };

    class contiguous_slots final {
    public:
        contiguous_slots(std::size_t count, asio::io_context& io_context, const worker_ref& worker);
        contiguous_slots(const contiguous_slots&) = delete;
        contiguous_slots& operator=(const contiguous_slots&) = delete;
        ~contiguous_slots();

        [[nodiscard]] std::size_t size() const noexcept {
            return size_;
        }
        [[nodiscard]] slot_type& operator[](std::size_t index) noexcept {
            return storage_[index].value_;
        }
        [[nodiscard]] const slot_type& operator[](std::size_t index) const noexcept {
            return storage_[index].value_;
        }

    private:
        union slot_cell {
            char uninitialized_{'\0'};
            slot_type value_;

            slot_cell() noexcept {}
            ~slot_cell() {}
        };

        void destroy_constructed() noexcept;

        std::unique_ptr<slot_cell[]> storage_{};
        std::size_t size_{0};
    };

    [[nodiscard]] static db_config_storage validate_pool_config(db_config_storage config);
    [[nodiscard]] db_statement_policy resolve_statement_policy(std::optional<db_statement_policy> policy) const noexcept {
        return policy.value_or(config_.statement_policy_);
    }
    task<void> connect_initial_slot(std::size_t index, operation_deadline timeout, stop_token shared_stop, stop_source& startup_cancel, std::exception_ptr& first_failure);
    task<void> ensure_tls_prepared(std::size_t index, const operation_deadline& deadline);
    void wake_tls_waiters() noexcept;
    task<void> rollback_cleanup_task(std::size_t index, db_query_cache_state* cache, db_write_set& pending_invalidation);

    class transaction_operation;
    template <typename result_type, bool exec_statement>
    task<result_type> run_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options, db_statement_policy policy);
    template <bool commit>
    task<void> finish_transaction(std::size_t index, const operation_options& options);
    task<void> retire_failed_transaction_slot(std::size_t index, const operation_deadline& timeout, const std::exception_ptr& failure);
    task<void> open_slot(std::size_t index, const operation_deadline& timeout);
    void start_lease(std::size_t index);
    void enter_lease_operation(std::size_t index);
    void enter_transaction_operation(std::size_t index);
    void leave_lease_operation(std::size_t index);
    [[nodiscard]] operation_deadline lease_operation_timeout(std::size_t index, const operation_deadline& timeout) const noexcept;
    void expire_idle_lease(std::size_t index) noexcept;
    [[nodiscard]] db_error lease_timed_out() const;
    enum class stream_retirement : bool {
        close_connection,
        drained_server_error,
    };
    void fail_stream(std::size_t index, typename leases_type::cancellation_guard& cancellation, stream_retirement retirement = stream_retirement::close_connection) noexcept;
    void require_slot_index(std::size_t index) const noexcept;

    asio::io_context& io_context_;
    db_config_storage config_;
    client_tls_config_storage tls_storage_;
    const worker_ref& worker_;
    std::uint64_t ddl_epoch_{0};
    stop_source shutdown_stop_{};
    bool joined_{false};
    bool tls_prepared_{false};
    bool tls_preparing_{false};
    contiguous_slots slots_;
    leases_type leases_;
    std::uint64_t arrivals_{0};
    intrusive_waiter_fifo<exclusive_wait> exclusive_waits_;
    // Declared after the lease pool, whose leases it borrows.
    [[no_unique_address]] typename driver_type::state_type state_;
    task_group maintenance_scope_;
};

#ifdef RUVIA_ENABLE_MARIADB
extern template class db_pipeline_state<mariadb_pipeline_io>;
extern template class db_pool<mariadb_driver>;
#endif
#ifdef RUVIA_ENABLE_POSTGRESQL
extern template class db_pipeline_state<postgresql_pipeline_io>;
extern template class db_pool<postgresql_driver>;
#endif

enum class db_pool_missing : std::uint8_t {
    reject,
    ignore,
};

// Only void cleanup operations may ignore an empty or disabled backend.
template <db_pool_missing missing = db_pool_missing::reject, typename visitor_type>
decltype(auto) visit_db_pool(const db_pool_ref_type& pool, visitor_type&& visitor) noexcept(missing == db_pool_missing::ignore) {
#ifdef RUVIA_ENABLE_MARIADB
    if (const auto* client = std::get_if<db_pool<mariadb_driver>*>(&pool); client != nullptr && *client != nullptr) {
        if constexpr (missing == db_pool_missing::ignore) {
            static_assert(requires { { std::forward<visitor_type>(visitor)(**client) } noexcept -> std::same_as<void>; },
                "ignoring a missing database pool requires a noexcept void visitor");
        }
        return std::forward<visitor_type>(visitor)(**client);
    }
#endif
#ifdef RUVIA_ENABLE_POSTGRESQL
    if (const auto* client = std::get_if<db_pool<postgresql_driver>*>(&pool); client != nullptr && *client != nullptr) {
        if constexpr (missing == db_pool_missing::ignore) {
            static_assert(requires { { std::forward<visitor_type>(visitor)(**client) } noexcept -> std::same_as<void>; },
                "ignoring a missing database pool requires a noexcept void visitor");
        }
        return std::forward<visitor_type>(visitor)(**client);
    }
#endif
    if constexpr (missing == db_pool_missing::ignore) {
        return;
    } else {
        throw std::logic_error("database backend is not available");
    }
}

[[nodiscard]] inline db_driver db_pool_driver(const db_pool_ref_type& pool) {
    return visit_db_pool(pool, [](const auto& client) noexcept {
        return client.config().driver_;
    });
}

// One socket wait on a slot held exclusively by a driver operation, bounded by
// the operation deadline and optional driver I/O timeout.
template <typename driver_type>
struct db_driver_socket_wait final {
    using pool_type = db_pool<driver_type>;
    pool_type& pool_;
    typename pool_type::slot_wait wait_;
    bool throw_on_expiry_{true};

    [[nodiscard]] bool await_ready() {
        return wait_.await_ready();
    }
    void operator&() const = delete;
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept {
        return wait_.await_suspend(continuation);
    }
    [[nodiscard]] db_socket_wait_result resume_raw() {
        const auto wait_result = wait_.await_resume();
        if (wait_result.expired_ && throw_on_expiry_) {
            throw pool_.timed_out();
        }
        return wait_result;
    }
    void await_resume() {
        check_db_socket_wait(resume_raw(), driver_type::driver, driver_type::name);
    }
};

}  // namespace ruvia::detail
