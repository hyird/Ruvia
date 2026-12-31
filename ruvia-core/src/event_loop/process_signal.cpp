#include "ruvia/process_signal.h"

#include <array>
#include <atomic>
#include <csignal>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <asio/signal_set.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "ruvia/worker_pool.h"

namespace ruvia {

namespace {

constexpr std::array<int, 2> default_process_signals{SIGINT, SIGTERM};

void validate_signal_list(std::span<const int> signals) {
    if (signals.empty()) {
        throw std::invalid_argument("process_signal_watcher requires at least one signal");
    }
    for (const int signal_number : signals) {
        if (signal_number <= 0) {
            throw std::invalid_argument("process_signal_watcher requires positive signal numbers");
        }
    }
}

}  // namespace

struct process_signal_watcher::impl_type final : std::enable_shared_from_this<impl_type> {
    impl_type(event_loop_ref loop_value, callback_type callback) :
        loop_(std::move(loop_value)),
        callback_(std::move(callback)) {}

    ~impl_type() {
        if (signals_.has_value()) {
            std::terminate();
        }
    }

    void start(std::span<const int> signals) {
        validate_signal_list(signals);
        const auto worker = loop_.worker();
        if (!worker.is_current()) {
            throw std::logic_error("process_signal_watcher must be constructed on its bound worker");
        }
        signals_.emplace(asio_context(loop_));
        try {
            for (const int signal_number : signals) {
                signals_->add(signal_number);
            }
            auto weak = weak_from_this();
            stop_registration_ = loop_.on_stop([weak = std::move(weak)]() -> task<void> {
                if (const auto self = weak.lock()) {
                    self->cancel_on_loop();
                }
                co_return;
            });
            arm();
        } catch (...) {
            cancel_on_loop();
            throw;
        }
    }

    void arm() {
        if (cancelled_.load(std::memory_order_acquire) || !signals_.has_value()) {
            return;
        }
        auto self = shared_from_this();
        signals_->async_wait([self = std::move(self)](const std::error_code& error, int signal_number) noexcept {
            if (error || self->cancelled_.load(std::memory_order_acquire)) {
                return;
            }
            self->callback_running_ = true;
            try {
                if (self->callback_) {
                    self->callback_(signal_number);
                }
            } catch (...) {
                report_unhandled_failure("process_signal_watcher callback", std::current_exception());
            }
            self->callback_running_ = false;
            if (self->clear_callback_after_run_) {
                self->clear_callback_after_run_ = false;
                self->callback_ = nullptr;
                return;
            }
            if (!self->cancelled_.load(std::memory_order_acquire)) {
                self->arm();
            }
        });
    }

    void cancel_on_loop() noexcept {
        cancelled_.store(true, std::memory_order_release);
        stop_registration_.reset();
        if (callback_running_) {
            clear_callback_after_run_ = true;
        } else {
            callback_ = nullptr;
        }
        if (signals_.has_value()) {
            std::error_code ignored;
            signals_->cancel(ignored);
            signals_->clear(ignored);
            signals_.reset();
        }
    }

    void cancel() noexcept {
        if (cancelled_.load(std::memory_order_acquire)) {
            return;
        }
        const auto worker = loop_.worker();
        if (!worker.valid()) {
            return;
        }
        if (!worker.is_current()) {
            std::terminate();
        }
        cancel_on_loop();
    }

    event_loop_ref loop_;
    std::optional<asio::signal_set> signals_;
    callback_type callback_;
    event_loop_stop_registration stop_registration_;
    bool callback_running_{false};
    bool clear_callback_after_run_{false};
    std::atomic<bool> cancelled_{false};
};

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, callback_type on_signal) :
    process_signal_watcher(loop, std::span<const int>(default_process_signals), std::move(on_signal)) {}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, std::span<const int> signals, callback_type on_signal) {
    if (!loop.valid()) {
        throw std::invalid_argument("process_signal_watcher requires a valid event_loop_ref");
    }
    if (!on_signal) {
        throw std::invalid_argument("process_signal_watcher requires a non-empty callback");
    }
    validate_signal_list(signals);
    impl_ = std::make_shared<impl_type>(loop, std::move(on_signal));
    impl_->start(signals);
}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, std::initializer_list<int> signals, callback_type on_signal) :
    process_signal_watcher(loop, std::span<const int>(signals.begin(), signals.size()), std::move(on_signal)) {}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, stop_source& stop) :
    process_signal_watcher(loop, std::span<const int>(default_process_signals), stop) {}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, std::span<const int> signals, stop_source& stop) :
    process_signal_watcher(loop, signals, [&stop](int) noexcept {
        stop.request_stop();
    }) {}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, std::initializer_list<int> signals, stop_source& stop) :
    process_signal_watcher(loop, std::span<const int>(signals.begin(), signals.size()), stop) {}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, worker_pool& pool) :
    process_signal_watcher(loop, std::span<const int>(default_process_signals), pool) {}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, std::span<const int> signals, worker_pool& pool) :
    process_signal_watcher(loop, signals, [&pool](int) noexcept {
        pool.request_stop();
    }) {}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, std::initializer_list<int> signals, worker_pool& pool) :
    process_signal_watcher(loop, std::span<const int>(signals.begin(), signals.size()), pool) {}

process_signal_watcher::process_signal_watcher(process_signal_watcher&&) noexcept = default;

process_signal_watcher& process_signal_watcher::operator=(process_signal_watcher&& other) noexcept {
    if (this != &other) {
        cancel();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

process_signal_watcher::~process_signal_watcher() {
    cancel();
}

void process_signal_watcher::cancel() noexcept {
    if (auto state = std::exchange(impl_, nullptr)) {
        state->cancel();
    }
}

}  // namespace ruvia
