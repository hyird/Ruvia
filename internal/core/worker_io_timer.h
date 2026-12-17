#pragma once

#include <chrono>
#include <memory>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

class retained_io_lease;

// Non-owning worker-bound capability borrowed from a live retained_io_lease.
class retained_io_token final {
public:
    constexpr retained_io_token() noexcept = default;

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return dispatcher_ != nullptr;
    }

    [[nodiscard]] constexpr bool valid() const noexcept {
        return dispatcher_ != nullptr;
    }

    [[nodiscard]] bool available() const noexcept;
    [[nodiscard]] worker_ref worker() const noexcept;
    [[nodiscard]] bool schedule_timer(worker_timer_registration& timer, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion) const;

private:
    friend class retained_io_lease;

    explicit constexpr retained_io_token(worker_dispatcher* dispatcher) noexcept :
        dispatcher_(dispatcher) {}

    worker_dispatcher* dispatcher_{nullptr};
};

// Scoped worker-bound lease that keeps I/O deadlines and retained blocking
// offloads available between admission close and lease release / finalization.
class retained_io_lease final {
public:
    retained_io_lease() noexcept = default;
    explicit retained_io_lease(const worker_ref& worker);
    ~retained_io_lease() noexcept {
        reset();
    }

    retained_io_lease(const retained_io_lease&) = delete;
    retained_io_lease& operator=(const retained_io_lease&) = delete;

    retained_io_lease(retained_io_lease&& other) noexcept :
        dispatcher_(std::exchange(other.dispatcher_, nullptr)) {}

    retained_io_lease& operator=(retained_io_lease&& other) noexcept {
        if (this != &other) {
            auto incoming = std::exchange(other.dispatcher_, nullptr);
            reset();
            dispatcher_ = std::move(incoming);
        }
        return *this;
    }

    void reset() noexcept;

    [[nodiscard]] explicit operator bool() const noexcept {
        return dispatcher_ != nullptr;
    }

    [[nodiscard]] retained_io_token token() const& noexcept RUVIA_LIFETIMEBOUND {
        return retained_io_token(dispatcher_.get());
    }
    retained_io_token token() const&& = delete;

private:
    std::shared_ptr<worker_dispatcher> dispatcher_;
};

[[nodiscard]] bool retained_io_available(retained_io_token token) noexcept;
[[nodiscard]] worker_ref retained_io_worker(retained_io_token token) noexcept;

// A host with peer dependencies may keep I/O deadlines alive between closing
// admission and finalization. Ordinary timers still stop at admission close.
void keep_io_timers_until_finalize(const worker_ref& worker) noexcept;
[[nodiscard]] bool schedule_io_timer(worker_timer_registration& timer, const worker_ref& worker, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion);
[[nodiscard]] bool schedule_io_timer(worker_timer_registration& timer, retained_io_token retained_io, std::chrono::steady_clock::time_point deadline, move_only_function<void(worker_timer_status) noexcept> completion);

}  // namespace ruvia::detail
