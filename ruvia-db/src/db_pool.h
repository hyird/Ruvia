#pragma once

#include <array>
#include <chrono>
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
#include <variant>
#include <vector>

#include <asio/io_context.hpp>

#include "db_config_storage.h"
#include "db_pipeline.h"
#include "db_slot_socket.h"
#include "mariadb_driver.h"
#include "postgresql_driver.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/db_executor.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/operation_options.h"
#include "ruvia/slot_pool.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia::detail {

// One worker-local database pool, shared by every driver. The pool owns lease
// scheduling, cancellation, deadlines, connection lifecycle, and the statement,
// stream and transaction shapes; a driver supplies its connection type, the
// protocol hooks that talk to its client library, and the state it keeps per
// connection (session_type) and per pool (state_type).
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

// How a stream ended. Either way the driver has read the statement to its end,
// released its result handle, and left the connection idle.
enum class db_stream_end : std::uint8_t {
    exhausted,
    // The statement produced no row set, which only its first result tells.
    no_row_set,
};

// One read of a stream: its next row, or how it ended.
using db_stream_step = std::variant<db_row, db_stream_end>;

enum class db_transaction_recovery : bool {
    retire_lease,
    recover_at_savepoint,
};

// The transaction operation owns this state; a statement borrows it until
// completion. A locally failed operation must not return a lease the pool has
// already returned.
enum class db_transaction_failure_action : std::uint8_t {
    retain_lease,
    abort_lease,
    lease_returned,
};

struct db_transaction_statement final {
    std::size_t slot_;
    db_transaction_recovery recovery_;
    db_transaction_failure_action on_failure_{db_transaction_failure_action::abort_lease};
};

// The configured port as a NUL-terminated buffer, the form both asio's
// resolver and libpq take it in.
[[nodiscard]] std::array<char, 6> format_db_port(std::uint16_t port);

// The driver hooks. Statement hooks run on a connected, leased slot under a
// deadline already constrained by the query timeout and, on a transaction or
// stream lease, by the lease deadline. `sql` views are
// NUL-terminated and contain no other NUL, and string parameters own their
// NUL-terminated storage for the entire hook call: raw SQL is checked once
// where it enters (prepare_db_statement), compiled SQL is built that way, and
// parameters are checked where they are encoded for the client library. Hooks
// throw on failure. A command_failed db_error or a std::invalid_argument
// promises that the command has been drained and the connection is idle -- a
// hook that cannot get there closes the slot before throwing -- so the pool
// keeps the connection; any other failure closes it.
//
// Outside transactions, query() and execute() run through the driver's
// pipeline (pipeline_io_type, db_pipeline_state), which shares connections between
// callers; state_type is that pipeline's per-pool state and session_type keeps
// the group of each connection. The state may keep a lease that release_slot()
// gives back for a caller of its own (take_released_slot() returns true),
// hears when a caller stops waiting for a lease, and is closed by close_now().
// Before any lease is reassigned, reusable_connection() must confirm that the
// drained connection is outside a transaction and safe for unrelated callers.
// idle_connection_alive() looks at a connection that sat in the pool, without
// blocking and before anything is sent on it: false when the server ended the
// session meanwhile, so the pool reconnects instead.
//
// Stream hooks are protocol steps only: the pool owns a stream's cancellation,
// deadline and the release of its slot. A stream's `result` handle is the
// driver's, kept in the slot (db_slot::stream_result_); a hook that frees it
// sets it to null, and after a hook throws the pool discards what is left of
// it (discard_stream()) and closes the slot.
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
    [[nodiscard]] static bool idle_connection_alive(connection_type& connection) noexcept;
    static task<db_rows> query(pool_type& pool, std::size_t slot, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline);
    static task<db_exec_result> execute(pool_type& pool, std::size_t slot, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline);
    static task<db_stream_start> start_stream(pool_type& pool, std::size_t slot, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline);
    static task<db_stream_step> read_stream_row(pool_type& pool, std::size_t slot, void*& result, std::vector<db_field>& fields, std::vector<std::string>& column_names, const operation_deadline& deadline);
    // Ends a stream before its rows ran out; on return the connection is idle.
    static task<void> close_stream(pool_type& pool, std::size_t slot, void*& result, const operation_deadline& deadline);
    static void discard_stream(void* result) noexcept;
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
    // nullopt if libpq cannot attest to the session's transaction state.
    [[nodiscard]] static std::optional<bool> transaction_open(connection_type& connection) noexcept;
    [[nodiscard]] static bool idle_connection_alive(connection_type& connection) noexcept;
    static task<db_rows> query(pool_type& pool, std::size_t slot, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline);
    static task<db_exec_result> execute(pool_type& pool, std::size_t slot, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline);
    static task<db_exec_result> commit(pool_type& pool, std::size_t slot, const operation_deadline& deadline);
    static task<db_stream_start> start_stream(pool_type& pool, std::size_t slot, std::string_view sql, std::span<const db_value> params, const operation_deadline& deadline);
    static task<db_stream_step> read_stream_row(pool_type& pool, std::size_t slot, void*& result, std::vector<db_field>& fields, std::vector<std::string>& column_names, const operation_deadline& deadline);
    // Ends a stream before its rows ran out; on return the connection is closed.
    static void close_stream(pool_type& pool, std::size_t slot, void*& result) noexcept;
    static void discard_stream(void* result) noexcept;
};

