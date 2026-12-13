#pragma once

#include <cassert>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/delivery_result.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

enum class channel_send_status : std::uint8_t {
    sent,
    // send() only: every slot is in use.
    full,
    closed,
    worker_stopping,
    // send_wait() only: its operation_options rejected admission or ended the wait.
    timed_out,
    cancelled,
};

template <typename t_type>
concept channel_object = std::is_object_v<t_type> && !std::is_const_v<t_type> && !std::is_volatile_v<t_type>;

template <typename t_type>
concept channel_value = channel_object<t_type> && std::move_constructible<t_type>;

template <channel_object t_type>
class channel_sender;
template <channel_object t_type>
class channel_receiver;
template <channel_object t_type>
class channel_send_operation;
template <channel_object t_type>
class channel_receive_operation;

struct channel_options final {
    // Bounds buffered and reserved sends. One extra slot permits a value
    // already assigned to a receiver while the buffer fills again.
    // A send may report full while every slot is temporarily in use.
    std::size_t capacity_{0};
};

template <channel_object t_type>
using channel_send_result = delivery_result<t_type, channel_send_status, channel_send_status::sent>;

namespace detail {

struct channel_open final {};
struct channel_closed final {};
struct channel_worker_stopping final {};

template <typename waiter_type>
struct channel_wake_list final {
    waiter_type* head_{nullptr};
    waiter_type* tail_{nullptr};

    void push_back(waiter_type& waiter) noexcept {
        waiter.wake_next_ = nullptr;
        auto* const entry = std::addressof(waiter);
        if (tail_ != nullptr) {
            tail_->wake_next_ = entry;
        } else {
            head_ = entry;
        }
        tail_ = entry;
    }

    void wake_all() noexcept {
        auto* cursor = std::exchange(head_, nullptr);
        tail_ = nullptr;
        while (cursor != nullptr) {
            auto* const current = std::exchange(cursor, cursor->wake_next_);
            current->wake_next_ = nullptr;
            current->wake();
        }
    }
};

template <typename t_type>
struct channel_state;

template <typename t_type>
struct channel_foreign_worker_watcher final {
    channel_foreign_worker_watcher(std::weak_ptr<channel_state<t_type>> channel, worker_id id) noexcept :
        channel_(std::move(channel)),
        worker_id_(id) {}

    void worker_stopping() noexcept {
        if (auto channel = channel_.lock()) {
            channel->foreign_worker_stopping(*this);
        }
    }

    // First member: unlinks after the other members are destroyed.
    worker_shutdown_registration shutdown_registration_;
    std::weak_ptr<channel_state<t_type>> channel_;
    const worker_id worker_id_;
    // Under the channel lock, the active list owns one watcher per foreign
    // worker with queued sends. previous_link_ points to the link owning this
    // entry; next_ is reused to batch unregistration outside the channel lock.
    std::shared_ptr<channel_foreign_worker_watcher>* previous_link_{nullptr};
    std::shared_ptr<channel_foreign_worker_watcher> next_;
    std::size_t pending_waiters_{0};
};

template <typename t_type>
struct channel_send_wake_batch final {
    channel_wake_list<channel_send_operation<t_type>> waiters_;
    std::shared_ptr<channel_foreign_worker_watcher<t_type>> retired_watchers_;

    void release_watchers() noexcept {
        while (retired_watchers_) {
            auto watcher = std::move(retired_watchers_);
            retired_watchers_ = std::move(watcher->next_);
        }
    }

    void wake_all() noexcept {
        release_watchers();
        waiters_.wake_all();
    }
};

template <typename t_type>
struct channel_wake_batch final {
    channel_wake_list<channel_receive_operation<t_type>> receives_;
    channel_send_wake_batch<t_type> sends_;
};

template <typename t_type>
struct channel_state final {
    struct node final {
        std::optional<t_type> value_;
        node* next_{nullptr};
    };

    using foreign_worker_watcher = channel_foreign_worker_watcher<t_type>;
    using send_wake_batch = channel_send_wake_batch<t_type>;

    static std::size_t slot_count(std::size_t capacity) {
        if (capacity == 0) {
            throw std::invalid_argument("channel capacity must be nonzero");
        }
        if (capacity == (std::numeric_limits<std::size_t>::max)()) {
            throw std::length_error("channel capacity is too large");
        }
        return capacity + 1;
    }

    channel_state(worker_ref target, std::size_t requested_capacity) :
        worker_(std::move(target)),
        slots_(slot_count(requested_capacity)),
        capacity_(requested_capacity) {
        if (!worker_.valid()) {
            throw std::invalid_argument("channel requires a valid worker");
        }
        for (auto& slot : slots_) {
            slot.next_ = free_;
            free_ = &slot;
        }
    }

    [[nodiscard]] std::unique_lock<std::mutex> lock_state() {
        return std::unique_lock(mutex_);
    }

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    [[nodiscard]] std::optional<channel_send_status> check_open_locked() const noexcept {
        if (std::holds_alternative<channel_closed>(lifecycle_)) {
            return channel_send_status::closed;
        }
        if (std::holds_alternative<channel_worker_stopping>(lifecycle_) || !worker_.accepting()) {
            return channel_send_status::worker_stopping;
        }
        return std::nullopt;
    }

