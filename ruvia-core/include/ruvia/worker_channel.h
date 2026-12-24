#pragma once

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia {

enum class channel_send_status : std::uint8_t {
    sent,
    full,
    closed,
    worker_stopping,
    timed_out,
    cancelled,
};

template <typename t_type>
concept worker_channel_value = std::is_object_v<t_type> && !std::is_const_v<t_type> && !std::is_volatile_v<t_type> && std::move_constructible<t_type>;

template <typename t_type>
concept worker_oneshot_value = std::is_void_v<t_type> || worker_channel_value<t_type>;

namespace detail {

[[nodiscard]] inline channel_send_status to_channel_send_status(wait_status status) noexcept {
    switch (status) {
        case wait_status::value:
            return channel_send_status::sent;
        case wait_status::closed:
            return channel_send_status::closed;
        case wait_status::worker_stopping:
            return channel_send_status::worker_stopping;
        case wait_status::timed_out:
            return channel_send_status::timed_out;
        case wait_status::cancelled:
            return channel_send_status::cancelled;
    }
    return channel_send_status::closed;
}

// Only small, trivial values can cross a critical section inline. All other
// values have a single, stable owner transferred without invoking T.
template <worker_channel_value t_type>
class worker_channel_state final {
    struct wake_batch;
    static constexpr bool inline_item = sizeof(t_type) <= sizeof(void*) &&
        std::is_trivially_move_constructible_v<t_type> && std::is_trivially_move_assignable_v<t_type> &&
        std::is_trivially_destructible_v<t_type> && std::is_nothrow_move_constructible_v<t_type> && std::is_nothrow_move_assignable_v<t_type>;

public:
    using item_type = std::conditional_t<inline_item, std::optional<t_type>, std::unique_ptr<t_type>>;

    template <typename u_type>
    [[nodiscard]] static item_type stage(u_type&& value) {
        if constexpr (inline_item) {
            return item_type(std::in_place, std::forward<u_type>(value));
        } else {
            return std::make_unique<t_type>(std::forward<u_type>(value));
        }
    }

    worker_channel_state(worker_ref worker_value, std::size_t capacity) :
        worker_(std::move(worker_value)),
        capacity_(capacity),
        slots_(std::make_unique<item_type[]>(capacity)) {}

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    [[nodiscard]] std::size_t capacity() const noexcept {
        return capacity_;
    }

    [[nodiscard]] bool closed() const noexcept {
        const std::lock_guard lock(mutex_);
        return terminal_locked().has_value();
    }

    [[nodiscard]] std::size_t size() const noexcept {
        const std::lock_guard lock(mutex_);
        return size_;
    }

    void worker_stopping() noexcept {
        finish(wait_status::worker_stopping, false);
    }

    void close(bool clear_items) noexcept {
        finish(wait_status::closed, clear_items);
    }

    template <typename u_type>
    [[nodiscard]] channel_send_status try_send(u_type&& value) {
        auto item = stage(std::forward<u_type>(value));
        wake_batch ready;
        const std::lock_guard lock(mutex_);
        return offer_locked(item, ready);
    }

    [[nodiscard]] channel_send_status offer(item_type& item, const worker_ref& caller, const stop_token& stop, const operation_deadline& deadline) noexcept {
        wake_batch ready;
        const std::lock_guard lock(mutex_);
        if (stop.stop_requested()) {
            return channel_send_status::cancelled;
        }
        if (deadline.expired()) {
            return channel_send_status::timed_out;
        }
        if (!caller.accepting()) {
            return channel_send_status::worker_stopping;
        }
        return offer_locked(item, ready);
    }

    [[nodiscard]] std::optional<t_type> try_receive() {
        item_type item;
        {
            wake_batch ready;
            const std::lock_guard lock(mutex_);
            if (!take_locked(item, ready)) {
                return std::nullopt;
            }
        }
        return std::optional<t_type>(std::in_place, std::move(*item));
    }

    // A receiver lives in its structured task. Only a contended sender needs
    // a separate owner, pinned by its caller's shutdown registry during a stop.
    struct waiter;
    using wait_queue = intrusive_waiter_fifo<waiter>;

    struct waiter final {
        waiter(worker_channel_state& state, operation_options options) noexcept :
            state_(state),
            worker_(state.worker_),
            queue_(state.receivers_),
            wait_(std::move(options)) {}

        waiter(worker_channel_state& state, const worker_ref& caller, item_type item, operation_options options) noexcept :
            state_(state),
            worker_(caller),
            queue_(state.senders_),
            item_(std::move(item)),
            wait_(std::move(options)) {}

        waiter(const waiter&) = delete;
        waiter& operator=(const waiter&) = delete;
        waiter(waiter&&) = delete;
        waiter& operator=(waiter&&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready() {
            if (sending()) {
                // send() already tried admission before allocating this waiter.
                wait_.bounds().start(worker_, "worker_channel::send must run on its caller worker");
                return false;
            }
            wait_.bounds().start(worker_, "worker_channel::receive must run on its bound worker");
            wake_batch ready;
            const std::lock_guard lock(state_.mutex_);
            return try_complete_locked(true, ready);
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            return suspend_bounded_wait<waiter, &waiter::on_end>(
                wait_, *this, continuation, bounded_wait_arm_mode::regular,
                [](std::coroutine_handle<>) -> bool {
                throw;
            },
                [this](bool armed, auto&& suspend_here) noexcept {
                wake_batch ready;
                const std::lock_guard lock(state_.mutex_);
                if (try_complete_locked(armed, ready)) {
                    return false;
                }
                queue_.push_back(*this);
                suspend_here();
                return true;
            });
        }

        [[nodiscard]] wait_status await_resume() noexcept {
            wait_.reset_stop();
            wait_.cancel_deadline();
            return wait_.completion().take_value();
        }

        void on_end(wait_status status) noexcept {
            wake_batch ready;
            const std::lock_guard lock(state_.mutex_);
            if (queue_.remove(*this)) {
                ready.complete(*this, status);
            }
        }

        waiter* previous_{nullptr};
        waiter* next_{nullptr};
        bool queued_{false};
        worker_channel_state& state_;
        const worker_ref& worker_;
        wait_queue& queue_;
        item_type item_;
        bounded_wait_node<wait_status> wait_;

    private:
        [[nodiscard]] bool sending() const noexcept {
            return &queue_ == &state_.senders_;
        }

        [[nodiscard]] bool try_complete_locked(bool armed, wake_batch& ready) noexcept {
            wait_status status;
            if (!sending() && state_.take_locked(item_, ready)) {
                status = wait_status::value;
            } else if (const auto terminal = state_.terminal_locked()) {
                status = *terminal;
            } else if (!armed || (sending() && !worker_.accepting())) {
                status = wait_status::worker_stopping;
            } else if (const auto ended = wait_.bounds().ended()) {
                status = *ended;
            } else if (sending() && state_.deliver_locked(item_, ready)) {
                status = wait_status::value;
            } else {
                return false;
            }
            (void)wait_.completion().complete(std::move(status));
            return true;
        }
    };

    struct pending_send final {
        pending_send(std::shared_ptr<worker_channel_state> state, worker_ref caller, item_type item, operation_options options) noexcept :
            state_(std::move(state)),
            caller_(std::move(caller)),
            sender_(*state_, caller_, std::move(item), std::move(options)) {}

        void worker_stopping() noexcept {
            sender_.on_end(wait_status::worker_stopping);
        }

        // No pointer into a task frame: a late callback can inspect queue
        // membership even after another thread published and retired the send.
        worker_shutdown_registration shutdown_registration_;
        std::shared_ptr<worker_channel_state> state_;
        worker_ref caller_;
        waiter sender_;
    };

    worker_shutdown_registration shutdown_registration_;

private:
    // Only suspended waiters are linked. Removal arbitrates completion, and
    // their tasks keep them alive until wake() publishes the sole resumption.
    // Reuse next_ after unlinking; draining a shutdown batch cannot allocate.
    struct wake_batch final {
        ~wake_batch() {
            while (auto* node = ready_.try_pop_front()) {
                node->wait_.wake(node->worker_);
            }
        }

        void complete(waiter& node, wait_status status) noexcept {
            (void)node.wait_.completion().complete(std::move(status));
            ready_.push_back(node);
        }

        intrusive_fifo<waiter, &waiter::next_> ready_;
    };

    [[nodiscard]] std::optional<wait_status> terminal_locked() const noexcept {
        if (!terminal_ && !worker_.accepting()) {
            return wait_status::worker_stopping;
        }
        return terminal_;
    }

    // A deadline or stop can precede its callback. Skip every expired head
    // before reserving either a message or the newly available slot.
    [[nodiscard]] waiter* pop_live_locked(wait_queue& queue, wake_batch& ready) noexcept {
        while (auto* node = queue.front()) {
            (void)queue.remove(*node);
            if (&queue == &senders_ && !node->worker_.accepting()) {
                ready.complete(*node, wait_status::worker_stopping);
            } else if (const auto ended = node->wait_.bounds().ended()) {
                ready.complete(*node, *ended);
            } else {
                return node;
            }
        }
        return nullptr;
    }

    [[nodiscard]] channel_send_status offer_locked(item_type& item, wake_batch& ready) noexcept {
        if (const auto terminal = terminal_locked()) {
            return to_channel_send_status(*terminal);
        }
        return deliver_locked(item, ready) ? channel_send_status::sent : channel_send_status::full;
    }

    // A successful admission transfers only an item handle, including when
    // directly satisfying a waiting receiver.
    [[nodiscard]] bool deliver_locked(item_type& item, wake_batch& ready) noexcept {
        if (auto* receiver = pop_live_locked(receivers_, ready)) {
            receiver->item_ = std::move(item);
            ready.complete(*receiver, wait_status::value);
        } else if (size_ < capacity_) {
            push_locked(item);
        } else {
            return false;
        }
        return true;
    }

    void push_locked(item_type& item) noexcept {
        slots_[(head_ + size_) % capacity_] = std::move(item);
        ++size_;
    }

    [[nodiscard]] bool take_locked(item_type& item, wake_batch& ready) noexcept {
        if (size_ == 0) {
            return false;
        }
        item = std::move(slots_[head_]);
        head_ = (head_ + 1) % capacity_;
        --size_;
        if (senders_.front() && !terminal_locked()) {
            if (auto* sender = pop_live_locked(senders_, ready)) {
                push_locked(sender->item_);
                ready.complete(*sender, wait_status::value);
            }
        }
        return true;
    }

    void finish(wait_status status, bool clear_items) noexcept {
        std::unique_ptr<item_type[]> discarded;
        wake_batch ready;
        const std::lock_guard lock(mutex_);
        if (clear_items) {
            discarded.swap(slots_);
            size_ = 0;
        }
        if (terminal_) {
            return;
        }
        terminal_ = status;
        for (auto* queue : {&receivers_, &senders_}) {
            while (auto* node = queue->front()) {
                (void)queue->remove(*node);
                ready.complete(*node, status);
            }
        }
    }

    worker_ref worker_;
    std::size_t capacity_;
    mutable std::mutex mutex_;
    std::unique_ptr<item_type[]> slots_;
    std::size_t head_{0};
    std::size_t size_{0};
    wait_queue receivers_;
    wait_queue senders_;
    std::optional<wait_status> terminal_;
};

template <worker_channel_value t_type>
[[nodiscard]] task<channel_send_status> channel_send_task(std::weak_ptr<worker_channel_state<t_type>> weak, worker_ref caller, typename worker_channel_state<t_type>::item_type item, operation_options options) {
    if (!caller.is_current()) {
        throw std::logic_error("worker_channel::send must run on its caller worker");
    }
    auto state = weak.lock();
    if (!state) {
        co_return channel_send_status::closed;
    }
    const operation_deadline deadline(options.timeout_);
    if (const auto status = state->offer(item, caller, options.stop_token_, deadline); status != channel_send_status::full) {
        co_return status;
    }

    // The same absolute bound covers admission, registration and suspension.
    options.timeout_ = deadline.timeout();
    if (caller.id() == state->worker().id()) {
        // The channel's own registration already covers this worker.
        typename worker_channel_state<t_type>::waiter sender(*state, caller, std::move(item), std::move(options));
        co_return to_channel_send_status(co_await sender);
    }
    using pending_type = typename worker_channel_state<t_type>::pending_send;
    auto pending = std::make_shared<pending_type>(std::move(state), std::move(caller), std::move(item), std::move(options));
    if (!pending->caller_.register_shutdown(pending, &pending_type::shutdown_registration_)) {
        co_return channel_send_status::worker_stopping;
    }
    const auto status = co_await pending->sender_;
    // A racing registry callback can outlive this task. Retire an undelivered
    // payload on the caller, not on the last thread holding the registration.
    pending->sender_.item_.reset();
    co_return to_channel_send_status(status);
}

}  // namespace detail

template <worker_channel_value t_type>
class worker_channel;

// Copyable, cross-thread weak handle to a worker_channel. Holding a sender
// never keeps the receiver or its worker alive.
template <worker_channel_value t_type>
class worker_channel_sender final {
public:
    worker_channel_sender() noexcept = default;
    worker_channel_sender(const worker_channel_sender&) noexcept = default;
    worker_channel_sender& operator=(const worker_channel_sender&) noexcept = default;
    worker_channel_sender(worker_channel_sender&&) noexcept = default;
    worker_channel_sender& operator=(worker_channel_sender&&) noexcept = default;

    [[nodiscard]] bool expired() const noexcept {
        const auto state = state_.lock();
        return !state || state->closed();
    }

    template <typename u_type = t_type>
        requires std::constructible_from<t_type, u_type&&>
    [[nodiscard]] channel_send_status try_send(u_type&& value) const {
        const auto state = state_.lock();
        if (!state) {
            return channel_send_status::closed;
        }
        return state->try_send(std::forward<u_type>(value));
    }

    // Backpressured cross-worker send. Suspends on `caller_worker` when the
    // channel is full until a slot opens, the channel closes, or `options` ends.
    template <typename u_type = t_type>
        requires std::constructible_from<t_type, u_type&&>
    [[nodiscard]] task<channel_send_status> send(const worker_ref& caller_worker, u_type&& value, operation_options options = {}) const {
        auto state = state_;
        auto caller = caller_worker;
        return detail::channel_send_task<t_type>(std::move(state), std::move(caller), detail::worker_channel_state<t_type>::stage(std::forward<u_type>(value)), std::move(options));
    }

    void close() const noexcept {
        if (const auto state = state_.lock()) {
            state->close(false);
        }
    }

private:
    friend class worker_channel<t_type>;

    explicit worker_channel_sender(std::weak_ptr<detail::worker_channel_state<t_type>> state) noexcept :
        state_(std::move(state)) {}

    std::weak_ptr<detail::worker_channel_state<t_type>> state_;
};

// Bounded cross-thread MPSC channel whose receiver is bound to one worker.
// Senders hold weak references so stale producers never retain the channel.
template <worker_channel_value t_type>
class worker_channel final {
public:
    explicit worker_channel(const worker_ref& worker_value, std::size_t capacity = 64) {
        if (!worker_value.valid()) {
            throw std::invalid_argument("worker_channel requires a valid worker");
        }
        if (capacity == 0) {
            throw std::invalid_argument("worker_channel capacity must be nonzero");
        }
        state_ = make_worker_wait_state<detail::worker_channel_state<t_type>>(worker_value, capacity);
    }

    worker_channel(const worker_channel&) = delete;
    worker_channel& operator=(const worker_channel&) = delete;
    worker_channel(worker_channel&&) noexcept = default;
    worker_channel& operator=(worker_channel&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        worker_channel incoming(std::move(other));
        state_.swap(incoming.state_);
        return *this;
    }

    ~worker_channel() {
        if (state_) {
            state_->close(true);
        }
    }

    [[nodiscard]] worker_channel_sender<t_type> sender() const noexcept {
        return worker_channel_sender<t_type>(state_);
    }

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return state_->worker();
    }
    const worker_ref& worker() const&& = delete;

    [[nodiscard]] std::size_t capacity() const noexcept {
        return state_ ? state_->capacity() : 0;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return state_ ? state_->size() : 0;
    }

    [[nodiscard]] bool closed() const noexcept {
        return !state_ || state_->closed();
    }

    template <typename u_type = t_type>
        requires std::constructible_from<t_type, u_type&&>
    [[nodiscard]] channel_send_status try_send(u_type&& value) const {
        // A converting constructor can replace or destroy the channel.
        const auto state = state_;
        if (!state) {
            return channel_send_status::closed;
        }
        return state->try_send(std::forward<u_type>(value));
    }

    [[nodiscard]] std::optional<t_type> try_receive() const {
        if (!state_) {
            return std::nullopt;
        }
        if (!state_->worker().is_current()) {
            throw std::logic_error("worker_channel::try_receive must run on its bound worker");
        }
        return state_->try_receive();
    }

    [[nodiscard]] task<wait_result<t_type>> receive(operation_options options = {}) & {
        return receive_as<wait_result<t_type>>(std::move(options));
    }
    task<wait_result<t_type>> receive(operation_options = {}) && = delete;

    // Closes the channel; queued items may still be drained until empty.
    void close() noexcept {
        if (state_) {
            state_->close(false);
        }
    }

    // Closes the channel and discards queued items immediately outside locks.
    void close_and_clear() noexcept {
        if (state_) {
            state_->close(true);
        }
    }

private:
    friend class worker_wakeup;

    // Snapshot the owner before returning a cold task. Wakeups use the same
    // wait without allocating a second coroutine just to discard monostate.
    template <typename result_type>
    [[nodiscard]] task<result_type> receive_as(operation_options options) {
        if (!state_) {
            throw std::logic_error("worker_channel has been moved from");
        }
        return receive_task<result_type>(state_, std::move(options));
    }

    template <typename result_type>
    [[nodiscard]] static task<result_type> receive_task(std::shared_ptr<detail::worker_channel_state<t_type>> state, operation_options options) {
        typename detail::worker_channel_state<t_type>::waiter receiver(*state, std::move(options));
        const auto status = co_await receiver;
        if constexpr (std::same_as<result_type, wait_status>) {
            co_return status;
        } else {
            if (status != wait_status::value) {
                co_return result_type::from_status(status);
            }
            co_return result_type::from_value(std::move(*receiver.item_));
        }
    }

    std::shared_ptr<detail::worker_channel_state<t_type>> state_;
};

// Cross-thread coalescing wakeup bound to one worker. Multiple notify() calls
// coalesce into one pending wakeup, and weak senders never retain the target.
class worker_wakeup_sender final {
public:
    worker_wakeup_sender() noexcept = default;

    [[nodiscard]] bool expired() const noexcept {
        return sender_.expired();
    }

    // False once the receiver is closed, destroyed, or its worker is stopping.
    bool notify() const noexcept {
        const auto status = sender_.try_send(std::monostate{});
        return status == channel_send_status::sent || status == channel_send_status::full;
    }

    void close() const noexcept {
        sender_.close();
    }

private:
    friend class worker_wakeup;

    explicit worker_wakeup_sender(worker_channel_sender<std::monostate> sender) noexcept :
        sender_(std::move(sender)) {}

    worker_channel_sender<std::monostate> sender_;
};

class worker_wakeup final {
public:
    explicit worker_wakeup(const worker_ref& worker_value) :
        channel_(worker_value, 1) {}

    worker_wakeup(const worker_wakeup&) = delete;
    worker_wakeup& operator=(const worker_wakeup&) = delete;
    worker_wakeup(worker_wakeup&&) noexcept = default;
    worker_wakeup& operator=(worker_wakeup&&) noexcept = default;

    [[nodiscard]] worker_wakeup_sender sender() const noexcept {
        return worker_wakeup_sender(channel_.sender());
    }

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return channel_.worker();
    }
    const worker_ref& worker() const&& = delete;

    bool notify() const noexcept {
        const auto status = channel_.try_send(std::monostate{});
        return status == channel_send_status::sent || status == channel_send_status::full;
    }

    [[nodiscard]] task<wait_status> wait(operation_options options = {}) & {
        return channel_.receive_as<wait_status>(std::move(options));
    }
    task<wait_status> wait(operation_options = {}) && = delete;

    void close() noexcept {
        channel_.close();
    }

private:
    worker_channel<std::monostate> channel_;
};

