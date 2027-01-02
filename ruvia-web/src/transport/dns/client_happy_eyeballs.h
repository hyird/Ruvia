#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <utility>

#include <asio/ip/tcp.hpp>

#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "transport/dns/dns_resolver.h"

namespace ruvia::detail {

// Outcome of asking a transport adapter to launch the next Happy Eyeballs attempt.
enum class happy_eyeballs_launch_status : std::uint8_t {
    // Launched an attempt and more candidate endpoints remain; arm the stagger delay.
    launched_more,
    // Launched the final candidate endpoint; no stagger delay needed.
    launched_last,
    // More endpoints remain, but every concurrent candidate slot is busy.
    slots_full,
    // No candidate endpoints remain to launch.
    exhausted,
    // Launch encountered a terminal error or cancellation; stop racing.
    stopped,
};

// RFC 8305 §4 endpoint cursor over either a single numeric IP literal or a DNS
// resolver result set, interleaving IPv6/IPv4 families and deduplicating
// endpoints without heap allocation.
class happy_eyeballs_endpoint_sequence final {
public:
    explicit happy_eyeballs_endpoint_sequence(const asio::ip::tcp::resolver::results_type& addresses RUVIA_LIFETIMEBOUND);
    explicit happy_eyeballs_endpoint_sequence(const asio::ip::tcp::endpoint& literal) noexcept;
    happy_eyeballs_endpoint_sequence(asio::ip::tcp::resolver::results_type&&) = delete;
    happy_eyeballs_endpoint_sequence(const asio::ip::tcp::resolver::results_type&&) = delete;
    happy_eyeballs_endpoint_sequence(const happy_eyeballs_endpoint_sequence&) = delete;
    happy_eyeballs_endpoint_sequence& operator=(const happy_eyeballs_endpoint_sequence&) = delete;

    [[nodiscard]] bool empty() const noexcept {
        return !next_.has_value();
    }
    [[nodiscard]] const std::optional<asio::ip::tcp::endpoint>& peek() const noexcept {
        return next_;
    }
    [[nodiscard]] bool has_more_after_next() const noexcept {
        return interleaver_ && interleaver_->has_next();
    }
    [[nodiscard]] std::size_t remaining_count() const noexcept;
    [[nodiscard]] std::optional<asio::ip::tcp::endpoint> take_next();

    // Divides `bound` across remaining concurrent attempt waves of width
    // `max_concurrent`, keeping at least the RFC 8305 attempt delay per wave.
    [[nodiscard]] operation_deadline wave_deadline(const operation_deadline& bound, std::size_t live_attempts, std::size_t max_concurrent) const noexcept;

private:
    std::optional<address_family_interleaver<asio::ip::tcp::resolver::results_type>> interleaver_;
    std::optional<asio::ip::tcp::endpoint> next_;
    std::size_t remaining_{0};
};

// Transport-agnostic RFC 8305 §4-5 Happy Eyeballs race scheduler shared by TCP
// (happy_eyeballs_dialer) and QUIC/HTTP/3 (http3_client_connection).
// Owns no transport resources; binds to the caller's race state fields and
// drives staggered launching, fast-fail advancement, winner selection, and
// loser cancellation/drain through the transport adapter.
struct happy_eyeballs_race_state final {
    const worker_ref& worker_;
    worker_signal& changed_;
    worker_timer_registration& delay_;
    std::optional<std::size_t>& winner_;
    std::exception_ptr& failure_;
    bool& launch_ready_;
    bool& cancelled_;

    // Schedules the next attempt at its stagger or fast-failure deadline.
    // Calls `on_cancel()` if the timer fails to schedule or the worker stops.
    template <typename on_cancel_type>
    void schedule_launch(std::chrono::steady_clock::time_point deadline, on_cancel_type&& on_cancel) noexcept {
        if (cancelled_ || winner_ || launch_ready_) {
            return;
        }
        delay_.cancel();
        try {
            if (schedule_io_timer(delay_, worker_, deadline, [this, on_cancel](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::cancelled) {
                    on_cancel();
                    return;
                }
                launch_ready_ = true;
                changed_.notify();
            })) {
                return;
            }
        } catch (...) {
            if (!failure_) {
                failure_ = std::current_exception();
            }
        }
        on_cancel();
    }

    // Bypass the normal stagger after a fast failure. The race loop still
    // enforces the minimum spacing between launches on every transport.
    void advance_on_failure() noexcept {
        if (!cancelled_ && !winner_) {
            delay_.cancel();
            launch_ready_ = true;
        }
        changed_.notify();
    }

    // Claims victory for attempt `index` if no winner or cancellation won first.
    [[nodiscard]] bool try_win(std::size_t index) noexcept {
        if (cancelled_ || failure_ || winner_) {
            return false;
        }
        winner_ = index;
        delay_.cancel();
        changed_.notify();
        return true;
    }

