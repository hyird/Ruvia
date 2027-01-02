#pragma once

#include <array>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "data/db_shared_admission.h"
#include "data/slot_pool.h"
#include "ruvia/db_result.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/pool_lease.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_timer.h"
#include "sql/execution/db_config_storage.h"
#include "sql/execution/db_connection_lease.h"
#include "sql/execution/db_slot_socket.h"
#include "sql/query/db_sql_lexer.h"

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
};

// A conversion error can wait until the driver drains the exchange. An
// allocation failure must escape immediately: a later server error or timeout
// would otherwise replace it, and the connection still has unread results.
template <typename materialize_type>
void store_db_output(db_rows& output, std::exception_ptr& failure, materialize_type materialize) {
    try {
        materialize();
    } catch (const std::bad_alloc&) {
        throw;
    } catch (...) {
        db_result_access::clear(output);
        failure = std::current_exception();
    }
}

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
    // Executed inside an open transaction, even if result delivery failed.
    pending,
    possible,
    confirmed,
    rolled_back,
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
// it when it leaves. Admission owns the queue position and stop registration;
// the statement owns any lease, reservation or flight until retirement.
template <typename io_type>
class db_pipeline_member final : public pipeline_admission<db_pipeline_member<io_type>, db_pipeline_event, db_pipeline_depth>::request {
public:
    using state_type = db_pipeline_state<io_type>;
    using admission_type = pipeline_admission<db_pipeline_member, db_pipeline_event, db_pipeline_depth>;

    db_pipeline_member(state_type& state, db_rows* rows, stop_token stop_token_value, db_statement_commit* commit);
    ~db_pipeline_member();

    db_pipeline_member(const db_pipeline_member&) = delete;
    db_pipeline_member& operator=(const db_pipeline_member&) = delete;

    void join() noexcept;
    void cancel_active() noexcept;

    state_type& state_;
    // The caller's result for query(); null for execute().
    db_rows* rows_;
    // Optional progress borrowed from the awaiting cache operation while this member is live.
    db_statement_commit* commit_;
    std::uint64_t affected_rows_{0};
    std::optional<std::uint64_t> insert_id_{};
    // The record of its flight while pending.
    db_pipeline_record<io_type>* record_{nullptr};
    db_pipeline_phase phase_{db_pipeline_phase::admitting};
    bool connecting_{false};
    bool may_retry_{true};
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

    // Outlives the founder if a follower is still using the connection.
    std::optional<db_connection_lease> connection_;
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

    db_pipeline_state(pool_type& pool, slot_pool& leases);
    ~db_pipeline_state();

    db_pipeline_state(const db_pipeline_state&) = delete;
    db_pipeline_state& operator=(const db_pipeline_state&) = delete;

    void sync_slot_connectivity(std::size_t slot) noexcept;
    [[nodiscard]] slot_pool::acquire_awaiter acquire(const operation_deadline& timeout, const stop_token& stop) & {
        return admission_.acquire(timeout, pool_.config().acquire_timeout_, stop);
    }

    void start_group(member_type& member, pool_lease lease);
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
    // A foreign stop may be visible before its worker callback runs.
    void expire_followers(member_type& reader, std::chrono::steady_clock::time_point now) noexcept;
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> earliest_deadline(std::size_t slot) const noexcept;
    // Fails every pending member and closes the connection.
    void fail_group(std::size_t slot, const std::exception_ptr& failure) noexcept;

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

    void require_usable(std::size_t slot) const;
    void sync_group_bucket(std::size_t slot) noexcept;
    void hand_off(member_type& reader) noexcept;
    void abandon(member_type& member) noexcept;
    void clear_flights(group_type& cleared) noexcept;
    void retire(member_type& member) noexcept;
    void leave(member_type& member) noexcept;
    void dissolve(std::size_t slot) noexcept;

