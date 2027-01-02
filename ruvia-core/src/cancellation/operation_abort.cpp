#include "ruvia/operation_abort.h"

#include <chrono>
#include <optional>
#include <stdexcept>
#include <utility>

#include "ruvia/failure_report.h"

namespace ruvia {

optional_operation_link::optional_operation_link(const operation_options& options, const stop_token& host_stop) {
    if (options.stop_token_.stoppable() && host_stop.stoppable() && options.stop_token_ != host_stop) {
        // The link allocation itself precedes its constructor's snapshot.
        link_ = std::make_unique<const linked_operation_options>(operation_options(options), stop_token(host_stop));
    } else if (!options.stop_token_.stoppable() && host_stop.stoppable()) {
        inline_options_ = {.timeout_ = options.timeout_, .stop_token_ = host_stop};
    } else {
        inline_options_ = options;
    }
}

optional_operation_link& optional_operation_link::operator=(optional_operation_link&& other) noexcept {
    // Retiring the old group may reenter assignment. Publish both parts
    // before releasing either the group or the inline token.
    optional_operation_link incoming(std::move(other));
    link_.swap(incoming.link_);
    std::swap(inline_options_, incoming.inline_options_);
    return *this;
}

operation_abort_guard::operation_abort_guard(const worker_ref& worker_value, const operation_options& options, function_ref<void() noexcept> interrupt, const char* operation_name) :
    operation_name_(operation_name) {
    if (!detail::worker_ref_access::can_resume_here(worker_value)) {
        throw std::logic_error("operation interrupt must be armed on its attached worker");
    }
    if (interrupt == nullptr || operation_name_ == nullptr) {
        throw std::invalid_argument("operation interrupt requires a callback and operation name");
    }
    // Growing the timer queue can reenter the caller and replace either
    // borrowed input. Bind first and keep the original token for admission.
    const auto stop = options.stop_token_;
    if (stop.stop_requested()) {
        throw_cause(operation_abort_cause::cancelled, operation_name_);
    }
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (options.timeout_) {
        const auto now = std::chrono::steady_clock::now();
        deadline = options.timeout_->deadline_from(now);
        if (*deadline <= now) {
            throw_cause(operation_abort_cause::timed_out, operation_name_);
        }
    }
    if (stop.has_state()) {
        cancellation_.arm(worker_value, stop, function_ref<void() noexcept>::from_member<&operation_abort_guard::cancel>(*this));
    }
    if (deadline) {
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
    // A foreign stop or a deadline crossed during timer setup can still
    // be awaiting delivery. Reject before starting the operation in either case.
    if (stop.stop_requested()) {
        throw_cause(operation_abort_cause::cancelled, operation_name_);
    }
    if (deadline && *deadline <= std::chrono::steady_clock::now()) {
        throw_cause(operation_abort_cause::timed_out, operation_name_);
    }
    interrupt_ = interrupt;
}

void operation_abort_guard::throw_if_interrupted() const {
    if (cause_.has_value()) {
        throw_cause(*cause_, operation_name_);
    }
}

void operation_abort_guard::throw_cause(operation_abort_cause cause, const char* operation_name) {
    throw std::system_error(std::make_error_code(cause == operation_abort_cause::timed_out ? std::errc::timed_out : std::errc::operation_canceled), operation_name != nullptr ? operation_name : "operation interrupted");
}

void operation_abort_guard::fire(operation_abort_cause cause) const noexcept {
    if (cause_.has_value()) {
        return;
    }
    cause_ = cause;
    if (interrupt_) {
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
        (is_cancellation_error(error.code()) && (interrupted_by(operation_abort_cause::cancelled) || interrupted_by(operation_abort_cause::worker_stopping)));
}

}  // namespace ruvia
