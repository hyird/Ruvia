#pragma once

#include <concepts>
#include <coroutine>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

namespace detail {

enum class bounded_wait_arm_mode : std::uint8_t {
    regular,
    retained_io,
};

// Shared intrusive completion node, deadline bounds, suspend-race state, and
// stop registration for one bounded worker wait. Declare as the last member of
// an awaiter so stop callback teardown completes before any state it touches.
class bounded_wait_node final : private worker_completion_node {
public:
    bounded_wait_node(worker_ref worker, operation_options options) noexcept;
    bounded_wait_node(const bounded_wait_node&) = delete;
    bounded_wait_node& operator=(const bounded_wait_node&) = delete;
    void operator&() const = delete;

    [[nodiscard]] wait_bounds& bounds() noexcept {
        return bounds_;
    }
    [[nodiscard]] const wait_bounds& bounds() const noexcept {
        return bounds_;
    }
    [[nodiscard]] suspend_race_state<wait_status>& completion() noexcept {
        return completion_;
    }

    void wake() noexcept;

    // Register before publishing the continuation, never under the domain
    // lock. A stop before linking is observed by the locked admission check.
    template <typename owner_type, void (owner_type::*on_end)(wait_status) noexcept>
    [[nodiscard]] bool arm(owner_type& owner, bounded_wait_arm_mode mode = bounded_wait_arm_mode::regular) {
        const bool armed = mode == bounded_wait_arm_mode::retained_io
            ? wait_bounds_access::arm_io_deadline<owner_type, on_end>(bounds_, owner)
            : bounds_.template arm_deadline<owner_type, on_end>(owner);
        if (armed && bounds_.token().stoppable()) {
            auto callback = [target = std::addressof(owner)]() noexcept {
                (target->*on_end)(wait_status::cancelled);
            };
            static_assert(move_only_function_fits_inline<decltype(callback)>);
            bounds_.token().register_callback(stop_registration_, std::move(callback));
        }
        return armed;
    }

    [[nodiscard]] wait_status take_value() noexcept;

private:
    static void run_completion(worker_completion_node* node);

    wait_bounds bounds_;
    suspend_race_state<wait_status> completion_;
    // Last so callback unregistration completes before timer and completion teardown.
    stop_registration stop_registration_;
};

// One producer and one worker-bound consumer. The producer owns the payload
// until finish(value) commits it. No payload code runs under the reply lock.
class worker_reply {
public:
    class receiver final {
    public:
        receiver(worker_ref worker, operation_options options, const char* affinity_message);
        receiver(const receiver&) = delete;
        receiver& operator=(const receiver&) = delete;
        void operator&() const = delete;

        [[nodiscard]] const wait_bounds& bounds() const noexcept {
            return wait_.bounds();
        }

        // Prepare before publishing work. False means the result can be
        // consumed inline. If publication throws, the producer must close
        // the reply before this unsuspended receiver leaves scope.
        bool prepare(worker_reply& reply);
        [[nodiscard]] bool await_ready() const noexcept {
            return pending_ == nullptr;
        }
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept;
        [[nodiscard]] wait_status await_resume() noexcept {
            return wait_.take_value();
        }

    private:
        bool resolve_locked(worker_reply& reply) noexcept;

        worker_reply* pending_{nullptr};
        bounded_wait_node wait_;
    };

    worker_reply(const worker_reply&) = delete;
    worker_reply& operator=(const worker_reply&) = delete;

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    [[nodiscard]] bool expired() const noexcept;
    bool finish(wait_status status) noexcept;
    void worker_stopping() noexcept;

    // Unlink only after the derived payload and all reply state have retired.
    worker_shutdown_registration shutdown_registration_;

protected:
    explicit worker_reply(worker_ref worker, bounded_wait_arm_mode mode = bounded_wait_arm_mode::regular) noexcept;
    ~worker_reply() = default;

    // With drain, a successful claim transfers exclusive retirement to the
    // producer. Only its value or close may complete the wait from then on.
    [[nodiscard]] bool try_claim(bool drain) noexcept;

private:
    struct draining final {};