namespace detail {

template <worker_oneshot_value t_type>
class worker_oneshot_state final {
public:
    using storage_type = std::conditional_t<std::is_void_v<t_type>, std::monostate, t_type>;

    explicit worker_oneshot_state(worker_ref worker_value) noexcept :
        worker_(std::move(worker_value)) {}

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    [[nodiscard]] bool expired() const noexcept {
        const std::lock_guard lock(mutex_);
        return terminal_.has_value() || !worker_.accepting();
    }

    void worker_stopping() noexcept {
        finish(wait_status::worker_stopping);
    }

    // The sole sender constructs value_ directly before publishing it. Only
    // a receiver that observed value may access it. Neither cancellation nor
    // abandonment touches a possibly in-progress construction.
    bool finish(wait_status status) noexcept {
        bounded_wait_node<wait_status>* waiter = nullptr;
        {
            const std::lock_guard lock(mutex_);
            if (terminal_) {
                return false;
            }
            waiter = std::exchange(waiter_, nullptr);
            if (!worker_.accepting()) {
                status = wait_status::worker_stopping;
            } else if (status == wait_status::value && waiter) {
                status = waiter->bounds().ended().value_or(status);
            }
            terminal_ = status;
            if (waiter) {
                (void)waiter->completion().complete(wait_status(status));
            }
        }
        if (waiter) {
            waiter->wake(worker_);
        }
        return status == wait_status::value;
    }

