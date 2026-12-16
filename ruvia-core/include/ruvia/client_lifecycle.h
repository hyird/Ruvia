#pragma once

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/capability_scope.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/failure_report.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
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

template <typename owner_type>
concept client_lifecycle_owner = requires(owner_type& owner, operation_options options) {
    { std::string_view(owner_type::client_name) };
    owner_type::throw_not_ready();
    { owner.shared_from_this() } -> std::same_as<std::shared_ptr<owner_type>>;
    requires(!requires { owner.backend().connect(std::move(options)); } || requires { { owner.backend().connect(std::move(options)) } -> std::same_as<task<void>>; });
    { owner.backend().close_now() } noexcept;
    requires(!requires { owner.backend().join(); } || requires { { owner.backend().join() } -> std::same_as<task<void>>; });
    requires(!requires { owner.backend().join_after_operations(); } || requires { { owner.backend().join_after_operations() } -> std::same_as<task<void>>; });
};

// Composed by an address-stable protocol owner, after its backend and memory.
// Owns the sole standalone-client startup/cancel/retirement chain. Backend
// connect/close/join and the not-ready error are explicit compile-time policies.
// No type erasure, extra sharing, or locking is added to operation admission.
template <typename owner_type>
class client_lifecycle final {
public:
    client_lifecycle(owner_type& owner_value RUVIA_LIFETIMEBOUND, const event_loop_ref& loop RUVIA_LIFETIMEBOUND, client_phase initial = client_phase::fresh) :
        owner_(owner_value),
        loop_(loop),
        worker_(require_valid_worker(loop_)),
        close_signal_(worker_),
        phase_(validate_initial_phase(initial)),
        operations_(worker_) {
        static_assert(check_owner_contract(), "owner_type must satisfy client_lifecycle_owner requirements");
        if (initial != client_phase::closed) {
            bind_stop();
        } else {
            // There is no stop callback or other observer before construction returns.
            operations_.close();
        }
    }
    client_lifecycle(owner_type&, event_loop_ref&&, client_phase = client_phase::fresh) = delete;
    client_lifecycle(owner_type&, const event_loop_ref&&, client_phase = client_phase::fresh) = delete;

    ~client_lifecycle() {
        if (phase_.load(std::memory_order_acquire) == lifecycle_state::fresh) {
            finish_unpublished_close();
        }
        if (phase_.load(std::memory_order_acquire) != lifecycle_state::closed || operations_.has_pending_operations()) {
            std::terminate();
        }
        if (close_failure_ && !close_failure_observed_) {
            report_unhandled_failure("client_lifecycle::close", std::move(close_failure_));
        }
    }

    client_lifecycle(const client_lifecycle&) = delete;
    client_lifecycle& operator=(const client_lifecycle&) = delete;
    client_lifecycle(client_lifecycle&&) = delete;
    client_lifecycle& operator=(client_lifecycle&&) = delete;

    [[nodiscard]] static event_loop_ref require_loop(event_loop_ref loop) {
        if (!loop.worker().valid()) {
            throw std::invalid_argument(message(" requires a valid event loop"));
        }
        return loop;
    }

    [[nodiscard]] task<void> connect(operation_options options = {})
        requires requires(owner_type& owner, operation_options opts) {
            { owner.backend().connect(std::move(opts)) } -> std::same_as<task<void>>;
        }
    {
        return connect_on_worker(owner_.shared_from_this(), std::move(options));
    }

    void require_ready() const {
        require_current(" must be used on its bound event loop");
        if (phase_.load(std::memory_order_acquire) != lifecycle_state::connected) {
            owner_type::throw_not_ready();
        }
    }

    [[nodiscard]] ::ruvia::capability_scope& capability_scope() & noexcept RUVIA_LIFETIMEBOUND {
        auto phase = phase_.load(std::memory_order_acquire);
        while (phase == lifecycle_state::fresh) {
            if (phase_.compare_exchange_weak(phase, lifecycle_state::fresh_scope_exposed, std::memory_order_acq_rel, std::memory_order_acquire)) {
                break;
            }
        }
        if (phase == lifecycle_state::closing_unpublished) {
            phase_.wait(lifecycle_state::closing_unpublished, std::memory_order_acquire);
        }
        return operations_;
    }
    ::ruvia::capability_scope& capability_scope() && = delete;

    [[nodiscard]] stop_token token() const& {
        return stop_.token();
    }
    stop_token token() const&& = delete;

    void request_stop() noexcept {
        stop_.request_stop();
        const bool current = worker_.is_current();
        const auto claimed = begin_close(current ? lifecycle_state::closing : lifecycle_state::closing_unpublished);
        if (!claimed.has_value()) {
            return;
        }
        if (current) {
            start_close();
            return;
        }
        if (*claimed == lifecycle_state::closing_unpublished) {
            finish_unpublished_close();
            return;
        }
        try {
            if (loop_.defer_cleanup([this, state = owner_.shared_from_this()] {
                start_close();
            })) {
                return;
            }
            if (phase_.load(std::memory_order_acquire) != lifecycle_state::closed) {
                std::terminate();
            }
        } catch (...) {
            report_unhandled_failure("client_lifecycle::request_stop", std::current_exception());
            if (phase_.load(std::memory_order_acquire) != lifecycle_state::closed) {
                std::terminate();
            }
        }
    }