    // Called under mutex_. Reservations hold capacity until publication.
    [[nodiscard]] node* reserve_node() noexcept {
        if (queued_ + reserved_ == capacity_ || free_ == nullptr) {
            return nullptr;
        }
        auto* slot = free_;
        free_ = slot->next_;
        slot->next_ = nullptr;
        ++reserved_;
        return slot;
    }

    void enqueue(node* slot) noexcept {
        slot->next_ = nullptr;
        if (tail_ != nullptr) {
            tail_->next_ = slot;
        } else {
            head_ = slot;
        }
        tail_ = slot;
        ++queued_;
    }

    [[nodiscard]] node* dequeue() noexcept {
        auto* slot = head_;
        if (slot == nullptr) {
            return nullptr;
        }
        head_ = slot->next_;
        if (head_ == nullptr) {
            tail_ = nullptr;
        }
        slot->next_ = nullptr;
        --queued_;
        return slot;
    }

    void recycle(node* slot) noexcept {
        slot->next_ = free_;
        free_ = slot;
    }

    // The channel lock guards both the send FIFO and watcher membership.
    bool detach_send_waiter(channel_send_operation<t_type>& waiter, send_wake_batch& send_wakes) noexcept;

    // Called under mutex_ whenever capacity may have been released: hands
    // each free slot, in FIFO order, to a waiting send_wait() as a
    // reservation it fills once it resumes on its own worker.
    void grant_send_waiters(send_wake_batch& send_wakes) noexcept;
    // Called under mutex_ by close and worker shutdown.
    void complete_send_waiters(channel_send_status status, send_wake_batch& send_wakes) noexcept;
    void complete_receive_waiters(wait_status status, bool preserve_ended, channel_wake_list<channel_receive_operation<t_type>>& receive_wakes) noexcept;

    using receive_wake_list = channel_wake_list<channel_receive_operation<t_type>>;
    // The first batch claims the publisher. Later batches append in commit
    // order; only the publisher may enqueue their continuations on the worker.
    void order_receive_wakes_locked(receive_wake_list& wakes) noexcept;
    void wake_receivers(receive_wake_list& wakes) noexcept;
    void wake(channel_wake_batch<t_type>& wakes) noexcept {
        wakes.sends_.release_watchers();
        wake_receivers(wakes.receives_);
        wakes.sends_.waiters_.wake_all();
    }

    [[nodiscard]] foreign_worker_watcher* find_foreign_watcher_locked(worker_id id) const noexcept {
        for (auto* watcher = foreign_watchers_.get(); watcher != nullptr; watcher = watcher->next_.get()) {
            if (watcher->worker_id_ == id) {
                return watcher;
            }
        }
        return nullptr;
    }

    void link_foreign_watcher_locked(std::shared_ptr<foreign_worker_watcher> watcher) noexcept {
        watcher->previous_link_ = &foreign_watchers_;
        if (foreign_watchers_) {
            foreign_watchers_->previous_link_ = &watcher->next_;
        }
        watcher->next_ = std::move(foreign_watchers_);
        foreign_watchers_ = std::move(watcher);
    }

    // Called under mutex_: publishes a filled reservation to the first live
    // pending receiver or the queue. Returns the rejection when the channel
    // closed or stopped since the reservation, leaving the value in the slot.
    [[nodiscard]] std::optional<channel_send_status> publish_reserved(node* slot, channel_wake_batch<t_type>& wakes) noexcept;

    // Called under mutex_ when a filled reservation is abandoned.
    void release_reserved(node* slot, send_wake_batch& send_wakes) noexcept {
        --reserved_;
        recycle(slot);
        grant_send_waiters(send_wakes);
    }

    // Owns one reserved or claimed slot; user destruction runs without mutex_.
    class node_guard final {
    public:
        node_guard(channel_state& state, node* slot) noexcept :
            state_(state),
            slot_(slot) {}
        node_guard(const node_guard&) = delete;
        node_guard& operator=(const node_guard&) = delete;
        ~node_guard() {
            if (slot_ != nullptr) {
                slot_->value_.reset();
                send_wake_batch send_wakes;
                {
                    auto lock = state_.lock_state();
                    state_.recycle(slot_);
                    state_.grant_send_waiters(send_wakes);
                }
                send_wakes.wake_all();
            }
        }
        void release() noexcept {
            slot_ = nullptr;
        }

    private:
        channel_state& state_;
        node* slot_;
    };

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    std::mutex mutex_;
    std::vector<node> slots_;
    const std::size_t capacity_;
    node* free_{nullptr};
    node* head_{nullptr};
    node* tail_{nullptr};
    std::size_t queued_{0};
    std::size_t reserved_{0};
    using lifecycle_type = std::variant<channel_open, channel_closed, channel_worker_stopping>;
    lifecycle_type lifecycle_;
    bool receiver_closed_{false};
    intrusive_waiter_fifo<channel_receive_operation<t_type>> receive_waiters_;
    intrusive_waiter_fifo<channel_send_operation<t_type>> send_waiters_;
    std::shared_ptr<foreign_worker_watcher> foreign_watchers_;