    struct receive_waiter final {
        receive_waiter(worker_oneshot_state& state, operation_options options) noexcept :
            state_(state),
            wait_(std::move(options)) {}

        receive_waiter(const receive_waiter&) = delete;
        receive_waiter& operator=(const receive_waiter&) = delete;
        receive_waiter(receive_waiter&&) = delete;
        receive_waiter& operator=(receive_waiter&&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready() {
            wait_.bounds().start(state_.worker_, "worker_oneshot::receive must run on its bound worker");
            const std::lock_guard lock(state_.mutex_);
            return try_complete_locked(true);
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            return suspend_bounded_wait<receive_waiter, &receive_waiter::on_end>(
                wait_, *this, continuation, bounded_wait_arm_mode::regular,
                [](std::coroutine_handle<>) -> bool {
                throw;
            },
                [this](bool armed, auto&& suspend_here) noexcept {
                const std::lock_guard lock(state_.mutex_);
                if (try_complete_locked(armed)) {
                    return false;
                }
                state_.waiter_ = std::addressof(wait_);
                suspend_here();
                return true;
            });
        }

        [[nodiscard]] wait_status await_resume() noexcept {
            wait_.reset_stop();
            wait_.cancel_deadline();
            return wait_.completion().take_value();
        }

    private:
        [[nodiscard]] bool try_complete_locked(bool armed) noexcept {
            if (!state_.terminal_) {
                if (!armed || !state_.worker_.accepting()) {
                    state_.terminal_ = wait_status::worker_stopping;
                } else {
                    state_.terminal_ = wait_.bounds().ended();
                }
            }
            if (!state_.terminal_) {
                return false;
            }
            (void)wait_.completion().complete(wait_status(*state_.terminal_));
            return true;
        }

        void on_end(wait_status status) noexcept {
            state_.finish(status);
        }

        worker_oneshot_state& state_;
        bounded_wait_node<wait_status> wait_;
    };

