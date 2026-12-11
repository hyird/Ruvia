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
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "db_config_storage.h"
#include "db_slot_socket.h"
#include "ruvia/db_executor.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

// Pipelining of buffered statements outside transactions, shared by the
// drivers whose protocol lets one connection carry several statements at
// once. A statement joins a pipeline group: one leased connection that
// several statements share, each sending its own flight so that a failed
// statement affects no other. Results are read in send order by one member at
// a time, the reader, which hands each finished statement's outcome to its
// member and passes the role on when its own statement completes. Members wait
// in their own coroutine frames; the group's bookkeeping is owned by the
// connection's slot and the pool, because a member that is cancelled leaves
// before its results arrive.
//
// A driver supplies an io_type with its protocol: what a flight and a group
// keep (flight_type, group_state), the statement its caller prepared
// (statement_type), and the hooks that open a group, queue a flight, read
// results without waiting, wait for and exchange I/O, and judge whether a
// connection can be reused once its group dissolves. Everything else --
// admission in arrival order, room, the reader role, deadlines, cancellation
// and connection failure -- is this one implementation.
//
// A statement that changes session state (SET, USE, BEGIN, LOCK, ...) changes
// it for every statement sharing the connection after it; such statements
// belong in a transaction. A group dissolving with its connection left inside
// a transaction block closes that connection.
template <typename driver_type>
class db_pool;
template <typename io_type>
class db_pipeline_state;
template <typename io_type>
struct db_pipeline_record;

// Statements one connection keeps in flight at once. Locally, 16 reached about
// six times the throughput of one statement per round trip on PostgreSQL, 8
// somewhat less and 32 no more; a deeper pipeline only adds queueing latency.
inline constexpr std::size_t db_pipeline_depth = 16;

enum class db_pipeline_phase : std::uint8_t {
    // Holds nothing.
    admitting,
    // Waits in the pool's arrival order for room in a group or a connection.
    parked,
    // Holds a lease and founds a group on it.
    leased,
    // A member holding room for a flight it has not sent yet.
    reserved,
    // A member whose flight is in the group.
    pending,
    // A member whose statement has an outcome, or was abandoned.
    settled,
};

// What woke a waiting member.
enum class db_pipeline_event : std::uint8_t {
    none,
    // Admission: a connection was leased for it, or room in a group reserved.
    leased,
    joined,
    // It reads the group's results now.
    reader,
    // Its statement finished; failure_ tells how.
    completed,
    // Its statement must be sent once more (a stale cached statement).
    retry,
    // Its group's connection failed with failure_.
    failed,
    timed_out,
    cancelled,
    closing,
};

// How the head flight of a group ended, as the driver read it.
struct db_pipeline_outcome final {
    std::exception_ptr failure_{};
    std::uint64_t affected_rows_{0};
    std::optional<std::uint64_t> insert_id_{};
    // The statement runs once more instead of completing.
    bool retry_{false};
};

enum class db_statement_commit : std::uint8_t {
    none,
    possible,
    confirmed,
};

// Non-owning view of a guaranteed NUL-terminated SQL string (a caller-owned
// std::string or a string literal), rejecting arbitrary std::string_view slices
// and temporary std::string objects at compile time for C APIs like libpq.
class db_c_str_view final {
public:
    constexpr db_c_str_view() noexcept = default;
    db_c_str_view(const std::string& text RUVIA_LIFETIMEBOUND) noexcept :
        data_(text.c_str()),
        size_(text.size()) {}
    db_c_str_view(std::string&&) = delete;

    constexpr db_c_str_view(const char* c_str) noexcept :
        data_(c_str != nullptr ? c_str : ""),
        size_(c_str != nullptr ? std::char_traits<char>::length(c_str) : 0) {}

    [[nodiscard]] constexpr const char* c_str() const noexcept {
        return data_;
    }
    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return {data_, size_};
    }
    [[nodiscard]] constexpr bool empty() const noexcept {
        return size_ == 0;
    }
    constexpr operator std::string_view() const noexcept {
        return view();
    }

private:
    const char* data_{""};
    std::size_t size_{0};
};

// One pipelined statement. It lives in its caller's coroutine frame; the
// group refers to it only while it is a member, through records that forget
// it when it leaves. Construction binds its stop token and makes it findable
// for cancellation; destruction gives back whatever it still holds -- a parked
// position, a lease, room or a flight in a group -- so every exit path of the
// statement shares one cleanup.
template <typename io_type>
class db_pipeline_member final {
public:
    using state_type = db_pipeline_state<io_type>;

    db_pipeline_member(state_type& state, db_rows* rows, const stop_token& stop_token_value, db_statement_commit* commit);
    ~db_pipeline_member();

    db_pipeline_member(const db_pipeline_member&) = delete;
    db_pipeline_member& operator=(const db_pipeline_member&) = delete;

    // Suspends until an event arrives, unless one already has.
    struct wait final {
        db_pipeline_member& member_;

        [[nodiscard]] bool await_ready() const noexcept {
            return member_.event_ != db_pipeline_event::none;
        }
        void operator&() const = delete;
        void await_suspend(std::coroutine_handle<> continuation) noexcept {
            member_.continuation_ = continuation;
        }
        [[nodiscard]] db_pipeline_event await_resume() noexcept {
            return member_.take_event();
        }
    };

    [[nodiscard]] db_pipeline_event take_event() noexcept {
        return std::exchange(event_, db_pipeline_event::none);
    }
    // Its stop token was triggered, even if the cancellation has not been
    // dispatched yet.
    [[nodiscard]] bool stopped() const noexcept {
        return cancel_requested_ || stop_token_.stop_requested();
    }

