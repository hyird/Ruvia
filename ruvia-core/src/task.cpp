#include "ruvia/task.h"

#include <algorithm>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

#include "ruvia/operation_scope.h"
#include "ruvia/worker_runtime.h"
#include "task_allocator.h"

namespace ruvia {

namespace {

// An optional, one-use fast path. Parameter construction can create another
// task and displace this hint; frame construction must also work without it.
thread_local void* g_pending_frame_allocation = nullptr;

[[nodiscard]] detail::task_frame_header* prefix_of_allocation(void* frame) noexcept {
    return std::launder(reinterpret_cast<detail::task_frame_header*>(static_cast<std::byte*>(frame) - sizeof(detail::task_frame_header)));
}

}  // namespace

namespace detail {

static_assert(sizeof(task_frame_header) == 48);
static_assert(sizeof(task_frame_header) % alignof(std::max_align_t) == 0);

void* task_frame_allocate_with_header(std::size_t bytes_value, std::size_t alignment) {
    const std::size_t effective_align = (std::max)(alignment, alignof(std::max_align_t));
    const std::size_t prefix_offset = (sizeof(task_frame_header) + effective_align - 1) & ~(effective_align - 1);
    if (bytes_value > (std::numeric_limits<std::size_t>::max)() - prefix_offset) [[unlikely]] {
        throw std::bad_alloc();
    }
    const std::size_t total_bytes = prefix_offset + bytes_value;
    void* raw_block = allocate_task_storage(total_bytes, effective_align);
    auto* bytes = ::new (raw_block) std::byte[total_bytes];
    auto* frame_bytes = bytes + prefix_offset;
    auto* header_bytes = frame_bytes - sizeof(task_frame_header);
    ::new (static_cast<void*>(header_bytes)) task_frame_header(raw_block);
    g_pending_frame_allocation = frame_bytes;
    return frame_bytes;
}

task_frame_header* acquire_task_frame_header(void* coroutine_address) {
    auto* allocation = std::exchange(g_pending_frame_allocation, nullptr);
    if (allocation == coroutine_address) [[likely]] {
        auto* header = prefix_of_allocation(allocation);
        header->coroutine_address_ = coroutine_address;
        header->inc_ref();  // One ref for the allocation, one for the task.
        return header;
    }
    // No matching allocation (e.g. the compiler embedded this frame). Never
    // look behind an opaque coroutine address. This block belongs solely to
    // the task; it can survive frame destruction, with no operator delete hook.
    auto* block = allocate_task_storage(sizeof(task_frame_header), alignof(std::max_align_t));
    auto* header = ::new (block) task_frame_header(block);
    header->coroutine_address_ = coroutine_address;
    return header;
}

void task_frame_deallocate_with_header(void* pointer) noexcept {
    if (pointer == nullptr) {
        return;
    }
    auto* header = prefix_of_allocation(pointer);
    if (g_pending_frame_allocation == pointer) [[unlikely]] {
        g_pending_frame_allocation = nullptr;
    }
    header->dec_ref();
}

void task_frame_header::dec_ref() noexcept {
    assert(refs_ > 0);
    if (--refs_ == 0) {
        void* raw_block = allocation_;
        this->~task_frame_header();
        free_task_storage(raw_block);
    }
}

void task_frame_header::terminate_contract_violation() noexcept {
    std::terminate();
}

void task_frame_header::destroy_coroutine_frame() noexcept {
    if (void* address = std::exchange(coroutine_address_, nullptr)) {
        const auto coroutine = std::coroutine_handle<>::from_address(address);
        if (!coroutine.done() && started_) [[unlikely]] {
            terminate_contract_violation();
        }
        coroutine.destroy();
    }
}

void task_frame_header::retire_scoped_owner() noexcept {
    if (phase_ == scope_phase::running || phase_ == scope_phase::completing || phase_ == scope_phase::retiring) [[unlikely]] {
        if (phase_ != scope_phase::retiring || scope_ == nullptr || !scope_->on_bound_worker()) {
            terminate_contract_violation();
        }
        // Scope-driven retirement pins the header and owns unlinking. Frame
        // cleanup may drop the now-invalid handle without interrupting it.
        dec_ref();
        return;
    }
    if (phase_ == scope_phase::cold) {
        if (!scope_->on_bound_worker()) [[unlikely]] {
            terminate_contract_violation();
        }
        phase_ = scope_phase::retiring;
        destroy_coroutine_frame();
        phase_ = scope_phase::expired;
    }
    leave_scope();
    dec_ref();
}

void task_frame_header::retire_owner() noexcept {
    if (phase_ != scope_phase::unscoped) [[unlikely]] {
        retire_scoped_owner();
        return;
    }
    destroy_coroutine_frame();
    dec_ref();
}

}  // namespace detail

void collect_thread_heap() noexcept {
    detail::collect_task_allocator();
}

}  // namespace ruvia
