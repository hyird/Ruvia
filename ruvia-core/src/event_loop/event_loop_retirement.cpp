#include <exception>
#include <mutex>
#include <utility>
#include <variant>

#include "event_loop/worker_loop_gate.h"
#include "worker/worker_dispatcher.h"

namespace ruvia::detail {

bool worker_loop_gate::try_begin_work(loop_work kind) noexcept {
    const std::lock_guard lock(retirement_mutex_);
    if (phase_ >= retirement_phase::drained ||
        (kind == loop_work::root && phase_ != retirement_phase::open) ||
        (kind == loop_work::stop_callback && phase_ == retirement_phase::sealed)) {
        return false;
    }
    ++pending_work_;
    return true;
}

void worker_loop_gate::finish_work() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        if (pending_work_ == 0) {
            std::terminate();
        }
        if (--pending_work_ != 0 || phase_ != retirement_phase::sealed) {
            return;
        }
        phase_ = retirement_phase::drained;
    }
    defer_stop_admission();
}

void worker_loop_gate::begin_retirement() noexcept {
    // The dispatcher has closed admission and finished both shutdown passes.
    // All observers have now had a chance to reserve asynchronous cleanup.
    {
        const std::lock_guard lock(retirement_mutex_);
        if (phase_ == retirement_phase::closed) {
            return;  // External context shutdown already abandoned this loop.
        }
        phase_ = retirement_phase::stopping;
    }
    try {
        (void)dispatcher_.defer_if_attached([self = shared_from_this()] {
            self->dispatcher_.timers().stop_admission();
            self->dispatcher_.seal_when_idle();
        }, worker_dispatcher::defer_kind::control);
    } catch (...) {
        fail_teardown_start(std::current_exception());
    }
}

void worker_loop_gate::seal_retirement() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        if (phase_ == retirement_phase::closed) {
            return;
        }
        if (pending_work_ != 0) {
            phase_ = retirement_phase::sealed;
            return;
        }
        phase_ = retirement_phase::drained;
    }
    defer_stop_admission();
}

void worker_loop_gate::defer_stop_admission() noexcept {
    try {
        // The last reservation may retire on a foreign thread. Even on the
        // owner, leave its completion/destructor stack before invoking hooks.
        (void)worker_.defer_completion([self = shared_from_this()] {
            self->run_stop_admission();
        });
    } catch (...) {
        fail_teardown_start(std::current_exception());
    }
}

void worker_loop_gate::run_stop_admission() noexcept {
    const auto* runtime = std::get_if<borrowed_runtime>(&context_ownership_);
    const bool explicit_finalize = runtime && runtime->run_stop_admission();
    {
        const std::lock_guard lock(retirement_mutex_);
        if (explicit_finalize && !finalize_requested_) {
            phase_ = retirement_phase::awaiting_finalize;
            return;
        }
        phase_ = retirement_phase::closed;
    }
    finalize_stop();
}

void worker_loop_gate::request_finalize() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        // Early requests, including reentry from the admission hook, cannot
        // overtake the retirement gate or release work inside the hook.
        if (phase_ != retirement_phase::awaiting_finalize) {
            finalize_requested_ = true;
            return;
        }
        phase_ = retirement_phase::closed;
    }
    dispatcher_.defer_or_terminate([self = shared_from_this()] {
        self->finalize_stop();
    });
}

void worker_loop_gate::finalize_stop() noexcept {
    dispatcher_.timers().stop();
    if (const auto* runtime = std::get_if<borrowed_runtime>(&context_ownership_)) {
        runtime->run_finalize();
    } else {
        dispatcher_.retire_context([this] {
            std::get<attached_context>(context_ownership_).claim_.release(this);
        });
    }
    work_.reset();
}

void worker_loop_gate::abandon() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        phase_ = retirement_phase::closed;
    }
    dispatcher_.detach_context();
    work_.reset();
}

void worker_loop_gate::fail_teardown_start(std::exception_ptr failure) noexcept {
    route_failure(std::move(failure));
    std::terminate();
}

}  // namespace ruvia::detail
