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
    impl_type(worker_ref worker_value, callback_type callback) :
        worker_(std::move(worker_value)),
        callback_(std::move(callback)) {}

    ~impl_type() {
        if (signals_.has_value()) {
            std::error_code ignored;
            signals_->cancel(ignored);
            signals_->clear(ignored);
            signals_.reset();
        }
    }

    void start(std::span<const int> signals) {
        if (!worker_.is_current()) {
            throw std::logic_error("process_signal_watcher must be constructed on its bound worker");
        }
        signals_.emplace(asio_context(worker_));
        try {
            for (const int signal_number : signals) {
                signals_->add(signal_number);
            }
            if (!worker_.register_shutdown(shared_from_this(), &impl_type::shutdown_registration_)) {
                throw std::runtime_error("cannot start process_signal_watcher on a stopping worker");
            }
            arm();
        } catch (...) {
            cancel_on_worker();
            throw;
        }
    }

    void worker_stopping() noexcept {
        if (worker_.is_current()) {
            cancel_on_worker();
            return;
        }
        defer_cancel();
    }

    void arm() {
        if (cancelled_.load(std::memory_order_acquire) || !signals_.has_value()) {
            return;
        }
        auto self = shared_from_this();
        signals_->async_wait([self = std::move(self)](const std::error_code& error, int signal_number) {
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

    void cancel_on_worker() noexcept {
        cancelled_.store(true, std::memory_order_release);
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

    void defer_cancel() noexcept {
        cancelled_.store(true, std::memory_order_release);
        try {
            (void)worker_.defer_completion([self = shared_from_this()]() noexcept {
                self->cancel_on_worker();
            });
        } catch (...) {
            // The outstanding signal wait keeps the context alive. No later
            // signal is guaranteed to release it after a failed handoff.
            report_unhandled_failure("process_signal_watcher::cancel", std::current_exception());
            std::terminate();
        }
    }

    void cancel() noexcept {
        if (cancelled_.exchange(true, std::memory_order_acq_rel)) {
            if (worker_.is_current()) {
                cancel_on_worker();
            }
            return;
        }
        if (!worker_.valid()) {
            return;
        }
        if (worker_.is_current()) {
            cancel_on_worker();
        } else {
            defer_cancel();
        }
    }

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    std::optional<asio::signal_set> signals_;
    callback_type callback_;
    bool callback_running_{false};
    bool clear_callback_after_run_{false};
    std::atomic<bool> cancelled_{false};
};

process_signal_watcher::process_signal_watcher(const worker_ref& worker, callback_type on_signal) :
    process_signal_watcher(worker, std::span<const int>(default_process_signals), std::move(on_signal)) {}

process_signal_watcher::process_signal_watcher(const worker_ref& worker, std::span<const int> signals, callback_type on_signal) {
    if (!worker.valid()) {
        throw std::invalid_argument("process_signal_watcher requires a valid worker_ref");
    }
    if (!on_signal) {
        throw std::invalid_argument("process_signal_watcher requires a non-empty callback");
    }
    validate_signal_list(signals);
    auto state = std::make_shared<impl_type>(worker, std::move(on_signal));
    state->start(signals);
    impl_ = state;
}

process_signal_watcher::process_signal_watcher(const worker_ref& worker, std::initializer_list<int> signals, callback_type on_signal) :
    process_signal_watcher(worker, std::span<const int>(signals.begin(), signals.size()), std::move(on_signal)) {}

process_signal_watcher::process_signal_watcher(process_signal_watcher&&) noexcept = default;

process_signal_watcher& process_signal_watcher::operator=(process_signal_watcher&& other) noexcept {
    if (this != &other) {
        // Retiring the old callback may install another watcher into *this.
        process_signal_watcher incoming(std::move(other));
        impl_.swap(incoming.impl_);
    }
    return *this;
}

process_signal_watcher::~process_signal_watcher() {
    cancel();
}

void process_signal_watcher::cancel() noexcept {
    if (auto state = impl_.lock()) {
        state->cancel();
    }
}

}  // namespace ruvia
