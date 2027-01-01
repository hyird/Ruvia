#include "client/client_lifecycle.h"

#include <atomic>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include "ruvia/capability_scope.h"
#include "ruvia/detail/worker_task.h"
#include "ruvia/failure_report.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"

namespace ruvia::detail {

static_assert(!std::is_polymorphic_v<client_lifecycle_core>);

namespace {

[[nodiscard]] std::string format_client_message(std::string_view client_name, std::string_view suffix) {
    std::string result(client_name);
    result.append(" client");
    result.append(suffix);
    return result;
}

}  // namespace

class client_lifecycle_core::caller_wait_guard final {
public:
    caller_wait_guard(client_lifecycle_core& lifecycle, bool active) noexcept :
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
    client_lifecycle_core& lifecycle_;
    bool active_;
};

client_lifecycle_core::client_lifecycle_core(void* owner, const client_lifecycle_ops& ops, const worker_ref& worker, client_phase initial) :
    owner_(owner),
    ops_(&ops),
    worker_(require_valid_worker(worker, ops_->client_name_)),
    close_signal_(worker_),
    phase_(validate_initial_phase(initial, ops_->client_name_)),
    operations_(worker_) {
    if (initial != client_phase::closed) {
        bind_stop();
    } else {
        // There is no stop callback or other observer before construction returns.
        operations_.close();
    }
}

client_lifecycle_core::~client_lifecycle_core() {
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

worker_ref client_lifecycle_core::require_worker(worker_ref worker, std::string_view client_name) {
    if (!worker.valid()) {
        throw std::invalid_argument(format_client_message(client_name, " requires a valid event loop"));
    }
    return worker;
}

task<void> client_lifecycle_core::connect(operation_options options) {
    return connect_on_worker(ops_->shared_from_this_(owner_), std::move(options));
}

void client_lifecycle_core::require_ready() const {
    require_current(" must be used on its bound event loop");
    if (phase_.load(std::memory_order_acquire) != lifecycle_state::connected) {
        ops_->throw_not_ready_();
    }
}

::ruvia::capability_scope& client_lifecycle_core::capability_scope() & noexcept {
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

stop_token client_lifecycle_core::token() const& {
    return stop_.token();
}

void client_lifecycle_core::request_stop() noexcept {
    stop_.request_stop();
    const bool current = worker_.is_current();
    bool claimed = false;
    const auto next_state = begin_close(current ? lifecycle_state::closing : lifecycle_state::closing_unpublished, claimed);
    if (!claimed) {
        return;
    }
    if (current) {
        start_close();
        return;
    }
    if (next_state == lifecycle_state::closing_unpublished) {
        finish_unpublished_close();
        return;
    }
    try {
        if (worker_.defer_cleanup([this, state = ops_->shared_from_this_(owner_)] {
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

task<void> client_lifecycle_core::shutdown() {
    return shutdown_owned(ops_->shared_from_this_(owner_), shutdown_mode::caller);
}

const worker_ref& client_lifecycle_core::require_valid_worker(const worker_ref& worker, std::string_view client_name) {
    if (!worker.valid()) {
        throw std::invalid_argument(format_client_message(client_name, " requires a valid event loop"));
    }
    return worker;
}

client_lifecycle_core::lifecycle_state client_lifecycle_core::validate_initial_phase(client_phase initial, std::string_view client_name) {
    switch (initial) {
        case client_phase::fresh:
            return lifecycle_state::fresh;
        case client_phase::connected:
            return lifecycle_state::connected;
        case client_phase::closed:
            return lifecycle_state::closed;
        default:
            throw std::invalid_argument(format_client_message(client_name, " initial phase cannot be connecting or closing"));
    }
}

void client_lifecycle_core::bind_stop() {
    std::shared_ptr<void> state;
    try {
        state = ops_->shared_from_this_(owner_);
        std::weak_ptr<void> weak = state;
        // The loop publishes the callback only after registration can no
        // longer fail. The worker does not use stop_registration_.
        stop_registration_ = worker_.on_stop([this, weak = std::move(weak)]() -> task<void> {
            if (auto pinned = weak.lock()) {
                return shutdown_owned(std::move(pinned), shutdown_mode::retirement);
            }
            return noop_shutdown();
        });
    } catch (...) {
        rollback_unpublished(std::move(state));
        throw;
    }
}

void client_lifecycle_core::require_current(std::string_view suffix) const {
    if (!worker_.is_current()) {
        throw std::logic_error(format_client_message(ops_->client_name_, suffix));
    }
}

void client_lifecycle_core::rollback_unpublished(std::shared_ptr<void> state) noexcept {
    // Registration failed during construction before anything was published.
    // Never capture `this` in deferred cleanup because unwinding throws out
    // of the constructor and destroys this object.
    stop_.request_stop();
    if (worker_.is_current()) {
        ops_->close_now_(owner_);
        finish_unpublished_close();
        return;
    }
    if (state) {
        const auto close_now = ops_->close_now_;
        try {
            (void)worker_.defer_cleanup([state = std::move(state), close_now] {
                close_now(state.get());
            });
        } catch (...) {
            report_unhandled_failure("client stop registration rollback", std::current_exception());
        }
    }
    finish_unpublished_close();
}

void client_lifecycle_core::finish_unpublished_close() noexcept {
    operations_.close();
    stop_registration_.reset();
    phase_.store(lifecycle_state::closed, std::memory_order_release);
    phase_.notify_all();
}

// This startup frame retains the client until completion.
task<void> client_lifecycle_core::connect_on_worker([[maybe_unused]] std::shared_ptr<void> owner_lifetime, operation_options options) {
    require_current(" must connect on its bound event loop");
    auto expected = phase_.load(std::memory_order_acquire);
    for (;;) {
        if (expected == lifecycle_state::fresh || expected == lifecycle_state::fresh_scope_exposed) {
            if (phase_.compare_exchange_weak(expected, lifecycle_state::connecting, std::memory_order_acq_rel, std::memory_order_acquire)) {
                break;
            }
        } else if (expected == lifecycle_state::closing || expected == lifecycle_state::closing_unpublished || expected == lifecycle_state::closed) {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled), format_client_message(ops_->client_name_, " closed before connecting"));
        } else {
            throw std::logic_error(format_client_message(ops_->client_name_, " can only connect once"));
        }
    }
    std::exception_ptr failure;
    connecting_ = true;
    try {
        if (stop_.stop_requested() || !worker_.accepting()) {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled), format_client_message(ops_->client_name_, " closed before connecting"));
        }
        // Host shutdown closes the backend independently. Linking that
        // stop into user cancellation would misreport closing as cancelled.
        if (ops_->connect_ != nullptr) {
            co_await ops_->connect_(owner_, std::move(options));
        }
        expected = lifecycle_state::connecting;
        if (!phase_.compare_exchange_strong(expected, lifecycle_state::connected, std::memory_order_acq_rel, std::memory_order_acquire)) {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled), format_client_message(ops_->client_name_, " stopped while connecting"));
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

client_lifecycle_core::lifecycle_state client_lifecycle_core::begin_close(lifecycle_state fresh_close, bool& claimed) noexcept {
    auto phase = phase_.load(std::memory_order_acquire);
    while (phase != lifecycle_state::closed && phase != lifecycle_state::closing && phase != lifecycle_state::closing_unpublished) {
        const auto next = phase == lifecycle_state::fresh ? fresh_close : lifecycle_state::closing;
        if (phase_.compare_exchange_weak(phase, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            claimed = true;
            return next;
        }
    }
    claimed = false;
    return phase;
}

task<void> client_lifecycle_core::noop_shutdown() {
    co_return;
}

task<void> client_lifecycle_core::shutdown_owned([[maybe_unused]] std::shared_ptr<void> state_value, shutdown_mode mode) {
    if (!worker_.is_current()) {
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

void client_lifecycle_core::start_close() noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
    bool claimed = false;
    (void)begin_close(lifecycle_state::closing, claimed);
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
    ops_->close_now_(owner_);
    try {
        worker_task(close_on_worker(), [this, state = ops_->shared_from_this_(owner_)](std::exception_ptr failure) noexcept {
            finish_close(std::move(failure));
        }).start(worker_);
    } catch (...) {
        report_unhandled_failure("client_lifecycle::start_close", std::current_exception());
        std::terminate();
    }
}

task<void> client_lifecycle_core::close_on_worker() {
    while (connecting_) {
        co_await close_signal_.wait();
    }
    std::exception_ptr failure;
    if (ops_->join_ != nullptr) {
        try {
            co_await ops_->join_(owner_);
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
    if (ops_->join_after_operations_ != nullptr) {
        try {
            co_await ops_->join_after_operations_(owner_);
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

void client_lifecycle_core::finish_close(std::exception_ptr failure) noexcept {
    if (!worker_.is_current() || !close_started_ || phase_.load(std::memory_order_acquire) != lifecycle_state::closing || connecting_ || operations_.has_pending_operations()) {
        std::terminate();
    }
    close_failure_ = std::move(failure);
    phase_.store(lifecycle_state::closed, std::memory_order_release);
    close_signal_.notify();
    if (close_failure_ && caller_close_waiters_ == 0) {
        close_failure_observed_ = true;
        worker_.report_failure(close_failure_);
    }
}

}  // namespace ruvia::detail