    pool_type& pool_;
    typename member_type::admission_type admission_;
    std::size_t statements_{0};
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

template <typename io_type>
db_pipeline_member<io_type>::db_pipeline_member(state_type& state, db_rows* rows, stop_token stop_token_value, db_statement_commit* commit) :
    admission_type::request(state.admission_, std::move(stop_token_value)),
    state_(state),
    rows_(rows),
    commit_(commit) {
    ++state_.statements_;
}

template <typename io_type>
db_pipeline_member<io_type>::~db_pipeline_member() {
    this->retire();
    state_.retire(*this);
}

template <typename io_type>
db_pipeline_state<io_type>::db_pipeline_state(pool_type& pool, slot_pool& leases) :
    pool_(pool),
    admission_(leases) {}

template <typename io_type>
db_pipeline_state<io_type>::~db_pipeline_state() {
    if (statements_ != 0) {
        std::terminate();
    }
}

template <typename io_type>
typename db_pipeline_state<io_type>::group_type& db_pipeline_state<io_type>::group(std::size_t slot) const noexcept {
    return pool_.slot(slot).session_.pipeline_;
}

template <typename io_type>
db_error db_pipeline_state<io_type>::cancelled() const {
    if (pool_.closing()) {
        return pool_.closing_error();
    }
    return db_error(backend_error_code::cancelled, driver_type::driver, "database operation cancelled");
}

template <typename io_type>
void db_pipeline_state<io_type>::sync_group_bucket(std::size_t slot) noexcept {
    const auto& slot_ref = pool_.slot(slot);
    const auto& candidate = slot_ref.session_.pipeline_;
    const bool eligible = candidate.members_ != 0 && !candidate.closing_ && !candidate.stalled() && slot_ref.connected_ && !slot_ref.close_requested_;
    admission_.load_.update(slot, eligible, candidate.pending_ + candidate.reserved_);
}

template <typename io_type>
void db_pipeline_state<io_type>::sync_slot_connectivity(std::size_t slot) noexcept {
    sync_group_bucket(slot);
}

template <typename io_type>
void db_pipeline_member<io_type>::join() noexcept {
    auto& joined = state_.group(this->slot_);
    ++joined.members_;
    ++joined.reserved_;
    phase_ = db_pipeline_phase::reserved;
    state_.sync_group_bucket(this->slot_);
    this->wake();
}

template <typename io_type>
void db_pipeline_state<io_type>::start_group(member_type& member, pool_lease lease) {
    group(member.slot_).connection_.emplace(pool_, std::move(lease));
    member.phase_ = db_pipeline_phase::leased;
    member.connecting_ = !pool_.slot(member.slot_).connected_;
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
    sync_group_bucket(member.slot_);
    admission_.dispatch();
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
    sync_group_bucket(index);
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
        sync_group_bucket(slot);
        admission_.dispatch();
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
        // Draining buffered rows can outlast a member's deadline or a
        // foreign stop. The driver has already recorded any durable write.
        if (outcome.failure_ != nullptr) {
            member->failure_ = std::move(outcome.failure_);
        } else if (member->stopped()) {
            event = db_pipeline_event::cancelled;
        } else if (member->deadline_ && *member->deadline_ <= std::chrono::steady_clock::now()) {
            event = db_pipeline_event::timed_out;
        } else {
            member->affected_rows_ = outcome.affected_rows_;
            member->insert_id_ = outcome.insert_id_;
        }
    }
    sync_group_bucket(slot);
    if (member == &reader) {
        member->event_ = event;
    } else {
        member->settle(event);
    }
    if (event != db_pipeline_event::retry) {
        admission_.dispatch();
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
        if (member == nullptr || member == &reader || member->event_ != db_pipeline_event::none) {
            continue;
        }
        if (member->stopped()) {
            member->cancel_active();
        } else if (member->deadline_.has_value() && *member->deadline_ <= now) {
            abandon(*member);
            member->settle(db_pipeline_event::timed_out);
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
            member->settle(db_pipeline_event::reader);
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
    sync_group_bucket(member.slot_);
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
            member->settle(db_pipeline_event::failed);
        }
    }
    clear_flights(failing);
    admission_.load_.remove(slot);
    pool_.close_slot(slot);
}

template <typename io_type>
void db_pipeline_member<io_type>::cancel_active() noexcept {
    switch (phase_) {
        case db_pipeline_phase::leased:
            if (connecting_) {
                state_.pool_.close_slot(this->slot_);
            }
            return;
        case db_pipeline_phase::pending: {
            auto& slot = state_.pool_.slot(this->slot_);
            if (slot.session_.pipeline_.reader_ == this) {
                // The reader leaves its wait and passes the role on.
                if (slot.wait_active_) {
                    slot.wait_socket_.cancel();
                }
            } else if (this->event_ == db_pipeline_event::none) {
                state_.abandon(*this);
                this->settle(db_pipeline_event::cancelled);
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
    switch (member.phase_) {
        case db_pipeline_phase::admitting:
            break;
        case db_pipeline_phase::leased:
            group(member.slot_).connection_.reset();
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
    const auto slot = member.slot_;
    member.phase_ = db_pipeline_phase::admitting;
    if (--group(slot).members_ != 0) {
        sync_group_bucket(slot);
        admission_.dispatch();
        return;
    }
    dissolve(slot);
}

// Remove the group and its flights before returning the physical grant.
template <typename io_type>
void db_pipeline_state<io_type>::dissolve(std::size_t slot) noexcept {
    auto& connection_slot = pool_.slot(slot);
    auto& dissolving = connection_slot.session_.pipeline_;
    admission_.load_.remove(slot);
    const bool drained = !dissolving.closing_ && connection_slot.connected_ && io_type::reusable(*this, slot);
    auto connection = std::move(*dissolving.connection_);
    dissolving.connection_.reset();
    clear_flights(dissolving);
    dissolving.failure_ = nullptr;
    dissolving.reserved_ = 0;
    dissolving.closing_ = false;
    if (drained) {
        connection.finish(db_connection_lease::outcome::drained);
    }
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
                (void)reader_.pool_.worker().defer_resume(continuation);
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
    member_type member(pipeline, returns_rows ? &output : nullptr, std::move(options.stop_token_), commit);

    if (auto lease = co_await member.admit(timeout.constrained_by(pool.config().acquire_timeout_))) {
        if (timeout.expired()) {
            throw pool.timed_out();
        }
        pipeline.start_group(member, std::move(*lease));
        if (member.connecting_) {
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
    const bool statement_is_ddl = is_ddl_sql(sql, io_type::driver_type::driver);
    bool sent_to_server = false;
    struct ddl_epoch_guard final {
        decltype(pool) pool_;
        bool active_;
        const bool& sent_;
        ~ddl_epoch_guard() noexcept {
            if (active_ && sent_) {
                pool_.increment_ddl_epoch();
            }
        }
    } ddl_guard{pool, statement_is_ddl, sent_to_server};
    for (;;) {
        pipeline.send(member, statement);
        sent_to_server = true;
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
        co_return db_result_access::make_exec_result(member.affected_rows_, member.insert_id_);
    }
}

}  // namespace ruvia::detail