    state_type& state_;
    // The caller's result for query(); null for execute().
    db_rows* rows_;
    // The caller's options outlive the statement's frame.
    const stop_token& stop_token_;
    // Optional progress borrowed from the awaiting cache operation while this member is live.
    db_statement_commit* commit_;
    std::uint64_t affected_rows_{0};
    std::optional<std::uint64_t> insert_id_{};
    std::exception_ptr failure_{};
    // The acquire deadline while parked, then the statement deadline from its first send.
    std::optional<std::chrono::steady_clock::time_point> deadline_{};
    std::coroutine_handle<> continuation_{};
    // The record of its flight while pending.
    db_pipeline_record<io_type>* record_{nullptr};
    // Its place in the pool's arrival order, shared with the callers waiting
    // for a lease.
    std::uint64_t arrival_{0};
    std::size_t slot_{0};
    db_pipeline_phase phase_{db_pipeline_phase::admitting};
    db_pipeline_event event_{db_pipeline_event::none};
    // Set when its cancellation is dispatched, which also unlinks it from the
    // statements a cancellation searches.
    bool cancel_requested_{false};
    bool connecting_{false};
    bool may_retry_{true};
    // The pool's FIFO of parked statements.
    db_pipeline_member* previous_parked_{nullptr};
    db_pipeline_member* next_parked_{nullptr};
    // The pool's cancellable statements, newest first.
    db_pipeline_member* previous_{nullptr};
    db_pipeline_member* next_{nullptr};
    worker_timer_registration admission_timer_;
    std::uint64_t cancellation_id_{0};
    worker_cancellation_registration<worker_cancellation_target<state_type>> cancellation_;
};

// One flight in a group, in send order.
template <typename io_type>
struct db_pipeline_record final {
    // Null once the member abandoned the statement; its results are discarded.
    db_pipeline_member<io_type>* member_{nullptr};
    typename io_type::flight_type flight_{};
    bool returns_rows_{false};
};

// The pipeline group of one connection; it exists while it has members. The
// records form a ring of the flights in send order; the head is the one whose
// results are read next.
template <typename io_type>
struct db_pipeline_group final {
    [[nodiscard]] db_pipeline_record<io_type>& record(std::size_t offset) noexcept {
        return records_[(head_ + offset) % db_pipeline_depth];
    }
    [[nodiscard]] const db_pipeline_record<io_type>& record(std::size_t offset) const noexcept {
        return records_[(head_ + offset) % db_pipeline_depth];
    }
    // Its oldest flight was abandoned: a statement sent now would wait behind
    // one whose caller already gave up on it, so the group takes nobody new
    // until that flight's results have been read.
    [[nodiscard]] bool stalled() const noexcept {
        return pending_ != 0 && records_[head_].member_ == nullptr;
    }

    std::array<db_pipeline_record<io_type>, db_pipeline_depth> records_{};
    // The driver's protocol state of the connection's flights.
    typename io_type::group_state io_{};
    // Why the connection failed, once closing_.
    std::exception_ptr failure_{};
    // When the reader's current socket wait ends at the latest.
    std::optional<std::chrono::steady_clock::time_point> wait_deadline_{};
    // Start of the connection's current stretch without progress -- no socket
    // readiness and no flight completed -- while flights are outstanding. The
    // I/O timeout counts from it whichever member holds the reader role.
    std::optional<std::chrono::steady_clock::time_point> stretch_start_{};
    db_pipeline_member<io_type>* reader_{nullptr};
    std::size_t head_{0};
    std::size_t pending_{0};
    // Room promised to members that have not sent their flight yet.
    std::size_t reserved_{0};
    std::size_t members_{0};
    // The connection failed; the group takes no members and dissolves.
    bool closing_{false};
};

// Per pool: admission into groups, in arrival order with the callers waiting
// for a lease. A statement founds a group on a free connection, else joins
// the group with the most room, else parks in a FIFO served by freed room and
// by released connections. A statement never joins a group ahead of an older
// caller still waiting for a lease: the groups drain to it, and a released
// connection goes to it. A parked statement older than every caller waiting
// for a lease takes a released connection itself, before the lease scheduler
// can hand it on.
template <typename io_type>
class db_pipeline_state final {
public:
    using driver_type = typename io_type::driver_type;
    using pool_type = db_pool<driver_type>;
    using member_type = db_pipeline_member<io_type>;
    using group_type = db_pipeline_group<io_type>;
    using record_type = db_pipeline_record<io_type>;
    using statement_type = typename io_type::statement_type;
    using cancellation_target_type = worker_cancellation_target<db_pipeline_state>;

    db_pipeline_state(pool_type& pool, const worker_ref& worker_value);
    ~db_pipeline_state();

    db_pipeline_state(const db_pipeline_state&) = delete;
    db_pipeline_state& operator=(const db_pipeline_state&) = delete;

    // db_pool hooks.
    [[nodiscard]] bool take_released_slot(std::size_t slot) noexcept;
    void exclusive_waiter_left() noexcept;
    // Fails every parked statement with closing.
    void close() noexcept;
    // worker_cancellation_target hook.
    void cancel_operation_by_id(std::uint64_t cancellation_id) noexcept;

    [[nodiscard]] const std::shared_ptr<cancellation_target_type>& cancellation_target() const& noexcept RUVIA_LIFETIMEBOUND {
        return cancellation_target_;
    }
    const std::shared_ptr<cancellation_target_type>& cancellation_target() const&& = delete;

    // The statement's way through a group, in order. admit() places it, or
    // parks it to be woken with the event admitted() checks. A statement that
    // leased a connection connects it if needed and founds a group on it.
    [[nodiscard]] db_pipeline_event admit(member_type& member, const operation_deadline& admission_deadline);
    void admitted(db_pipeline_event event) const;
    [[nodiscard]] bool must_connect(member_type& member);
    void connected(member_type& member, const std::exception_ptr& failure);
    void found_group(member_type& member);
    // Queues the member's flight in its reserved room; it becomes the reader
    // when the group has none.
    void send(member_type& member, statement_type& statement);
    [[nodiscard]] bool reads(const member_type& member) const noexcept;
    // Turns the event that ended the member's wait into its outcome: false
    // once it completed, true when it must be sent once more; throws its
    // failure.
    [[nodiscard]] bool retries(member_type& member, db_pipeline_event event) const;

