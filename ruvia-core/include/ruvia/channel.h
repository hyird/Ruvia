#pragma once

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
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
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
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

// Type-erased link base for one channel slot; derived typed nodes embed
// `std::optional<t_type>` next to this single pointer with zero extra heap
// allocations or virtual dispatch.
struct channel_slot_link {
    channel_slot_link* next_{nullptr};
};

struct channel_send_outcome final {
    channel_send_status status_;
    // The reserved slot when status_ is sent.
    channel_slot_link* slot_;
};

struct channel_foreign_worker_watcher;
struct channel_send_wake_batch;
struct channel_wake_batch;
class channel_state_base;

class channel_send_waiter_base final {
public:
    channel_send_waiter_base(std::shared_ptr<channel_state_base> state_value, operation_options options) noexcept;
    channel_send_waiter_base(channel_send_waiter_base&& other) noexcept;
    channel_send_waiter_base(const channel_send_waiter_base&) = delete;
    channel_send_waiter_base& operator=(const channel_send_waiter_base&) = delete;
    channel_send_waiter_base& operator=(channel_send_waiter_base&&) = delete;
    void operator&() const = delete;
    ~channel_send_waiter_base();

    void require_cold_for_move() const noexcept;
    [[nodiscard]] bool await_ready();
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);
    [[nodiscard]] channel_send_outcome take_outcome() noexcept;
    [[nodiscard]] channel_state_base& state() const noexcept {
        return *state_;
    }

private:
    friend class channel_state_base;
    friend struct channel_send_wake_batch;
    friend class ::ruvia::intrusive_waiter_fifo<channel_send_waiter_base>;

    enum class phase : std::uint8_t {
        cold,
        started,
        moved_from,
    };

    [[nodiscard]] static channel_send_status send_status(wait_status status) noexcept;
    [[nodiscard]] std::optional<channel_send_status> check_wait_ended() const noexcept;
    void complete_ready(channel_send_outcome outcome) noexcept;
    [[nodiscard]] bool complete_locked(channel_send_outcome outcome) noexcept;
    void wake() noexcept;
    void on_end(wait_status status) noexcept;

    std::shared_ptr<channel_state_base> state_;
    channel_send_waiter_base* previous_{nullptr};
    channel_send_waiter_base* next_{nullptr};
    channel_send_waiter_base* wake_next_{nullptr};
    channel_foreign_worker_watcher* foreign_watcher_{nullptr};
    // The awaiting worker, which may differ from the channel's.
    worker_ref worker_;
    bool queued_{false};
    phase phase_{phase::cold};
    // Last so stop callback unregistration completes before anything it touches
    // begins destruction.
    bounded_wait_node<channel_send_outcome> wait_;
};

class channel_receive_waiter_base final {
public:
    channel_receive_waiter_base(std::shared_ptr<channel_state_base> state_value, operation_options options) noexcept;
    channel_receive_waiter_base(channel_receive_waiter_base&& other) noexcept;
    channel_receive_waiter_base(const channel_receive_waiter_base&) = delete;
    channel_receive_waiter_base& operator=(const channel_receive_waiter_base&) = delete;
    channel_receive_waiter_base& operator=(channel_receive_waiter_base&&) = delete;
    void operator&() const = delete;
    ~channel_receive_waiter_base() noexcept = default;

    [[nodiscard]] bool await_ready();
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation);
    [[nodiscard]] wait_result<channel_slot_link*> take_outcome() noexcept;
    // Detaches any pre-suspend waiter attachment and returns an unconsumed
    // ready slot for the typed operation to destroy and recycle.
    [[nodiscard]] channel_slot_link* teardown() noexcept;
    [[nodiscard]] channel_state_base& state() const noexcept {
        return *state_;
    }

