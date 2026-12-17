#include "ruvia/one_shot.h"

#include <cassert>
#include <coroutine>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/operation_options.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_wait.h"

namespace ruvia::detail {

static_assert(!std::is_polymorphic_v<one_shot_state_base>);
static_assert(!std::is_polymorphic_v<one_shot_waiter_base>);

one_shot_state_base::one_shot_state_base(worker_ref target, void (*discard_ready)(one_shot_state_base&) noexcept) :
    discard_ready_(discard_ready),
    worker_(std::move(target)) {
    if (!worker_.valid()) {
        throw std::invalid_argument("one-shot requires a valid worker");
    }
}

one_shot_state_base::~one_shot_state_base() noexcept = default;

std::optional<one_shot_send_status> one_shot_state_base::send_rejection() const noexcept {
    switch (lifecycle_) {
        case one_shot_phase::pending:
            if (accepts_completion()) {
                return std::nullopt;
            }
            return one_shot_send_status::worker_stopping;
        case one_shot_phase::completing:
            return one_shot_send_status::in_progress;
        case one_shot_phase::ready:
        case one_shot_phase::consumed:
            return one_shot_send_status::already_sent;
        case one_shot_phase::receiver_closed:
            return one_shot_send_status::receiver_closed;
        case one_shot_phase::worker_stopping:
            return one_shot_send_status::worker_stopping;
    }
    std::terminate();
}

one_shot_state_base::deferred_wake one_shot_state_base::publish_ready() noexcept {
    // A late publication still belongs to the next wait.
    auto wake = wait_slot_.complete_ended_wait();
    if (!wait_slot_.occupied()) {
        lifecycle_ = one_shot_phase::ready;
        return wake;
    }
    lifecycle_ = one_shot_phase::consumed;
    return wait_slot_.complete(wait_result<void>::from_value());
}

one_shot_state_base::deferred_wake one_shot_state_base::stop_exchange() noexcept {
    lifecycle_ = one_shot_phase::worker_stopping;
    return wait_slot_.complete(wait_status::worker_stopping);
}

void one_shot_state_base::worker_stopping() noexcept {
    deferred_wake wake_waiter;
    {
        const std::scoped_lock lock(mutex_);
        if (lifecycle_ != one_shot_phase::pending && lifecycle_ != one_shot_phase::completing) {
            return;
        }
        wake_waiter = stop_exchange();
    }
    wake_waiter.wake();
}

void one_shot_state_base::close_receiver() noexcept {
    bool discard = false;
    deferred_wake wake_waiter;
    {
        const std::scoped_lock lock(mutex_);
        discard = lifecycle_ == one_shot_phase::ready;
        if (!discard && lifecycle_ != one_shot_phase::pending && lifecycle_ != one_shot_phase::completing) {
            return;
        }
        lifecycle_ = one_shot_phase::receiver_closed;
        // Closing the receiver does not override an already-ended wait.
        wake_waiter = wait_slot_.complete_ended_wait();
        if (wait_slot_.occupied()) {
            wake_waiter = wait_slot_.complete(wait_status::closed);
        }
    }
    wake_waiter.wake();
    if (discard && discard_ready_ != nullptr) {
        discard_ready_(*this);
    }
}

std::optional<one_shot_send_status> one_shot_state_base::send_void() noexcept {
    std::optional<one_shot_send_status> rejection;
    deferred_wake wake_waiter;
    {
        auto lock = lock_state();
        rejection = send_rejection();
        if (!rejection) {
            wake_waiter = publish_ready();
        } else if (*rejection == one_shot_send_status::worker_stopping) {
            wake_waiter = stop_exchange();
        }
    }
    wake_waiter.wake();
    return rejection;
}

std::optional<one_shot_send_status> one_shot_state_base::begin_send() noexcept {
    auto lock = lock_state();
    auto rejection = send_rejection();
    if (!rejection) {
        lifecycle_ = one_shot_phase::completing;
    }
    return rejection;
}

void one_shot_state_base::abort_send() noexcept {
    auto lock = lock_state();
    if (lifecycle_ == one_shot_phase::completing) {
        lifecycle_ = one_shot_phase::pending;
    }
}

std::optional<one_shot_send_status> one_shot_state_base::commit_send() noexcept {
    std::optional<one_shot_send_status> rejection;
    deferred_wake wake_waiter;
    {
        auto lock = lock_state();
        if (lifecycle_ == one_shot_phase::receiver_closed) {
            rejection = one_shot_send_status::receiver_closed;
        } else if (lifecycle_ == one_shot_phase::worker_stopping || !accepts_completion()) {
            wake_waiter = stop_exchange();
            rejection = one_shot_send_status::worker_stopping;
        } else {
            wake_waiter = publish_ready();
        }
    }
    wake_waiter.wake();
    return rejection;
}

one_shot_waiter_base::one_shot_waiter_base(std::shared_ptr<one_shot_state_base> state_value, operation_options options) noexcept :
    wait_(std::move(state_value), std::move(options)) {}

one_shot_waiter_base::one_shot_waiter_base(one_shot_waiter_base&&) noexcept = default;

one_shot_waiter_base::~one_shot_waiter_base() noexcept = default;

bool one_shot_waiter_base::teardown() noexcept {
    const auto unconsumed = wait_.detach_ready_before_suspend();
    return unconsumed && unconsumed->has_value();
}

bool one_shot_waiter_base::await_ready() {
    wait_.start("one-shot wait must run on its bound worker");
    auto& owner_value = wait_.state();
    auto lock = owner_value.lock_state();
    if (owner_value.lifecycle_ == one_shot_phase::ready) {
        owner_value.lifecycle_ = one_shot_phase::consumed;
        wait_.complete_ready(wait_result<void>::from_value());
        return true;
    }
    if (owner_value.lifecycle_ == one_shot_phase::worker_stopping) {
        wait_.complete_ready(wait_status::worker_stopping);
        return true;
    }
    if (owner_value.lifecycle_ == one_shot_phase::receiver_closed || owner_value.lifecycle_ == one_shot_phase::consumed) {
        wait_.complete_ready(wait_status::closed);
        return true;
    }
    assert(owner_value.lifecycle_ == one_shot_phase::pending || owner_value.lifecycle_ == one_shot_phase::completing);
    return wait_.complete_or_publish("one-shot supports one pending receiver");
}

bool one_shot_waiter_base::await_suspend(std::coroutine_handle<> continuation) {
    return wait_.suspend(continuation);
}

wait_result<void> one_shot_waiter_base::take_outcome() noexcept {
    return wait_.take_value();
}

}  // namespace ruvia::detail