    void close(bool retire_receiver) noexcept;
    void worker_stopping() noexcept;
    void foreign_worker_stopping(foreign_worker_watcher& watcher) noexcept;

private:
    // Guarded by mutex_; the active publisher may be outside the lock.
    receive_wake_list queued_receive_wakes_;
    bool publishing_receive_wakes_{false};

    void discard_buffered() noexcept;
};

template <typename t_type>
void channel_state<t_type>::close(bool retire_receiver) noexcept {
    bool drain = false;
    channel_wake_batch<t_type> wakes;
    {
        auto lock = lock_state();
        // The first receiver retirement owns the drain, including when a
        // buffered value's destructor closes or destroys the receiver again.
        drain = retire_receiver && !std::exchange(receiver_closed_, true);
        if (std::holds_alternative<channel_open>(lifecycle_)) {
            lifecycle_.template emplace<channel_closed>();
            // A close cannot overtake a bound that already ended a pending wait.
            complete_receive_waiters(wait_status::closed, true, wakes.receives_);
            complete_send_waiters(channel_send_status::closed, wakes.sends_);
        }
    }
    wake(wakes);
    if (drain) {
        discard_buffered();
    }
}

// Retirement leaves the lifecycle closed or stopping, so no sender can publish
// again and the queue only shrinks here. Buffered values die now, on the
// retiring thread, rather than with the last sender wherever it drops. Each
// value is unpublished under the lock but destroyed in its slot after the lock
// is released, so its destructor may close this channel or drop its endpoints;
// the caller keeps the state alive until the drain returns.
template <typename t_type>
void channel_state<t_type>::discard_buffered() noexcept {
    for (;;) {
        node* retired;
        {
            auto lock = lock_state();
            retired = dequeue();
        }
        if (retired == nullptr) {
            return;
        }
        node_guard guard(*this, retired);
    }
}

template <typename t_type>
void channel_state<t_type>::worker_stopping() noexcept {
    channel_wake_batch<t_type> wakes;
    {
        auto lock = lock_state();
        lifecycle_.template emplace<channel_worker_stopping>();
        complete_receive_waiters(wait_status::worker_stopping, false, wakes.receives_);
        complete_send_waiters(channel_send_status::worker_stopping, wakes.sends_);
    }
    wake(wakes);
}

}  // namespace detail

// One send_wait(): single-use, movable only before it is awaited. It owns the
// value until delivery and returns it in the result otherwise. A slot granted
// while it waits is reserved for it and filled when it resumes on the worker
// that awaited it.
// An already-stopped token or expired deadline rejects before reserving a slot;
// after admission cancellation remains cooperative and does not undo delivery.
template <channel_object t_type>
class channel_send_operation final : private worker_completion_node {
    enum class phase : std::uint8_t {
        cold,
        started,
        moved_from,
    };

public:
    channel_send_operation(const channel_send_operation&) = delete;
    channel_send_operation& operator=(const channel_send_operation&) = delete;
    channel_send_operation(channel_send_operation&& other) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
        worker_completion_node{nullptr, &run_completion},
        value_([&other]() -> t_type&& {
            if (other.phase_ == phase::started) {
                std::terminate();
            }
            return std::move(other.value_);
        }()),
        bounds_(std::move(other.bounds_)) {
        // Keep the source bound to its channel if moving the payload throws.
        state_ = std::move(other.state_);
        phase_ = std::exchange(other.phase_, phase::moved_from);
    }
    channel_send_operation& operator=(channel_send_operation&&) = delete;
    void operator&() const = delete;

    ~channel_send_operation() {
        stop_registration_.reset();
        // Clean up any pre-suspend waiter attachment or reserved slot under the lock.
        if (state_ && phase_ == phase::started) {
            typename state_type::send_wake_batch send_wakes;
            {
                auto lock = state_->lock_state();
                if (completion_.unconsumed_after_suspend()) {
                    std::terminate();
                }
                state_->detach_send_waiter(*this, send_wakes);
                if (auto unconsumed = completion_.take_ready_before_suspend(); unconsumed && unconsumed->slot_ != nullptr) {
                    state_->release_reserved(unconsumed->slot_, send_wakes);
                }
            }
            send_wakes.wake_all();
        }
    }

