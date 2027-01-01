#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>

#include <asio/ip/tcp.hpp>

#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

// Worker-local connection timeouts: per-phase inactivity and completion
// deadlines, the write stall clock, graceful drain requests, and eviction of
// the longest reusable connection at the connection cap.
namespace ruvia::detail {

class connection_control_record;
class connection_lifecycle;

// Monotonic milliseconds shared by worker-local deadlines (connection scanner,
// WebSocket liveness, tunnel drain). Values are comparable only with each
// other, never with wall-clock time.
[[nodiscard]] inline std::int64_t steady_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// A stamp that starts a deadline rounds up, so millisecond truncation never
// fires it early against the floored steady_now_ms().
[[nodiscard]] inline std::int64_t steady_stamp_ms() noexcept {
    return std::chrono::ceil<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// `now` plus a non-negative `delay`, saturating so an unbounded configured
// timeout never wraps into the past.
[[nodiscard]] inline std::int64_t steady_deadline_ms(std::int64_t now, std::chrono::milliseconds delay) noexcept {
    const auto maximum = (std::numeric_limits<std::int64_t>::max)();
    return now > maximum - delay.count() ? maximum : now + delay.count();
}

[[nodiscard]] inline std::int64_t steady_deadline_ms(std::int64_t now, std::chrono::steady_clock::duration delay) noexcept {
    return steady_deadline_ms(now, ceil_milliseconds(delay));
}

// Worker-owned connection activity tracking options, copied from the server
// configuration after validate_server_limits has checked every duration.
struct connection_scanner_options final {
    timeout_duration scan_interval_{std::chrono::seconds(1)};
    // Inactivity timeouts measured from the connection's last successful I/O
    // (idle_timeout_ also bounds phase::awaiting_stream, measured from entering
    // it). Absence disables the corresponding phase timeout.
    std::optional<timeout_duration> idle_timeout_{};
    std::optional<timeout_duration> initial_read_timeout_{};
    std::optional<timeout_duration> payload_read_timeout_{};
    std::optional<timeout_duration> write_timeout_{};
    // Absolute phase deadlines, independent of successful I/O progress.
    std::optional<timeout_duration> initial_read_completion_timeout_{};
    std::optional<timeout_duration> payload_read_completion_timeout_{};
    // Absolute deadline of one write operation, from its start; write
    // progress does not renew it.
    std::optional<timeout_duration> write_completion_timeout_{};
};

// Product limit: a connection that a timeout asked to end through its drain
// callback (an HTTP/2 GOAWAY drain, bounded by its own round-trip limit) has
// this long to do so before the scanner closes its socket, whatever its
// activity in the meantime.
inline constexpr std::chrono::milliseconds connection_close_grace{std::chrono::seconds(2)};

// What the scanner acts on when it ends a connection. close() ends it at once
// (timeout past its grace, eviction, worker stop); cancel() aborts its pending
// read so the owner can end it gracefully. A TCP session binds its socket; a
// QUIC connection, which shares its worker's UDP socket, binds itself.
class connection_transport final {
public:
    using action_type = void (*)(void*) noexcept;

    constexpr connection_transport() noexcept = default;
    constexpr connection_transport(void* target, action_type close_action, action_type cancel_action) noexcept :
        target_(target),
        close_(close_action),
        cancel_(cancel_action) {}

    [[nodiscard]] static connection_transport tcp(asio::ip::tcp::socket& socket) noexcept;
    [[nodiscard]] bool valid() const noexcept {
        return target_ != nullptr;
    }

    void close() const noexcept {
        close_(target_);
    }
    void cancel() const noexcept {
        cancel_(target_);
    }

private:
    void* target_{nullptr};
    action_type close_{nullptr};
    action_type cancel_{nullptr};
};

// Worker-affine connection timeout owner. Its implementation is allocated once
// per scanner; entries and checks remain caller-owned intrusive nodes, with no
// per-connection allocation by the scanner.
class connection_scanner final {
private:
    struct impl_type;

public:
    // Product-owned callbacks. A tick runs on the worker during each scan; a
    // drain callback runs on the worker when a connection timeout asks the
    // connection to end gracefully (HTTP/2 or HTTP/3 GOAWAY).
    using periodic_check_type = void (*)(void*, std::int64_t) noexcept;
    using drain_check_type = void (*)(void*) noexcept;

    enum class phase : std::uint8_t {
        idle,
        // A multiplexed session (HTTP/2) with no open stream: idle_timeout runs
        // from entering the phase, so frames that open no stream (PING,
        // SETTINGS, WINDOW_UPDATE) and this side's writes do not renew it.
        awaiting_stream,
        reading_initial,
        reading_payload,
        long_lived,
        writing,
    };

    class entry;

    // Per-connection node; callback registration is allocation-free.
    // The entry detaches any remaining nodes when it is destroyed.
    class periodic_check_registration final {
    public:
        periodic_check_registration() noexcept = default;
        ~periodic_check_registration() noexcept;
        periodic_check_registration(const periodic_check_registration&) = delete;
        periodic_check_registration& operator=(const periodic_check_registration&) = delete;
        periodic_check_registration(periodic_check_registration&&) = delete;
        periodic_check_registration& operator=(periodic_check_registration&&) = delete;
        void reset() noexcept;

    private:
        friend class connection_scanner;
        friend class entry;
        entry* entry_{nullptr};
        periodic_check_registration* prev_{nullptr};
        periodic_check_registration* next_{nullptr};
        void* target_{nullptr};
        periodic_check_type tick_{nullptr};
        drain_check_type drain_{nullptr};
    };

    // Connection-owned node. touch()/set_phase() sample monotonic activity time;
    // the scanner samples its comparison clock once per tick. Delayed scans
    // never backdate activity or shorten configured timeouts.
    //
    // Writes have their own stall clock, independent of the phase that times
    // reads (downstream write_timeout bounds every write, as in Pingora): it
    // runs while the entry is in the `writing` phase or a write_scope is open,
    // and only write progress renews it. Progress is a transfer of at least
    // one byte to the peer: the bound lifecycle's native socket stream
    // reports each one, beneath any TLS record buffering, so queued or
    // failed output never counts. Beside it, each write operation has
    // an absolute completion clock from its start that progress never renews,
    // so a peer draining a byte per write_timeout still cannot hold a write.
    // Destruction detaches the entry and its checks, including during a periodic
    // callback. Destroying the scanner detaches its entries and checks.
    class entry final {
    public:
        entry() noexcept = default;
        ~entry() noexcept;
        entry(const entry&) = delete;
        entry& operator=(const entry&) = delete;
        entry(entry&&) = delete;
        entry& operator=(entry&&) = delete;
        // Binds the connection's lifecycle, which must outlive the entry, and
        // makes the entry the one its native socket stream reports write
        // progress to, replacing any entry bound before. Rebinding or
        // destruction withdraws the entry; output completing after that
        // renews no clock.
        void bind_lifecycle(connection_lifecycle* lifecycle) noexcept;
        void bind_control_record(connection_control_record* record) noexcept;
        [[nodiscard]] connection_lifecycle* lifecycle() const noexcept;
        void touch() noexcept;
        // Records transport progress of a write that bypasses the native
        // stream (a raw-socket ciphertext writer, a QUIC datagram): activity
        // that also renews the write stall clock.
        void note_write_progress() noexcept;
        // Records progress of a write that continues as a new write
        // operation (the next slice of a file body): renews the stall clock
        // and restarts write_completion_timeout's.
        void begin_next_write() noexcept;
        // The same absolute limit the scanner enforces, for offloaded work
        // which closing the transport alone cannot wake.
        [[nodiscard]] operation_deadline write_deadline() const noexcept;
        void expire_write() noexcept;
        // Not for long_lived: an upgrade enters that phase via enter_long_lived().
        // Ends a request-head read started by read_request_head().
        void set_phase(phase next_phase) noexcept;
        // Reads the head of the connection's next request, timed by
        // `timeout_phase`. No request is admitted until a later set_phase();
        // touch() keeps the read open. A timeout cancels the read and sets
        // close_requested().
        void read_request_head(phase timeout_phase) noexcept;
        // The scanner asked the connection to end gracefully: it cancelled a
        // request-head read, or invoked a drain callback for a timeout -- or
        // it already closed the socket to evict the connection. The owner
        // closes without waiting for further input. Activity no longer
        // extends the connection: the scanner closes its socket once the
        // request's grace passes -- one scan interval for a cancelled read
        // (covering a cancel the transport lost), connection_close_grace for
        // a drain callback.
        [[nodiscard]] bool close_requested() const noexcept {
            return close_requested_;
        }

        // Hands the entry back, when it ends, to the phase it had when it
        // began: same phase, same phase start and request-head state, with
        // the time of the end as activity. A write nested in another phase
        // (held output flushed in the middle of a handler) thus leaves that
        // phase's deadlines, and drain's view of the request, as they were.
        class phase_scope final {
        public:
            explicit phase_scope(entry& entry_value) noexcept :
                entry_(entry_value),
                phase_started_ms_(entry_value.phase_started_ms_),
                phase_(entry_value.phase_),
                reading_request_head_(entry_value.reading_request_head_) {}
            phase_scope(entry& entry_value, phase next_phase) noexcept :
                phase_scope(entry_value) {
                entry_.set_phase(next_phase);
            }
            ~phase_scope();
            phase_scope(const phase_scope&) = delete;
            phase_scope& operator=(const phase_scope&) = delete;

        private:
            entry& entry_;
            std::int64_t phase_started_ms_;
            phase phase_;
            bool reading_request_head_;
        };

        // Arms the write stall and completion clocks for one write without
        // changing the phase, for a writer that runs beside the connection's
        // reader. Both clocks start when the outermost scope opens.
        class write_scope final {
        public:
            explicit write_scope(entry& entry_value) noexcept;
            ~write_scope();
            write_scope(const write_scope&) = delete;
            write_scope& operator=(const write_scope&) = delete;

        private:
            entry& entry_;
        };

        // Moves an established upgrade into the untimed long_lived phase.
        void enter_long_lived() noexcept;
        [[nodiscard]] std::int64_t last_active_ms() const noexcept;
        // `drain` is optional: a connection whose read or idle phase times
        // out is asked once through it to end gracefully, instead of being
        // closed.
        void register_periodic_check(periodic_check_registration& registration, void* target, periodic_check_type tick, drain_check_type drain = nullptr) noexcept;

    private:
        friend class connection_scanner;
        friend class connection_control_record;
        friend class connection_lifecycle;
        friend class periodic_check_registration;
        friend struct impl_type;
        // The bound lifecycle's native stream sent bytes. Renews the write
        // stall clock while a write is pending; other output (a TLS
        // handshake flight, a response the socket took at once outside a
        // write) is not write progress.
        void note_transport_write() noexcept;
        void close_transport() noexcept;
        void release_write_progress() noexcept;
        [[nodiscard]] bool linked() const noexcept;
        // A write is under way: the write stall clock runs, and a timeout
        // cannot end the connection gracefully.
        [[nodiscard]] bool write_pending() const noexcept {
            return phase_ == phase::writing || write_scopes_ != 0;
        }
        [[nodiscard]] std::optional<std::int64_t> write_deadline_ms() const noexcept;
        [[nodiscard]] bool has_drain_check() const noexcept;
        void notify_drain() noexcept;
        void remove_periodic_check(periodic_check_registration& registration) noexcept;
        void detach_periodic_checks() noexcept;
        // Between requests with nothing in flight: an HTTP/1 keep-alive
        // connection awaiting its next request head, or a multiplexed session
        // without a stream. Such a connection may give up its slot.
        [[nodiscard]] bool reusable() const noexcept {
            return transport_.valid() && !close_requested_ && ((reading_request_head_ && phase_ == phase::idle) || phase_ == phase::awaiting_stream);
        }
        // Links the entry at the newest end of the scanner's reusable list
        // when it became reusable, unlinks it when it stopped being so.
        void sync_reusable() noexcept;
        void unlink_reusable() noexcept;
        connection_transport transport_{};
        connection_control_record* record_{nullptr};
        connection_scanner* scanner_{nullptr};
        entry* prev_{nullptr};
        entry* next_{nullptr};
        std::int64_t last_active_ms_{0};
        std::int64_t phase_started_ms_{0};
        // Last write progress, or the start of the write; the write stall
        // clock's reference while write_pending().
        std::int64_t write_progress_ms_{0};
        // Start of the pending write operation; write_completion_timeout's
        // reference while write_pending().
        std::int64_t write_started_ms_{0};
        // Valid while close_requested_: when the scanner closes the socket.
        std::int64_t close_deadline_ms_{0};
        phase phase_{phase::idle};
        bool reading_request_head_{false};
        bool close_requested_{false};
        std::uint32_t write_scopes_{0};
        periodic_check_registration* periodic_checks_{nullptr};
        periodic_check_registration* periodic_scan_next_{nullptr};
        // Links in the scanner's reusable list, oldest first; null outside it.
        entry* reusable_prev_{nullptr};
        entry* reusable_next_{nullptr};
    };

    // Binds a connection's transport to an entry for the guard lifetime; its
    // destructor safely detaches even if the scanner was destroyed first. An
    // entry has one registration owner: binding an already-bound entry throws
    // std::logic_error without changing its existing binding or checks.
    class guard final {
    public:
        guard(connection_scanner& scanner, entry& entry_value, connection_transport transport_value);
        ~guard();
        guard(const guard&) = delete;
        guard& operator=(const guard&) = delete;

    private:
        entry& entry_;
    };
    connection_scanner(worker_ref worker_value, connection_scanner_options options);
    // Detaches every entry and check. A periodic check may destroy its scanner
    // (or stop and restart it): the running scan visits no further node and
    // releases the remaining scanner state when it returns.
    // Destruction on another thread waits for an in-progress scan to finish.
    ~connection_scanner() noexcept;
    connection_scanner(const connection_scanner&) = delete;
    connection_scanner& operator=(const connection_scanner&) = delete;

    void start();
    void stop() noexcept;
    // Closes every connection at once (a worker stop): there is no drain.
    void close_all() noexcept;
    // Admission at the connection cap, as nginx reuses idle keep-alive
    // connections when worker_connections run out: closes the connection
    // that has been reusable longest (see entry::reusable(); one with a write
    // still under way is skipped) and returns whether one was found. Its
    // socket closes now; its slot is released once its session unwinds.
    [[nodiscard]] bool evict_oldest_reusable() noexcept;

private:
    friend class entry;
    friend class guard;
    friend struct impl_type;
    static void detach_entry(entry& entry) noexcept;
    std::unique_ptr<impl_type> impl_;
};

struct connection_scanner::impl_type final {
    explicit impl_type(connection_scanner* owner_value, worker_ref worker_value, connection_scanner_options options);

    // Detaches every entry and registration and disarms the timer. Returns true
    // when called from inside this scanner's own scan callback: that scan still
    // runs on this stack and takes ownership of the impl, freeing it on return.
    // On another thread it first waits for a running round to end; no round
    // starts after it returns.
    [[nodiscard]] bool retire() noexcept;

    void start();
    void stop() noexcept;
    void register_entry(entry& entry, connection_transport transport_value);
    void unregister_entry(entry& entry) noexcept;
    void close_all() noexcept;
    // Arms the next scan. Scanning parks (no timer armed) once no entry is
    // tracked and the quiet period's trim has run; the next registration
    // re-arms it, so an idle worker holds no scanner timer work.
    void schedule();
    // One timer expiry on the worker: scans, collects the thread heap after a
    // quiet period and re-arms. Returns true when a callback retired the
    // scanner; the caller then frees the impl.
    [[nodiscard]] bool scan_round();
    // Visits every entry; returns whether none was in a request exchange or
    // active since `interval_start`.
    [[nodiscard]] bool scan(std::int64_t interval_start) noexcept;
    [[nodiscard]] bool is_timed_out(const entry& entry, std::int64_t now) const noexcept;
    // A write is pending and has made no progress for write_timeout, or has
    // outlasted write_completion_timeout since it started.
    [[nodiscard]] bool write_overdue(const entry& entry, std::int64_t now) const noexcept;
    [[nodiscard]] static bool active_since(const entry& entry, std::int64_t interval_start) noexcept;
    // Ends a timed-out connection: the first time gracefully when its owner
    // can (a pending request-head read, or a drain callback outside writing),
    // otherwise -- including once a graceful request's grace has passed -- by
    // closing its socket.
    void expire(entry& entry) noexcept;
    // Cancels the entry's pending read and closes its socket at `deadline_ms`
    // unless the owner ended the connection first.
    static void request_close(entry& entry, std::int64_t deadline_ms) noexcept;
    static void record_close_request(entry& entry, std::int64_t deadline_ms) noexcept;
    struct timer_state_type final {
        explicit timer_state_type(impl_type* owner_value) noexcept :
            owner_(owner_value) {}
        // Guards owner_ and scanning_ only; a round runs callbacks unlocked.
        std::mutex mutex_;
        // Signalled when scanning_ clears, for a retire() on another thread.
        std::condition_variable scan_ended_;
        // Detached by retire(); an expiry finding none starts no round.
        impl_type* owner_;
        // Owned here only between ~connection_scanner() during an active round
        // and that round's unlocked teardown.
        std::unique_ptr<impl_type> retired_impl_{};
        // A round is running on the worker.
        bool scanning_{false};
    };

    connection_scanner* owner_;
    worker_ref worker_;
    worker_timer_registration timer_;
    std::shared_ptr<timer_state_type> timer_state_;
    connection_scanner_options options_;
    std::int64_t cached_now_ms_{0};
    // Latest activity of an entry that has since been unregistered.
    std::int64_t retired_activity_ms_{(std::numeric_limits<std::int64_t>::min)()};
    entry sentinel_{};
    // Entries for which entry::reusable() holds, oldest first.
    entry reusable_sentinel_{};
    entry* scan_current_{nullptr};
    entry* scan_next_{nullptr};
    std::atomic_bool running_{false};
    // Worker-local: a callback retired the scanner during the running round,
    // which frees the impl once it ends.
    bool release_after_scan_{false};
    // Worker-local: the current quiet period has been trimmed.
    bool quiet_trimmed_{false};
};

}  // namespace ruvia::detail
