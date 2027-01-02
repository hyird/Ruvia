#pragma once

#include <coroutine>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/delivery_result.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia::detail {

template <typename t_type>
struct remote_task_traits final {
    static constexpr bool is_task = false;
    using value_type = t_type;
};

template <typename t_type>
struct remote_task_traits<task<t_type>> final {
    static constexpr bool is_task = true;
    using value_type = t_type;
};

// Construct directly in the shared slot. A failed value construction leaves
// the sender responsible for publishing the exception instead.
template <typename t_type>
using worker_call_reply = worker_reply_slot<std::variant<worker_reply_value_t<t_type>, std::exception_ptr>>;

inline constexpr char worker_call_affinity[] = "worker call must be awaited on its caller worker";
void require_active_call(const wait_bounds& bounds);
[[noreturn]] void throw_call_interrupted(wait_status status);
[[noreturn]] void throw_call_rejected(post_status status);

// An unbound awaitable can complete a child on a foreign thread. Separate
// completion from extraction so the owner retires the frame in await_resume().
template <typename awaiter_type>
struct child_completion final {
    awaiter_type& awaiter_;

    [[nodiscard]] bool await_ready() const {
        return static_cast<bool>(awaiter_.await_ready());
    }
    template <typename promise_type>
    decltype(auto) await_suspend(std::coroutine_handle<promise_type> continuation) const {
        return awaiter_.await_suspend(continuation);
    }
    void await_resume() const noexcept {}
};

struct return_to_owner_worker final {
    const worker_ref& worker_;

    [[nodiscard]] bool await_ready() const noexcept {
        return worker_.is_current();
    }
    void await_suspend(std::coroutine_handle<> continuation) const noexcept {
        const auto worker = worker_;
        worker.defer_resume(continuation);
    }
    void await_resume() const noexcept {}
};

// The job owns fn, or lends it and its context until this task retires. A
// queued job no longer has authority to start once the caller stops waiting.
template <typename result_type, typename fn_type, typename... context_types>
[[nodiscard]] task<void> run_remote_target_task(fn_type fn, typename worker_call_reply<result_type>::sender reply, context_types&... contexts) {
    if (reply.expired()) {
        co_return;
    }
    try {
        const auto worker = worker_ref::current();
        auto awaiter = std::invoke(fn, contexts...).operator co_await();
        co_await child_completion{awaiter};
        co_await return_to_owner_worker{worker};
        if constexpr (std::is_void_v<result_type>) {
            awaiter.await_resume();
            reply.emplace(std::in_place_index<0>);
        } else {
            reply.emplace(std::in_place_index<0>, awaiter.await_resume());
        }
    } catch (...) {
        reply.emplace(std::in_place_index<1>, std::current_exception());
    }
}

// Both hosts invoke prepare synchronously inside the target's reservation.
// The receiver owns the only deadline and stop registration. The sender
// closes it on any subsequent construction failure or unstarted job drop.
template <typename result_type, typename dispatch_type>
[[nodiscard]] task<result_type> dispatch_worker_call(std::optional<worker_ref> caller, operation_options options, dispatch_type dispatch) {
    using reply_type = worker_call_reply<result_type>;
    std::shared_ptr<reply_type> state;
    worker_reply::receiver receiver(caller ? std::move(*caller) : worker_ref::current(), std::move(options), worker_call_affinity);
    require_active_call(receiver.bounds());
    auto prepare = [&receiver, &state] {
        state = make_worker_wait_state<reply_type>(receiver.bounds().worker());
        if (!receiver.prepare(*state)) {
            // An interruption committed inline. Reject the reservation rather
            // than publish a job that has already lost its caller.
            throw_call_interrupted(receiver.await_resume());
        }
        return typename reply_type::sender(state);
    };
    if (const auto posted = dispatch(prepare); posted != post_status::accepted) {
        throw_call_rejected(posted);
    }
    if (const auto status = co_await receiver; status != wait_status::value) {
        throw_call_interrupted(status);
    }
    auto& outcome = *state->value_;
    if (const auto* failure = std::get_if<1>(&outcome)) {
        std::rethrow_exception(*failure);
    }
    if constexpr (!std::is_void_v<result_type>) {
        co_return std::get<0>(std::move(outcome));
    }
}

}  // namespace ruvia::detail