    [[nodiscard]] bool await_ready() {
        if (phase_ != phase::cold) {
            throw std::logic_error("channel send cannot be awaited");
        }
        phase_ = phase::started;
        if (!state_) {
            complete_ready({channel_send_status::closed, nullptr});
            return true;
        }
        worker_ = worker_ref::current();
        bounds_.start(worker_, "channel send_wait must be awaited on a worker");
        auto& state = *state_;
        // The candidate is registered and, if unused, destroyed without
        // the channel lock. It becomes visible only with its first waiter.
        using watcher_type = typename state_type::foreign_worker_watcher;
        std::shared_ptr<watcher_type> candidate;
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
            if (auto* slot = state.reserve_node()) {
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
            candidate = std::make_shared<watcher_type>(state_, worker_.id());
            if (!worker_.register_shutdown(candidate, &watcher_type::shutdown_registration_)) {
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

    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        auto& state = *state_;
        typename state_type::send_wake_batch send_wakes;
        bool armed = false;
        try {
            armed = bounds_.arm_deadline<channel_send_operation, &channel_send_operation::on_end>(*this);
        } catch (...) {
            bool detached;
            {
                auto lock = state.lock_state();
                detached = state.detach_send_waiter(*this, send_wakes);
            }
            send_wakes.wake_all();
            if (detached) {
                throw;
            }
            // A reservation or terminal status was already committed.
            return false;
        }
        bool suspended = false;
        {
            auto lock = state.lock_state();
            if (queued_ && (!armed || !worker_.accepting())) {
                state.detach_send_waiter(*this, send_wakes);
                complete_ready({channel_send_status::worker_stopping, nullptr});
            }
            suspended = completion_.suspend(continuation);
        }
        send_wakes.wake_all();
        if (!suspended) {
            bounds_.cancel_deadline();
        }
        // Registered only once the wait really suspends; a stop already
        // requested runs the callback inline and completes the wait.
        if (suspended && bounds_.token().stoppable()) {
            // Unregistration keeps the waiter alive through the callback.
            bounds_.token().register_callback(stop_registration_, [this]() noexcept {
                on_end(wait_status::cancelled);
            });
        }
        return suspended;
    }

    [[nodiscard]] channel_send_result<t_type> await_resume() {
        using result_type = channel_send_result<t_type>;
        const auto outcome = completion_.take_value();
        if (outcome.status_ != channel_send_status::sent) {
            return detail::delivery_access::reject<result_type>(outcome.status_, std::move(value_));
        }
        auto& state = *state_;
        typename state_type::node_guard guard(state, outcome.slot_);
        try {
            outcome.slot_->value_.emplace(std::move(value_));
        } catch (...) {
            typename state_type::send_wake_batch send_wakes;
            {
                auto lock = state.lock_state();
                state.release_reserved(outcome.slot_, send_wakes);
                guard.release();
            }
            send_wakes.wake_all();
            throw;
        }
        std::optional<channel_send_status> rejection;
        detail::channel_wake_batch<t_type> wakes;
        {
            auto lock = state.lock_state();
            rejection = state.publish_reserved(outcome.slot_, wakes);
            if (!rejection) {
                guard.release();
            }
        }
        state.wake(wakes);
        if (rejection) {
            return detail::delivery_access::reject<result_type>(*rejection, std::move(*outcome.slot_->value_));
        }
        return detail::delivery_access::accept<result_type>();
    }

private:
    using state_type = detail::channel_state<t_type>;
    using node = typename state_type::node;

    friend class channel_sender<t_type>;
    friend struct detail::channel_state<t_type>;
    friend struct detail::channel_wake_list<channel_send_operation>;
    friend class intrusive_waiter_fifo<channel_send_operation>;

    struct outcome_type final {
        channel_send_status status_;
        // The reserved slot when status_ is sent.
        node* slot_;
    };

    channel_send_operation(std::shared_ptr<state_type> state_value, t_type&& value, operation_options options) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
        worker_completion_node{nullptr, &run_completion},
        state_(std::move(state_value)),
        value_(std::move(value)),
        bounds_(std::move(options)) {}

    channel_send_operation(std::shared_ptr<state_type> state_value, const t_type& value, operation_options options) noexcept(std::is_nothrow_copy_constructible_v<t_type>)
        requires std::copy_constructible<t_type>
        :
        worker_completion_node{nullptr, &run_completion},
        state_(std::move(state_value)),
        value_(value),
        bounds_(std::move(options)) {}

    static void run_completion(worker_completion_node* node_value) noexcept {
        const auto continuation = static_cast<channel_send_operation*>(node_value)->completion_.continuation();
        continuation.resume();
    }

    [[nodiscard]] static channel_send_status send_status(wait_status status) noexcept {
        switch (status) {
            case wait_status::timed_out:
                return channel_send_status::timed_out;
            case wait_status::cancelled:
                return channel_send_status::cancelled;
            default:
                return channel_send_status::worker_stopping;
        }
    }

    [[nodiscard]] std::optional<channel_send_status> check_wait_ended() const noexcept {
        if (const auto ended = bounds_.ended()) {
            return send_status(*ended);
        }
        if (!worker_.accepting()) {
            return channel_send_status::worker_stopping;
        }
        return std::nullopt;
    }

    void complete_ready(outcome_type outcome) noexcept {
        (void)completion_.complete(std::move(outcome));
    }

    // Under the state lock, once removed from the queue. Returns true if the
    // caller must invoke wake() after releasing the lock.
    [[nodiscard]] bool complete_locked(outcome_type outcome) noexcept {
        return completion_.complete(std::move(outcome));
    }

    void wake() noexcept {
        bounds_.cancel_deadline();
        const auto worker = worker_;
        this->next_ = nullptr;
        worker.enqueue_completion_or_terminate(*this);
    }

    void on_end(wait_status status) noexcept {
        typename state_type::send_wake_batch send_wakes;
        {
            auto lock = state_->lock_state();
            if (state_->detach_send_waiter(*this, send_wakes) && complete_locked({send_status(status), nullptr})) {
                send_wakes.waiters_.push_back(*this);
            }
        }
        send_wakes.wake_all();
    }

    std::shared_ptr<state_type> state_;
    channel_send_operation* previous_{nullptr};
    channel_send_operation* next_{nullptr};
    channel_send_operation* wake_next_{nullptr};
    typename state_type::foreign_worker_watcher* foreign_watcher_{nullptr};
    t_type value_;
    // The awaiting worker, which may differ from the channel's.
    worker_ref worker_;
    wait_bounds bounds_;
    bool queued_{false};
    phase phase_{phase::cold};
    suspend_race_state<outcome_type> completion_;
    // Last so callback unregistration completes before anything it touches
    // begins destruction.
    stop_registration stop_registration_;
};

template <channel_object t_type>
class channel_receive_operation final : private worker_completion_node {
    enum class phase : std::uint8_t {
        cold,
        started,
        moved_from,
    };

public:
    channel_receive_operation(channel_receive_operation&& other) noexcept :
        worker_completion_node{nullptr, &run_completion},
        state_([&other]() -> std::shared_ptr<state_type> {
            if (other.phase_ == phase::started) {
                std::terminate();
            }
            return std::move(other.state_);
        }()),
        bounds_(std::move(other.bounds_)),
        phase_(std::exchange(other.phase_, phase::moved_from)) {}
    channel_receive_operation(const channel_receive_operation&) = delete;
    channel_receive_operation& operator=(const channel_receive_operation&) = delete;
    channel_receive_operation& operator=(channel_receive_operation&&) = delete;
    void operator&() const = delete;

    ~channel_receive_operation() {
        stop_registration_.reset();
        if (state_ && phase_ == phase::started) {
            node* ready_slot = nullptr;
            {
                auto lock = state_->lock_state();
                if (completion_.unconsumed_after_suspend()) {
                    std::terminate();
                }
                (void)state_->receive_waiters_.remove(*this);
                if (auto unconsumed = completion_.take_ready_before_suspend(); unconsumed && unconsumed->has_value()) {
                    ready_slot = unconsumed->value();
                }
            }
            if (ready_slot != nullptr) {
                typename state_type::node_guard guard(*state_, ready_slot);
            }
        }
    }

    [[nodiscard]] bool await_ready() {
        if (phase_ != phase::cold || !state_) {
            throw std::logic_error("channel receive cannot be awaited");
        }
        phase_ = phase::started;
        bounds_.start(state_->worker(), "channel receive must run on its bound worker");
        auto& owner_value = *state_;
        typename state_type::send_wake_batch send_wakes;
        bool ready = false;
        {
            auto lock = owner_value.lock_state();
            if (!owner_value.receiver_closed_) {
                if (auto* item = owner_value.dequeue()) {
                    owner_value.grant_send_waiters(send_wakes);
                    (void)completion_.complete(wait_result<node*>::from_value(item));
                    ready = true;
                }
            }
            if (!ready) {
                if (std::holds_alternative<detail::channel_worker_stopping>(owner_value.lifecycle_)) {
                    (void)completion_.complete(wait_result<node*>::from_status(wait_status::worker_stopping));
                    ready = true;
                } else if (std::holds_alternative<detail::channel_closed>(owner_value.lifecycle_)) {
                    (void)completion_.complete(wait_result<node*>::from_status(wait_status::closed));
                    ready = true;
                } else if (const auto ended = bounds_.ended()) {
                    (void)completion_.complete(wait_result<node*>::from_status(*ended));
                    ready = true;
                } else {
                    assert(std::holds_alternative<detail::channel_open>(owner_value.lifecycle_));
                    owner_value.receive_waiters_.push_back(*this);
                }
            }
        }
        send_wakes.wake_all();
        return ready;
    }

    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        auto& owner_value = *state_;
        bool armed = false;
        try {
            armed = bounds_.arm_deadline<channel_receive_operation, &channel_receive_operation::on_end>(*this);
        } catch (...) {
            auto lock = owner_value.lock_state();
            if (owner_value.receive_waiters_.remove(*this)) {
                throw;
            }
            // A value or terminal status was already committed.
            return false;
        }
        bool cancel_timer = false;
        bool suspended = false;
        {
            auto lock = owner_value.lock_state();
            if (!armed) {
                if (owner_value.receive_waiters_.remove(*this)) {
                    (void)completion_.complete(wait_result<node*>::from_status(wait_status::worker_stopping));
                }
            } else if (!queued_) {
                cancel_timer = true;
            }
            suspended = completion_.suspend(continuation);
            if (!suspended) {
                cancel_timer = true;
            }
        }
        if (cancel_timer) {
            bounds_.cancel_deadline();
        }
        if (suspended && bounds_.token().stoppable()) {
            bounds_.token().register_callback(stop_registration_, [this]() noexcept {
                on_end(wait_status::cancelled);
            });
        }
        return suspended;
    }

    [[nodiscard]] wait_result<t_type> await_resume() {
        auto result = completion_.take_value();
        if (!result.has_value()) {
            return wait_result<t_type>::from_status(result.status());
        }
        const auto state = detail::receive_access::pin<t_type>(*this);
        auto* item = result.value();
        typename state_type::node_guard guard(*state, item);
        return wait_result<t_type>::from_value(std::move(*item->value_));
    }

private:
    friend class channel_receiver<t_type>;
    friend struct detail::receive_access;
    friend struct detail::channel_state<t_type>;
    friend struct detail::channel_wake_list<channel_receive_operation>;
    friend class intrusive_waiter_fifo<channel_receive_operation>;

    using state_type = detail::channel_state<t_type>;
    using node = typename state_type::node;

    channel_receive_operation(std::shared_ptr<state_type> state_value, operation_options options) noexcept :
        worker_completion_node{nullptr, &run_completion},
        state_(std::move(state_value)),
        bounds_(std::move(options)) {}

    static void run_completion(worker_completion_node* node_value) noexcept {
        const auto continuation = static_cast<channel_receive_operation*>(node_value)->completion_.continuation();
        continuation.resume();
    }

    [[nodiscard]] bool complete_result(wait_result<node*>&& result_value) noexcept {
        return completion_.complete(std::move(result_value));
    }

    [[nodiscard]] bool complete_status(wait_status status) noexcept {
        return completion_.complete(wait_result<node*>::from_status(status));
    }

    void wake() noexcept {
        bounds_.cancel_deadline();
        const auto worker = state_->worker();
        this->next_ = nullptr;
        worker.enqueue_completion_or_terminate(*this);
    }

    void on_end(wait_status status) noexcept {
        auto& state = *state_;
        detail::channel_wake_list<channel_receive_operation> wakes;
        {
            auto lock = state.lock_state();
            if (state.receive_waiters_.remove(*this) && complete_status(status)) {
                wakes.push_back(*this);
                state.order_receive_wakes_locked(wakes);
            }
        }
        state.wake_receivers(wakes);
    }

    std::shared_ptr<state_type> state_;
    channel_receive_operation* previous_{nullptr};
    channel_receive_operation* next_{nullptr};
    channel_receive_operation* wake_next_{nullptr};
    wait_bounds bounds_;
    bool queued_{false};
    phase phase_{phase::cold};
    suspend_race_state<wait_result<node*>> completion_;
    // Last so callback unregistration completes before anything it touches
    // begins destruction.
    stop_registration stop_registration_;
};

namespace detail {

template <typename t_type>
bool channel_state<t_type>::detach_send_waiter(channel_send_operation<t_type>& waiter, send_wake_batch& send_wakes) noexcept {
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

template <typename t_type>
void channel_state<t_type>::grant_send_waiters(send_wake_batch& send_wakes) noexcept {
    while (auto* waiter = send_waiters_.front()) {
        if (!std::holds_alternative<channel_open>(lifecycle_)) {
            return;
        }
        // The sender's timer, stop callback, or worker shutdown may still
        // be pending. An ended wait cannot claim newly available capacity.
        if (const auto ended = waiter->check_wait_ended()) {
            detach_send_waiter(*waiter, send_wakes);
            if (waiter->complete_locked({*ended, nullptr})) {
                send_wakes.waiters_.push_back(*waiter);
            }
            continue;
        }
        auto* slot = reserve_node();
        if (slot == nullptr) {
            return;
        }
        detach_send_waiter(*waiter, send_wakes);
        if (waiter->complete_locked({channel_send_status::sent, slot})) {
            send_wakes.waiters_.push_back(*waiter);
        }
    }
}

template <typename t_type>
void channel_state<t_type>::complete_send_waiters(channel_send_status status, send_wake_batch& send_wakes) noexcept {
    while (auto* waiter = send_waiters_.front()) {
        detach_send_waiter(*waiter, send_wakes);
        const auto ended = status == channel_send_status::closed ? waiter->bounds_.ended() : std::nullopt;
        if (waiter->complete_locked({ended ? waiter->send_status(*ended) : status, nullptr})) {
            send_wakes.waiters_.push_back(*waiter);
        }
    }
}

template <typename t_type>
void channel_state<t_type>::complete_receive_waiters(wait_status status, bool preserve_ended, channel_wake_list<channel_receive_operation<t_type>>& receive_wakes) noexcept {
    while (auto* waiter = receive_waiters_.front()) {
        (void)receive_waiters_.remove(*waiter);
        const auto ended = preserve_ended ? waiter->bounds_.ended() : std::nullopt;
        if (waiter->complete_status(ended.value_or(status))) {
            receive_wakes.push_back(*waiter);
        }
    }
    order_receive_wakes_locked(receive_wakes);
}

template <typename t_type>
void channel_state<t_type>::order_receive_wakes_locked(receive_wake_list& wakes) noexcept {
    if (wakes.head_ == nullptr) {
        return;
    }
    if (!publishing_receive_wakes_) {
        publishing_receive_wakes_ = true;
        return;
    }
    if (queued_receive_wakes_.tail_ == nullptr) {
        queued_receive_wakes_.head_ = wakes.head_;
    } else {
        queued_receive_wakes_.tail_->wake_next_ = wakes.head_;
    }
    queued_receive_wakes_.tail_ = wakes.tail_;
    wakes = {};
}

template <typename t_type>
void channel_state<t_type>::wake_receivers(receive_wake_list& wakes) noexcept {
    if (wakes.head_ == nullptr) {
        return;
    }
    for (;;) {
        wakes.wake_all();
        auto lock = lock_state();
        if (queued_receive_wakes_.head_ == nullptr) {
            publishing_receive_wakes_ = false;
            return;
        }
        wakes = std::exchange(queued_receive_wakes_, {});
    }
}

template <typename t_type>
void channel_state<t_type>::foreign_worker_stopping(foreign_worker_watcher& watcher) noexcept {
    send_wake_batch send_wakes;
    {
        auto lock = lock_state();
        // The registry pins this exact watcher through the callback. A
        // candidate not yet linked or a watcher already retired has no waiters.
        for (auto* waiter = send_waiters_.front(); watcher.pending_waiters_ != 0;) {
            auto* const next = waiter->next_;
            if (waiter->foreign_watcher_ == std::addressof(watcher)) {
                detach_send_waiter(*waiter, send_wakes);
                if (waiter->complete_locked({channel_send_status::worker_stopping, nullptr})) {
                    send_wakes.waiters_.push_back(*waiter);
                }
            }
            waiter = next;
        }
    }
    send_wakes.wake_all();
}

template <typename t_type>
std::optional<channel_send_status> channel_state<t_type>::publish_reserved(node* slot, channel_wake_batch<t_type>& wakes) noexcept {
    --reserved_;
    auto rejection = check_open_locked();
    if (!rejection) {
        while (auto* waiter = receive_waiters_.front()) {
            (void)receive_waiters_.remove(*waiter);
            if (const auto ended = waiter->bounds_.ended()) {
                if (waiter->complete_status(*ended)) {
                    wakes.receives_.push_back(*waiter);
                }
                continue;
            }
            if (waiter->complete_result(wait_result<node*>::from_value(slot))) {
                wakes.receives_.push_back(*waiter);
            }
            order_receive_wakes_locked(wakes.receives_);
            // A direct handoff never occupied the queue.
            grant_send_waiters(wakes.sends_);
            return rejection;
        }
        enqueue(slot);
        order_receive_wakes_locked(wakes.receives_);
    }
    return rejection;
}

}  // namespace detail

template <channel_object t_type>
class channel_sender final {
public:
    channel_sender() noexcept {
        static_assert(channel_value<t_type>);
    }
    channel_sender(const channel_sender&) noexcept = default;
    channel_sender& operator=(const channel_sender&) noexcept = default;
    channel_sender(channel_sender&&) noexcept = default;
    channel_sender& operator=(channel_sender&&) noexcept = default;
    ~channel_sender() {
        static_assert(channel_value<t_type>);
    }

