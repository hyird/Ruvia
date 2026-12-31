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
        // Inline resumption may destroy the scope.
        worker_ref_access::resume_later_or_inline(worker, std::exchange(continuation_, {}));
    }
}

void scope_join::finish(cold_wait& wait) noexcept {
    if (continuation_) {
        std::terminate();
    }
    wait.resume();
    phase_ = phase::joined;
}

}  // namespace ruvia::detail
