#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <system_error>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/steady_timer.hpp>

#include "ruvia/move_only_function.h"
#include "ruvia/worker_timer.h"
#include "worker/worker_lanes.h"

namespace ruvia::detail {

class worker_dispatcher;

inline constexpr std::size_t no_timer_slot = static_cast<std::size_t>(-1);

// One pending deadline in the indexed min-heap. `slot_` indexes `slots_`,
// whose `heap_index_` tracks the entry's current position for O(log N) / O(1) tail removal.
struct timer_entry final {
    std::chrono::steady_clock::time_point deadline_;
    std::uint64_t sequence_{0};
    std::size_t slot_{no_timer_slot};
};

enum class timer_kind : std::uint8_t {
    regular,
    io,
};

enum class timer_cancel_delivery : std::uint8_t {
    notify_cancelled,
    discard,
};

struct timer_slot final {
    // The worker publishes and clears the generation under timer_mutex_; only
    // the worker may read it unlocked. Remote requests race with claim under
    // that same mutex, never with the callback move or invocation.
    std::uint64_t generation_{0};
    std::optional<timer_cancel_delivery> remote_cancel_;
    timer_kind kind_{timer_kind::regular};
    std::size_t next_free_{no_timer_slot};
    std::size_t heap_index_{no_timer_slot};
    move_only_function<void(worker_timer_status) noexcept> completion_;
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
// Worker-affine timer heap isolated on its own cache line with a dedicated
// leaf `timer_mutex_`. Never nests with worker_dispatcher::mutex_ or hooks_mutex_.
class alignas(64) worker_timer_queue final {
public:
    worker_timer_queue(asio::io_context& io_context, std::size_t baseline_capacity);

    worker_timer_queue(const worker_timer_queue&) = delete;
    worker_timer_queue& operator=(const worker_timer_queue&) = delete;

    [[nodiscard]] bool schedule(worker_dispatcher& dispatcher, worker_timer_registration& registration, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept>&& completion, timer_kind kind);
    [[nodiscard]] bool has_occupied_timer_on_worker(std::size_t slot, std::uint64_t generation) const noexcept;
    [[nodiscard]] bool has_occupied_timer_foreign(std::size_t slot, std::uint64_t generation) const noexcept;
    // Step 1 of the two-step lock-free-nesting remote cancel protocol: records
    // cancellation under timer_mutex_ only and returns true when the caller
    // must follow up with a detached-safe wakeup post after unlocking.
    [[nodiscard]] bool record_remote_cancel(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept;
    // On the worker: discards quietly (returning false) or erases the heap
    // entry for deferred notification (returning true).
    [[nodiscard]] bool prepare_local_cancel(std::size_t slot, std::uint64_t generation, timer_cancel_delivery delivery) noexcept;
    void complete_cancellation(std::size_t slot, std::uint64_t generation) noexcept;
    void on_wait_complete(worker_dispatcher& dispatcher, std::uint64_t generation, const std::error_code& error);

    [[nodiscard]] bool acquire_retained_io(const worker_dispatcher& dispatcher);
    void release_retained_io(const worker_dispatcher& dispatcher) noexcept;
    [[nodiscard]] bool has_retained_io() const noexcept {
        return retained_io_leases_.load(std::memory_order_acquire) != 0;
    }
    [[nodiscard]] bool retained_io_available() const noexcept {
        return has_retained_io() && !stopping();
    }
    [[nodiscard]] bool stopping() const noexcept {
        return stopping_.load(std::memory_order_acquire);
    }
    // Owner only. A retained I/O lease keeps only I/O deadlines admissible.
    [[nodiscard]] bool admission_stopped(timer_kind kind) const noexcept {
        return stopping() || (regular_stopping_ && (kind == timer_kind::regular || !has_retained_io()));
    }
    void stop_admission() noexcept;
    void stop(timer_cancel_delivery delivery = timer_cancel_delivery::notify_cancelled) noexcept;

private:
    [[nodiscard]] bool has_occupied_timer_locked(std::size_t slot, std::uint64_t generation) const noexcept;
    [[nodiscard]] bool due_this_round(const timer_entry& entry) const noexcept;
    [[nodiscard]] bool entry_earlier(const timer_entry& left, const timer_entry& right) const noexcept;
    static constexpr std::size_t slot_block_size = 16;
    using slot_block = std::array<timer_slot, slot_block_size>;
    [[nodiscard]] std::size_t slot_capacity() const noexcept {
        return blocks_.size() * slot_block_size;
    }
    [[nodiscard]] timer_slot& slot_at(std::size_t index) const noexcept {
        return (*blocks_[index / slot_block_size])[index % slot_block_size];
    }
    void grow_slots();
    void place_entry(std::size_t index, const timer_entry& entry) noexcept;
    void sift_up(std::size_t index, timer_entry entry_value) noexcept;
    void sift_down(std::size_t index, timer_entry entry_value) noexcept;
    void erase_heap_entry(std::size_t slot_index) noexcept;
    void release_drained_heap() noexcept;
    void release_slot(std::size_t slot_index, std::optional<worker_timer_status> outcome) noexcept;
    void arm(worker_dispatcher& dispatcher);
    void fire(worker_dispatcher& dispatcher);
    void fail(std::string_view context_value, std::exception_ptr failure) noexcept;

    // Dedicated leaf mutex for block publication and shared slot fields
    // (generation_, remote_cancel_). Never nested with worker_dispatcher::mutex_.
    mutable std::mutex timer_mutex_;
    std::optional<asio::steady_timer> timer_;
    const std::size_t baseline_capacity_;
    std::vector<timer_entry> heap_;
    std::vector<std::unique_ptr<slot_block>> blocks_;
    std::size_t free_slot_{no_timer_slot};
    // Includes reservations and callbacks being moved out, until slot reuse is safe.
    std::size_t slots_in_use_{0};
    std::uint64_t next_sequence_{1};
    std::uint64_t arm_generation_{0};
    // The deadline the asio timer waits for while `armed_`; every live heap
    // entry is due no earlier, so later schedules need not re-arm.
    std::chrono::steady_clock::time_point armed_deadline_{};
    bool armed_{false};
    bool arming_{false};
    bool dispatching_{false};
    std::chrono::steady_clock::time_point round_deadline_{};
    std::uint64_t round_sequence_limit_{0};
    std::atomic<std::size_t> retained_io_leases_{0};
    bool regular_stopping_{false};
    std::atomic_bool stopping_{false};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

inline bool worker_timer_queue::due_this_round(const timer_entry& entry) const noexcept {
    return entry.deadline_ <= round_deadline_ && entry.sequence_ < round_sequence_limit_;
}

inline bool worker_timer_queue::entry_earlier(const timer_entry& left, const timer_entry& right) const noexcept {
    // A callback can add overdue timers ahead of the next eligible one.
    // Without rewriting deadlines, keep this round's expirations first.
    if (dispatching_) {
        const bool left_due = due_this_round(left);
        if (left_due != due_this_round(right)) {
            return left_due;
        }
    }
    return left.deadline_ < right.deadline_ || (left.deadline_ == right.deadline_ && left.sequence_ < right.sequence_);
}

}  // namespace ruvia::detail