    // Drives the RFC 8305 race loop until a winner connects, cancellation or
    // fatal failure occurs, or all candidates fail; then closes every loser
    // and waits until every non-winning attempt has drained.
    //
    // Adapter contract:
    //   launch_next() -> happy_eyeballs_launch_status
    //   has_more() const noexcept -> bool
    //   has_pending(std::optional<std::size_t> keep_winner) const noexcept -> bool
    //   close_losers(std::optional<std::size_t> keep_winner) noexcept
    //   external_cancelled() const noexcept -> bool
    //   on_external_cancel() noexcept
    template <typename adapter_type>
    [[nodiscard]] task<void> run(adapter_type& adapter) & {
        using clock = std::chrono::steady_clock;
        constexpr std::chrono::milliseconds minimum_delay{10};  // RFC 8305 §5.
        std::optional<clock::time_point> earliest_launch;
        const auto on_cancel = [&adapter]() noexcept {
            adapter.on_external_cancel();
        };
        launch_ready_ = true;
        try {
            while (!winner_ && !cancelled_ && !failure_) {
                if (adapter.external_cancelled()) {
                    adapter.on_external_cancel();
                    break;
                }
                if (launch_ready_) {
                    launch_ready_ = false;
                    if (earliest_launch && clock::now() < *earliest_launch) {
                        schedule_launch(*earliest_launch, on_cancel);
                    } else {
                        const auto status = adapter.launch_next();
                        if (status == happy_eyeballs_launch_status::launched_more) {
                            const auto launched_at = clock::now();
                            earliest_launch = deadline_after(launched_at, minimum_delay);
                            schedule_launch(deadline_after(launched_at, happy_eyeballs_attempt_delay), on_cancel);
                        } else if (status == happy_eyeballs_launch_status::slots_full) {
                            launch_ready_ = true;
                        } else if (status == happy_eyeballs_launch_status::stopped) {
                            break;
                        }
                    }
                }
                if (winner_ || cancelled_ || failure_) {
                    break;
                }
                if (!adapter.has_more() && !adapter.has_pending(std::nullopt)) {
                    break;
                }
                co_await changed_.wait();
            }
        } catch (...) {
            if (!failure_) {
                failure_ = std::current_exception();
            }
            winner_.reset();
        }
        delay_.cancel();
        // Closing a QUIC candidate notifies changed_ itself. Only issue closes
        // on entry and when a retained winner is revoked, never on every wake.
        if (!cancelled_) {
            // An explicit cancellation already closed every candidate.
            adapter.close_losers(winner_);
        }
        while (winner_ && !cancelled_ && !failure_ && !adapter.external_cancelled()) {
            if (!adapter.has_pending(winner_)) {
                co_return;
            }
            co_await changed_.wait();
        }
        if (winner_) {
            adapter.close_losers(std::nullopt);
            winner_.reset();
        }
        while (adapter.has_pending(std::nullopt)) {
            co_await changed_.wait();
        }
    }

    template <typename adapter_type>
    task<void> run(adapter_type&) && = delete;
};

// Owning Happy Eyeballs race scheduler for transports (such as HTTP/3) that
// reuse one scheduler across sequential endpoint selections.
class happy_eyeballs_race_scheduler final {
public:
    explicit happy_eyeballs_race_scheduler(const worker_ref& worker) :
        worker_(worker),
        changed_(worker) {}
    happy_eyeballs_race_scheduler(worker_ref&&) = delete;
    happy_eyeballs_race_scheduler(const happy_eyeballs_race_scheduler&) = delete;
    happy_eyeballs_race_scheduler& operator=(const happy_eyeballs_race_scheduler&) = delete;

    void reset() noexcept {
        delay_.cancel();
        winner_.reset();
        failure_ = nullptr;
        launch_ready_ = false;
        cancelled_ = false;
    }

    void cancel() noexcept {
        cancelled_ = true;
        winner_.reset();
        delay_.cancel();
        changed_.notify();
    }

    [[nodiscard]] happy_eyeballs_race_state state() noexcept {
        return {worker_, changed_, delay_, winner_, failure_, launch_ready_, cancelled_};
    }

    [[nodiscard]] worker_signal& signal() noexcept {
        return changed_;
    }
    [[nodiscard]] std::optional<std::size_t>& winner() noexcept {
        return winner_;
    }
    [[nodiscard]] const std::optional<std::size_t>& winner() const noexcept {
        return winner_;
    }
    [[nodiscard]] std::exception_ptr& failure() noexcept {
        return failure_;
    }
    [[nodiscard]] bool cancelled() const noexcept {
        return cancelled_;
    }
    void cancel_delay() noexcept {
        delay_.cancel();
    }

private:
    const worker_ref& worker_;
    worker_signal changed_;
    std::optional<std::size_t> winner_;
    std::exception_ptr failure_;
    bool launch_ready_{false};
    bool cancelled_{false};
    worker_timer_registration delay_;
};

}  // namespace ruvia::detail
