#include "ruvia/detail/scope_join.h"

#include <coroutine>
#include <exception>
#include <stdexcept>
#include <utility>

#include "ruvia/worker_ref.h"

namespace ruvia::detail {

void scope_join::claim(const char* conflict) {
    if (!open()) {
        throw std::logic_error(conflict);
    }
    phase_ = phase::joining;
}

bool scope_join::suspend(cold_wait& wait, bool pending, std::coroutine_handle<> continuation) noexcept {
    // A composing awaiter may have driven the last retirement since await_ready().
    if (!pending) {
        return false;
    }
    wait.suspend();
    continuation_ = continuation;
    return true;
}

void scope_join::notify(const worker_ref& worker) noexcept {
    if (continuation_) {
        // A full resume ring must not turn retirement into a recursive join.
        // The scope stays pinned until await_resume(), so use its own node.
        run_ = &resume;
        if (!worker.enqueue_completion(*this)) {
            resume(this);  // Detached: there is no later turn.
        }
    }
}

void scope_join::resume(worker_completion_node* node) {
    std::exchange(static_cast<scope_join*>(node)->continuation_, {}).resume();
}

void scope_join::finish(cold_wait& wait) noexcept {
    if (continuation_) {
        std::terminate();
    }
    wait.resume();
    phase_ = phase::joined;
}

}  // namespace ruvia::detail
