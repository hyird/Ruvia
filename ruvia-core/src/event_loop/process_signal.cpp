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
    explicit impl_type(worker_ref worker_value) noexcept :
        worker_(std::move(worker_value)) {}

    static std::shared_ptr<impl_type> create(worker_ref worker, std::span<const int> signals, callback_type&& callback) {
        if (!worker.valid()) {
            throw std::invalid_argument("process_signal_watcher requires a valid worker_ref");
        }
        if (!callback) {
            throw std::invalid_argument("process_signal_watcher requires a non-empty callback");
        }
        validate_signal_list(signals);
        auto state = std::make_shared<impl_type>(std::move(worker));
        state->start(signals, std::move(callback));
        return state;
    }

    ~impl_type() {
        if (signals_.has_value()) {
            std::error_code ignored;
            signals_->cancel(ignored);
            signals_->clear(ignored);
            signals_.reset();
        }
    }

    void start(std::span<const int> signals, callback_type&& callback) {
        if (!worker_.is_current()) {
            throw std::logic_error("process_signal_watcher must be constructed on its bound worker");
        }
        signals_.emplace(asio_context(worker_));
        try {
            for (const int signal_number : signals) {
                signals_->add(signal_number);
            }
            // A callback move can retire the caller's worker and signal list.
            callback_ = std::move(callback);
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

    // Initiating async_wait may allocate and synchronously reenter shutdown.
    // Neither the signal set nor the running callback may be retired mid-call.
    struct activity final {
        explicit activity(impl_type& owner) noexcept :
            owner_(owner) {
            owner_.busy_ = true;
        }
        activity(const activity&) = delete;
        activity& operator=(const activity&) = delete;
        ~activity() {
            owner_.busy_ = false;
            if (owner_.cancelled_.load(std::memory_order_acquire)) {
                owner_.cancel_on_worker();
            }
        }
        impl_type& owner_;
    };

    void arm() {
        if (cancelled_.load(std::memory_order_acquire) || !signals_.has_value()) {
            return;
        }
        const activity initiating(*this);
        signals_->async_wait([self = shared_from_this()](const std::error_code& error, int signal_number) {
            if (error || self->cancelled_.load(std::memory_order_acquire)) {
                return;
            }
            {
                const activity delivering(*self);
                try {
                    self->callback_(signal_number);
                } catch (...) {
                    report_unhandled_failure("process_signal_watcher callback", std::current_exception());
                }
            }
            self->arm();
        });
    }

    void cancel_on_worker() noexcept {
        cancelled_.store(true, std::memory_order_release);
        if (busy_) {
            return;
        }
        callback_ = nullptr;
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
    bool busy_{false};
    std::atomic<bool> cancelled_{false};
};

process_signal_watcher::process_signal_watcher(const worker_ref& worker, callback_type on_signal) :
    impl_(impl_type::create(worker, default_process_signals, std::move(on_signal))) {}

process_signal_watcher::process_signal_watcher(const worker_ref& worker, std::span<const int> signals, callback_type on_signal) :
    impl_(impl_type::create(worker, signals, std::move(on_signal))) {}

process_signal_watcher::process_signal_watcher(const worker_ref& worker, std::initializer_list<int> signals, callback_type on_signal) :
    impl_(impl_type::create(worker, std::span<const int>(signals.begin(), signals.size()), std::move(on_signal))) {}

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
