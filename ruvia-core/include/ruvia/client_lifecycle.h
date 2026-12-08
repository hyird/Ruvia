#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <asio/bind_executor.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop.h"
#include "ruvia/failure_report.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"

namespace ruvia {

enum class client_phase : std::uint8_t {
    fresh,
    connecting,
    connected,
    closing,
    closed,
};

// Composed by an address-stable protocol owner, after its backend and memory.
// Owns the sole standalone-client startup/cancel/retirement chain. Backend
// connect/close/join and the not-ready error are explicit compile-time policies.
// No type erasure, extra sharing, or locking is added to operation admission.
template <typename owner_type>
class client_lifecycle final {
public:
    client_lifecycle(owner_type& owner_value, const event_loop& loop RUVIA_LIFETIMEBOUND, const worker_ref& worker_value RUVIA_LIFETIMEBOUND, client_phase initial = client_phase::fresh) :
        owner_(owner_value),
        loop_(loop),
        worker_(worker_value),
        close_signal_(worker_value),
        phase_(initial) {
        operations_.bind_worker(worker_value);
    }
    client_lifecycle(owner_type&, event_loop&&, const worker_ref&, client_phase = client_phase::fresh) = delete;
    client_lifecycle(owner_type&, const event_loop&&, const worker_ref&, client_phase = client_phase::fresh) = delete;
    client_lifecycle(owner_type&, const event_loop&, worker_ref&&, client_phase = client_phase::fresh) = delete;
    client_lifecycle(owner_type&, const event_loop&, const worker_ref&&, client_phase = client_phase::fresh) = delete;
    client_lifecycle(owner_type&, event_loop&&, worker_ref&&, client_phase = client_phase::fresh) = delete;

    ~client_lifecycle() {
        if (phase_.load(std::memory_order_acquire) != client_phase::closed || !close_complete_ || operations_.has_pending_operations()) {
            std::terminate();
        }
        if (close_failure_ && !close_failure_observed_) {
            report_unhandled_failure("client_lifecycle::close", std::move(close_failure_));
        }
    }

    client_lifecycle(const client_lifecycle&) = delete;
    client_lifecycle& operator=(const client_lifecycle&) = delete;

    [[nodiscard]] static event_loop require_loop(event_loop loop) {
        if (!loop.worker().valid()) {
            throw std::invalid_argument(message(" requires a valid event loop"));
        }
        return loop;
    }

    void bind_stop() {
        std::shared_ptr<owner_type> state;
        try {
            state = owner_.shared_from_this();
            std::weak_ptr<owner_type> weak = state;
            stop_registration_ = loop_.on_stop([weak = std::move(weak)]() -> task<void> {
                return shutdown_if_alive(weak);
            });
        } catch (...) {
            rollback_unpublished(std::move(state));
            throw;
        }
    }

    [[nodiscard]] task<void> connect(operation_options options = {}) {
        return connect_on_worker(owner_.shared_from_this(), std::move(options));
    }

    void require_ready() const {
        require_current(" must be used on its bound event loop");
        if (phase_.load(std::memory_order_acquire) != client_phase::connected) {
            owner_type::throw_not_ready();
        }
    }

    [[nodiscard]] ::ruvia::operation_scope& operation_scope() & noexcept RUVIA_LIFETIMEBOUND {
        return operations_;
    }
    ::ruvia::operation_scope& operation_scope() && = delete;

    [[nodiscard]] stop_token token() const& noexcept {
        return stop_.token();
    }
    stop_token token() const&& = delete;

    void request_close() noexcept {
        stop_.request_stop();
        if (!begin_close()) {
            return;
        }
        if (worker_.is_current()) {
            start_close();
            return;
        }
        try {
            if (!loop_.defer_cleanup([state = owner_.shared_from_this()] {
                state->lifecycle_.start_close();
            }) &&
                phase_.load(std::memory_order_acquire) != client_phase::closed) {
                std::terminate();
            }
        } catch (...) {
            report_unhandled_failure("client_lifecycle::request_close", std::current_exception());
            if (phase_.load(std::memory_order_acquire) != client_phase::closed) {
                std::terminate();
            }
        }
    }

