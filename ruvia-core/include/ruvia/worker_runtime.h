#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>

#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

enum class worker_runtime_state : std::uint8_t {
    ready,
    running,
    stopping,
    stopped,
};

class event_loop_ref;
class worker_group;

namespace detail {
struct borrowed_runtime;
struct event_loop_state;
class worker_dispatcher;
struct worker_runtime_access;
}  // namespace detail

enum class worker_io_policy : std::uint8_t {
    synchronized,
    single_owner,
};

struct worker_runtime_options final {
    std::size_t queue_capacity_{4096};
    worker_io_policy io_policy_{worker_io_policy::single_owner};
    // Borrowed pool for run_blocking() on this worker; it must outlive the
    // runtime. Null leaves the worker without one.
    blocking_pool* blocking_pool_{nullptr};
};

struct worker_runtime_hooks final {
    // Owner thread, once, at launch; publish readiness via mark_ready().
    move_only_function<void()> startup_{};
    // Owner thread, once, after request_serve() follows readiness; throwing fails runtime.
    move_only_function<void()> serve_{};
    // Owner thread after admission/shutdown close; custom policy must call finalize().
    move_only_function<void() noexcept> stop_admission_{};
    // Owner thread, once, before releasing the work guard; move/dtor may reenter finalize().
    move_only_function<void() noexcept> finalize_{};
    // First failure only, on the reporting thread.
    move_only_function<void(std::exception_ptr) noexcept> failure_{};
    // Terminal owner-thread cleanup after I/O/completions drain and endpoint detaches.
    move_only_function<void() noexcept> shutdown_{};
};

// Unique owner of a worker thread, io_context, dispatcher, and startup/serve/
// stop/drain/join lifecycle. Hook targets must remain alive through join().
class worker_runtime final {
    class impl_type;

public:
    explicit worker_runtime(worker_runtime_options options = {});
    ~worker_runtime();

    worker_runtime(const worker_runtime&) = delete;
    worker_runtime& operator=(const worker_runtime&) = delete;
    worker_runtime(worker_runtime&&) = delete;
    worker_runtime& operator=(worker_runtime&&) = delete;

    // Configure once before launch/stop.
    void configure(worker_runtime_hooks hooks);
    // Launches owner thread; false if already stopped, throws logic_error if called twice.
    [[nodiscard]] bool start();
    // Two-phase startup barrier. wait_* returns false if stopped first, rethrows
    // first failure, and throws logic_error on a pending phase from the owner thread.
    void mark_ready() noexcept;
    [[nodiscard]] bool wait_until_ready();
    void request_serve();
    [[nodiscard]] bool wait_until_serving();
    // Aborts pending phases and closes dispatcher admission before returning.
    void request_stop() noexcept;
    // Records first failure (returns true for winner), wakes waiters, requests stop.
    bool fail(std::exception_ptr failure) noexcept;
    // Cold-path control serialized with finalization; false once stopping.
    [[nodiscard]] bool post_control(move_only_function<void()> control) noexcept;
    // Phase-two owner-thread finalization; first call wins and releases work guard.
    void finalize() noexcept;
    // Joins owner thread (draining cold owner if needed); does not rethrow run failures.
    // Throws logic_error on self-join, shutdown-observer, or unfinished-admission stacks.
    void join();
    // Snapshots target and caller; joins asynchronously without blocking caller's loop.
    [[nodiscard]] task<void> async_join(const worker_ref& caller) &;
    task<void> async_join(const worker_ref&) && = delete;
    // Takes reporting ownership of the first failure; repeated calls return it.
    [[nodiscard]] std::exception_ptr observe_failure() noexcept;
    [[nodiscard]] worker_runtime_state state() const noexcept;
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    // Lazily created event_loop_ref borrowing this runtime (must not outlive it).
    [[nodiscard]] event_loop_ref loop() & RUVIA_LIFETIMEBOUND;
    event_loop_ref loop() && = delete;

private:
    friend class worker_group;
    friend struct detail::borrowed_runtime;
    friend struct detail::event_loop_state;
    friend struct detail::worker_runtime_access;
    static void request_stop(const std::shared_ptr<impl_type>& impl) noexcept;
    static void finish_loop_stop_admission(const std::shared_ptr<impl_type>& impl) noexcept;
    [[nodiscard]] detail::worker_dispatcher& dispatcher() & noexcept;
    [[nodiscard]] std::exception_ptr recorded_failure() const noexcept;
    void bind_group(worker_group& group);
    void unbind_group(worker_group& group) noexcept;

    std::shared_ptr<impl_type> impl_;
};

// Sequences borrowed worker_runtime members through one start/serve/stop/join
// lifecycle (members must outlive the group; call join() explicitly to retire).
// All calls except request_stop() and stop_requested() belong to one thread.
class worker_group final {
    struct impl_type;

public:
    worker_group();
    ~worker_group();

    worker_group(const worker_group&) = delete;
    worker_group& operator=(const worker_group&) = delete;
    worker_group(worker_group&&) = delete;
    worker_group& operator=(worker_group&&) = delete;

    void add(worker_runtime& member RUVIA_LIFETIME_CAPTURE_BY_THIS);
    void launch();
    [[nodiscard]] bool start();
    [[nodiscard]] bool serve();
    void request_stop() noexcept;
    [[nodiscard]] bool stop_requested() const noexcept;
    // Rejects self-join / observer / posting / reentrant stacks with logic_error
    // without stopping. Otherwise stops and joins all members, returning `primary`
    // or the first member failure and reporting distinct additional failures once.
    [[nodiscard]] std::exception_ptr join(std::exception_ptr primary = nullptr) noexcept;

private:
    friend class worker_runtime;
    friend class worker_pool;

    [[nodiscard]] const char* join_rejection() const noexcept;
    [[nodiscard]] std::exception_ptr join_members(std::exception_ptr primary) noexcept;
    [[nodiscard]] bool failure_admission_closed() const noexcept;
    void member_failed(worker_runtime& member, std::exception_ptr failure) noexcept;
    void member_stopping() noexcept;

    std::unique_ptr<impl_type> impl_;
};

// Optional purge tuning applied to the embedded mimalloc allocator.
// Unset fields keep their current settings. No-op under system allocator.
struct allocator_purge_options final {
    std::optional<long> purge_delay_ms_{};
    std::optional<long> arena_purge_mult_{};
    std::optional<bool> page_reclaim_on_free_{};
};

void configure_allocator_purge(allocator_purge_options options) noexcept;

// Collects the calling thread's mimalloc heap and, when `force` is true, forces
// the shared arenas to purge. Live allocations are untouched. A completely idle
// thread never runs mimalloc's deferred collection by itself, so a worker that
// went quiet calls this once on its own thread.
// Does nothing when Core uses the system allocator.
void collect_thread_heap(bool force = true) noexcept;

}  // namespace ruvia
