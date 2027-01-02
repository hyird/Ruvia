#include "ruvia/process_signal.h"

#include <array>
#include <atomic>
#include <bitset>
#include <csignal>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <asio/error.hpp>
#include <asio/signal_set.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/root_task.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

namespace {

constexpr std::array<int, 2> default_process_signals{SIGINT, SIGTERM};

// Match the signal number domain used by Asio, including its fallback on
// platforms without NSIG. Repeated entries are one subscription.
#if defined(NSIG) && NSIG > 0
constexpr int signal_limit = NSIG;
#else
constexpr int signal_limit = 128;
#endif
using signal_selection = std::bitset<signal_limit>;

[[nodiscard]] signal_selection select_signals(std::span<const int> signals) {
    if (signals.empty()) {
        throw std::invalid_argument("process_signal_watcher requires at least one signal");
    }
    signal_selection selected;
    for (const int signal_number : signals) {
        if (signal_number <= 0) {
            throw std::invalid_argument("process_signal_watcher requires positive signal numbers");
        }
        if (signal_number >= signal_limit) {
            throw std::system_error(asio::error::invalid_argument, "add");
        }
        selected.set(static_cast<std::size_t>(signal_number));
    }
    return selected;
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
        // Both state allocation and signal registration can reenter the caller
        // and retire the borrowed list. Snapshot it before either operation.
        const auto selected = select_signals(signals);
        auto state = std::make_shared<impl_type>(std::move(worker));
        state->start(selected, std::move(callback));
        return state;
    }

    void start(const signal_selection& selected, callback_type&& callback) {
        if (!worker_.is_current()) {
            throw std::logic_error("process_signal_watcher must be constructed on its bound worker");
        }
        signals_.emplace(asio_context(worker_));
        try {
            for (int signal_number = 1; signal_number < signal_limit; ++signal_number) {
                if (selected.test(static_cast<std::size_t>(signal_number))) {
                    signals_->add(signal_number);
                }
            }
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
        cancel();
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
        if (busy_ || !signals_) {
            return;
        }
        // Destroying the set cancels its wait and unregisters its signals.
        // Neither native teardown nor capture destruction may reenter it.
        busy_ = true;
        signals_.reset();
        detail::function_access::retire(callback_);
        busy_ = false;
    }

    void cancel() noexcept {
        // The owner may finish a pending foreign cancellation synchronously.
        // Foreign callers, including shutdown, only post on the first request.
        if (worker_.is_current()) {
            cancel_on_worker();
            return;
        }
        if (cancelled_.load(std::memory_order_acquire)) {
            return;
        }
        // A concurrent shutdown observer can see cancelled_ and skip its
        // own post. Hold retirement open until the completion lane takes over.
        const detail::root_task_retirement handoff(detail::worker_dispatcher::of(worker_)->loop_gate());
        if (!handoff || cancelled_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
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