    [[nodiscard]] std::optional<wait_status> ended_locked(const bounded_wait_node* waiter) const noexcept;
    [[nodiscard]] bounded_wait_node* commit_locked(wait_status status) noexcept;
    void interrupt(wait_status status) noexcept;

    worker_ref worker_;
    mutable std::mutex mutex_;
    bounded_wait_node* waiter_{nullptr};
    std::variant<bounded_wait_arm_mode, draining, wait_status> state_;
};

template <typename t_type>
using worker_reply_value_t = std::conditional_t<std::is_void_v<t_type>, std::monostate, t_type>;

// A weak, single-producer endpoint. The receiver owns the slot; only a
// delivery in progress pins it. Dropping an unsent endpoint closes the wait.
template <typename t_type>
struct worker_reply_slot final : worker_reply {
    explicit worker_reply_slot(worker_ref worker) noexcept :
        worker_reply(std::move(worker)) {}

    std::optional<worker_reply_value_t<t_type>> value_;

    class sender final {
    public:
        sender() noexcept = default;
        explicit sender(const std::shared_ptr<worker_reply_slot>& state) noexcept :
            state_(state) {}

        sender(const sender&) = delete;
        sender& operator=(const sender&) = delete;
        sender(sender&&) noexcept = default;
        sender& operator=(sender&& other) noexcept {
            if (this != &other) {
                sender incoming(std::move(other));
                state_.swap(incoming.state_);
            }
            return *this;
        }

        ~sender() {
            close();
        }

        [[nodiscard]] bool expired() const noexcept {
            const auto state = state_.lock();
            return !state || state->expired();
        }

        void close() noexcept {
            if (const auto state = std::exchange(state_, {}).lock()) {
                state->finish(wait_status::closed);
            }
        }

        // A throwing constructor leaves the slot empty and the endpoint
        // live: the producer can report that failure or let the endpoint close.
        template <typename... args_type>
        bool emplace(args_type&&... args) {
            const auto state = state_.lock();
            if (!state || state->expired()) {
                return false;
            }
            state->value_.emplace(std::forward<args_type>(args)...);
            state_.reset();
            if (state->finish(wait_status::value)) {
                return true;
            }
            state->value_.reset();
            return false;
        }

    private:
        std::weak_ptr<worker_reply_slot> state_;
    };
};

}  // namespace detail

// A shared owner that links itself into its worker's shutdown registry
// through a worker_shutdown_registration member named shutdown_registration_.
template <typename state_type>
concept worker_shutdown_registered = worker_shutdown_observer<state_type> && std::same_as<decltype(state_type::shutdown_registration_), worker_shutdown_registration>;

// Allocates a worker-bound state and links its shutdown_registration_ into its
// worker's shutdown registry. Losing admission to stop is cancellation even
// when a caller has already checked accepting() before constructing the state.
template <typename state_type, typename... arg_types>
    requires worker_shutdown_registered<state_type> && requires(const state_type& state) {
        { state.worker() } -> std::same_as<const worker_ref&>;
    }
[[nodiscard]] std::shared_ptr<state_type> make_worker_wait_state(arg_types&&... args) {
    auto state_value = std::make_shared<state_type>(std::forward<arg_types>(args)...);
    if (!state_value->worker().register_shutdown(state_value, &state_type::shutdown_registration_)) {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled), "cannot register state on a stopping worker");
    }
    return state_value;
}

// Non-allocating intrusive FIFO linked through previous_/next_/queued_ members.
// Caller's lock guards every call; a waiter must be removed before destruction.
template <typename waiter_type>
class intrusive_waiter_fifo final {
public:
    intrusive_waiter_fifo() noexcept = default;
    intrusive_waiter_fifo(const intrusive_waiter_fifo&) = delete;
    intrusive_waiter_fifo& operator=(const intrusive_waiter_fifo&) = delete;
    intrusive_waiter_fifo(intrusive_waiter_fifo&&) = delete;
    intrusive_waiter_fifo& operator=(intrusive_waiter_fifo&&) = delete;

