#include "ruvia/worker_wait.h"

#include <coroutine>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <variant>

#include "ruvia/function_ref.h"
#include "ruvia/operation_options.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_completion_node.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "task/join_dependency.h"
#include "worker/worker_dispatcher.h"

namespace ruvia::detail {

bounded_wait_node::bounded_wait_node(worker_ref worker, operation_options options) noexcept :
    worker_completion_node{nullptr, &run_completion},
    bounds_(std::move(worker), std::move(options)) {}

void bounded_wait_node::wake() noexcept {
    // The receiving worker may destroy the node as soon as it is enqueued.
    const auto worker = bounds_.worker();
    worker.enqueue_completion_or_terminate(*this);
}

namespace {
using pending_wakes = function_ref<bool(const worker_dispatcher&) noexcept>;
}  // namespace

bool worker_dispatcher::join_depends_on_current_thread() const noexcept {
    return join_dependency<worker_dispatcher>::contains(*this) || join_dependency<pending_wakes>::any([this](pending_wakes pending) noexcept {
        return pending(*this);
    });
}

bounded_wait_node::wake_batch::~wake_batch() {
    auto* node = ready_.try_pop_front();
    if (!node) {
        return;
    }
    if (ready_.empty()) {
        static_cast<bounded_wait_node*>(node)->wake();
        return;
    }
    // Posting one wake can reenter join() before the rest are published.
    // Those waiters are already committed: shutdown cannot wake them again.
    const auto contains = [this](const worker_dispatcher& dispatcher) noexcept {
        for (auto* pending = ready_.front(); pending; pending = pending->next_) {
            if (worker_dispatcher::of(static_cast<bounded_wait_node*>(pending)->bounds().worker()) == &dispatcher) {
                return true;
            }
        }
        return false;
    };
    const pending_wakes pending(contains);
    const join_dependency publishing(pending);
    do {
        static_cast<bounded_wait_node*>(node)->wake();
        node = ready_.try_pop_front();
    } while (node);
}

void bounded_wait_node::wake_batch::complete(bounded_wait_node& node, wait_status status) noexcept {
    (void)node.completion_.complete(std::move(status));
    ready_.push_back(node);
}

void bounded_wait_node::run_completion(worker_completion_node* node) {
    static_cast<bounded_wait_node*>(node)->completion_.continuation().resume();
}

wait_status bounded_wait_node::take_value() noexcept {
    stop_registration_.reset();
    bounds_.cancel_deadline();
    return completion_.take_value();
}

worker_reply::worker_reply(worker_ref worker, bounded_wait_arm_mode mode) noexcept :
    worker_(std::move(worker)),
    state_(mode) {}

std::optional<wait_status> worker_reply::ended_locked(const bounded_wait_node* waiter) const noexcept {
    if (const auto* terminal = std::get_if<wait_status>(&state_)) {
        return *terminal;
    }
    const auto* mode = std::get_if<bounded_wait_arm_mode>(&state_);
    if (!mode) {
        return std::nullopt;  // Draining a claimed producer.
    }
    if (*mode == bounded_wait_arm_mode::regular && !worker_.accepting()) {
        return wait_status::worker_stopping;
    }
    return waiter ? waiter->bounds().ended() : std::nullopt;
}

bool worker_reply::expired() const noexcept {
    const std::lock_guard lock(mutex_);
    return ended_locked(waiter_).has_value();
}

bounded_wait_node* worker_reply::commit_locked(wait_status status) noexcept {
    state_ = status;
    auto* waiter = std::exchange(waiter_, nullptr);
    // An inline completion before await_suspend needs no queued resumption.
    return waiter && waiter->completion().complete(std::move(status)) ? waiter : nullptr;
}

bool worker_reply::try_claim(bool drain) noexcept {
    bounded_wait_node* wake;
    {
        const std::lock_guard lock(mutex_);
        // Only prepared work can be claimed. If interruption unlinked the
        // waiter, it owns any unclaimed joined capture.
        if (!waiter_) {
            return false;
        }
        const auto ended = ended_locked(waiter_);
        if (!ended) {
            if (drain) {
                state_.emplace<draining>();
            }
            return true;
        }
        wake = commit_locked(*ended);
    }
    if (wake) {
        wake->wake();
    }
    return false;
}

bool worker_reply::finish(wait_status status) noexcept {
    bounded_wait_node* wake;
    {
        const std::lock_guard lock(mutex_);
        if (std::holds_alternative<wait_status>(state_)) {
            return false;
        }
        // Constructing or moving the payload may have crossed a bound.
        status = ended_locked(waiter_).value_or(status);
        wake = commit_locked(status);
    }
    if (wake) {
        wake->wake();
    }
    return status == wait_status::value;
}

void worker_reply::interrupt(wait_status status) noexcept {
    bounded_wait_node* wake;
    {
        const std::lock_guard lock(mutex_);
        if (!std::holds_alternative<bounded_wait_arm_mode>(state_)) {
            return;
        }
        wake = commit_locked(status);
    }
    if (wake) {
        wake->wake();
    }
}

void worker_reply::worker_stopping() noexcept {
    interrupt(wait_status::worker_stopping);
}

worker_reply::receiver::receiver(worker_ref worker, operation_options options, const char* affinity_message) :
    wait_(std::move(worker), std::move(options)) {
    wait_.bounds().start(affinity_message);
}

bool worker_reply::receiver::resolve_locked(worker_reply& reply) noexcept {
    const auto ended = reply.ended_locked(std::addressof(wait_));
    if (!ended) {
        return false;
    }
    reply.waiter_ = std::addressof(wait_);
    (void)reply.commit_locked(*ended);
    return true;
}

bool worker_reply::receiver::prepare(worker_reply& reply) {
    if (wait_bounds_access::has_deadline(bounds()) || bounds().token().stoppable()) {
        bounded_wait_arm_mode mode;
        {
            const std::lock_guard lock(reply.mutex_);
            if (resolve_locked(reply)) {
                return false;
            }
            mode = std::get<bounded_wait_arm_mode>(reply.state_);
        }
        // Arming can throw or synchronously interrupt the reply. Neither
        // path can observe a pointer to a partially prepared frame.
        if (!wait_.arm<worker_reply, &worker_reply::interrupt>(reply, mode)) {
            reply.worker_stopping();
        }
    }
    const std::lock_guard lock(reply.mutex_);
    if (resolve_locked(reply)) {
        return false;
    }
    pending_ = &reply;
    reply.waiter_ = std::addressof(wait_);
    return true;
}

bool worker_reply::receiver::await_suspend(std::coroutine_handle<> continuation) noexcept {
    const std::lock_guard lock(pending_->mutex_);
    return wait_.completion().suspend(continuation);
}

}  // namespace ruvia::detail
