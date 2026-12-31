#pragma once

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/pool_lease.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

enum class pool_slot_abort_reason : std::uint8_t {
    none,
    cancelled,
    closing,
};

// Physical leases and worker-local cancellation identities. Transport waits
// own their timers; neither a deadline nor a driver handle belongs to a lease.
class slot_pool final {
    static constexpr unsigned slot_index_bits = 16;
    static constexpr std::uint64_t slot_index_mask = (std::uint64_t{1} << slot_index_bits) - 1;
    static constexpr std::uint64_t max_cancellation_generation = (std::uint64_t{1} << (64 - slot_index_bits)) - 1;

public:
    static constexpr std::size_t max_slot_count = std::size_t{1} << slot_index_bits;

    template <typename owner_type>
    slot_pool(owner_type& owner RUVIA_LIFETIMEBOUND, std::size_t slot_count, worker_ref worker) :
        slot_pool(std::addressof(owner), slot_count, std::move(worker), operations<owner_type>) {}
    ~slot_pool();

    slot_pool(const slot_pool&) = delete;
    slot_pool& operator=(const slot_pool&) = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return scheduler_.worker();
    }
    const worker_ref& worker() const&& = delete;

    class acquire_awaiter final {
    public:
        acquire_awaiter(const slot_pool& pool RUVIA_LIFETIMEBOUND, pool_lease_acquire_operation acquire) noexcept :
            pool_(pool),
            acquire_(std::move(acquire)) {}
        void operator&() const = delete;
        [[nodiscard]] bool await_ready() {
            return acquire_.await_ready();
        }
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            return acquire_.await_suspend(continuation);
        }
        [[nodiscard]] std::size_t await_resume();

    private:
        const slot_pool& pool_;
        pool_lease_acquire_operation acquire_;
    };

    void release(std::size_t slot) noexcept {
        scheduler_.release(slot);
    }
    [[nodiscard]] bool close() noexcept;
    [[nodiscard]] bool closing() const noexcept {
        return scheduler_.closed();
    }

    // Retire the registration before the slot can be handed to its next owner.
    class cancellation_guard final {
    public:
        cancellation_guard(slot_pool& pool RUVIA_LIFETIMEBOUND, std::size_t slot, const stop_token& stop);
        void finish() noexcept {
            registration_.reset();
        }

    private:
        worker_cancellation_registration_base registration_;
    };

    void reset_abort(std::size_t slot) noexcept;
    void cancel_operation_by_id(std::uint64_t cancellation_id) noexcept;
    [[nodiscard]] bool aborted(std::size_t slot) const noexcept;
    void throw_if_aborted(std::size_t slot) const;
    [[noreturn]] void throw_aborted(pool_slot_abort_reason reason) const;

private:
    template <typename, typename, std::size_t>
    friend class pipeline_admission;

    struct slot_state final {
        std::uint64_t cancellation_id_{0};
        pool_slot_abort_reason abort_reason_{pool_slot_abort_reason::none};
    };
    struct operations_type final {
        void (*throw_acquire_failure_)(const void*, wait_status);
        void (*throw_aborted_)(const void*, pool_slot_abort_reason);
        void (*cancel_slot_)(void*, std::size_t) noexcept;
    };
    template <typename owner_type>
    static constexpr operations_type operations{
        [](const void* owner, wait_status status) {
        owner_type::slot_policy::throw_acquire_failure(*static_cast<const owner_type*>(owner), status);
    },
        [](const void* owner, pool_slot_abort_reason reason) {
        owner_type::slot_policy::throw_aborted(*static_cast<const owner_type*>(owner), reason);
    },
        [](void* owner, std::size_t slot) noexcept {
        owner_type::slot_policy::cancel_slot(*static_cast<owner_type*>(owner), slot);
    }
    };

    slot_pool(void* owner, std::size_t slot_count, worker_ref worker, const operations_type& ops);
    [[nodiscard]] std::uint64_t next_cancellation_id(std::size_t slot);

    void* owner_;
    const operations_type& ops_;
    std::size_t slot_count_;
    std::unique_ptr<slot_state[]> slots_;
    pool_lease_scheduler scheduler_;
    std::shared_ptr<worker_cancellation_target<slot_pool>> cancellation_target_;
    std::uint64_t next_cancellation_generation_{0};
};

}  // namespace ruvia::detail