    worker_shutdown_registration shutdown_registration_;
    std::optional<storage_type> value_;

private:
    worker_ref worker_;
    mutable std::mutex mutex_;
    bounded_wait_node<wait_status>* waiter_{nullptr};
    std::optional<wait_status> terminal_;
};

}  // namespace detail

template <worker_oneshot_value t_type>
class worker_oneshot;

// Move-only single-use cross-thread reply handle. Holds a weak reference so a
// late reply never extends the receiver or its worker; destroying an unsent
// sender closes the oneshot so the receiver never hangs.
template <worker_oneshot_value t_type>
class worker_oneshot_sender final {
public:
    worker_oneshot_sender() noexcept = default;
    worker_oneshot_sender(const worker_oneshot_sender&) = delete;
    worker_oneshot_sender& operator=(const worker_oneshot_sender&) = delete;
    worker_oneshot_sender(worker_oneshot_sender&&) noexcept = default;
    worker_oneshot_sender& operator=(worker_oneshot_sender&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        worker_oneshot_sender incoming(std::move(other));
        state_.swap(incoming.state_);
        return *this;
    }

    ~worker_oneshot_sender() {
        close();
    }

    [[nodiscard]] bool expired() const noexcept {
        const auto state = state_.lock();
        return !state || state->expired();
    }