    [[nodiscard]] task<void> shutdown() {
        return shutdown_owned(owner_.shared_from_this(), shutdown_mode::caller);
    }

private:
    enum class shutdown_mode : std::uint8_t { caller,
        retirement };

    class caller_wait_guard final {
    public:
        caller_wait_guard(client_lifecycle& lifecycle, bool active) noexcept :
            lifecycle_(lifecycle),
            active_(active) {
            if (active_) {
                ++lifecycle_.caller_close_waiters_;
            }
        }

        caller_wait_guard(const caller_wait_guard&) = delete;
        caller_wait_guard& operator=(const caller_wait_guard&) = delete;

        ~caller_wait_guard() {
            if (active_) {
                --lifecycle_.caller_close_waiters_;
            }
        }

    private:
        client_lifecycle& lifecycle_;
        bool active_;
    };

    [[nodiscard]] static std::string message(std::string_view suffix) {
        std::string result(owner_type::client_name);
        result.append(" client");
        result.append(suffix);
        return result;
    }

    void require_current(std::string_view suffix) const {
        if (!worker_.is_current()) {
            throw std::logic_error(message(suffix));
        }
    }

    void rollback_unpublished(std::shared_ptr<owner_type> state) noexcept {
        // Registration failed before anyone could start backend work or obtain a
        // capability. There is nothing asynchronous to join.
        (void)begin_close();
        stop_.request_stop();
        if (worker_.is_current()) {
            close_unpublished_on_worker();
            return;
        }
        if (state) {
            try {
                if (loop_.defer_cleanup([state] {
                    state->lifecycle_.close_unpublished_on_worker();
                })) {
                    return;
                }
            } catch (...) {
                report_unhandled_failure("client stop registration rollback", std::current_exception());
            }
        }
        // No worker can take this cleanup. The still-cold backend is destroyed
        // with its unpublished owner; do not invoke its worker-affine API here.
        finish_unpublished_close();
    }

    void close_unpublished_on_worker() noexcept {
        owner_.backend().close_now();
        finish_unpublished_close();
    }

    void finish_unpublished_close() noexcept {
        operations_.close();
        publish_closed();
    }

