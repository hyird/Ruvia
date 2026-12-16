#include "ruvia/channel.h"

#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/operation_options.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_wait.h"

namespace ruvia::detail {

static_assert(!std::is_polymorphic_v<channel_state_base>);
static_assert(!std::is_polymorphic_v<channel_send_waiter_base>);
static_assert(!std::is_polymorphic_v<channel_receive_waiter_base>);

struct channel_foreign_worker_watcher final {
    channel_foreign_worker_watcher(std::weak_ptr<channel_state_base> channel, worker_id id) noexcept :
        channel_(std::move(channel)),
        worker_id_(id) {}

    void worker_stopping() noexcept {
        if (auto channel = channel_.lock()) {
            channel->foreign_worker_stopping(*this);
        }
    }

    // First member: unlinks after the other members are destroyed.
    worker_shutdown_registration shutdown_registration_;
    std::weak_ptr<channel_state_base> channel_;
    const worker_id worker_id_;
    // Under the channel lock, the active list owns one watcher per foreign
    // worker with queued sends. previous_link_ points to the link owning this
    // entry; next_ is reused to batch unregistration outside the channel lock.
    std::shared_ptr<channel_foreign_worker_watcher>* previous_link_{nullptr};
    std::shared_ptr<channel_foreign_worker_watcher> next_;
    std::size_t pending_waiters_{0};
};

struct channel_send_wake_batch final {
    channel_state_base::send_wake_list waiters_;
    std::shared_ptr<channel_foreign_worker_watcher> retired_watchers_;

    void release_watchers() noexcept {
        while (retired_watchers_) {
            auto watcher = std::move(retired_watchers_);
            retired_watchers_ = std::move(watcher->next_);
        }
    }