    template <typename u_type = t_type>
        requires(!std::is_void_v<t_type> && std::constructible_from<t_type, u_type&&>)
    bool send(u_type&& value) && {
        return deliver(std::forward<u_type>(value));
    }

    bool send() &&
        requires std::is_void_v<t_type>
    {
        return deliver();
    }

    void close() noexcept {
        if (const auto state = std::exchange(state_, {}).lock()) {
            state->finish(wait_status::closed);
        }
    }

private:
    template <worker_oneshot_value u_type>
    friend std::pair<worker_oneshot<u_type>, worker_oneshot_sender<u_type>> make_worker_oneshot(const worker_ref& worker_value);

    explicit worker_oneshot_sender(std::weak_ptr<detail::worker_oneshot_state<t_type>> state) noexcept :
        state_(std::move(state)) {}

    template <typename... args_type>
    bool deliver(args_type&&... args) {
        // Consume the endpoint before invoking user code, but retain its close
        // obligation until construction succeeds (including during unwinding).
        worker_oneshot_sender guard(std::move(*this));
        const auto state = guard.state_.lock();
        if (!state || state->expired()) {
            return false;
        }
        state->value_.emplace(std::forward<args_type>(args)...);
        guard.state_.reset();
        if (state->finish(wait_status::value)) {
            return true;
        }
        state->value_.reset();
        return false;
    }