    // Services for the reader. read_buffered() reads the results available
    // without waiting and returns true once the reader's own statement
    // finished, after handing the role on.
    [[nodiscard]] bool read_buffered(member_type& reader);
    // Abandons the pending followers whose deadline passed.
    void expire_followers(member_type& reader, std::chrono::steady_clock::time_point now) noexcept;
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> earliest_deadline(std::size_t slot) const noexcept;
    // Fails every pending member and closes the connection.
    void fail_group(std::size_t slot, const std::exception_ptr& failure) noexcept;
    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    // Services for the driver's hooks.
    [[nodiscard]] pool_type& pool() const noexcept {
        return pool_;
    }
    // Statements this pool runs now, in every phase from admission on.
    [[nodiscard]] std::size_t statements() const noexcept {
        return statements_;
    }
    [[nodiscard]] group_type& group(std::size_t slot) const noexcept;
    // Hands the head flight's outcome to its member, which the reader settles
    // itself and wakes any other; an abandoned flight's outcome is discarded.
    void complete_head(std::size_t slot, member_type& reader, db_pipeline_outcome outcome);
    [[nodiscard]] db_error cancelled() const;

private:
    friend class db_pipeline_member<io_type>;

    // Whether a statement of this arrival may take a connection or room: no
    // older caller still waits for a lease.
    [[nodiscard]] bool may_share(std::uint64_t arrival) const noexcept;
    // Places a statement whose turn it is: a free connection, else room in the
    // group with the most of it that is not stalled.
    [[nodiscard]] db_pipeline_event place(member_type& member) noexcept;
    [[nodiscard]] std::optional<std::size_t> roomiest_group() const noexcept;
    void join(member_type& member, std::size_t slot) noexcept;
    void park(member_type& member, const operation_deadline& admission_deadline);
    void unpark(member_type& member) noexcept;
    [[nodiscard]] member_type* next_waiter() noexcept;
    // Serves parked statements in arrival order.
    void dispatch() noexcept;
    // Records what woke a member and posts its resumption.
    void settle(member_type& member, db_pipeline_event event) noexcept;
    void require_usable(std::size_t slot) const;
    void hand_off(member_type& reader) noexcept;
    void abandon(member_type& member) noexcept;
    void clear_flights(group_type& cleared) noexcept;
    void unlink(member_type& member) noexcept;
    void retire(member_type& member) noexcept;
    void leave(member_type& member) noexcept;
    void dissolve(std::size_t slot) noexcept;

    pool_type& pool_;
    const worker_ref& worker_;
    member_type* members_{nullptr};
    std::size_t statements_{0};
    member_type* parked_head_{nullptr};
    member_type* parked_tail_{nullptr};
    std::shared_ptr<cancellation_target_type> cancellation_target_;
};

}  // namespace ruvia::detail

// Definitions of db_pipeline_member and db_pipeline_state, instantiated by the
// driver translation units that run a pipeline and by db_pool.cpp, which runs
// statements through it (run_pipelined).
//
// The io_type hooks, all static, each on a connected, leased slot of a group:
//   statement_type prepare(std::string_view sql, std::span<const db_value>, db_statement_policy)
//       Validates and prepares what queue() needs, before admission.
//   void open(state_type&, std::size_t slot)
//       Readies a connection for a new group; a failure closes it.
//   bool queue(state_type&, std::size_t slot, member_type&, statement_type&, flight_type&)
//       Queues the member's flight. A failure that leaves the protocol out of
//       step fails the group before it is thrown. True when a waiting reader
//       must look again.
//   bool advance(state_type&, std::size_t slot, member_type& reader)
//       One step without waiting: sends, reads or finishes a flight, handing
//       a finished one to complete_head(). False when it needs a wait first.
//   db_socket_readiness wanted(pool_type&, std::size_t slot)
//       What the next wait waits for; none pauses the reader for one worker
//       turn instead, after which advance() is asked again.
//   db_slot_socket::native_socket_type socket(pool_type&, std::size_t slot)
//       The connection's socket for that wait; throws when it has none.
//   void exchange(state_type&, std::size_t slot, db_socket_readiness ready)
//       Continues the protocol after a readiness wake.
//   bool reusable(state_type&, std::size_t slot) noexcept
//       Whether a dissolving group's protocol exchange is complete, with no
//       unread results. The pool checks transaction state before reassigning it.
// group_state has reset(), called when its group's flights are cleared.