private:
    friend class channel_state_base;
    friend struct receive_access;
    friend class ::ruvia::intrusive_waiter_fifo<channel_receive_waiter_base>;

    enum class phase : std::uint8_t {
        cold,
        started,
        moved_from,
    };

    [[nodiscard]] bool complete_result(wait_result<channel_slot_link*>&& result_value) noexcept;
    [[nodiscard]] bool complete_status(wait_status status) noexcept;
    void wake() noexcept;
    void on_end(wait_status status) noexcept;

    std::shared_ptr<channel_state_base> state_;
    channel_receive_waiter_base* previous_{nullptr};
    channel_receive_waiter_base* next_{nullptr};
    channel_receive_waiter_base* wake_next_{nullptr};
    bool queued_{false};
    phase phase_{phase::cold};
    // Last so stop callback unregistration completes before anything it touches
    // begins destruction.
    bounded_wait_node<wait_result<channel_slot_link*>> wait_;
};

// Non-template base owning all channel synchronization, capacity accounting,
// slot queues, waiter FIFOs, foreign-worker shutdown watchers, and wake ordering.
class channel_state_base {
public:
    channel_state_base(const channel_state_base&) = delete;
    channel_state_base& operator=(const channel_state_base&) = delete;

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    void worker_stopping() noexcept;
    // Closes the channel; returns true iff this call retired the receiver side
    // for the first time and the caller must drain buffered values.
    [[nodiscard]] bool close_state(bool retire_receiver) noexcept;
    [[nodiscard]] std::optional<channel_send_status> try_reserve_for_send(channel_slot_link*& slot) noexcept;
    void release_reserved_and_wake(channel_slot_link* slot) noexcept;
    [[nodiscard]] std::optional<channel_send_status> publish_reserved_and_wake(channel_slot_link* slot) noexcept;
    void recycle_and_wake(channel_slot_link* slot) noexcept;
    [[nodiscard]] channel_slot_link* dequeue_for_discard() noexcept;

    // First member: unlinks from the worker registry after every other member
    // (including derived slot storage) is gone.
    worker_shutdown_registration shutdown_registration_;

protected:
    [[nodiscard]] static std::size_t slot_count(std::size_t capacity);

    channel_state_base(worker_ref target, std::size_t requested_capacity);
    ~channel_state_base() noexcept;

    void init_free_slot(channel_slot_link& slot) noexcept {
        slot.next_ = free_;
        free_ = &slot;
    }

private:
    friend class channel_send_waiter_base;
    friend class channel_receive_waiter_base;
    friend struct channel_foreign_worker_watcher;
    friend struct channel_send_wake_batch;
    friend struct channel_wake_batch;

    using slot_queue = intrusive_fifo<channel_slot_link, &channel_slot_link::next_>;
    using receive_wake_list = intrusive_fifo<channel_receive_waiter_base, &channel_receive_waiter_base::wake_next_>;
    using send_wake_list = intrusive_fifo<channel_send_waiter_base, &channel_send_waiter_base::wake_next_>;

    [[nodiscard]] std::unique_lock<std::mutex> lock_state() {
        return std::unique_lock(mutex_);
    }
    [[nodiscard]] std::optional<channel_send_status> check_open_locked() const noexcept;
    [[nodiscard]] channel_slot_link* reserve_slot_locked() noexcept;
    void enqueue_slot_locked(channel_slot_link* slot) noexcept;
    [[nodiscard]] channel_slot_link* dequeue_slot_locked() noexcept;
    void recycle_slot_locked(channel_slot_link* slot) noexcept;

    bool detach_send_waiter_locked(channel_send_waiter_base& waiter, channel_send_wake_batch& send_wakes) noexcept;
    void grant_send_waiters_locked(channel_send_wake_batch& send_wakes) noexcept;
    void complete_send_waiters_locked(channel_send_status status, channel_send_wake_batch& send_wakes) noexcept;
    void complete_receive_waiters_locked(wait_status status, bool preserve_ended, receive_wake_list& receive_wakes) noexcept;
    void order_receive_wakes_locked(receive_wake_list& wakes) noexcept;
    void wake_receivers(receive_wake_list& wakes) noexcept;
    void wake(channel_wake_batch& wakes) noexcept;
    [[nodiscard]] channel_foreign_worker_watcher* find_foreign_watcher_locked(worker_id id) const noexcept;
    void link_foreign_watcher_locked(std::shared_ptr<channel_foreign_worker_watcher> watcher) noexcept;
    [[nodiscard]] std::optional<channel_send_status> publish_reserved_locked(channel_slot_link* slot, channel_wake_batch& wakes) noexcept;
    void release_reserved_locked(channel_slot_link* slot, channel_send_wake_batch& send_wakes) noexcept;
    void foreign_worker_stopping(channel_foreign_worker_watcher& watcher) noexcept;

