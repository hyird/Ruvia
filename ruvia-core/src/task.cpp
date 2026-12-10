#include "ruvia/task.h"

#include <algorithm>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <utility>

#include "ruvia/operation_scope.h"
#include "ruvia/worker_runtime.h"
#include "task_allocator.h"

namespace ruvia {

namespace detail {

void* task_frame_allocate(std::size_t bytes_value, std::size_t alignment) {
    return allocate_task_storage(bytes_value, (std::max)(alignment, alignof(std::max_align_t)));
}

void task_frame_deallocate(void* pointer) noexcept {
    if (pointer != nullptr) {
        free_task_storage(pointer);
    }
}

void scoped_task_node::dec_ref() noexcept {
    assert(refs_ > 0);
    if (--refs_ == 0) {
        this->~scoped_task_node();
        free_task_storage(this);
    }
}

void scoped_task_node::terminate_contract_violation() noexcept {
    std::terminate();
}

void scoped_task_node::destroy_coroutine_frame() noexcept {
    if (void* address = std::exchange(coroutine_address_, nullptr)) {
        const auto coroutine = std::coroutine_handle<>::from_address(address);
        if (!coroutine.done() && started_) [[unlikely]] {
            terminate_contract_violation();
        }
        coroutine.destroy();
    }
}

void scoped_task_node::retire_owner() noexcept {
    if (phase_ == scope_phase::running || phase_ == scope_phase::completing || phase_ == scope_phase::retiring) [[unlikely]] {
        if (phase_ != scope_phase::retiring || scope_ == nullptr || !scope_->on_bound_worker()) {
            terminate_contract_violation();
        }
        // Scope-driven retirement pins the node and owns unlinking. Frame
        // cleanup may drop the now-invalid handle without interrupting it.
        dec_ref();
        return;
    }
    if (phase_ == scope_phase::cold) {
        if (scope_ == nullptr || !scope_->on_bound_worker()) [[unlikely]] {
            terminate_contract_violation();
        }
        phase_ = scope_phase::retiring;
        destroy_coroutine_frame();
        phase_ = scope_phase::expired;
    }
    leave_scope();
    dec_ref();
}

}  // namespace detail

void collect_thread_heap() noexcept {
    detail::collect_task_allocator();
}

}  // namespace ruvia
