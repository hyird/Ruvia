#include "client/http3/http3_client_internal.h"

#ifdef RUVIA_ENABLE_HTTP3

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/error.hpp>
#include <asio/ip/udp.hpp>

#include "client/exchange/http_client_deadlines.h"
#include "client/exchange/http_client_execution.h"
#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "ruvia/http_client_types.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_timer.h"
#include "transport/dns/client_happy_eyeballs.h"

namespace ruvia::detail {
namespace {

[[noreturn]] void rethrow_http3_selection_failure(std::exception_ptr failure) {
    try {
        std::rethrow_exception(std::move(failure));
    } catch (const client_failure_exception&) {
        throw;
    } catch (const std::system_error&) {
        throw client_failure_exception(make_error_code(http_client_errc::connect_failed), "HTTP/3 endpoint connection failed");
    }
}

}  // namespace

http3_client_connection::address_race::address_race(http_client_pool& pool, http3_client_tls& shared_tls, const http3_client_route& route, std::size_t index) :
    pool_(pool),
    shared_tls_(shared_tls),
    route_(route),
    index_(index),
    resolver_(pool.worker()),
    selection_(1, pool.worker()),
    scheduler_(pool.worker()) {}

void http3_client_connection::address_race::cancel(std::error_code reason) noexcept {
    if (reason_) {
        return;
    }
    reason_ = reason;
    resolver_.cancel();
    if (retained_) {
        retained_->close(reason);
    }
    for (auto& entry : candidates_) {
        if (entry.connection_) {
            entry.connection_->close(reason);
        }
    }
    scheduler_.cancel();
}

void http3_client_connection::address_race::close_losers(std::optional<std::size_t> keep) noexcept {
    for (std::size_t index = 0; index != candidates_.size(); ++index) {
        if (index != keep && candidates_[index].connection_) {
            candidates_[index].connection_->close();
        }
    }
}

bool http3_client_connection::address_race::pending(std::optional<std::size_t> keep) const noexcept {
    for (std::size_t index = 0; index != candidates_.size(); ++index) {
        const auto& entry = candidates_[index];
        if (entry.running_ || (entry.connection_ && index != keep && entry.connection_->io_tasks_ != 0)) {
            return true;
        }
    }
    return false;
}

task<void> http3_client_connection::address_race::run_candidate(std::size_t index, std::string_view host, operation_deadline bound, const bool* abandoned) {
    auto& entry = candidates_[index];
    // A queued candidate may first run after the race has already closed it.
    if (reason_ || scheduler_.winner() || scheduler_.failure()) {
        entry.running_ = false;
        scheduler_.signal().notify();
        co_return;
    }
    auto& connection = *entry.connection_;
    try {
        co_await connection.connect_handshake(host, false, bound, {}, abandoned);
        if (!reason_ && (abandoned == nullptr || !*abandoned)) {
            (void)scheduler_.state().try_win(index);
        }
    } catch (const std::bad_alloc&) {
        scheduler_.failure() = std::current_exception();
        cancel(make_error_code(http_client_errc::io_error));
    } catch (...) {
        last_failure_ = std::current_exception();
        scheduler_.state().advance_on_failure();
    }
    entry.running_ = false;
    scheduler_.signal().notify();
}

struct http3_client_connection::address_race::adapter final {
    address_race& race_;
    happy_eyeballs_endpoint_sequence& sequence_;
    std::unique_ptr<session>& retained_;
    std::string_view host_;
    const operation_deadline& bound_;
    const stop_token& stop_;
    http_client_response_state& response_;

