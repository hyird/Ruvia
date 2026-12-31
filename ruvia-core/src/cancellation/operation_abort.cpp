#include "ruvia/operation_abort.h"

#include <chrono>
#include <exception>
#include <stdexcept>

namespace ruvia {

optional_operation_link::optional_operation_link(const operation_options& options, const stop_token& host_stop) {
    if (options.stop_token_.stoppable() && host_stop.stoppable() && options.stop_token_ != host_stop) {
        link_ = std::make_unique<const linked_operation_options>(options, host_stop);
    } else if (!options.stop_token_.stoppable() && host_stop.stoppable()) {
        inline_options_ = {.timeout_ = options.timeout_, .stop_token_ = host_stop};
    } else {
        inline_options_ = options;
    }
}

operation_abort_source::~operation_abort_source() {
    if (running_ != nullptr) {
        std::terminate();
    }
    if (target_) {
        target_->detach(*this);
    }
}

void operation_abort_source::require_worker(worker_id bound, worker_id current) {
    if (bound != 0 && bound != current) {
        throw std::logic_error("operation interrupt source belongs to another worker");
    }
}

void operation_abort_source::cancel_operation_by_id(std::uint64_t id) noexcept {
    if (id == 0) {
        return;
    }
    for (auto* running = running_; running != nullptr; running = running->next_) {
        if (running->id_ == id) {
            running->fire(operation_abort_cause::cancelled);
            return;
        }
    }
}

operation_abort_guard::operation_abort_guard(operation_abort_source& source, const worker_ref& worker_value, const operation_options& options, void* target, interrupt_type interrupt, const char* operation_name) :
    source_(source),
    target_(target),
    interrupt_(interrupt),
    operation_name_(operation_name) {
    if (!worker_value.is_current()) {
        throw std::logic_error("operation interrupt must be armed on its worker");
    }
    const auto current = worker_value.id();
    auto bound = source_.worker_id_.load(std::memory_order_acquire);
    operation_abort_source::require_worker(bound, current);
    if (interrupt_ == nullptr || operation_name_ == nullptr) {
        throw std::invalid_argument("operation interrupt requires a callback and operation name");
    }
    if (options.stop_token_.stop_requested()) {
        throw_cause(operation_abort_cause::cancelled, operation_name_);
    }
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (options.timeout_.has_value()) {
        const auto now = std::chrono::steady_clock::now();
        deadline = options.timeout_->deadline_from(now);
        if (*deadline <= now) {
            throw_cause(operation_abort_cause::timed_out, operation_name_);
        }
    }
    if (bound == 0 && !source_.worker_id_.compare_exchange_strong(bound, current, std::memory_order_acq_rel, std::memory_order_acquire)) {
        operation_abort_source::require_worker(bound, current);
    }
    const bool stoppable = options.stop_token_.stoppable();
    if (stoppable && !source_.target_) {
        source_.target_ = make_worker_cancellation_target(source_, worker_value);
    }
    if (deadline.has_value()) {
        if (!timer_.schedule(worker_value, *deadline, [this](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                fire(operation_abort_cause::timed_out);
            } else if (outcome == worker_timer_status::cancelled) {
                fire(operation_abort_cause::worker_stopping);
            }
        })) {
            throw_cause(operation_abort_cause::worker_stopping, operation_name_);
        }
    }
    if (stoppable) {
        next_ = source_.running_;
        source_.running_ = this;
        arming_ = true;
        try {
            cancellation_.bind(source_.target_, id_);
            cancellation_.arm(options.stop_token_);
        } catch (...) {
            arming_ = false;
            cancellation_.reset();
            unlink();
            throw;
        }
        arming_ = false;
        if (cause_.has_value()) {
            const auto abort_cause = *cause_;
            cancellation_.reset();
            unlink();
            timer_.cancel();
            throw_cause(abort_cause, operation_name_);
        }
    }
}

operation_abort_guard::~operation_abort_guard() {
    if (cancellation_.bound()) {
        cancellation_.reset();
        unlink();
    }
}

void operation_abort_guard::throw_if_interrupted() const {
    if (cause_.has_value()) {
        throw_cause(*cause_, operation_name_);
    }
}

void operation_abort_guard::throw_cause(operation_abort_cause cause, const char* operation_name) {
    throw std::system_error(std::make_error_code(cause == operation_abort_cause::timed_out ? std::errc::timed_out : std::errc::operation_canceled), operation_name != nullptr ? operation_name : "operation interrupted");
}

void operation_abort_guard::unlink() noexcept {
    for (auto** link = &source_.running_; *link != nullptr; link = &(*link)->next_) {
        if (*link == this) {
            *link = next_;
            return;
        }
    }
}

void operation_abort_guard::fire(operation_abort_cause cause) noexcept {
    if (cause_.has_value()) {
        return;
    }
    cause_ = cause;
    if (!arming_) {
        interrupt_(target_);
    }
}

std::optional<operation_options> operation_steps::try_next() const noexcept {
    if (deadline_.expired()) {
        return std::nullopt;
    }
    return operation_options{.timeout_ = deadline_.timeout(), .stop_token_ = stop_};
}

bool operation_steps::interrupted_by(operation_abort_cause cause) const noexcept {
    switch (cause) {
        case operation_abort_cause::timed_out:
            return deadline_.expired();
        case operation_abort_cause::cancelled:
            return stop_.stop_requested();
        case operation_abort_cause::worker_stopping: {
            const auto current = worker_ref::current();
            return current.valid() && !current.accepting();
        }
    }
    return false;
}

bool operation_steps::interrupted(const std::system_error& error) const noexcept {
    return (error.code() == std::errc::timed_out && interrupted_by(operation_abort_cause::timed_out)) ||
        (error.code() == std::errc::operation_canceled && (interrupted_by(operation_abort_cause::cancelled) || interrupted_by(operation_abort_cause::worker_stopping)));
}

}  // namespace ruvia