    worker_ref worker_;
    std::mutex mutex_;
    const std::size_t capacity_;
    channel_slot_link* free_{nullptr};
    slot_queue queue_;
    std::size_t queued_{0};
    std::size_t reserved_{0};
    using lifecycle_type = std::variant<channel_open, channel_closed, channel_worker_stopping>;
    lifecycle_type lifecycle_;
    bool receiver_closed_{false};
    intrusive_waiter_fifo<channel_receive_waiter_base> receive_waiters_;
    intrusive_waiter_fifo<channel_send_waiter_base> send_waiters_;
    std::shared_ptr<channel_foreign_worker_watcher> foreign_watchers_;
    // Guarded by mutex_; the active publisher may be outside the lock.
    receive_wake_list queued_receive_wakes_;
    bool publishing_receive_wakes_{false};
};

template <typename t_type>
struct channel_state final : channel_state_base {
    struct node final : channel_slot_link {
        std::optional<t_type> value_;
    };

    channel_state(worker_ref target, std::size_t requested_capacity) :
        channel_state_base(std::move(target), requested_capacity),
        slots_(slot_count(requested_capacity)) {
        for (auto& slot : slots_) {
            init_free_slot(slot);
        }
    }

    // Owns one reserved or claimed slot; user destruction runs without mutex_.
    class slot_guard final {
    public:
        slot_guard(channel_state& state, channel_slot_link* slot) noexcept :
            state_(state),
            slot_(slot) {}
        slot_guard(const slot_guard&) = delete;
        slot_guard& operator=(const slot_guard&) = delete;
        ~slot_guard() {
            if (slot_ != nullptr) {
                static_cast<node*>(slot_)->value_.reset();
                state_.recycle_and_wake(slot_);
            }
        }
        void release() noexcept {
            slot_ = nullptr;
        }

    private:
        channel_state& state_;
        channel_slot_link* slot_;
    };

    template <typename arg_type>
    [[nodiscard]] channel_send_result<t_type> commit_reserved_slot(channel_slot_link* slot, arg_type&& value) {
        using result_type = channel_send_result<t_type>;
        auto* const entry = static_cast<node*>(slot);
        slot_guard guard(*this, slot);
        try {
            entry->value_.emplace(std::forward<arg_type>(value));
        } catch (...) {
            guard.release();
            release_reserved_and_wake(slot);
            throw;
        }
        const auto rejection = publish_reserved_and_wake(slot);
        if (!rejection) {
            guard.release();
            return delivery_access::accept<result_type>();
        }
        return delivery_access::reject<result_type>(*rejection, std::move(*entry->value_));
    }

    void close_receiver() noexcept {
        if (close_state(true)) {
            discard_buffered();
        }
    }

    // Retirement leaves the lifecycle closed or stopping, so no sender can
    // publish again and the queue only shrinks here. Each value is unpublished
    // under the lock but destroyed in its slot outside the lock.
    void discard_buffered() noexcept {
        while (auto* const retired = dequeue_for_discard()) {
            slot_guard guard(*this, retired);
        }
    }

    std::vector<node> slots_;
};

}  // namespace detail