    [[nodiscard]] happy_eyeballs_launch_status launch_next() {
        if (sequence_.empty()) {
            return happy_eyeballs_launch_status::exhausted;
        }
        const auto target = *sequence_.peek();
        const asio::ip::udp::endpoint udp_endpoint(target.address(), target.port());
        for (std::size_t index = 0; index != race_.candidates_.size(); ++index) {
            auto& entry = race_.candidates_[index];
            if (entry.running_ || (entry.connection_ && entry.connection_->io_tasks_ != 0)) {
                continue;
            }
            if (entry.connection_) {
                entry.connection_->race_signal_ = nullptr;
                entry.connection_.reset();
            }
            if (retained_ && (!retained_->connect_endpoint_ || *retained_->connect_endpoint_ == udp_endpoint)) {
                race_.retained_ = nullptr;
                entry.connection_ = std::move(retained_);
            } else {
                entry.connection_ = std::make_unique<session>(race_.pool_, nullptr, race_.shared_tls_, race_.route_, race_.index_);
            }
            entry.connection_->connect_endpoint_ = udp_endpoint;
            entry.connection_->race_signal_ = &race_.scheduler_.signal();
            std::size_t live = 0;
            for (const auto& other : race_.candidates_) {
                live += other.running_;
            }
            const auto candidate_bound = sequence_.wave_deadline(bound_, live, race_.candidates_.size());
            entry.running_ = true;
            try {
                race_.pool_.tasks().spawn(race_.run_candidate(index, host_, candidate_bound, &response_.flags_.abandoned_));
            } catch (...) {
                entry.running_ = false;
                entry.connection_->close();
                throw;
            }
            (void)sequence_.take_next();
            return sequence_.empty() ? happy_eyeballs_launch_status::launched_last : happy_eyeballs_launch_status::launched_more;
        }
        return happy_eyeballs_launch_status::slots_full;
    }
    [[nodiscard]] bool has_more() const noexcept {
        return !sequence_.empty();
    }
    [[nodiscard]] bool has_pending(std::optional<std::size_t> keep) const noexcept {
        return race_.pending(keep);
    }
    void close_losers(std::optional<std::size_t> keep) noexcept {
        race_.close_losers(keep);
    }
    [[nodiscard]] bool external_cancelled() const noexcept {
        return race_.reason_.has_value() || race_.retired_ || response_.flags_.abandoned_ || stop_.stop_requested();
    }
    void on_external_cancel() noexcept {
        race_.cancel(race_.retired_ ? make_error_code(http_client_errc::closing) : std::make_error_code(std::errc::operation_canceled));
    }
};

task<std::unique_ptr<http3_client_connection::session>> http3_client_connection::address_race::retire_session(std::unique_ptr<session>& active_session, stop_token stop, const http_client_response_state& response) {
    if (!active_session) {
        co_return nullptr;
    }
    active_session->race_signal_ = &scheduler_.signal();
    // Closing the socket does not retire an exchange suspended on a worker
    // signal. Its stream owner must detach before the session can be moved.
    while (!active_session->streams_.empty() && !reason_ && !response.flags_.abandoned_) {
        co_await scheduler_.signal().wait();
    }
    if (reason_ || response.flags_.abandoned_ || stop.stop_requested()) {
        active_session->race_signal_ = nullptr;
        throw client_failure_exception(retired_ ? make_error_code(http_client_errc::closing) : reason_.value_or(std::make_error_code(std::errc::operation_canceled)), "HTTP/3 endpoint selection stopped");
    }
    retained_ = active_session.get();
    active_session->close();
    while (active_session->io_tasks_ != 0 || active_session->borrowed_operations_ != 0) {
        co_await scheduler_.signal().wait();
    }
    active_session->race_signal_ = nullptr;
    active_session->reset_transport();
    active_session->owner_connection_ = nullptr;
    co_return std::move(active_session);
}

task<void> http3_client_connection::address_race::resolve_and_run(std::string_view host, std::uint16_t port, std::unique_ptr<session>& retained, const operation_deadline& bound, client_request_execution& execution) {
    auto resolved = co_await pool_.resolve_addresses(host, port_number(port), resolver_, bound, execution);
    if (reason_) {
        throw client_failure_exception(*reason_, "HTTP/3 resolution stopped");
    }
    if (resolved.error_ || (!resolved.literal_ && resolved.addresses_.empty())) {
        if (bound.expired() || resolved.error_ == asio::error::timed_out) {
            throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP/3 DNS resolution timed out");
        }
        if (!pool_.worker().accepting() && resolved.error_ == asio::error::operation_aborted) {
            throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 client is closing");
        }
        if (resolved.error_ == asio::error::no_buffer_space) {
            throw client_failure_exception(make_error_code(http_client_errc::queue_full), "HTTP/3 DNS resolution queue full");
        }
        throw client_failure_exception(make_error_code(http_client_errc::resolve_failed), "HTTP/3 DNS resolution failed");
    }
    std::optional<happy_eyeballs_endpoint_sequence> sequence;
    if (resolved.literal_) {
        sequence.emplace(*resolved.literal_);
    } else {
        sequence.emplace(resolved.addresses_);
    }
    adapter race_adapter{*this, *sequence, retained, host, bound, execution.stop_, execution.response_};
    auto race_state = scheduler_.state();
    co_await race_state.run(race_adapter);
}

void http3_client_connection::address_race::finalize_selection(http3_client_connection& owner, std::unique_ptr<session>& active_session, std::unique_ptr<session>& retained, std::chrono::steady_clock::time_point selection_started, std::exception_ptr failure, stop_token stop, const http_client_response_state& response) {
    retained_ = nullptr;
    const auto winner = scheduler_.winner();
    for (std::size_t index = 0; index != candidates_.size(); ++index) {
        auto& entry = candidates_[index];
        if (entry.connection_) {
            entry.connection_->race_signal_ = nullptr;
        }
        if (index == winner) {
            active_session = std::move(entry.connection_);
            active_session->owner_connection_ = &owner;
            active_session->connect_duration_ = (std::max)(std::chrono::steady_clock::duration{}, std::chrono::steady_clock::now() - selection_started - active_session->tls_duration_);
        } else {
            entry.connection_.reset();
        }
    }
    scheduler_.winner().reset();
    const auto restore_retained = [&]() noexcept {
        if (!active_session && retained) {
            retained->owner_connection_ = &owner;
            active_session = std::move(retained);
        }
    };
    if (scheduler_.failure()) {
        restore_retained();
        rethrow_http3_selection_failure(scheduler_.failure());
    }
    if (reason_ || retired_ || response.flags_.abandoned_ || stop.stop_requested()) {
        restore_retained();
        throw client_failure_exception(retired_ ? make_error_code(http_client_errc::closing) : reason_.value_or(std::make_error_code(std::errc::operation_canceled)), "HTTP/3 endpoint selection stopped");
    }
    if (failure) {
        restore_retained();
        rethrow_http3_selection_failure(std::move(failure));
    }
    if (!active_session) {
        restore_retained();
        if (last_failure_) {
            rethrow_http3_selection_failure(last_failure_);
        }
        throw client_failure_exception(make_error_code(http_client_errc::connect_failed), "no HTTP/3 endpoint completed its handshake");
    }
}

task<void> http3_client_connection::select_endpoint(bool allow_early, client_request_execution& execution) {
    auto& deadlines = execution.deadlines_;
    const auto& stop = execution.stop_;
    auto& response = execution.response_;
    auto& race = *race_;
    const std::string_view host = route_.host_;
    const auto port = route_.port_;
    auto acquired = co_await race.selection_.acquire({.timeout_ = deadlines.active_deadline().timeout(), .stop_token_ = stop});
    if (!acquired.has_value()) {
        throw_http_client_wait_failure(acquired.status(), "HTTP/3 endpoint selection");
    }
    if (race.retired_) {
        throw client_failure_exception(make_error_code(http_client_errc::closing), "HTTP/3 client is retired");
    }
    if (response.flags_.abandoned_ || stop.stop_requested()) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP/3 endpoint selection cancelled");
    }
    if (session_ && session_->usable()) {
        co_return;
    }
    unlink_idle();
    if (session_ && session_->streams_.empty() && allow_early && race.pool_.config().http3_.enable_early_data_) {
        if (const auto* ticket = tls_.find(route_); ticket != nullptr && ticket->session_ && ticket->endpoint_) {
            session_->connect_endpoint_ = *ticket->endpoint_;
            co_return;
        }
    }
    race.selecting_ = true;
    struct selecting_guard final {
        http_client_pool& pool_;
        bool& selecting_;
        ~selecting_guard() noexcept {
            selecting_ = false;
            pool_.admission_changed();
        }
    } selecting_scope{pool_, race.selecting_};
    race.reason_.reset();
    race.last_failure_ = nullptr;
    race.scheduler_.reset();
    const auto cancel_race = [&race]() noexcept {
        race.cancel(std::make_error_code(std::errc::operation_canceled));
    };
    http_client_response_cancellation cancellation(response, cancel_race);
    cancellation.arm(stop);
    worker_timer_registration deadline_timer;
    const auto arm_timeout = [&](const operation_deadline& bound) {
        if (const auto deadline = bound.deadline()) {
            if (!deadline_timer.schedule(race.pool_.worker(), *deadline, [&race](worker_timer_status outcome) noexcept {
                race.cancel(outcome == worker_timer_status::expired ? std::make_error_code(std::errc::timed_out) : make_error_code(http_client_errc::closing));
            })) {
                throw_http_client_wait_failure(wait_status::worker_stopping, "HTTP/3 endpoint selection");
            }
        }
    };
    std::chrono::steady_clock::time_point selection_started{};
    std::unique_ptr<session> retained;
    std::exception_ptr failure;
    try {
        if (session_ && (!session_->streams_.empty() || session_->io_tasks_ != 0 || session_->borrowed_operations_ != 0)) {
            arm_timeout(deadlines.active_deadline());
        }
        retained = co_await race.retire_session(session_, stop, response);
        deadline_timer.cancel();
        if (race.reason_) {
            throw client_failure_exception(*race.reason_, "HTTP/3 endpoint selection stopped");
        }
        selection_started = std::chrono::steady_clock::now();
        const auto& bound = deadlines.begin_connect();
        arm_timeout(bound);
        co_await race.resolve_and_run(host, port, retained, bound, execution);
    } catch (...) {
        failure = std::current_exception();
        race.scheduler_.winner().reset();
    }
    race.scheduler_.cancel_delay();
    deadline_timer.cancel();
    race.finalize_selection(*this, session_, retained, selection_started, std::move(failure), stop, response);
    deadlines.begin_acquire();
}

}  // namespace ruvia::detail

#endif