// One pooled connection. The driver owns the native socket; db_slot_socket
// waits on a Ruvia-owned duplicate of it. Pending Asio handlers, deadline
// continuations and pipeline records address the slot, so it never moves.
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

    // The only execution path for raw SQL, compiled queries and transactions.
    // Outside a transaction, a driver that pipelines statements shares
    // connections between query() and execute() callers. `io_metrics` is the
    // request's counter block, or null outside a request.
    //
    // A transaction (begin_transaction() to commit/rollback) and a stream
    // (stream() until its rows run out or it is closed) each hold one lease
    // under config().transaction_timeout_: every operation on it runs under
    // the earlier of its own deadline and the lease deadline, and a lease
    // whose deadline passes between operations has its connection closed by
    // the lease timer; its next operation fails with timeout and gives the
    // slot back.
    task<db_rows> query(std::string sql, std::vector<db_value> params, operation_options options, request_io_metrics* io_metrics = nullptr);
    task<db_exec_result> execute(std::string sql, std::vector<db_value> params, operation_options options, request_io_metrics* io_metrics = nullptr);
    task<db_stream_result> stream(std::string sql, std::vector<db_value> params, operation_options options);
    task<std::optional<db_row>> read_stream_row(std::size_t slot, std::vector<db_field>& fields, std::vector<std::string>& column_names, const operation_options& options);
    task<void> close_stream(std::size_t slot, const operation_options& options);
    void abort_stream(std::size_t slot) noexcept;
    task<db_rows> query_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options);
    task<db_exec_result> execute_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options);
    task<db_transaction> begin_transaction(operation_options operation_options_value, db_transaction_options transaction_options);
    task<void> commit_transaction(std::size_t slot, const operation_options& options);
    task<void> rollback_transaction(std::size_t slot, const operation_options& options);
    void abort_transaction(std::size_t slot) noexcept;

    // Services for driver hooks.
    [[nodiscard]] const db_config_storage& config() const noexcept {
        return config_;
    }
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    [[nodiscard]] slot_type& slot(std::size_t index) noexcept {
        return *slots_[index];
    }
    // Lease services for driver hooks. A driver never waits for a lease: the
    // pool's own waits (lease_acquire) are the only callers the lease scheduler
    // queues, so arrival order covers every one of them.
    [[nodiscard]] bool closing() const noexcept {
        return leases_.closing();
    }
    void throw_if_aborted(std::size_t index) const {
        leases_.throw_if_aborted(index);
    }
    // Starts an operation on a leased slot: clears a cancellation its previous
    // operation left, while closing stays permanent.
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
    // Gives a lease back, unless the driver state keeps it for a caller of its
    // own. Every lease this pool hands out ends here, and so does the lease
    // deadline of a transaction or stream.
    void release_slot(std::size_t index) noexcept;
    // Runs once per new lease, before its first statement: closes the leased
    // slot's pooled connection when the server ended the session while it sat
    // idle, so the next connect_slot() replaces it and nothing is sent on a
    // dead connection.
    void retire_dead_idle_connection(std::size_t index) noexcept;
    // Connects a leased slot unless it is connected; a failure closes it. A
    // pool that does not reconnect (db_config_storage::reconnect_) fails here
    // for a slot whose connection ended.
    task<void> connect_slot(std::size_t index, const operation_deadline& timeout);
    // Closes the slot's connection now, or -- while a wait still borrows it --
    // wakes that wait so the driving coroutine finishes the close.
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
    // The callable owns its native connection and inputs while off-worker;
    // cancellation can retire the slot but cannot end this joined wait early.
    template <typename fn_type>
    [[nodiscard]] task<std::invoke_result_t<fn_type&>> run_connect_step(std::size_t index, operation_deadline deadline, fn_type fn) {
        require_connecting(index, deadline);
        db_slot_active_wait_guard active(slot(index));
        auto result = co_await run_blocking(worker_, [fn = std::move(fn), deadline, stop = slot(index).startup_stop_->token()]() mutable {
            using result_type = std::invoke_result_t<fn_type&>;
            if (stop.stop_requested() || deadline.expired()) {
                return std::optional<result_type>{};
            }
            return std::optional<result_type>(std::in_place, fn());
        });
        require_connecting(index, deadline);
        auto value = std::move(result).take_value();
        if (!value) {
            std::terminate();
        }
        co_return std::move(*value);
    }
    // One wait on a leased slot: readiness of the driver's current socket, or
    // a timed pause without a socket (MariaDB connect), under an optional
    // per-wait timeout. Not a coroutine: await_ready() registers the socket and
    // arms the slot deadline, await_suspend() hands the coroutine to the
    // readiness wait or the deadline, and await_resume() classifies the
    // outcome -- so a wait allocates nothing. Cancellation, closing, operation
    // timeout, and wait failures are thrown as db_error; slot-deadline expiry
    // and socket errors are returned for the driver to interpret, and a pause
    // always returns expired. Once the slot is connected, the socket's
    // registration persists across waits.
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
        // The slot is marked borrowed between arming and resumption.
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
    template <typename result_type>
    using statement_hook_type = task<result_type> (*)(db_pool&, std::size_t, std::string_view, std::span<const db_value>, const operation_deadline&);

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
        static void on_leave(void* context) noexcept {
            static_cast<exclusive_wait*>(context)->leave();
        }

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

    // The pool's only wait for a lease: stamped before the lease scheduler
    // queues it, linked only when suspended, and unlinked immediately when its
    // acquire resolves.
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
            acquire_.set_on_leave(&exclusive_wait::on_leave, &waiting_);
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

    template <typename result_type>
    task<result_type> run_on_transaction_slot(db_transaction_statement& transaction, std::string sql, std::vector<db_value> params, const operation_options& options, statement_hook_type<result_type> statement);
    template <bool commit>
    task<void> finish_transaction(std::size_t index, const operation_options& options);
    task<void> retire_failed_transaction_slot(std::size_t index, const operation_deadline& timeout, const std::exception_ptr& failure);
    task<void> open_slot(std::size_t index, const operation_deadline& timeout);
    // Starts the lease deadline of a transaction or stream on its fresh lease,
    // with its first operation running.
    void start_lease(std::size_t index);
    // Starts one operation on a transaction or stream lease: reports an
    // aborted slot, then a lease whose deadline has passed.
    void enter_lease_operation(std::size_t index);
    void enter_transaction_operation(std::size_t index);
    // Leaves the lease held and idle after an operation succeeded; throws
    // timeout when the lease deadline passed meanwhile, so the operation fails
    // and its caller retires the lease.
    void leave_lease_operation(std::size_t index);
    // The earlier of an operation's own deadline and its lease deadline.
    [[nodiscard]] operation_deadline lease_operation_timeout(std::size_t index, const operation_deadline& timeout) const noexcept;
    // Lease timer expiry: closes an idle lease's connection, so the server
    // ends its transaction and releases its locks while the holder keeps the
    // lease.
    void expire_idle_lease(std::size_t index) noexcept;
    [[nodiscard]] db_error lease_timed_out() const;
    enum class stream_retirement : bool { close_connection,
        drained_server_error };
    void fail_stream(std::size_t index, typename leases_type::cancellation_guard& cancellation, stream_retirement retirement = stream_retirement::close_connection) noexcept;
    // Every lease names a slot of this pool; any other index breaks the lease
    // lifecycle, which nothing can unwind from.
    void require_slot_index(std::size_t index) const noexcept;

    asio::io_context& io_context_;
    db_config_storage config_;
    const worker_ref& worker_;
    // Declared before the lease pool: pending deadline timers address slots.
    // Each slot is allocated once and stays put while the pool lives.
    std::vector<std::unique_ptr<slot_type>> slots_;
    leases_type leases_;
    std::uint64_t arrivals_{0};
    intrusive_waiter_fifo<exclusive_wait> exclusive_waits_;
    // Declared after the lease pool, whose leases it borrows.
    [[no_unique_address]] typename driver_type::state_type state_;
};