    [[nodiscard]] bool valid() const noexcept {
        return state_ != nullptr;
    }

    // The sender must remain alive throughout the call, including payload
    // moves and destruction. Concurrent sends are delivered in publication
    // order; closure during a payload move returns that value as rejected.
    // Never reports timed_out or cancelled.
    [[nodiscard]] channel_send_result<t_type> send(t_type&& value) const {
        return send_impl(std::move(value));
    }
    [[nodiscard]] channel_send_result<t_type> send(const t_type& value) const
        requires std::copy_constructible<t_type>
    {
        return send_impl(value);
    }

    // The waiting form of send(): a cold operation that, once awaited, takes a
    // free slot at once or suspends until the receiver releases one. Waiting
    // senders are served in FIFO order. It must be awaited on a worker thread,
    // which is where it resumes (std::logic_error elsewhere); the channel's
    // worker need not be that worker. A value that is not delivered -- the
    // channel closed or its worker stopped, the awaiting worker stopped
    // (worker_stopping), options.timeout_ elapsed (timed_out), or
    // options.stop_token_ fired (cancelled) -- returns in the result. Without
    // a timeout or stop token, the wait lasts until a slot frees, the channel
    // closes, or either worker stops.
    template <typename u_type = t_type>
        requires std::same_as<u_type, t_type> && channel_value<u_type>
    [[nodiscard]] channel_send_operation<t_type> send_wait(t_type&& value, operation_options options = {}) const noexcept(std::is_nothrow_move_constructible_v<u_type>) {
        return channel_send_operation<t_type>(state_, std::move(value), std::move(options));
    }
    template <typename u_type = t_type>
        requires std::same_as<u_type, t_type> && channel_value<u_type> && std::copy_constructible<u_type>
    [[nodiscard]] channel_send_operation<t_type> send_wait(const t_type& value, operation_options options = {}) const noexcept(std::is_nothrow_copy_constructible_v<u_type>) {
        return channel_send_operation<t_type>(state_, value, std::move(options));
    }