    [[nodiscard]] waiter_type* front() const noexcept {
        return head_;
    }

    void push_back(waiter_type& waiter) noexcept {
        waiter.previous_ = tail_;
        waiter.next_ = nullptr;
        waiter.queued_ = true;
        if (tail_ != nullptr) {
            tail_->next_ = std::addressof(waiter);
        } else {
            head_ = std::addressof(waiter);
        }
        tail_ = std::addressof(waiter);
    }

    // False when `waiter` was not queued.
    [[nodiscard]] bool remove(waiter_type& waiter) noexcept {
        if (!waiter.queued_) {
            return false;
        }
        if (waiter.previous_ != nullptr) {
            waiter.previous_->next_ = waiter.next_;
        } else {
            head_ = waiter.next_;
        }
        if (waiter.next_ != nullptr) {
            waiter.next_->previous_ = waiter.previous_;
        } else {
            tail_ = waiter.previous_;
        }
        waiter.previous_ = nullptr;
        waiter.next_ = nullptr;
        waiter.queued_ = false;
        return true;
    }

private:
    waiter_type* head_{nullptr};
    waiter_type* tail_{nullptr};
};

namespace detail {

// Shared by the contended waits of one caller worker. The registration in
// each frame joins a racing notification before that frame can be retired.
[[nodiscard]] stop_token wait_shutdown_token(const worker_ref& worker);

enum class fifo_wait_mode : std::uint8_t {
    admission,  // Check interruption before granting new work.
    drain,      // An already available result takes precedence.
    cleanup,    // Already admitted work must finish even during shutdown.
};

// One queue per resource, one address-stable entry per waiting coroutine.
// A handoff may borrow a typed payload slot from that same frame. The resource
// owns the lock so two queues can exchange payloads in one critical section.
template <typename payload_type = std::monostate>
    requires(std::is_lvalue_reference_v<payload_type> || std::same_as<payload_type, std::monostate>)
class bounded_wait_fifo final {
    struct entry final {
        entry(bounded_wait_fifo& queue, worker_ref worker, operation_options options, fifo_wait_mode mode, payload_type payload) noexcept :
            queue_(queue),
            payload_(payload),
            mode_(mode),
            wait_(std::move(worker), std::move(options)) {}

        [[nodiscard]] std::optional<wait_status> ended() const noexcept {
            if (mode_ == fifo_wait_mode::cleanup) {
                return std::nullopt;
            }
            return wait_.bounds().worker().accepting() ? wait_.bounds().ended() : wait_status::worker_stopping;
        }

        [[nodiscard]] bool arm() {
            if (mode_ == fifo_wait_mode::cleanup) {
                return true;
            }
            // The first token and deadline setup can allocate. Finish both
            // before exposing this frame to a foreign stop callback.
            const auto& worker = wait_.bounds().worker();
            const auto stopping = queue_.owner_ == worker.id() ? stop_token{} : wait_shutdown_token(worker);
            if (!wait_.template arm<entry, &entry::on_end>(*this)) {
                return false;
            }
            if (stopping.stoppable()) {
                auto stop = [this]() noexcept {
                    on_end(wait_status::worker_stopping);
                };
                static_assert(move_only_function_fits_inline<decltype(stop)>);
                stopping.register_callback(shutdown_, std::move(stop));
            }
            return true;
        }

        void on_end(wait_status status) noexcept {
            batch ready;
            const std::lock_guard lock(queue_.mutex_);
            if (queue_.pending_.remove(*this)) {
                ready.complete(*this, status);
            }
        }

        bounded_wait_fifo& queue_;
        payload_type payload_;
        fifo_wait_mode mode_;
        entry* previous_{nullptr};
        entry* next_{nullptr};
        bool queued_{false};
        bounded_wait_node wait_;
        stop_registration shutdown_;
    };

public:
    // Declare before locking. Unlink and commit under the resource lock,
    // then publish exactly one resumption per entry after releasing the lock.
    class batch final {
    public:
        ~batch() {
            while (auto* node = ready_.try_pop_front()) {
                node->wait_.wake();
            }
        }

