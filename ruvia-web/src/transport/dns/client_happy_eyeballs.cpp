#include "transport/dns/client_happy_eyeballs.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

happy_eyeballs_endpoint_sequence::happy_eyeballs_endpoint_sequence(const asio::ip::tcp::resolver::results_type& addresses) :
    remaining_(addresses.size()) {
    if (!addresses.empty()) {
        interleaver_.emplace(addresses);
        next_ = interleaver_->next();
    }
}

happy_eyeballs_endpoint_sequence::happy_eyeballs_endpoint_sequence(const asio::ip::tcp::endpoint& literal) noexcept :
    next_(literal),
    remaining_(1) {}

std::size_t happy_eyeballs_endpoint_sequence::remaining_count() const noexcept {
    if (!next_) {
        return 0;
    }
    return has_more_after_next() ? remaining_ : 1;
}

std::optional<asio::ip::tcp::endpoint> happy_eyeballs_endpoint_sequence::take_next() {
    auto current = std::move(next_);
    next_.reset();
    if (!current) {
        return std::nullopt;
    }
    if (remaining_ != 0) {
        --remaining_;
    }
    if (interleaver_) {
        next_ = interleaver_->next();
    }
    return current;
}

operation_deadline happy_eyeballs_endpoint_sequence::wave_deadline(const operation_deadline& bound, std::size_t live_attempts, std::size_t max_concurrent) const noexcept {
    const auto width = (std::max)(max_concurrent, std::size_t{1});
    const auto remaining = remaining_count();
    const auto waves = (remaining + live_attempts + width - 1) / width;
    if (const auto left = bound.remaining()) {
        const auto divisor = static_cast<std::int64_t>((std::min)(waves, static_cast<std::size_t>((std::numeric_limits<std::int64_t>::max)())));
        const auto slice = (std::max)(happy_eyeballs_attempt_delay, *left / (std::max)(divisor, std::int64_t{1}));
        return bound.constrained_by(slice);
    }
    return bound;
}

}  // namespace ruvia::detail

namespace ruvia {

happy_eyeballs_dialer::happy_eyeballs_dialer(const worker_ref& worker, const asio::ip::tcp::socket::executor_type& executor, const asio::ip::tcp::resolver::results_type& addresses) :
    worker_(worker),
    executor_(executor),
    changed_(worker),
    attempts_(),
    operations_(worker) {
    if (addresses.empty()) {
        return;
    }
    attempts_.reserve(addresses.size());
    detail::happy_eyeballs_endpoint_sequence sequence(addresses);
    while (auto endpoint = sequence.take_next()) {
        attempts_.emplace_back(*endpoint);
    }
}

happy_eyeballs_dialer::~happy_eyeballs_dialer() {
    delay_.cancel();
    if (active_ != 0) {
        std::terminate();
    }
}

void happy_eyeballs_dialer::close_active() noexcept {
    for (auto& current : attempts_) {
        if (current.active_ && current.socket_) {
            close_socket(*current.socket_);
            // The completion still retires active_, but no longer owns a socket.
            current.socket_.reset();
        }
    }
}

void happy_eyeballs_dialer::cancel() noexcept {
    if (cancelled_) {
        return;
    }
    cancelled_ = true;
    if (winner_ && attempts_[*winner_].socket_) {
        close_socket(*attempts_[*winner_].socket_);
    }
    winner_.reset();
    delay_.cancel();
    close_active();
    changed_.notify();
}

void happy_eyeballs_dialer::on_connect(std::size_t index, const std::error_code& error) noexcept {
    auto& current = attempts_[index];
    if (!current.active_ || active_ == 0) {
        std::terminate();
    }
    current.active_ = false;
    --active_;
    auto race = detail::happy_eyeballs_race_state{worker_, changed_, delay_, winner_, failure_, launch_ready_, cancelled_};
    if (!error && race.try_win(index)) {
        // The race owner closes and drains all losing attempts.
        return;
    }
    if (error && error != asio::error::operation_aborted) {
        last_error_ = error;
        race.advance_on_failure();
    } else {
        changed_.notify();
    }
    if (current.socket_) {
        close_socket(*current.socket_);
        current.socket_.reset();
    }
}

task<happy_eyeballs_result> happy_eyeballs_dialer::connect() & {
    return operations_.attach(run_race());
}

task<happy_eyeballs_result> happy_eyeballs_dialer::run_race() {
    if (std::exchange(started_, true)) {
        throw std::logic_error("Happy Eyeballs dialer can only connect once");
    }
    if (cancelled_) {
        co_return happy_eyeballs_result{{}, asio::error::operation_aborted};
    }
    if (attempts_.empty()) {
        co_return happy_eyeballs_result{{}, asio::error::host_not_found};
    }

    struct tcp_race_adapter final {
        happy_eyeballs_dialer& dialer_;

        [[nodiscard]] detail::happy_eyeballs_launch_status launch_next() noexcept {
            if (dialer_.next_ == dialer_.attempts_.size()) {
                return detail::happy_eyeballs_launch_status::exhausted;
            }
            const auto index = dialer_.next_++;
            auto& current = dialer_.attempts_[index];
            try {
                current.socket_.emplace(dialer_.executor_);
                current.active_ = true;
                ++dialer_.active_;
                current.socket_->async_connect(current.endpoint_, [&dialer = dialer_, index](const std::error_code& error) noexcept {
                    dialer.on_connect(index, error);
                });
            } catch (...) {
                if (current.active_) {
                    current.active_ = false;
                    --dialer_.active_;
                }
                if (current.socket_) {
                    close_socket(*current.socket_);
                    current.socket_.reset();
                }
                dialer_.failure_ = std::current_exception();
                dialer_.cancel();
                return detail::happy_eyeballs_launch_status::stopped;
            }
            return dialer_.next_ < dialer_.attempts_.size() ? detail::happy_eyeballs_launch_status::launched_more : detail::happy_eyeballs_launch_status::launched_last;
        }
        [[nodiscard]] bool has_more() const noexcept {
            return dialer_.next_ < dialer_.attempts_.size();
        }
        [[nodiscard]] bool has_pending(std::optional<std::size_t>) const noexcept {
            return dialer_.active_ != 0;
        }
        void close_losers(std::optional<std::size_t> keep_winner) noexcept {
            if (!keep_winner && dialer_.winner_ && dialer_.attempts_[*dialer_.winner_].socket_) {
                close_socket(*dialer_.attempts_[*dialer_.winner_].socket_);
            }
            dialer_.close_active();
        }
        [[nodiscard]] bool external_cancelled() const noexcept {
            return dialer_.cancelled_;
        }
        void on_external_cancel() noexcept {
            dialer_.cancel();
        }
    } adapter{*this};

    auto race = detail::happy_eyeballs_race_state{worker_, changed_, delay_, winner_, failure_, launch_ready_, cancelled_};
    co_await race.run(adapter);
    if (failure_) {
        std::rethrow_exception(failure_);
    }
    if (cancelled_) {
        co_return happy_eyeballs_result{{}, asio::error::operation_aborted};
    }
    if (winner_) {
        auto socket = std::move(*attempts_[*winner_].socket_);
        attempts_[*winner_].socket_.reset();
        co_return happy_eyeballs_result{std::move(socket), {}};
    }
    co_return happy_eyeballs_result{{}, last_error_ ? last_error_ : std::error_code(asio::error::host_unreachable)};
}

}  // namespace ruvia