    // Stop sending while allowing the receiver to drain buffered values.
    void close() const noexcept {
        if (state_) {
            state_->close(false);
        }
    }

private:
    explicit channel_sender(std::shared_ptr<detail::channel_state<t_type>> state_value) noexcept :
        state_(std::move(state_value)) {}

    template <typename arg_type>
    [[nodiscard]] channel_send_result<t_type> send_impl(arg_type&& value) const {
        // Payload code may synchronously rebind this handle while the call is active.
        const auto state = state_;
        if (state == nullptr) {
            return detail::delivery_access::reject<channel_send_result<t_type>>(channel_send_status::closed, std::forward<arg_type>(value));
        }
        using state_type = detail::channel_state<t_type>;
        typename state_type::node* slot = nullptr;
        std::optional<channel_send_status> rejection;
        {
            auto lock = state->lock_state();
            rejection = state->check_open_locked();
            if (!rejection && (slot = state->reserve_node()) == nullptr) {
                rejection = channel_send_status::full;
            }
        }
        if (rejection) {
            return detail::delivery_access::reject<channel_send_result<t_type>>(*rejection, std::forward<arg_type>(value));
        }

        typename state_type::node_guard guard(*state, slot);
        try {
            slot->value_.emplace(std::forward<arg_type>(value));
        } catch (...) {
            typename state_type::send_wake_batch send_wakes;
            {
                auto lock = state->lock_state();
                state->release_reserved(slot, send_wakes);
                guard.release();
            }
            send_wakes.wake_all();
            throw;
        }
        detail::channel_wake_batch<t_type> wakes;
        {
            auto lock = state->lock_state();
            rejection = state->publish_reserved(slot, wakes);
            if (!rejection) {
                guard.release();
            }
        }
        state->wake(wakes);
        if (rejection) {
            return detail::delivery_access::reject<channel_send_result<t_type>>(*rejection, std::move(*slot->value_));
        }
        return detail::delivery_access::accept<channel_send_result<t_type>>();
    }