namespace ruvia::detail {

// db_config's read and write timeouts bound waiting without socket progress in
// that direction; waiting while output is pending waits to write.
[[nodiscard]] inline std::optional<timeout_duration> db_io_timeout(const db_config_storage& config, db_socket_readiness wanted) noexcept {
    return has_db_socket_readiness(wanted, db_socket_readiness::write) ? config.write_timeout_ : config.read_timeout_;
}

[[nodiscard]] constexpr unsigned char ascii_lower_byte(unsigned char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<unsigned char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] constexpr bool is_ascii_sql_space(unsigned char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f' || ch == '\v';
}

[[nodiscard]] constexpr bool is_ascii_sql_alnum(unsigned char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

[[nodiscard]] inline bool ascii_iequals_token(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        const auto a = static_cast<unsigned char>(lhs[i]);
        const auto b = static_cast<unsigned char>(rhs[i]);
        if (ascii_lower_byte(a) != ascii_lower_byte(b)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::string_view leading_sql_keyword(std::string_view sql) noexcept {
    std::size_t pos = 0;
    while (pos < sql.size()) {
        while (pos < sql.size() && is_ascii_sql_space(static_cast<unsigned char>(sql[pos]))) {
            ++pos;
        }
        if (pos == sql.size()) {
            break;
        }
        if (pos + 1 < sql.size() && sql[pos] == '-' && sql[pos + 1] == '-') {
            pos += 2;
            while (pos < sql.size() && sql[pos] != '\n') {
                ++pos;
            }
            continue;
        }
        if (sql[pos] == '#') {
            ++pos;
            while (pos < sql.size() && sql[pos] != '\n') {
                ++pos;
            }
            continue;
        }
        if (pos + 1 < sql.size() && sql[pos] == '/' && sql[pos + 1] == '*') {
            std::size_t depth = 1;
            pos += 2;
            while (pos + 1 < sql.size() && depth > 0) {
                if (sql[pos] == '/' && sql[pos + 1] == '*') {
                    ++depth;
                    pos += 2;
                } else if (sql[pos] == '*' && sql[pos + 1] == '/') {
                    --depth;
                    pos += 2;
                } else {
                    ++pos;
                }
            }
            if (depth != 0) {
                pos = sql.size();
            }
            continue;
        }
        break;
    }
    const std::size_t start = pos;
    while (pos < sql.size() && (is_ascii_sql_alnum(static_cast<unsigned char>(sql[pos])) || sql[pos] == '_')) {
        ++pos;
    }
    return sql.substr(start, pos - start);
}

// Identifies statements likely to alter server catalog / prepared statement
// result shapes so cached prepared statements re-verify metadata via Describe.
[[nodiscard]] inline bool is_ddl_sql(std::string_view sql) noexcept {
    const std::string_view keyword = leading_sql_keyword(sql);
    return ascii_iequals_token(keyword, "CREATE") || ascii_iequals_token(keyword, "ALTER") || ascii_iequals_token(keyword, "DROP") || ascii_iequals_token(keyword, "TRUNCATE") || ascii_iequals_token(keyword, "RENAME") || ascii_iequals_token(keyword, "COMMENT") || ascii_iequals_token(keyword, "GRANT") || ascii_iequals_token(keyword, "REVOKE");
}

template <typename io_type>
db_pipeline_member<io_type>::db_pipeline_member(state_type& state, db_rows* rows, const stop_token& stop_token_value, db_statement_commit* commit) :
    state_(state),
    rows_(rows),
    stop_token_(stop_token_value),
    commit_(commit),
    cancellation_(state.cancellation_target(), cancellation_id_) {
    cancellation_.arm(stop_token_);
    // Linked once binding cannot fail; a stop delivered while binding is seen
    // through stopped(). Newest first: a stop source runs its newest callback
    // first, so stopping every statement at once (a client closing) finds each
    // one at the front.
    next_ = state_.members_;
    if (next_ != nullptr) {
        next_->previous_ = this;
    }
    state_.members_ = this;
    ++state_.statements_;
}

template <typename io_type>
db_pipeline_member<io_type>::~db_pipeline_member() {
    state_.retire(*this);
}

template <typename io_type>
db_pipeline_state<io_type>::db_pipeline_state(pool_type& pool, const worker_ref& worker_value) :
    pool_(pool),
    worker_(worker_value),
    cancellation_target_(make_worker_cancellation_target(*this, worker_value)) {}

template <typename io_type>
db_pipeline_state<io_type>::~db_pipeline_state() {
    cancellation_target_->detach(*this);
    // Started statements complete before their pool is destroyed.
    if (members_ != nullptr || parked_head_ != nullptr) {
        std::terminate();
    }
}

template <typename io_type>
typename db_pipeline_state<io_type>::group_type& db_pipeline_state<io_type>::group(std::size_t slot) const noexcept {
    return pool_.slot(slot).session_.pipeline_;
}

template <typename io_type>
db_error db_pipeline_state<io_type>::cancelled() const {
    return db_error(backend_error_code::cancelled, driver_type::driver, "database operation cancelled");
}

template <typename io_type>
bool db_pipeline_state<io_type>::may_share(std::uint64_t arrival) const noexcept {
    const auto oldest = pool_.oldest_exclusive_arrival();
    return !oldest.has_value() || arrival < *oldest;
}

// A resume from inside the reader, a stop callback or a timer would re-enter
// the woken statement; it is deferred to the worker instead. Taking the
// continuation makes each suspension resumable exactly once.
template <typename io_type>
void db_pipeline_state<io_type>::settle(member_type& member, db_pipeline_event event) noexcept {
    member.event_ = event;
    if (auto continuation = std::exchange(member.continuation_, {})) {
        (void)worker_.defer_resume(continuation);
    }
}

template <typename io_type>
std::optional<std::size_t> db_pipeline_state<io_type>::roomiest_group() const noexcept {
    std::optional<std::size_t> roomiest;
    std::size_t lowest_load = db_pipeline_depth;
    for (std::size_t index = 0; index < pool_.config().pool_size_per_worker_; ++index) {
        const auto& candidate = group(index);
        const auto load = candidate.pending_ + candidate.reserved_;
        if (candidate.members_ != 0 && !candidate.closing_ && !candidate.stalled() && pool_.slot(index).connected_ && load < lowest_load) {
            roomiest = index;
            lowest_load = load;
        }
    }
    return roomiest;
}

template <typename io_type>
void db_pipeline_state<io_type>::join(member_type& member, std::size_t slot) noexcept {
    auto& joined = group(slot);
    ++joined.members_;
    ++joined.reserved_;
    member.slot_ = slot;
    member.phase_ = db_pipeline_phase::reserved;
}

template <typename io_type>
db_pipeline_event db_pipeline_state<io_type>::place(member_type& member) noexcept {
    if (!may_share(member.arrival_)) {
        return db_pipeline_event::none;
    }
    if (const auto slot = pool_.try_lease()) {
        member.slot_ = *slot;
        member.phase_ = db_pipeline_phase::leased;
        return db_pipeline_event::leased;
    }
    if (const auto slot = roomiest_group()) {
        join(member, *slot);
        return db_pipeline_event::joined;
    }
    return db_pipeline_event::none;
}

// Parked statements go first, so an arrival only places itself when nobody
// is parked.
template <typename io_type>
db_pipeline_event db_pipeline_state<io_type>::admit(member_type& member, const operation_deadline& admission_deadline) {
    if (pool_.closing()) {
        throw pool_.closing_error();
    }
    if (member.stopped()) {
        throw cancelled();
    }
    member.arrival_ = pool_.next_arrival();
    if (admission_deadline.expired()) {
        pool_type::slot_policy::throw_acquire_failure(pool_, wait_status::timed_out);
    }
    if (parked_head_ == nullptr) {
        if (const auto event = place(member); event != db_pipeline_event::none) {
            return event;
        }
    }
    park(member, admission_deadline);
    return db_pipeline_event::none;
}

template <typename io_type>
void db_pipeline_state<io_type>::admitted(db_pipeline_event event) const {
    switch (event) {
        case db_pipeline_event::leased:
        case db_pipeline_event::joined:
            return;
        case db_pipeline_event::timed_out:
            pool_type::slot_policy::throw_acquire_failure(pool_, wait_status::timed_out);
        case db_pipeline_event::cancelled:
            throw cancelled();
        case db_pipeline_event::closing:
            throw pool_.closing_error();
        default:
            std::terminate();
    }
}

template <typename io_type>
void db_pipeline_state<io_type>::park(member_type& member, const operation_deadline& admission_deadline) {
    member.deadline_ = admission_deadline.deadline();
    if (const auto deadline_value = member.deadline_) {
        if (*deadline_value <= std::chrono::steady_clock::now()) {
            pool_type::slot_policy::throw_acquire_failure(pool_, wait_status::timed_out);
        }
        // A stopped timer queue arms nothing; the statement still leaves
        // through admission, its stop token or close().
        (void)member.admission_timer_.schedule(worker_, *deadline_value, [this, &member](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired && member.phase_ == db_pipeline_phase::parked) {
                unpark(member);
                member.phase_ = db_pipeline_phase::admitting;
                settle(member, db_pipeline_event::timed_out);
            }
        });
    }
    member.previous_parked_ = parked_tail_;
    member.next_parked_ = nullptr;
    if (parked_tail_ != nullptr) {
        parked_tail_->next_parked_ = &member;
    } else {
        parked_head_ = &member;
    }
    parked_tail_ = &member;
    member.phase_ = db_pipeline_phase::parked;
}

// Leaves the phase to the caller, which knows where the statement goes next.
template <typename io_type>
void db_pipeline_state<io_type>::unpark(member_type& member) noexcept {
    member.admission_timer_.cancel();
    if (member.previous_parked_ != nullptr) {
        member.previous_parked_->next_parked_ = member.next_parked_;
    } else {
        parked_head_ = member.next_parked_;
    }
    if (member.next_parked_ != nullptr) {
        member.next_parked_->previous_parked_ = member.previous_parked_;
    } else {
        parked_tail_ = member.previous_parked_;
    }
    member.previous_parked_ = nullptr;
    member.next_parked_ = nullptr;
}

// A release can run before a queued timer or cross-thread cancellation callback.
template <typename io_type>
auto db_pipeline_state<io_type>::next_waiter() noexcept -> member_type* {
    while (parked_head_ != nullptr) {
        auto& head = *parked_head_;
        const bool stopped = head.stopped();
        if (!stopped && (!head.deadline_ || *head.deadline_ > std::chrono::steady_clock::now())) {
            return &head;
        }
        unpark(head);
        head.phase_ = db_pipeline_phase::admitting;
        settle(head, stopped ? db_pipeline_event::cancelled : db_pipeline_event::timed_out);
    }
    return nullptr;
}

template <typename io_type>
void db_pipeline_state<io_type>::dispatch() noexcept {
    while (!pool_.closing()) {
        auto* head = next_waiter();
        if (head == nullptr) {
            return;
        }
        const auto event = place(*head);
        if (event == db_pipeline_event::none) {
            return;
        }
        unpark(*head);
        settle(*head, event);
    }
}

// A released connection goes to the oldest parked statement unless an older
// caller waits for it in the lease scheduler. Room would have admitted that
// statement already.
template <typename io_type>
bool db_pipeline_state<io_type>::take_released_slot(std::size_t slot) noexcept {
    if (pool_.closing()) {
        return false;
    }
    auto* waiting = next_waiter();
    if (waiting == nullptr || !may_share(waiting->arrival_)) {
        return false;
    }
    auto& head = *waiting;
    unpark(head);
    head.slot_ = slot;
    head.phase_ = db_pipeline_phase::leased;
    settle(head, db_pipeline_event::leased);
    return true;
}

template <typename io_type>
void db_pipeline_state<io_type>::exclusive_waiter_left() noexcept {
    dispatch();
}

template <typename io_type>
void db_pipeline_state<io_type>::close() noexcept {
    while (parked_head_ != nullptr) {
        auto& head = *parked_head_;
        unpark(head);
        head.phase_ = db_pipeline_phase::admitting;
        settle(head, db_pipeline_event::closing);
    }
}

// Every lease a statement founds a group on passes here first.
template <typename io_type>
bool db_pipeline_state<io_type>::must_connect(member_type& member) {
    pool_.reset_abort(member.slot_);
    if (member.stopped()) {
        throw cancelled();
    }
    pool_.retire_dead_idle_connection(member.slot_);
    member.connecting_ = !pool_.slot(member.slot_).connected_;
    return member.connecting_;
}

// A stop while connecting closed the slot, which ended the connect.
template <typename io_type>
void db_pipeline_state<io_type>::connected(member_type& member, const std::exception_ptr& failure) {
    member.connecting_ = false;
    if (failure == nullptr) {
        return;
    }
    if (member.stopped()) {
        throw cancelled();
    }
    std::rethrow_exception(failure);
}

template <typename io_type>
void db_pipeline_state<io_type>::found_group(member_type& member) {
    io_type::open(*this, member.slot_);
    auto& founded = group(member.slot_);
    founded.members_ = 1;
    founded.reserved_ = 1;
    member.phase_ = db_pipeline_phase::reserved;
    dispatch();
}

template <typename io_type>
void db_pipeline_state<io_type>::require_usable(std::size_t slot) const {
    const auto& checked = group(slot);
    if (checked.closing_) {
        std::rethrow_exception(checked.failure_);
    }
    pool_.throw_if_aborted(slot);
    if (!pool_.slot(slot).connected_) {
        throw pool_.closing_error();
    }
}

template <typename io_type>
void db_pipeline_state<io_type>::send(member_type& member, statement_type& statement) {
    if (member.stopped()) {
        throw cancelled();
    }
    if (member.deadline_.has_value() && *member.deadline_ <= std::chrono::steady_clock::now()) {
        throw pool_.timed_out();
    }
    const auto index = member.slot_;
    auto& slot = pool_.slot(index);
    auto& sending = slot.session_.pipeline_;
    require_usable(index);
    typename io_type::flight_type flight{};
    const bool wake = io_type::queue(*this, index, member, statement, flight);
    auto& record = sending.record(sending.pending_);
    record = {&member, std::move(flight), member.rows_ != nullptr};
    ++sending.pending_;
    --sending.reserved_;
    member.record_ = &record;
    member.phase_ = db_pipeline_phase::pending;
    if (sending.reader_ == nullptr) {
        sending.reader_ = &member;
        return;
    }
    if (!slot.wait_active_) {
        return;
    }
    // The waiting reader looks again when the driver asks for it, or when
    // this statement's deadline comes first.
    const bool earlier = member.deadline_.has_value() && (!sending.wait_deadline_.has_value() || *member.deadline_ < *sending.wait_deadline_);
    if (wake || earlier) {
        slot.wait_socket_.cancel();
    }
}

template <typename io_type>
bool db_pipeline_state<io_type>::reads(const member_type& member) const noexcept {
    return group(member.slot_).reader_ == &member;
}

template <typename io_type>
bool db_pipeline_state<io_type>::retries(member_type& member, db_pipeline_event event) const {
    switch (event) {
        case db_pipeline_event::completed:
            if (member.failure_ != nullptr) {
                std::rethrow_exception(member.failure_);
            }
            return false;
        case db_pipeline_event::retry:
            return true;
        case db_pipeline_event::failed:
            std::rethrow_exception(member.failure_);
        case db_pipeline_event::timed_out:
            throw pool_.timed_out();
        case db_pipeline_event::cancelled:
            throw cancelled();
        default:
            std::terminate();
    }
}

template <typename io_type>
void db_pipeline_state<io_type>::complete_head(std::size_t slot, member_type& reader, db_pipeline_outcome outcome) {
    auto& completing = group(slot);
    auto& record = completing.records_[completing.head_];
    completing.stretch_start_.reset();
    auto* member = record.member_;
    record = {};
    completing.head_ = (completing.head_ + 1) % db_pipeline_depth;
    --completing.pending_;
    if (member == nullptr) {
        dispatch();
        return;
    }
    member->record_ = nullptr;
    auto event = db_pipeline_event::completed;
    if (outcome.retry_) {
        // The retry keeps the room it frees, and goes to the tail.
        member->may_retry_ = false;
        member->phase_ = db_pipeline_phase::reserved;
        ++completing.reserved_;
        event = db_pipeline_event::retry;
    } else {
        member->phase_ = db_pipeline_phase::settled;
        member->affected_rows_ = outcome.affected_rows_;
        member->insert_id_ = outcome.insert_id_;
        member->failure_ = std::move(outcome.failure_);
    }
    if (member == &reader) {
        member->event_ = event;
    } else {
        settle(*member, event);
    }
    if (event != db_pipeline_event::retry) {
        dispatch();
    }
}

template <typename io_type>
bool db_pipeline_state<io_type>::read_buffered(member_type& reader) {
    const auto slot = reader.slot_;
    require_usable(slot);
    while (reader.event_ == db_pipeline_event::none) {
        if (!io_type::advance(*this, slot, reader)) {
            return false;
        }
    }
    // Results already available reach their members before the role passes
    // on; a failure among them no longer concerns the reader's own outcome.
    auto& reading = group(slot);
    try {
        while (reading.pending_ != 0 && !reading.closing_ && io_type::advance(*this, slot, reader)) {
        }
    } catch (...) {
        fail_group(slot, std::current_exception());
    }
    hand_off(reader);
    return true;
}

template <typename io_type>
void db_pipeline_state<io_type>::expire_followers(member_type& reader, std::chrono::steady_clock::time_point now) noexcept {
    auto& reading = group(reader.slot_);
    for (std::size_t offset = 0; offset < reading.pending_; ++offset) {
        auto* member = reading.record(offset).member_;
        if (member != nullptr && member != &reader && member->event_ == db_pipeline_event::none && member->deadline_.has_value() && *member->deadline_ <= now) {
            abandon(*member);
            settle(*member, db_pipeline_event::timed_out);
        }
    }
}

template <typename io_type>
std::optional<std::chrono::steady_clock::time_point> db_pipeline_state<io_type>::earliest_deadline(std::size_t slot) const noexcept {
    const auto& reading = group(slot);
    std::optional<std::chrono::steady_clock::time_point> earliest;
    for (std::size_t offset = 0; offset < reading.pending_; ++offset) {
        const auto* member = reading.record(offset).member_;
        if (member != nullptr && member->event_ == db_pipeline_event::none && member->deadline_.has_value() && (!earliest.has_value() || *member->deadline_ < *earliest)) {
            earliest = member->deadline_;
        }
    }
    return earliest;
}

template <typename io_type>
void db_pipeline_state<io_type>::hand_off(member_type& reader) noexcept {
    auto& reading = group(reader.slot_);
    if (reading.reader_ != &reader) {
        return;
    }
    reading.reader_ = nullptr;
    for (std::size_t offset = 0; offset < reading.pending_; ++offset) {
        auto* member = reading.record(offset).member_;
        if (member != nullptr && member != &reader && member->event_ == db_pipeline_event::none) {
            reading.reader_ = member;
            settle(*member, db_pipeline_event::reader);
            return;
        }
    }
}

template <typename io_type>
void db_pipeline_state<io_type>::abandon(member_type& member) noexcept {
    if (member.record_ != nullptr) {
        member.record_->member_ = nullptr;
        member.record_ = nullptr;
    }
    member.phase_ = db_pipeline_phase::settled;
}

template <typename io_type>
void db_pipeline_state<io_type>::clear_flights(group_type& cleared) noexcept {
    for (std::size_t offset = 0; offset < cleared.pending_; ++offset) {
        cleared.record(offset) = {};
    }
    cleared.io_.reset();
    cleared.wait_deadline_.reset();
    cleared.stretch_start_.reset();
    cleared.reader_ = nullptr;
    cleared.head_ = 0;
    cleared.pending_ = 0;
}

// The first failure is the group's; a designated reader that has not resumed
// yet learns it instead of its role.
template <typename io_type>
void db_pipeline_state<io_type>::fail_group(std::size_t slot, const std::exception_ptr& failure) noexcept {
    auto& failing = group(slot);
    if (!failing.closing_) {
        failing.closing_ = true;
        failing.failure_ = failure;
    }
    for (std::size_t offset = 0; offset < failing.pending_; ++offset) {
        auto* member = failing.record(offset).member_;
        if (member == nullptr) {
            continue;
        }
        member->record_ = nullptr;
        member->phase_ = db_pipeline_phase::settled;
        if (member->event_ == db_pipeline_event::none || member->event_ == db_pipeline_event::reader) {
            member->failure_ = failing.failure_;
            settle(*member, db_pipeline_event::failed);
        }
    }
    clear_flights(failing);
    pool_.close_slot(slot);
}

template <typename io_type>
void db_pipeline_state<io_type>::unlink(member_type& member) noexcept {
    if (member.previous_ != nullptr) {
        member.previous_->next_ = member.next_;
    } else {
        members_ = member.next_;
    }
    if (member.next_ != nullptr) {
        member.next_->previous_ = member.previous_;
    }
    member.previous_ = nullptr;
    member.next_ = nullptr;
}

// A cancelled statement leaves the search, so stopping every statement at once
// costs one step each.
template <typename io_type>
void db_pipeline_state<io_type>::cancel_operation_by_id(std::uint64_t cancellation_id) noexcept {
    if (cancellation_id == 0) {
        return;
    }
    auto* member = members_;
    while (member != nullptr && member->cancellation_id_ != cancellation_id) {
        member = member->next_;
    }
    if (member == nullptr) {
        return;
    }
    unlink(*member);
    member->cancel_requested_ = true;
    switch (member->phase_) {
        case db_pipeline_phase::parked:
            unpark(*member);
            member->phase_ = db_pipeline_phase::admitting;
            settle(*member, db_pipeline_event::cancelled);
            return;
        case db_pipeline_phase::leased:
            if (member->connecting_) {
                pool_.close_slot(member->slot_);
            }
            return;
        case db_pipeline_phase::pending: {
            auto& slot = pool_.slot(member->slot_);
            if (slot.session_.pipeline_.reader_ == member) {
                // The reader leaves its wait and passes the role on.
                if (slot.wait_active_) {
                    slot.wait_socket_.cancel();
                }
            } else if (member->event_ == db_pipeline_event::none) {
                abandon(*member);
                settle(*member, db_pipeline_event::cancelled);
            }
            return;
        }
        // Running, or about to: it sees stopped() at its next step.
        case db_pipeline_phase::admitting:
        case db_pipeline_phase::reserved:
        case db_pipeline_phase::settled:
            return;
    }
}

template <typename io_type>
void db_pipeline_state<io_type>::retire(member_type& member) noexcept {
    --statements_;
    if (!member.cancel_requested_) {
        unlink(member);
    }
    switch (member.phase_) {
        case db_pipeline_phase::admitting:
            break;
        case db_pipeline_phase::parked:
            unpark(member);
            break;
        case db_pipeline_phase::leased:
            member.phase_ = db_pipeline_phase::admitting;
            pool_.release_slot(member.slot_);
            break;
        case db_pipeline_phase::reserved:
            --group(member.slot_).reserved_;
            leave(member);
            break;
        case db_pipeline_phase::pending:
            hand_off(member);
            abandon(member);
            leave(member);
            break;
        case db_pipeline_phase::settled:
            hand_off(member);
            leave(member);
            break;
    }
}

template <typename io_type>
void db_pipeline_state<io_type>::leave(member_type& member) noexcept {
    member.phase_ = db_pipeline_phase::admitting;
    if (--group(member.slot_).members_ != 0) {
        dispatch();
        return;
    }
    dissolve(member.slot_);
}

// The last member gives the connection back. A failed or incomplete protocol
// exchange closes it here; release_slot() checks transaction state before
// either scheduler hands it to another caller.
template <typename io_type>
void db_pipeline_state<io_type>::dissolve(std::size_t slot) noexcept {
    auto& connection_slot = pool_.slot(slot);
    auto& dissolving = connection_slot.session_.pipeline_;
    if (dissolving.closing_ || !connection_slot.connected_ || !io_type::reusable(*this, slot)) {
        pool_.close_slot(slot);
    }
    clear_flights(dissolving);
    dissolving.failure_ = nullptr;
    dissolving.reserved_ = 0;
    dissolving.closing_ = false;
    pool_.release_slot(slot);
}

// Reads the group's results for one statement while it holds the reader role,
// from taking the role to the statement's outcome. A stop or the statement's
// deadline abandons the statement, which passes the role on as it leaves; any
// other failure while reading fails the connection for every member.
template <typename io_type>
class db_pipeline_reader final {
public:
    using clock_type = std::chrono::steady_clock;
    using state_type = db_pipeline_state<io_type>;
    using pool_type = typename state_type::pool_type;
    using member_type = typename state_type::member_type;

    db_pipeline_reader(pool_type& pool, member_type& member) noexcept :
        pool_(pool),
        member_(member) {}

    db_pipeline_reader(const db_pipeline_reader&) = delete;
    db_pipeline_reader& operator=(const db_pipeline_reader&) = delete;

    // One socket wait; a failure of the wait itself fails the connection.
    // Without a socket wait it pauses for one worker turn instead: the driver
    // has queued nothing to wait for yet, and statements arriving in this
    // turn should go out with what it just sent.
    class socket_wait final {
    public:
        explicit socket_wait(db_pipeline_reader& reader) noexcept :
            reader_(reader) {}
        socket_wait(db_pipeline_reader& reader, std::size_t slot, db_slot_socket::native_socket_type native, db_socket_readiness wanted, std::optional<clock_type::time_point> deadline) noexcept :
            reader_(reader) {
            wait_.emplace(reader.pool_, slot, db_deadline_kind::socket, native, wanted, deadline, reader.unbounded_);
        }
        socket_wait(const socket_wait&) = delete;
        socket_wait& operator=(const socket_wait&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready() {
            if (!wait_.has_value()) {
                return false;
            }
            try {
                return wait_->await_ready();
            } catch (...) {
                reader_.fail(std::current_exception());
            }
        }
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept {
            if (!wait_.has_value()) {
                (void)reader_.pool_.state().worker().defer_resume(continuation);
                return true;
            }
            return wait_->await_suspend(continuation);
        }
        void await_resume() {
            if (!wait_.has_value()) {
                return;
            }
            try {
                reader_.waited(wait_->await_resume());
            } catch (...) {
                reader_.fail(std::current_exception());
            }
        }

    private:
        db_pipeline_reader& reader_;
        std::optional<typename pool_type::slot_wait> wait_;
    };

    // Reads what is available; true once the statement has its outcome.
    [[nodiscard]] bool read() {
        auto& state = pool_.state();
        if (member_.stopped()) {
            throw state.cancelled();
        }
        const auto now = clock_type::now();
        if (member_.deadline_.has_value() && *member_.deadline_ <= now) {
            throw pool_.timed_out();
        }
        state.expire_followers(member_, now);
        try {
            return state.read_buffered(member_);
        } catch (...) {
            fail(std::current_exception());
        }
    }

    // Waits for what the driver needs until the earliest deadline of a
    // pending member or the I/O timeout of the direction waited for, counted
    // from the connection's last progress.
    [[nodiscard]] socket_wait wait() {
        try {
            const auto slot = member_.slot_;
            auto& group = pool_.state().group(slot);
            const auto wanted = io_type::wanted(pool_, slot);
            if (wanted == db_socket_readiness::none) {
                return socket_wait(*this);
            }
            const auto now = clock_type::now();
            if (!group.stretch_start_.has_value()) {
                group.stretch_start_ = now;
            }
            io_deadline_.reset();
            if (const auto io_timeout = db_io_timeout(pool_.config(), wanted)) {
                io_deadline_ = deadline_after(*group.stretch_start_, io_timeout->value());
            }
            auto until = pool_.state().earliest_deadline(slot);
            if (io_deadline_.has_value() && (!until.has_value() || *io_deadline_ < *until)) {
                until = io_deadline_;
            }
            group.wait_deadline_ = until;
            return socket_wait(*this, slot, io_type::socket(pool_, slot), wanted, until);
        } catch (...) {
            fail(std::current_exception());
        }
    }

private:
    // A cancelled wait (a stop, a member joining with an earlier deadline or
    // a driver asking to look again) returns to read(), which looks again.
    void waited(const db_socket_wait_result& result) {
        auto& state = pool_.state();
        auto& group = state.group(member_.slot_);
        group.wait_deadline_.reset();
        check_db_socket_wait(result, io_type::driver_type::driver, io_type::driver_type::name);
        if (result.ready_ != db_socket_readiness::none) {
            group.stretch_start_.reset();
            io_type::exchange(state, member_.slot_, result.ready_);
        } else if (result.expired_ && io_deadline_.has_value() && clock_type::now() >= *io_deadline_) {
            throw pool_.timed_out();
        }
    }

    [[noreturn]] void fail(const std::exception_ptr& failure) {
        auto& state = pool_.state();
        state.fail_group(member_.slot_, failure);
        if (member_.stopped()) {
            throw state.cancelled();
        }
        std::rethrow_exception(member_.failure_ != nullptr ? member_.failure_ : failure);
    }

    pool_type& pool_;
    member_type& member_;
    const operation_deadline unbounded_{std::nullopt};
    std::optional<clock_type::time_point> io_deadline_{};
};

// One buffered statement outside a transaction, as a member of a pipeline
// group: admission, a connection of its own when it founds a group, its
// flight, then its outcome -- read by itself while it holds the reader role,
// else handed over by the reader. Every wait is an awaiter on this frame, so a
// statement costs no coroutine frame beyond this one unless it connects. The
// member's destructor gives back whatever it holds on every exit path.
template <typename io_type, typename result_type>
task<result_type> run_pipelined(typename db_pipeline_state<io_type>::pool_type& pool, std::string sql, std::vector<db_value> params, operation_options options, db_statement_policy policy, request_io_metrics* io_metrics, db_statement_commit* commit) {
    using member_type = db_pipeline_member<io_type>;
    constexpr bool returns_rows = std::is_same_v<result_type, db_rows>;
    scoped_request_io_timer timer(io_metrics, "db");
    const operation_deadline timeout(options.timeout_);
    auto statement = io_type::prepare(sql, std::span<const db_value>(params), policy);
    auto& pipeline = pool.state();
    auto output = db_result_access::make_result();
    member_type member(pipeline, returns_rows ? &output : nullptr, options.stop_token_, commit);

    // Waiting for admission is bounded like acquiring a lease.
    if (pipeline.admit(member, timeout.constrained_by(pool.config().acquire_timeout_)) == db_pipeline_event::none) {
        pipeline.admitted(co_await typename member_type::wait{member});
    }
    if (member.phase_ == db_pipeline_phase::leased) {
        if (pipeline.must_connect(member)) {
            std::exception_ptr failure;
            try {
                co_await pool.connect_slot(member.slot_, timeout);
            } catch (...) {
                failure = std::current_exception();
            }
            pipeline.connected(member, failure);
        }
        pipeline.found_group(member);
    }

    member.deadline_ = timeout.constrained_by(pool.config().command_timeout_).deadline();
    for (;;) {
        pipeline.send(member, statement);
        auto event = db_pipeline_event::none;
        while (event == db_pipeline_event::none) {
            if (pipeline.reads(member)) {
                db_pipeline_reader<io_type> reader(pool, member);
                while (!reader.read()) {
                    co_await reader.wait();
                }
                event = member.take_event();
            } else if ((event = co_await typename member_type::wait{member}) == db_pipeline_event::reader) {
                event = db_pipeline_event::none;
            }
        }
        if (!pipeline.retries(member, event)) {
            break;
        }
    }
    if constexpr (returns_rows) {
        co_return output;
    } else {
        if (is_ddl_sql(sql)) {
            pool.increment_ddl_epoch();
        }
        co_return db_result_access::make_exec_result(member.affected_rows_, member.insert_id_);
    }
}

}  // namespace ruvia::detail