    [[nodiscard]] task<void> shutdown() {
        return shutdown_owned(owner_.shared_from_this(), shutdown_mode::caller);
    }

private:
    static constexpr bool check_owner_contract() noexcept {
        return requires(owner_type& owner, operation_options options) {
            { std::string_view(owner_type::client_name) };
            owner_type::throw_not_ready();
            { owner.shared_from_this() } -> std::same_as<std::shared_ptr<owner_type>>;
            requires(!requires { owner.backend().connect(std::move(options)); } || requires { { owner.backend().connect(std::move(options)) } -> std::same_as<task<void>>; });
            { owner.backend().close_now() } noexcept;
            requires(!requires { owner.backend().join(); } || requires { { owner.backend().join() } -> std::same_as<task<void>>; });
            requires(!requires { owner.backend().join_after_operations(); } || requires { { owner.backend().join_after_operations() } -> std::same_as<task<void>>; });
        };
    }

    // Exposing a fresh scope competes atomically with claiming an empty,
    // off-worker close. Only the winner can touch the scope until publication.
    enum class lifecycle_state : std::uint8_t {
        fresh,
        fresh_scope_exposed,
        connecting,
        connected,
        closing,
        closing_unpublished,
        closed,
    };

    enum class shutdown_mode : std::uint8_t {
        caller,
        retirement,
    };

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

    [[nodiscard]] static const worker_ref& require_valid_worker(const event_loop_ref& loop) {
        if (!loop.worker().valid()) {
            throw std::invalid_argument(message(" requires a valid event loop"));
        }
        return loop.worker();
    }

    [[nodiscard]] static lifecycle_state validate_initial_phase(client_phase initial) {
        switch (initial) {
            case client_phase::fresh:
                return lifecycle_state::fresh;
            case client_phase::connected:
                return lifecycle_state::connected;
            case client_phase::closed:
                return lifecycle_state::closed;
            default:
                throw std::invalid_argument(message(" initial phase cannot be connecting or closing"));
        }
    }