    std::shared_ptr<detail::channel_state<t_type>> state_;
    template <channel_value u_type>
    friend std::pair<channel_sender<u_type>, channel_receiver<u_type>> make_channel(worker_ref, channel_options);
};

template <channel_object t_type>
class channel_receiver final {
public:
    channel_receiver() = delete;
    channel_receiver(const channel_receiver&) = delete;
    channel_receiver& operator=(const channel_receiver&) = delete;
    channel_receiver(channel_receiver&&) noexcept = default;
    channel_receiver& operator=(channel_receiver&&) = delete;

    ~channel_receiver() {
        static_assert(channel_value<t_type>);
        close();
    }

    [[nodiscard]] bool valid() const noexcept {
        return state_ != nullptr;
    }
    // The receive operation: single-use, movable only before it is awaited,
    // and started on the receiver's worker by co_await. Dropping a cold one
    // has no effect on the channel. Multiple pending receives are served in
    // strict FIFO order.
    using receive_operation = channel_receive_operation<t_type>;

    // The receiver owns the receive side: destroying it prevents cold receives
    // from consuming buffered values and closes pending receives. Require a
    // named owner so storing an operation cannot silently turn a temporary
    // receiver into an already-closed operation. A relative options.timeout_
    // bounds the wait from its start; a deadline that has passed reports
    // timed_out once nothing is buffered.
    [[nodiscard]] receive_operation receive(operation_options options = {}) & noexcept RUVIA_LIFETIMEBOUND {
        return receive_operation(state_, std::move(options));
    }
    receive_operation receive(operation_options = {}) && = delete;

