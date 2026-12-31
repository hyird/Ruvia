#include "ruvia/task.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <utility>

#include "ruvia/capability_scope.h"
#include "ruvia/worker_runtime.h"
#include "task/scoped_task_node.h"
#include "task/task_allocator.h"
#include "worker/worker_dispatcher.h"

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

bool scoped_task_header::has_live_frame() const noexcept {
    return static_cast<const scoped_task_node*>(this)->has_live_frame_impl();
}

bool scoped_task_header::forbids_owner_move() const noexcept {
    return static_cast<const scoped_task_node*>(this)->forbids_owner_move_impl();
}

void scoped_task_header::terminate_contract_violation() noexcept {
    std::terminate();
}

void scoped_task_header::check_start_worker(const worker_ref* destination) const {
    static_cast<const scoped_task_node*>(this)->check_start_worker_impl(destination);
}

void scoped_task_header::retire_owner() noexcept {
    static_cast<scoped_task_node*>(this)->retire_owner_impl();
}

scoped_task_node::scoped_task_node(void* coroutine_address, const worker_ref& worker) noexcept :
    scoped_task_header(coroutine_address),
    dispatcher_(worker_dispatcher::of(worker)->weak_from_this()) {}

void scoped_task_node::check_start_worker_impl(const worker_ref* destination) const {
    if (phase_.load(std::memory_order_acquire) == scope_phase::expired) {
        return;
    }
    const auto dispatcher = dispatcher_.lock();
    if (dispatcher == nullptr || !dispatcher->is_current() || (destination != nullptr && worker_dispatcher::of(*destination) != dispatcher.get())) {
        throw std::logic_error("operation scope operation must run on its bound worker");
    }
}

void scoped_task_node::dec_ref() noexcept {
    const auto refs = refs_.fetch_sub(1, std::memory_order_acq_rel);
    assert(refs > 0);
    if (refs == 1) {
        this->~scoped_task_node();
        free_task_storage(this);
    }
}

void scoped_task_node::destroy_coroutine_frame() noexcept {
    if (void* address = std::exchange(coroutine_address_, nullptr)) {
        const auto coroutine = std::coroutine_handle<>::from_address(address);
        if (!coroutine.done() && started()) [[unlikely]] {
            terminate_contract_violation();
        }
        coroutine.destroy();
    }
}

void scoped_task_node::retire_owner_impl() noexcept {
    const auto phase = phase_.load(std::memory_order_acquire);
    if (phase == scope_phase::running || phase == scope_phase::completing || phase == scope_phase::retiring) [[unlikely]] {
        const auto dispatcher = dispatcher_.lock();
        if (phase != scope_phase::retiring || dispatcher == nullptr || !dispatcher->is_current()) {
            terminate_contract_violation();
        }
        // Scope-driven retirement pins the node and owns unlinking. Frame
        // cleanup may drop the now-invalid handle without interrupting it.
        dec_ref();
        return;
    }
    if (phase == scope_phase::cold) {
        const auto dispatcher = dispatcher_.lock();
        if (dispatcher == nullptr || !dispatcher->is_current()) [[unlikely]] {
            terminate_contract_violation();
        }
        auto* scope = scope_;
        ++scope->retiring_count_;
        retire_cold_frame();
        scope->complete_retiring_operation();
    }
    dec_ref();
}

}  // namespace detail

void configure_allocator_purge(allocator_purge_options options) noexcept {
    detail::configure_task_allocator_purge(options.purge_delay_ms_, options.arena_purge_mult_, options.page_reclaim_on_free_);
}

void collect_thread_heap(bool force) noexcept {
    detail::collect_task_allocator(force);
}

}  // namespace ruvia