#ifdef RUVIA_ENABLE_MARIADB
extern template class db_pipeline_state<mariadb_pipeline_io>;
extern template class db_pool<mariadb_driver>;
#endif
#ifdef RUVIA_ENABLE_POSTGRESQL
extern template class db_pipeline_state<postgresql_pipeline_io>;
extern template class db_pool<postgresql_driver>;
#endif

// Every pool operation dispatches on the configured backend; reaching the end
// means the build has no driver for it.
[[noreturn]] inline void throw_unavailable_db_backend() {
    throw std::logic_error("database backend is not available");
}

// db_pool_ref_type is a closed backend set. Keep its single checked dispatch here so
// handle, stream, transaction, and registry operations cannot drift into
// subtly different null or unavailable-backend behavior.
template <typename visitor_type>
decltype(auto) visit_db_pool([[maybe_unused]] const db_pool_ref_type& pool, [[maybe_unused]] visitor_type&& visitor) {
#ifdef RUVIA_ENABLE_MARIADB
    if (const auto* client = std::get_if<db_pool<mariadb_driver>*>(&pool); client != nullptr && *client != nullptr) {
        return std::forward<visitor_type>(visitor)(**client);
    }
#endif
#ifdef RUVIA_ENABLE_POSTGRESQL
    if (const auto* client = std::get_if<db_pool<postgresql_driver>*>(&pool); client != nullptr && *client != nullptr) {
        return std::forward<visitor_type>(visitor)(**client);
    }
#endif
    throw_unavailable_db_backend();
}

// Destruction and immediate close paths cannot report an empty backend. They
// deliberately ignore it while preserving the same closed-set dispatch.
template <typename visitor_type>
void visit_db_pool_if_present([[maybe_unused]] const db_pool_ref_type& pool, [[maybe_unused]] visitor_type&& visitor) noexcept {
#ifdef RUVIA_ENABLE_MARIADB
    if (const auto* client = std::get_if<db_pool<mariadb_driver>*>(&pool); client != nullptr && *client != nullptr) {
        std::forward<visitor_type>(visitor)(**client);
        return;
    }
#endif
#ifdef RUVIA_ENABLE_POSTGRESQL
    if (const auto* client = std::get_if<db_pool<postgresql_driver>*>(&pool); client != nullptr && *client != nullptr) {
        std::forward<visitor_type>(visitor)(**client);
    }
#endif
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