    std::weak_ptr<detail::worker_oneshot_state<t_type>> state_;
};

// Single-use cross-thread reply receiver bound to one worker.
template <worker_oneshot_value t_type>
class worker_oneshot final {
public:
    worker_oneshot(const worker_oneshot&) = delete;
    worker_oneshot& operator=(const worker_oneshot&) = delete;
    worker_oneshot(worker_oneshot&&) noexcept = default;
    worker_oneshot& operator=(worker_oneshot&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        worker_oneshot incoming(std::move(other));
        state_.swap(incoming.state_);
        return *this;
    }

    ~worker_oneshot() {
        if (state_) {
            state_->finish(wait_status::closed);
        }
    }

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return state_->worker();
    }
    const worker_ref& worker() const&& = delete;

    [[nodiscard]] task<wait_result<t_type>> receive(operation_options options = {}) && {
        if (!state_) {
            throw std::logic_error("worker_oneshot has been moved from");
        }
        return receive_task(std::move(*this), std::move(options));
    }

private:
    template <worker_oneshot_value u_type>
    friend std::pair<worker_oneshot<u_type>, worker_oneshot_sender<u_type>> make_worker_oneshot(const worker_ref& worker_value);

    explicit worker_oneshot(std::shared_ptr<detail::worker_oneshot_state<t_type>> state) noexcept :
        state_(std::move(state)) {}

