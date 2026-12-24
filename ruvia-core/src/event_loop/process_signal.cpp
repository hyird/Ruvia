#include "ruvia/process_signal.h"

#include <array>
#include <atomic>
#include <csignal>
#include <exception>
#include <memory>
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

}  // namespace

struct process_signal_watcher::impl_type final : std::enable_shared_from_this<impl_type> {
    impl_type(event_loop_ref loop_value, callback_type callback) :
        loop_(std::move(loop_value)),
        signals_(asio_context(loop_)),
        callback_(std::move(callback)) {}

    void start(std::span<const int> signals) {
        if (signals.empty()) {
            throw std::invalid_argument("process_signal_watcher requires at least one signal");
        }
        for (const int signal_number : signals) {
            signals_.add(signal_number);
        }
        auto weak = weak_from_this();
        stop_registration_ = loop_.on_stop([weak = std::move(weak)]() -> task<void> {
            if (const auto self = weak.lock()) {
                self->cancel_on_loop();
            }
            co_return;
        });
        arm();
    }

    void arm() {
        if (cancelled_.load(std::memory_order_acquire)) {
            return;
        }
        auto self = shared_from_this();
        signals_.async_wait([self = std::move(self)](const std::error_code& error, int signal_number) noexcept {
            if (error || self->cancelled_.load(std::memory_order_acquire)) {
                return;
            }
            try {
                if (self->callback_) {
                    self->callback_(signal_number);
                }
            } catch (...) {
                report_unhandled_failure("process_signal_watcher callback", std::current_exception());
            }
            if (!self->cancelled_.load(std::memory_order_acquire)) {
                self->arm();
            }
        });
    }

    void cancel_on_loop() noexcept {
        cancelled_.store(true, std::memory_order_release);
        std::error_code ignored;
        signals_.cancel(ignored);
        signals_.clear(ignored);
    }

    void cancel() noexcept {
        if (cancelled_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        stop_registration_.reset();
        const auto worker = loop_.worker();
        if (worker.is_current()) {
            cancel_on_loop();
            return;
        }
        try {
            auto self = shared_from_this();
            if (!worker.defer_completion([self = std::move(self)]() noexcept {
                self->cancel_on_loop();
            })) {
                // Loop already retired; signal_set cancellation is no longer needed.
            }
        } catch (...) {
            report_unhandled_failure("process_signal_watcher::cancel", std::current_exception());
        }
    }

    event_loop_ref loop_;
    asio::signal_set signals_;
    callback_type callback_;
    event_loop_stop_registration stop_registration_;
    std::atomic<bool> cancelled_{false};
};

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, callback_type on_signal) :
    process_signal_watcher(loop, default_process_signals, std::move(on_signal)) {}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, std::span<const int> signals, callback_type on_signal) {
    if (!loop.valid()) {
        throw std::invalid_argument("process_signal_watcher requires a valid event_loop_ref");
    }
    if (!on_signal) {
        throw std::invalid_argument("process_signal_watcher requires a non-empty callback");
    }
    impl_ = std::make_shared<impl_type>(loop, std::move(on_signal));
    impl_->start(signals);
}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, stop_source& stop) :
    process_signal_watcher(loop, [&stop](int) noexcept {
        stop.request_stop();
    }) {}

process_signal_watcher::process_signal_watcher(const event_loop_ref& loop, worker_pool& pool) :
    process_signal_watcher(loop, [&pool](int) noexcept {
        pool.request_stop();
    }) {}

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
