#include "ruvia/operation_abort.h"

#include <chrono>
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

operation_abort_guard::operation_abort_guard(const worker_ref& worker_value, const operation_options& options, function_ref<void() noexcept> interrupt, const char* operation_name) :
    interrupt_(interrupt),
    operation_name_(operation_name) {
    if (!worker_value.is_current()) {
        throw std::logic_error("operation interrupt must be armed on its worker");
    }
    if (interrupt_ == nullptr || operation_name_ == nullptr) {
        throw std::invalid_argument("operation interrupt requires a callback and operation name");
    }
    if (options.stop_token_.stop_requested()) {
        throw_cause(operation_abort_cause::cancelled, operation_name_);
    }
    if (options.timeout_) {
        const auto now = std::chrono::steady_clock::now();
        const auto deadline = options.timeout_->deadline_from(now);
        if (deadline <= now) {
            throw_cause(operation_abort_cause::timed_out, operation_name_);
        }
        if (!timer_.schedule(worker_value, deadline, [this](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                fire(operation_abort_cause::timed_out);
            } else if (outcome == worker_timer_status::cancelled) {
                fire(operation_abort_cause::worker_stopping);
            }
        })) {
            throw_cause(operation_abort_cause::worker_stopping, operation_name_);
        }
    }
    if (options.stop_token_.has_state()) {
        arming_ = true;
        try {
            cancellation_.arm(worker_value, options.stop_token_, function_ref<void() noexcept>::from_member<&operation_abort_guard::cancel>(*this));
        } catch (...) {
            arming_ = false;
            cancellation_.reset();
            timer_.cancel();
            throw;
        }
        arming_ = false;
        if (cause_.has_value()) {
            const auto abort_cause = *cause_;
            cancellation_.reset();
            timer_.cancel();
            throw_cause(abort_cause, operation_name_);
        }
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

void operation_abort_guard::fire(operation_abort_cause cause) noexcept {
    if (cause_.has_value()) {
        return;
    }
    cause_ = cause;
    if (!arming_) {
        interrupt_();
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