    // The cold task owns the receiver, including the duty to close if it is
    // discarded while a sender holds a temporary strong reference.
    [[nodiscard]] static task<wait_result<t_type>> receive_task(worker_oneshot receiver, operation_options options) {
        auto& state = *receiver.state_;
        typename detail::worker_oneshot_state<t_type>::receive_waiter waiter(state, std::move(options));
        const auto status = co_await waiter;
        if (status != wait_status::value) {
            co_return wait_result<t_type>::from_status(status);
        }
        if constexpr (std::is_void_v<t_type>) {
            co_return wait_result<void>::from_value();
        } else {
            co_return wait_result<t_type>::from_value(std::move(*state.value_));
        }
    }

    std::shared_ptr<detail::worker_oneshot_state<t_type>> state_;
};

template <worker_oneshot_value t_type>
[[nodiscard]] std::pair<worker_oneshot<t_type>, worker_oneshot_sender<t_type>> make_worker_oneshot(const worker_ref& worker_value) {
    if (!worker_value.valid()) {
        throw std::invalid_argument("make_worker_oneshot requires a valid worker");
    }
    auto state = make_worker_wait_state<detail::worker_oneshot_state<t_type>>(worker_value);
    worker_oneshot_sender<t_type> sender(state);
    return {worker_oneshot<t_type>(std::move(state)), std::move(sender)};
}

}  // namespace ruvia