// One send_wait(): single-use, movable only before it is awaited. It owns the
// value until delivery and returns it in the result otherwise. A slot granted
// while it waits is reserved for it and filled when it resumes on the worker
// that awaited it.
// An already-stopped token or expired deadline rejects before reserving a slot;
// after admission cancellation remains cooperative and does not undo delivery.
template <channel_object t_type>
class channel_send_operation final {
public:
    channel_send_operation(const channel_send_operation&) = delete;
    channel_send_operation& operator=(const channel_send_operation&) = delete;
    channel_send_operation(channel_send_operation&& other) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
        value_([&other]() -> t_type&& {
            other.waiter_.require_cold_for_move();
            return std::move(other.value_);
        }()),
        // Keep the source bound to its channel if moving the payload throws.
        waiter_(std::move(other.waiter_)) {}
    channel_send_operation& operator=(channel_send_operation&&) = delete;
    void operator&() const = delete;
    ~channel_send_operation() = default;

    [[nodiscard]] bool await_ready() {
        return waiter_.await_ready();
    }

    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        return waiter_.await_suspend(continuation);
    }

    [[nodiscard]] channel_send_result<t_type> await_resume() {
        using result_type = channel_send_result<t_type>;
        const auto outcome = waiter_.take_outcome();
        if (outcome.status_ != channel_send_status::sent) {
            return detail::delivery_access::reject<result_type>(outcome.status_, std::move(value_));
        }
        return static_cast<state_type&>(waiter_.state()).commit_reserved_slot(outcome.slot_, std::move(value_));
    }

private:
    using state_type = detail::channel_state<t_type>;

    friend class channel_sender<t_type>;

    channel_send_operation(std::shared_ptr<state_type> state_value, t_type&& value, operation_options options) noexcept(std::is_nothrow_move_constructible_v<t_type>) :
        value_(std::move(value)),
        waiter_(std::move(state_value), std::move(options)) {}

    channel_send_operation(std::shared_ptr<state_type> state_value, const t_type& value, operation_options options) noexcept(std::is_nothrow_copy_constructible_v<t_type>)
        requires std::copy_constructible<t_type>
        :
        value_(value),
        waiter_(std::move(state_value), std::move(options)) {}

    // Declared before waiter_ so moving value_ runs before moving waiter_, and
    // waiter_ tears down before value_ is destroyed.
    t_type value_;
    detail::channel_send_waiter_base waiter_;
};

template <channel_object t_type>
class channel_receive_operation final {
public:
    channel_receive_operation(channel_receive_operation&&) noexcept = default;
    channel_receive_operation(const channel_receive_operation&) = delete;
    channel_receive_operation& operator=(const channel_receive_operation&) = delete;
    channel_receive_operation& operator=(channel_receive_operation&&) = delete;
    void operator&() const = delete;

    ~channel_receive_operation() {
        if (auto* const ready_slot = waiter_.teardown()) {
            auto& owner = static_cast<state_type&>(waiter_.state());
            typename state_type::slot_guard guard(owner, ready_slot);
        }
    }

    [[nodiscard]] bool await_ready() {
        return waiter_.await_ready();
    }

    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        return waiter_.await_suspend(continuation);
    }

    [[nodiscard]] wait_result<t_type> await_resume() {
        auto result = waiter_.take_outcome();
        if (!result.has_value()) {
            return wait_result<t_type>::from_status(result.status());
        }
        const auto state = detail::receive_access::pin<t_type>(waiter_);
        auto* const item = result.value();
        auto& typed_state = static_cast<state_type&>(*state);
        typename state_type::slot_guard guard(typed_state, item);
        return wait_result<t_type>::from_value(std::move(*static_cast<node*>(item)->value_));
    }

private:
    friend class channel_receiver<t_type>;

    using state_type = detail::channel_state<t_type>;
    using node = typename state_type::node;

    channel_receive_operation(std::shared_ptr<state_type> state_value, operation_options options) noexcept :
        waiter_(std::move(state_value), std::move(options)) {}

    detail::channel_receive_waiter_base waiter_;
};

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
            (void)state_->close_state(false);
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
        detail::channel_slot_link* slot = nullptr;
        if (const auto rejection = state->try_reserve_for_send(slot)) {
            return detail::delivery_access::reject<channel_send_result<t_type>>(*rejection, std::forward<arg_type>(value));
        }
        return state->commit_reserved_slot(slot, std::forward<arg_type>(value));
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
        return state_->worker();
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
            pinned->close_receiver();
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