    // This startup frame retains the client until completion.
    task<void> connect_on_worker([[maybe_unused]] std::shared_ptr<owner_type> owner_lifetime, operation_options options) {
        require_current(" must connect on its bound event loop");
        auto expected = client_phase::fresh;
        if (!phase_.compare_exchange_strong(expected, client_phase::connecting, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (expected == client_phase::closing || expected == client_phase::closed) {
                throw std::runtime_error(message(" closed before connecting"));
            }
            throw std::logic_error(message(" can only connect once"));
        }
        std::exception_ptr failure;
        connecting_ = true;
        try {
            if (stop_.stop_requested() || !worker_.accepting()) {
                throw std::runtime_error(message(" closed before connecting"));
            }
            // Host shutdown closes the backend independently. Linking that
            // stop into user cancellation would misreport closing as cancelled.
            co_await owner_.backend().connect(std::move(options));
            expected = client_phase::connecting;
            if (!phase_.compare_exchange_strong(expected, client_phase::connected, std::memory_order_acq_rel, std::memory_order_acquire)) {
                throw std::runtime_error(message(" stopped while connecting"));
            }
        } catch (...) {
            failure = std::current_exception();
        }
        connecting_ = false;
        close_signal_.notify();
        if (failure) {
            // We may beat a foreign request_close()'s deferred callback even
            // if it already claimed the closing phase. Join the same close in
            // either order and preserve the startup error.
            // A distinct close failure remains available to shutdown().
            const caller_wait_guard waiter_guard(*this, true);
            start_close();
            while (!close_complete_) {
                co_await close_signal_.wait();
            }
            if (close_failure_ && equivalent_failures(close_failure_, failure)) {
                close_failure_observed_ = true;
            }
            std::rethrow_exception(failure);
        }
    }

    [[nodiscard]] bool begin_close() noexcept {
        auto phase = phase_.load(std::memory_order_acquire);
        while (phase != client_phase::closed && phase != client_phase::closing) {
            if (phase_.compare_exchange_weak(phase, client_phase::closing, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] static task<void> shutdown_if_alive(std::weak_ptr<owner_type> weak) {
        if (auto state = weak.lock()) {
            co_await shutdown_owned(std::move(state), shutdown_mode::retirement);
        }
    }

    [[nodiscard]] static task<void> shutdown_owned(std::shared_ptr<owner_type> state_value, shutdown_mode mode) {
        auto& lifecycle = state_value->lifecycle_;
        if (!lifecycle.loop_.worker().is_current()) {
            throw std::logic_error("client shutdown must run on its bound event loop");
        }
        const caller_wait_guard waiter_guard(lifecycle, mode == shutdown_mode::caller);
        // The coroutine frame retains the client until its cleanup completes.
        lifecycle.start_close();
        while (!lifecycle.close_complete_) {
            co_await lifecycle.close_signal_.wait();
        }
        if (mode == shutdown_mode::caller && lifecycle.close_failure_) {
            lifecycle.close_failure_observed_ = true;
            std::rethrow_exception(lifecycle.close_failure_);
        }
    }

    void start_close() noexcept {
        if (!worker_.is_current()) {
            std::terminate();
        }
        (void)begin_close();
        if (close_started_ || close_complete_) {
            return;
        }
        close_started_ = true;
        stop_.request_stop();
        static_assert(noexcept(owner_.backend().close_now()));
        owner_.backend().close_now();
        try {
            ruvia::async_start(close_on_worker(), asio::bind_executor(asio_executor(loop_), [state = owner_.shared_from_this()](std::exception_ptr failure) {
                state->lifecycle_.finish_close(std::move(failure));
            }));
        } catch (...) {
            report_unhandled_failure("client_lifecycle::start_close", std::current_exception());
            std::terminate();
        }
    }

    task<void> close_on_worker() {
        while (connecting_) {
            co_await close_signal_.wait();
        }
        std::exception_ptr failure;
        if constexpr (requires { owner_.backend().join(); }) {
            try {
                co_await owner_.backend().join();
            } catch (...) {
                failure = std::current_exception();
            }
        }
        try {
            co_await operations_.close_and_join();
        } catch (...) {
            auto second = std::current_exception();
            if (failure == nullptr) {
                failure = std::move(second);
            } else if (!equivalent_failures(second, failure)) {
                report_unhandled_failure("client operation scope close", std::move(second));
            }
        }
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
    }

    void finish_close(std::exception_ptr failure) noexcept {
        if (!worker_.is_current() || !close_started_ || close_complete_ || connecting_ || operations_.has_pending_operations()) {
            std::terminate();
        }
        close_failure_ = std::move(failure);
        publish_closed();
        close_signal_.notify();
        if (close_failure_ && caller_close_waiters_ == 0) {
            close_failure_observed_ = true;
            loop_.report_failure(close_failure_);
        }
    }

    void publish_closed() noexcept {
        close_complete_ = true;
        phase_.store(client_phase::closed, std::memory_order_release);
    }

    owner_type& owner_;
    const event_loop& loop_;
    const worker_ref& worker_;
    stop_source stop_;
    worker_signal close_signal_;
    bool close_started_{};
    bool close_complete_{};
    std::exception_ptr close_failure_;
    bool close_failure_observed_{};
    std::size_t caller_close_waiters_{0};
    std::atomic<client_phase> phase_;
    bool connecting_{};
    // Destroy stop registration first to unlink callbacks before invalidating
    // cold operations in operations_.
    ::ruvia::operation_scope operations_;
    event_loop_stop_registration stop_registration_;
};

}  // namespace ruvia
