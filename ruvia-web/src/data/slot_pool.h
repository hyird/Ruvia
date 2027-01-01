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

// Physical leases and per-slot abort reasons. Transport waits own their
// timers; neither a deadline nor a driver handle belongs to a lease.
class slot_pool final {
public:
    template <typename owner_type>
    slot_pool(owner_type& owner RUVIA_LIFETIMEBOUND, std::size_t slot_count, worker_ref worker) :
        slot_pool(std::addressof(owner), slot_count, std::move(worker), owner_binding<owner_type>::operations) {}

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
        [[nodiscard]] pool_lease await_resume();

    private:
        const slot_pool& pool_;
        pool_lease_acquire_operation acquire_;
    };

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
        void cancel() noexcept;

        slot_pool& pool_;
        std::size_t slot_;
        worker_cancellation_registration registration_;
    };

    void reset_abort(std::size_t slot) noexcept;
    [[nodiscard]] bool aborted(std::size_t slot) const noexcept;
    void throw_if_aborted(std::size_t slot) const;
    void require_active(bool stop_requested) const;

private:
    template <typename, typename, std::size_t>
    friend class pipeline_admission;

    struct operations_type final {
        void (*throw_acquire_timeout_)(const void*);
        void (*throw_aborted_)(const void*, pool_slot_abort_reason);
        void (*cancel_slot_)(void*, std::size_t) noexcept;
    };
    template <typename owner_type>
    struct owner_binding final {
        static void throw_acquire_timeout(const void* owner) {
            owner_type::slot_policy::throw_acquire_timeout(*static_cast<const owner_type*>(owner));
        }
        static void throw_aborted(const void* owner, pool_slot_abort_reason reason) {
            owner_type::slot_policy::throw_aborted(*static_cast<const owner_type*>(owner), reason);
        }
        static void cancel_slot(void* owner, std::size_t slot) noexcept {
            owner_type::slot_policy::cancel_slot(*static_cast<owner_type*>(owner), slot);
        }

        static constexpr operations_type operations{&throw_acquire_timeout, &throw_aborted, &cancel_slot};
    };

    slot_pool(void* owner, std::size_t slot_count, worker_ref worker, const operations_type& ops);
    [[noreturn]] void throw_acquire_failure(wait_status status) const;
    [[noreturn]] void throw_aborted(pool_slot_abort_reason reason) const;

    void* owner_;
    const operations_type& ops_;
    std::size_t slot_count_;
    std::unique_ptr<pool_slot_abort_reason[]> abort_reasons_;
    pool_lease_scheduler scheduler_;
};

}  // namespace ruvia::detail