    // The worker every receive must run on. Makes the receive-side affinity
    // contract queryable instead of only failing at await time. A moved-from
    // receiver has no bound worker and throws std::logic_error.
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND {
        if (!state_) {
            throw std::logic_error("channel receiver has no bound worker");
        }
        return state_->worker_;
    }
    const worker_ref& worker() const&& = delete;

    // Retire the receive side: the first caller destroys buffered values on
    // its thread. Reentrant calls do not restart the drain. Later receives
    // report closed, or worker_stopping if the worker has stopped. The state
    // itself lives until all endpoints and tasks owning it retire.
    void close() noexcept {
        if (state_) {
            // A buffered payload destructor may destroy this receiver and the
            // last sender, so the drain runs on its own owner of the state.
            const auto pinned = state_;
            pinned->close(true);
        }
    }

private:
    explicit channel_receiver(std::shared_ptr<detail::channel_state<t_type>> state_value) noexcept :
        state_(std::move(state_value)) {}

    std::shared_ptr<detail::channel_state<t_type>> state_;
    template <channel_value u_type>
    friend std::pair<channel_sender<u_type>, channel_receiver<u_type>> make_channel(worker_ref, channel_options);
};

template <channel_value t_type>
// The value parameter accepts both lvalue and rvalue worker refs before
// transferring the stable dispatcher endpoint into the channel state.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
[[nodiscard]] std::pair<channel_sender<t_type>, channel_receiver<t_type>> make_channel(worker_ref worker_value, channel_options options) {
    auto state_value = make_worker_wait_state<detail::channel_state<t_type>>(std::move(worker_value), options.capacity_);
    channel_sender<t_type> sender(state_value);
    return std::pair(std::move(sender), channel_receiver<t_type>(std::move(state_value)));
}

}  // namespace ruvia