    void wake_all() noexcept {
        release_watchers();
        auto* cursor = waiters_.take_all();
        while (cursor != nullptr) {
            auto* const current = std::exchange(cursor, cursor->wake_next_);
            current->wake_next_ = nullptr;
            current->wake();
        }
    }
};

struct channel_wake_batch final {
    channel_state_base::receive_wake_list receives_;
    channel_send_wake_batch sends_;
};

std::size_t channel_state_base::slot_count(std::size_t capacity) {
    if (capacity == 0) {
        throw std::invalid_argument("channel capacity must be nonzero");
    }
    if (capacity == (std::numeric_limits<std::size_t>::max)()) {
        throw std::length_error("channel capacity is too large");
    }
    return capacity + 1;
}

channel_state_base::channel_state_base(worker_ref target, std::size_t requested_capacity) :
    worker_(std::move(target)),
    capacity_([requested_capacity] {
        (void)slot_count(requested_capacity);
        return requested_capacity;
    }()) {
    if (!worker_.valid()) {
        throw std::invalid_argument("channel requires a valid worker");
    }
}

channel_state_base::~channel_state_base() noexcept = default;

std::optional<channel_send_status> channel_state_base::check_open_locked() const noexcept {
    if (std::holds_alternative<channel_closed>(lifecycle_)) {
        return channel_send_status::closed;
    }
    if (std::holds_alternative<channel_worker_stopping>(lifecycle_) || !worker_.accepting()) {
        return channel_send_status::worker_stopping;
    }
    return std::nullopt;
}

channel_slot_link* channel_state_base::reserve_slot_locked() noexcept {
    if (queued_ + reserved_ == capacity_ || free_ == nullptr) {
        return nullptr;
    }
    auto* const slot = free_;
    free_ = slot->next_;
    slot->next_ = nullptr;
    ++reserved_;
    return slot;
}

void channel_state_base::enqueue_slot_locked(channel_slot_link* slot) noexcept {
    queue_.push_back(*slot);
    ++queued_;
}

channel_slot_link* channel_state_base::dequeue_slot_locked() noexcept {
    auto* const slot = queue_.try_pop_front();
    if (slot != nullptr) {
        --queued_;
    }
    return slot;
}

void channel_state_base::recycle_slot_locked(channel_slot_link* slot) noexcept {
    slot->next_ = free_;
    free_ = slot;
}

bool channel_state_base::detach_send_waiter_locked(channel_send_waiter_base& waiter, channel_send_wake_batch& send_wakes) noexcept {
    if (!send_waiters_.remove(waiter)) {
        return false;
    }
    auto* const watcher = std::exchange(waiter.foreign_watcher_, nullptr);
    if (watcher != nullptr && --watcher->pending_waiters_ == 0) {
        auto* const link = std::exchange(watcher->previous_link_, nullptr);
        auto retired = std::move(*link);
        *link = std::move(retired->next_);
        if (*link) {
            (*link)->previous_link_ = link;
        }
        retired->next_ = std::move(send_wakes.retired_watchers_);
        send_wakes.retired_watchers_ = std::move(retired);
    }
    return true;
}

void channel_state_base::grant_send_waiters_locked(channel_send_wake_batch& send_wakes) noexcept {
    while (auto* waiter = send_waiters_.front()) {
        if (!std::holds_alternative<channel_open>(lifecycle_)) {
            return;
        }
        // The sender's timer, stop callback, or worker shutdown may still
        // be pending. An ended wait cannot claim newly available capacity.
        if (const auto ended = waiter->check_wait_ended()) {
            detach_send_waiter_locked(*waiter, send_wakes);
            if (waiter->complete_locked({*ended, nullptr})) {
                send_wakes.waiters_.push_back(*waiter);
            }
            continue;
        }
        auto* const slot = reserve_slot_locked();
        if (slot == nullptr) {
            return;
        }
        detach_send_waiter_locked(*waiter, send_wakes);
        if (waiter->complete_locked({channel_send_status::sent, slot})) {
            send_wakes.waiters_.push_back(*waiter);
        }
    }
}

void channel_state_base::complete_send_waiters_locked(channel_send_status status, channel_send_wake_batch& send_wakes) noexcept {
    while (auto* waiter = send_waiters_.front()) {
        detach_send_waiter_locked(*waiter, send_wakes);
        const auto ended = status == channel_send_status::closed ? waiter->wait_.bounds().ended() : std::nullopt;
        if (waiter->complete_locked({ended ? channel_send_waiter_base::send_status(*ended) : status, nullptr})) {
            send_wakes.waiters_.push_back(*waiter);
        }
    }
}

void channel_state_base::complete_receive_waiters_locked(wait_status status, bool preserve_ended, receive_wake_list& receive_wakes) noexcept {
    while (auto* waiter = receive_waiters_.front()) {
        (void)receive_waiters_.remove(*waiter);
        const auto ended = preserve_ended ? waiter->wait_.bounds().ended() : std::nullopt;
        if (waiter->complete_status(ended.value_or(status))) {
            receive_wakes.push_back(*waiter);
        }
    }
    order_receive_wakes_locked(receive_wakes);
}

void channel_state_base::order_receive_wakes_locked(receive_wake_list& wakes) noexcept {
    if (wakes.empty()) {
        return;
    }
    if (!publishing_receive_wakes_) {
        publishing_receive_wakes_ = true;
        return;
    }
    queued_receive_wakes_.splice_back(wakes);
}

void channel_state_base::wake_receivers(receive_wake_list& wakes) noexcept {
    if (wakes.empty()) {
        return;
    }
    for (;;) {
        auto* cursor = wakes.take_all();
        while (cursor != nullptr) {
            auto* const current = std::exchange(cursor, cursor->wake_next_);
            current->wake_next_ = nullptr;
            current->wake();
        }
        auto lock = lock_state();
        if (queued_receive_wakes_.empty()) {
            publishing_receive_wakes_ = false;
            return;
        }
        wakes = std::move(queued_receive_wakes_);
    }
}

void channel_state_base::wake(channel_wake_batch& wakes) noexcept {
    wakes.sends_.release_watchers();
    wake_receivers(wakes.receives_);
    wakes.sends_.wake_all();
}

channel_foreign_worker_watcher* channel_state_base::find_foreign_watcher_locked(worker_id id) const noexcept {
    for (auto* watcher = foreign_watchers_.get(); watcher != nullptr; watcher = watcher->next_.get()) {
        if (watcher->worker_id_ == id) {
            return watcher;
        }
    }
    return nullptr;
}

void channel_state_base::link_foreign_watcher_locked(std::shared_ptr<channel_foreign_worker_watcher> watcher) noexcept {
    watcher->previous_link_ = &foreign_watchers_;
    if (foreign_watchers_) {
        foreign_watchers_->previous_link_ = &watcher->next_;
    }
    watcher->next_ = std::move(foreign_watchers_);
    foreign_watchers_ = std::move(watcher);
}

std::optional<channel_send_status> channel_state_base::publish_reserved_locked(channel_slot_link* slot, channel_wake_batch& wakes) noexcept {
    --reserved_;
    auto rejection = check_open_locked();
    if (!rejection) {
        while (auto* waiter = receive_waiters_.front()) {
            (void)receive_waiters_.remove(*waiter);
            if (const auto ended = waiter->wait_.bounds().ended()) {
                if (waiter->complete_status(*ended)) {
                    wakes.receives_.push_back(*waiter);
                }
                continue;
            }
            if (waiter->complete_result(wait_result<channel_slot_link*>::from_value(slot))) {
                wakes.receives_.push_back(*waiter);
            }
            order_receive_wakes_locked(wakes.receives_);
            // A direct handoff never occupied the queue.
            grant_send_waiters_locked(wakes.sends_);
            return rejection;
        }
        enqueue_slot_locked(slot);
        order_receive_wakes_locked(wakes.receives_);
    }
    return rejection;
}

void channel_state_base::release_reserved_locked(channel_slot_link* slot, channel_send_wake_batch& send_wakes) noexcept {
    --reserved_;
    recycle_slot_locked(slot);
    grant_send_waiters_locked(send_wakes);
}

bool channel_state_base::close_state(bool retire_receiver) noexcept {
    bool drain = false;
    channel_wake_batch wakes;
    {
        auto lock = lock_state();
        // The first receiver retirement owns the drain, including when a
        // buffered value's destructor closes or destroys the receiver again.
        drain = retire_receiver && !std::exchange(receiver_closed_, true);
        if (std::holds_alternative<channel_open>(lifecycle_)) {
            lifecycle_.emplace<channel_closed>();
            // A close cannot overtake a bound that already ended a pending wait.
            complete_receive_waiters_locked(wait_status::closed, true, wakes.receives_);
            complete_send_waiters_locked(channel_send_status::closed, wakes.sends_);
        }
    }
    wake(wakes);
    return drain;
}

void channel_state_base::worker_stopping() noexcept {
    channel_wake_batch wakes;
    {
        auto lock = lock_state();
        lifecycle_.emplace<channel_worker_stopping>();
        complete_receive_waiters_locked(wait_status::worker_stopping, false, wakes.receives_);
        complete_send_waiters_locked(channel_send_status::worker_stopping, wakes.sends_);
    }
    wake(wakes);
}

void channel_state_base::foreign_worker_stopping(channel_foreign_worker_watcher& watcher) noexcept {
    channel_send_wake_batch send_wakes;
    {
        auto lock = lock_state();
        // The registry pins this exact watcher through the callback. A
        // candidate not yet linked or a watcher already retired has no waiters.
        for (auto* waiter = send_waiters_.front(); watcher.pending_waiters_ != 0;) {
            auto* const next = waiter->next_;
            if (waiter->foreign_watcher_ == std::addressof(watcher)) {
                detach_send_waiter_locked(*waiter, send_wakes);
                if (waiter->complete_locked({channel_send_status::worker_stopping, nullptr})) {
                    send_wakes.waiters_.push_back(*waiter);
                }
            }
            waiter = next;
        }
    }
    send_wakes.wake_all();
}

std::optional<channel_send_status> channel_state_base::try_reserve_for_send(channel_slot_link*& slot) noexcept {
    auto lock = lock_state();
    auto rejection = check_open_locked();
    if (!rejection && (slot = reserve_slot_locked()) == nullptr) {
        rejection = channel_send_status::full;
    }
    return rejection;
}

void channel_state_base::release_reserved_and_wake(channel_slot_link* slot) noexcept {
    channel_send_wake_batch send_wakes;
    {
        auto lock = lock_state();
        release_reserved_locked(slot, send_wakes);
    }
    send_wakes.wake_all();
}

std::optional<channel_send_status> channel_state_base::publish_reserved_and_wake(channel_slot_link* slot) noexcept {
    std::optional<channel_send_status> rejection;
    channel_wake_batch wakes;
    {
        auto lock = lock_state();
        rejection = publish_reserved_locked(slot, wakes);
    }
    wake(wakes);
    return rejection;
}

void channel_state_base::recycle_and_wake(channel_slot_link* slot) noexcept {
    channel_send_wake_batch send_wakes;
    {
        auto lock = lock_state();
        recycle_slot_locked(slot);
        grant_send_waiters_locked(send_wakes);
    }
    send_wakes.wake_all();
}

channel_slot_link* channel_state_base::dequeue_for_discard() noexcept {
    auto lock = lock_state();
    return dequeue_slot_locked();
}

channel_send_waiter_base::channel_send_waiter_base(std::shared_ptr<channel_state_base> state_value, operation_options options) noexcept :
    state_(std::move(state_value)),
    wait_(std::move(options)) {}

channel_send_waiter_base::channel_send_waiter_base(channel_send_waiter_base&& other) noexcept :
    state_([&other]() -> std::shared_ptr<channel_state_base> {
        other.require_cold_for_move();
        return std::move(other.state_);
    }()),
    phase_(std::exchange(other.phase_, phase::moved_from)),
    wait_(std::move(other.wait_)) {}

channel_send_waiter_base::~channel_send_waiter_base() {
    wait_.reset_stop();
    // Clean up any pre-suspend waiter attachment or reserved slot under the lock.
    if (state_ && phase_ == phase::started) {
        channel_send_wake_batch send_wakes;
        {
            auto lock = state_->lock_state();
            if (wait_.completion().unconsumed_after_suspend()) {
                std::terminate();
            }
            state_->detach_send_waiter_locked(*this, send_wakes);
            if (auto unconsumed = wait_.completion().take_ready_before_suspend(); unconsumed && unconsumed->slot_ != nullptr) {
                state_->release_reserved_locked(unconsumed->slot_, send_wakes);
            }
        }
        send_wakes.wake_all();
    }
}

void channel_send_waiter_base::require_cold_for_move() const noexcept {
    if (phase_ == phase::started) {
        std::terminate();
    }
}

bool channel_send_waiter_base::await_ready() {
    if (phase_ != phase::cold) {
        throw std::logic_error("channel send cannot be awaited");
    }
    phase_ = phase::started;
    if (!state_) {
        complete_ready({channel_send_status::closed, nullptr});
        return true;
    }
    worker_ = worker_ref::current();
    wait_.bounds().start(worker_, "channel send_wait must be awaited on a worker");
    auto& state = *state_;
    // The candidate is registered and, if unused, destroyed without
    // the channel lock. It becomes visible only with its first waiter.
    std::shared_ptr<channel_foreign_worker_watcher> candidate;
    auto lock = state.lock_state();
    for (;;) {
        if (const auto rejection = state.check_open_locked()) {
            complete_ready({*rejection, nullptr});
            return true;
        }
        if (const auto ended = check_wait_ended()) {
            complete_ready({*ended, nullptr});
            return true;
        }
        if (auto* const slot = state.reserve_slot_locked()) {
            complete_ready({channel_send_status::sent, slot});
            return true;
        }
        if (worker_.id() == state.worker_.id()) {
            break;
        }
        foreign_watcher_ = state.find_foreign_watcher_locked(worker_.id());
        if (foreign_watcher_ != nullptr) {
            break;
        }
        if (candidate) {
            foreign_watcher_ = candidate.get();
            state.link_foreign_watcher_locked(std::move(candidate));
            break;
        }
        lock.unlock();
        candidate = std::make_shared<channel_foreign_worker_watcher>(state_, worker_.id());
        if (!worker_.register_shutdown(candidate, &channel_foreign_worker_watcher::shutdown_registration_)) {
            complete_ready({channel_send_status::worker_stopping, nullptr});
            return true;
        }
        lock.lock();
        // If shutdown already visited the candidate without a waiter,
        // the next check_wait_ended() sees the worker stop under this lock.
    }
    if (foreign_watcher_ != nullptr) {
        ++foreign_watcher_->pending_waiters_;
    }
    state.send_waiters_.push_back(*this);
    return false;
}

bool channel_send_waiter_base::await_suspend(std::coroutine_handle<> continuation) {
    auto& state = *state_;
    return suspend_bounded_wait<channel_send_waiter_base, &channel_send_waiter_base::on_end>(
        wait_,
        *this,
        continuation,
        bounded_wait_arm_mode::regular,
        [this, &state](std::coroutine_handle<>) -> bool {
        channel_send_wake_batch send_wakes;
        bool detached;
        {
            auto lock = state.lock_state();
            detached = state.detach_send_waiter_locked(*this, send_wakes);
        }
        send_wakes.wake_all();
        if (detached) {
            throw;
        }
        // A reservation or terminal status was already committed.
        return false;
    },
        [this, &state](bool armed, auto&& suspend_here) noexcept -> bool {
        channel_send_wake_batch send_wakes;
        bool still_bounded = false;
        {
            auto lock = state.lock_state();
            if (queued_ && (!armed || !worker_.accepting())) {
                state.detach_send_waiter_locked(*this, send_wakes);
                complete_ready({channel_send_status::worker_stopping, nullptr});
            }
            still_bounded = queued_;
            suspend_here();
        }
        send_wakes.wake_all();
        return still_bounded;
    });
}

channel_send_outcome channel_send_waiter_base::take_outcome() noexcept {
    return wait_.completion().take_value();
}

channel_send_status channel_send_waiter_base::send_status(wait_status status) noexcept {
    switch (status) {
        case wait_status::timed_out:
            return channel_send_status::timed_out;
        case wait_status::cancelled:
            return channel_send_status::cancelled;
        default:
            return channel_send_status::worker_stopping;
    }
}

std::optional<channel_send_status> channel_send_waiter_base::check_wait_ended() const noexcept {
    if (const auto ended = wait_.bounds().ended()) {
        return send_status(*ended);
    }
    if (!worker_.accepting()) {
        return channel_send_status::worker_stopping;
    }
    return std::nullopt;
}

void channel_send_waiter_base::complete_ready(channel_send_outcome outcome) noexcept {
    (void)wait_.completion().complete(std::move(outcome));
}

bool channel_send_waiter_base::complete_locked(channel_send_outcome outcome) noexcept {
    return wait_.completion().complete(std::move(outcome));
}

void channel_send_waiter_base::wake() noexcept {
    wait_.wake(worker_);
}

void channel_send_waiter_base::on_end(wait_status status) noexcept {
    channel_send_wake_batch send_wakes;
    {
        auto lock = state_->lock_state();
        if (state_->detach_send_waiter_locked(*this, send_wakes) && complete_locked({send_status(status), nullptr})) {
            send_wakes.waiters_.push_back(*this);
        }
    }
    send_wakes.wake_all();
}

channel_receive_waiter_base::channel_receive_waiter_base(std::shared_ptr<channel_state_base> state_value, operation_options options) noexcept :
    state_(std::move(state_value)),
    wait_(std::move(options)) {}

channel_receive_waiter_base::channel_receive_waiter_base(channel_receive_waiter_base&& other) noexcept :
    state_([&other]() -> std::shared_ptr<channel_state_base> {
        if (other.phase_ == phase::started) {
            std::terminate();
        }
        return std::move(other.state_);
    }()),
    phase_(std::exchange(other.phase_, phase::moved_from)),
    wait_(std::move(other.wait_)) {}

channel_slot_link* channel_receive_waiter_base::teardown() noexcept {
    wait_.reset_stop();
    if (!state_ || phase_ != phase::started) {
        return nullptr;
    }
    auto lock = state_->lock_state();
    if (wait_.completion().unconsumed_after_suspend()) {
        std::terminate();
    }
    (void)state_->receive_waiters_.remove(*this);
    if (auto unconsumed = wait_.completion().take_ready_before_suspend(); unconsumed && unconsumed->has_value()) {
        return unconsumed->value();
    }
    return nullptr;
}

bool channel_receive_waiter_base::await_ready() {
    if (phase_ != phase::cold || !state_) {
        throw std::logic_error("channel receive cannot be awaited");
    }
    phase_ = phase::started;
    wait_.bounds().start(state_->worker(), "channel receive must run on its bound worker");
    auto& owner_value = *state_;
    channel_send_wake_batch send_wakes;
    bool ready = false;
    {
        auto lock = owner_value.lock_state();
        if (!owner_value.receiver_closed_) {
            if (auto* const item = owner_value.dequeue_slot_locked()) {
                owner_value.grant_send_waiters_locked(send_wakes);
                (void)complete_result(wait_result<channel_slot_link*>::from_value(item));
                ready = true;
            }
        }
        if (!ready) {
            if (std::holds_alternative<channel_worker_stopping>(owner_value.lifecycle_)) {
                (void)complete_status(wait_status::worker_stopping);
                ready = true;
            } else if (std::holds_alternative<channel_closed>(owner_value.lifecycle_)) {
                (void)complete_status(wait_status::closed);
                ready = true;
            } else if (const auto ended = wait_.bounds().ended()) {
                (void)complete_status(*ended);
                ready = true;
            } else {
                assert(std::holds_alternative<channel_open>(owner_value.lifecycle_));
                owner_value.receive_waiters_.push_back(*this);
            }
        }
    }
    send_wakes.wake_all();
    return ready;
}

bool channel_receive_waiter_base::await_suspend(std::coroutine_handle<> continuation) {
    auto& owner_value = *state_;
    return suspend_bounded_wait<channel_receive_waiter_base, &channel_receive_waiter_base::on_end>(
        wait_,
        *this,
        continuation,
        bounded_wait_arm_mode::regular,
        [this, &owner_value](std::coroutine_handle<>) -> bool {
        auto lock = owner_value.lock_state();
        if (owner_value.receive_waiters_.remove(*this)) {
            throw;
        }
        // A value or terminal status was already committed.
        return false;
    },
        [this, &owner_value](bool armed, auto&& suspend_here) noexcept -> bool {
        auto lock = owner_value.lock_state();
        if (!armed && owner_value.receive_waiters_.remove(*this)) {
            (void)complete_status(wait_status::worker_stopping);
        }
        const bool still_bounded = queued_;
        suspend_here();
        return still_bounded;
    });
}

wait_result<channel_slot_link*> channel_receive_waiter_base::take_outcome() noexcept {
    return wait_.completion().take_value();
}

bool channel_receive_waiter_base::complete_result(wait_result<channel_slot_link*>&& result_value) noexcept {
    return wait_.completion().complete(std::move(result_value));
}

bool channel_receive_waiter_base::complete_status(wait_status status) noexcept {
    return wait_.completion().complete(wait_result<channel_slot_link*>::from_status(status));
}

void channel_receive_waiter_base::wake() noexcept {
    wait_.wake(state_->worker());
}

void channel_receive_waiter_base::on_end(wait_status status) noexcept {
    auto& state = *state_;
    channel_state_base::receive_wake_list wakes;
    {
        auto lock = state.lock_state();
        if (state.receive_waiters_.remove(*this) && complete_status(status)) {
            wakes.push_back(*this);
            state.order_receive_wakes_locked(wakes);
        }
    }
    state.wake_receivers(wakes);
}

}  // namespace ruvia::detail