        void complete_all(bounded_wait_fifo& queue, wait_status status) noexcept {
            while (auto* node = queue.pending_.front()) {
                (void)queue.pending_.remove(*node);
                complete(*node, status);
            }
        }

        // A stop or deadline can precede dispatch of its callback. Never
        // reserve a permit, slot or message for an already interrupted head.
        // A non-null slot is already committed; fill or consume it before
        // unlocking. The waiting worker cannot resume until this batch flushes.
        [[nodiscard]] std::remove_reference_t<payload_type>* grant_one(bounded_wait_fifo& queue) noexcept {
            while (auto* node = queue.pending_.front()) {
                (void)queue.pending_.remove(*node);
                if (const auto ended = node->ended()) {
                    complete(*node, *ended);
                    continue;
                }
                complete(*node, wait_status::value);
                return std::addressof(node->payload_);
            }
            return nullptr;
        }

    private:
        friend struct entry;

        void complete(entry& node, wait_status status) noexcept {
            (void)node.wait_.completion().complete(std::move(status));
            ready_.push_back(node);
        }

        intrusive_fifo<entry, &entry::next_> ready_;
    };

    // If the resource itself observes a worker's shutdown, its queues do
    // not need a second subscription for callers on that worker.
    explicit bounded_wait_fifo(std::mutex& mutex, worker_id owner = 0) noexcept :
        mutex_(mutex),
        owner_(owner) {}

    [[nodiscard]] bool empty() const noexcept {
        return pending_.front() == nullptr;
    }

    template <typename probe_type>
    class operation final {
    public:
        operation(bounded_wait_fifo& queue, worker_ref worker, operation_options options, fifo_wait_mode mode, payload_type payload, probe_type probe) :
            probe_(std::move(probe)),
            node_(queue, std::move(worker), std::move(options), mode, payload) {}

        operation(const operation&) = delete;
        operation& operator=(const operation&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready() {
            node_.wait_.bounds().start();
            batch ready;
            const std::lock_guard lock(node_.queue_.mutex_);
            return try_complete_locked(ready, true);
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            // Arm before publication. A synchronous or racing stop sees an
            // unlinked node and the locked recheck observes the stop instead.
            const bool armed = node_.arm();
            batch ready;
            const std::lock_guard lock(node_.queue_.mutex_);
            if (try_complete_locked(ready, armed)) {
                return false;
            }
            node_.queue_.pending_.push_back(node_);
            return node_.wait_.completion().suspend(continuation);
        }

        [[nodiscard]] wait_status await_resume() noexcept {
            node_.shutdown_.reset();
            return node_.wait_.take_value();
        }

    private:
        [[nodiscard]] bool try_complete_locked(batch& ready, bool armed) noexcept {
            const bool drain = node_.mode_ == fifo_wait_mode::drain;
            std::optional<wait_status> status;
            if (drain) {
                status = probe_(ready);
            }
            if (!status) {
                status = armed ? node_.ended() : wait_status::worker_stopping;
            }
            if (!status && !drain) {
                status = probe_(ready);
            }
            if (!status) {
                return false;
            }
            (void)node_.wait_.completion().complete(std::move(*status));
            return true;
        }

        probe_type probe_;
        entry node_;
    };

    // The nonthrowing probe commits a result under the queue lock or returns
    // nullopt to wait. Both the immediate and post-registration path use it.
    template <typename probe_type>
        requires requires(probe_type& probe, batch& ready) {
            { probe(ready) } noexcept -> std::same_as<std::optional<wait_status>>;
        }
    [[nodiscard]] auto wait(worker_ref worker, operation_options options, probe_type probe, fifo_wait_mode mode = fifo_wait_mode::admission, payload_type payload = {}) & {
        return operation<probe_type>(*this, std::move(worker), std::move(options), mode, payload, std::move(probe));
    }

private:
    std::mutex& mutex_;
    worker_id owner_;
    intrusive_waiter_fifo<entry> pending_;
};

}  // namespace detail

}  // namespace ruvia