    void bind_stop() {
        std::shared_ptr<owner_type> state;
        try {
            state = owner_.shared_from_this();
            std::weak_ptr<owner_type> weak = state;
            // The loop publishes the callback only after registration can no
            // longer fail. The worker does not use stop_registration_.
            stop_registration_ = loop_.on_stop([this, weak = std::move(weak)]() -> task<void> {
                return shutdown_if_alive(this, weak);
            });
        } catch (...) {
            rollback_unpublished(std::move(state));
            throw;
        }
    }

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
        // Registration failed during construction before anything was published.
        // Never capture `this` in deferred cleanup because unwinding throws out
        // of the constructor and destroys this object.
        stop_.request_stop();
        if (worker_.is_current()) {
            owner_.backend().close_now();
            finish_unpublished_close();
            return;
        }
        if (state) {
            try {
                (void)loop_.defer_cleanup([state = std::move(state)] {
                    state->backend().close_now();
                });
            } catch (...) {
                report_unhandled_failure("client stop registration rollback", std::current_exception());
            }
        }
        finish_unpublished_close();
    }

    void finish_unpublished_close() noexcept {
        operations_.close();
        stop_registration_.reset();
        phase_.store(lifecycle_state::closed, std::memory_order_release);
        phase_.notify_all();
    }

    // This startup frame retains the client until completion.
    task<void> connect_on_worker([[maybe_unused]] std::shared_ptr<owner_type> owner_lifetime, operation_options options) {
        require_current(" must connect on its bound event loop");
        auto expected = phase_.load(std::memory_order_acquire);
        for (;;) {
            if (expected == lifecycle_state::fresh || expected == lifecycle_state::fresh_scope_exposed) {
                if (phase_.compare_exchange_weak(expected, lifecycle_state::connecting, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    break;
                }
            } else if (expected == lifecycle_state::closing || expected == lifecycle_state::closing_unpublished || expected == lifecycle_state::closed) {
                throw std::runtime_error(message(" closed before connecting"));
            } else {
                throw std::logic_error(message(" can only connect once"));
            }
        }
        std::exception_ptr failure;
        connecting_ = true;
        try {
            if (stop_.stop_requested() || !worker_.accepting()) {
                throw std::runtime_error(message(" closed before connecting"));
            }
            // Host shutdown closes the backend independently. Linking that
            // stop into user cancellation would misreport closing as cancelled.
            if constexpr (requires { owner_.backend().connect(std::move(options)); }) {
                co_await owner_.backend().connect(std::move(options));
            }
            expected = lifecycle_state::connecting;
            if (!phase_.compare_exchange_strong(expected, lifecycle_state::connected, std::memory_order_acq_rel, std::memory_order_acquire)) {
                throw std::runtime_error(message(" stopped while connecting"));
            }
        } catch (...) {
            failure = std::current_exception();
        }
        connecting_ = false;
        close_signal_.notify();
        if (failure) {
            // We may beat a foreign request_stop()'s deferred callback even
            // if it already claimed the closing phase. Join the same close in
            // either order and preserve the startup error.
            // A distinct close failure remains available to shutdown().
            const caller_wait_guard waiter_guard(*this, true);
            start_close();
            while (phase_.load(std::memory_order_acquire) != lifecycle_state::closed) {
                co_await close_signal_.wait();
            }
            if (close_failure_ && equivalent_failures(close_failure_, failure)) {
                close_failure_observed_ = true;
            }
            std::rethrow_exception(failure);
        }
    }

    [[nodiscard]] std::optional<lifecycle_state> begin_close(lifecycle_state fresh_close) noexcept {
        auto phase = phase_.load(std::memory_order_acquire);
        while (phase != lifecycle_state::closed && phase != lifecycle_state::closing && phase != lifecycle_state::closing_unpublished) {
            const auto next = phase == lifecycle_state::fresh ? fresh_close : lifecycle_state::closing;
            if (phase_.compare_exchange_weak(phase, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return next;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] static task<void> shutdown_if_alive(client_lifecycle* self, std::weak_ptr<owner_type> weak) {
        if (auto state = weak.lock()) {
            co_await self->shutdown_owned(std::move(state), shutdown_mode::retirement);
        }
    }

    [[nodiscard]] task<void> shutdown_owned([[maybe_unused]] std::shared_ptr<owner_type> state_value, shutdown_mode mode) {
        if (!loop_.worker().is_current()) {
            throw std::logic_error("client shutdown must run on its bound event loop");
        }
        const caller_wait_guard waiter_guard(*this, mode == shutdown_mode::caller);
        // The coroutine frame retains the client until its cleanup completes.
        start_close();
        while (phase_.load(std::memory_order_acquire) != lifecycle_state::closed) {
            co_await close_signal_.wait();
        }
        if (mode == shutdown_mode::caller && close_failure_) {
            close_failure_observed_ = true;
            std::rethrow_exception(close_failure_);
        }
    }

    void start_close() noexcept {
        if (!worker_.is_current()) {
            std::terminate();
        }
        (void)begin_close(lifecycle_state::closing);
        // A foreign close of an unexposed fresh scope never needs the worker.
        // It publishes closed before unregistering from the event loop.
        const auto phase = phase_.load(std::memory_order_acquire);
        if (phase == lifecycle_state::closing_unpublished) {
            phase_.wait(lifecycle_state::closing_unpublished, std::memory_order_acquire);
            return;
        }
        if (phase == lifecycle_state::closed || close_started_) {
            return;
        }
        close_started_ = true;
        stop_.request_stop();
        static_assert(noexcept(owner_.backend().close_now()));
        owner_.backend().close_now();
        try {
            detail::root_task_state<void>::launch_worker_task(worker_, close_on_worker(), [this, state = owner_.shared_from_this()](std::exception_ptr failure) noexcept {
                finish_close(std::move(failure));
            });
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
        // Some backends drain maintenance produced by retiring idle capabilities.
        if constexpr (requires { owner_.backend().join_after_operations(); }) {
            try {
                co_await owner_.backend().join_after_operations();
            } catch (...) {
                auto second = std::current_exception();
                if (failure == nullptr) {
                    failure = std::move(second);
                } else if (!equivalent_failures(second, failure)) {
                    report_unhandled_failure("client backend close", std::move(second));
                }
            }
        }
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
    }

    void finish_close(std::exception_ptr failure) noexcept {
        if (!worker_.is_current() || !close_started_ || phase_.load(std::memory_order_acquire) != lifecycle_state::closing || connecting_ || operations_.has_pending_operations()) {
            std::terminate();
        }
        close_failure_ = std::move(failure);
        phase_.store(lifecycle_state::closed, std::memory_order_release);
        close_signal_.notify();
        if (close_failure_ && caller_close_waiters_ == 0) {
            close_failure_observed_ = true;
            loop_.report_failure(close_failure_);
        }
    }

    owner_type& owner_;
    const event_loop_ref& loop_;
    const worker_ref& worker_;
    stop_source stop_;
    worker_signal close_signal_;
    std::exception_ptr close_failure_;
    std::size_t caller_close_waiters_{0};
    std::atomic<lifecycle_state> phase_;
    bool close_started_{};
    bool close_failure_observed_{};
    bool connecting_{};
    // Destroy stop registration first to unlink callbacks before invalidating
    // cold operations in operations_.
    ::ruvia::capability_scope operations_;
    event_loop_stop_registration stop_registration_;
};

}  // namespace ruvia
