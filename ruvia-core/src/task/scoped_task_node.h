#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <type_traits>

#include "ruvia/task.h"
#include "worker/worker_dispatcher.h"

namespace ruvia {

class capability_scope;
class worker_ref;

namespace detail {

// Heap-allocated only when a task is attached to a capability_scope. Its fixed
// address lets scope retirement destroy a cold coroutine while leaving a valid
// control block for the task owner.
class scoped_task_node final : public scoped_task_header {
public:
    enum class scope_phase : std::uint8_t {
        cold,
        running,
        completing,
        retiring,
        complete,
        expired,
    };

    scoped_task_node(void* coroutine_address, const worker_ref& worker) noexcept;

    ~scoped_task_node() {
        const auto phase = phase_.load(std::memory_order_acquire);
        if (scope_ != nullptr || phase == scope_phase::running || phase == scope_phase::completing || phase == scope_phase::retiring) [[unlikely]] {
            terminate_contract_violation();
        }
    }

    scoped_task_node(const scoped_task_node&) = delete;
    scoped_task_node& operator=(const scoped_task_node&) = delete;
    scoped_task_node(scoped_task_node&&) = delete;
    scoped_task_node& operator=(scoped_task_node&&) = delete;

    [[nodiscard]] bool has_live_frame_impl() const noexcept {
        const auto phase = phase_.load(std::memory_order_acquire);
        return phase == scope_phase::cold || phase == scope_phase::running || phase == scope_phase::completing;
    }

    [[nodiscard]] bool started() const noexcept {
        const auto phase = phase_.load(std::memory_order_acquire);
        return phase == scope_phase::running || phase == scope_phase::completing || phase == scope_phase::complete;
    }

    [[nodiscard]] bool forbids_owner_move_impl() const noexcept {
        const auto phase = phase_.load(std::memory_order_acquire);
        return phase == scope_phase::running || phase == scope_phase::retiring;
    }

    void mark_started_impl() noexcept;
    void check_start_worker_impl(const worker_ref* destination = nullptr) const;
    void prepare_start_impl() const;
    [[nodiscard]] const worker_ref& bound_worker_impl() const noexcept;
    void prepare_completion_impl() noexcept;
    void finish_completion_impl() noexcept;
    void retire_owner_impl() noexcept;

private:
    friend class ::ruvia::capability_scope;

    void inc_ref() noexcept {
        refs_.fetch_add(1, std::memory_order_relaxed);
    }
    void dec_ref() noexcept;
    void destroy_coroutine_frame() noexcept;
    // The caller holds one reference and accounts for retirement on the scope.
    void retire_cold_frame() noexcept;

    // Snapshot the endpoint without extending its lifetime past scope retirement.
    const std::weak_ptr<worker_dispatcher> dispatcher_;
    capability_scope* scope_{nullptr};
    scoped_task_node* previous_{nullptr};
    scoped_task_node* next_{nullptr};
    // Foreign takeover checks may only observe the phase and weak endpoint.
    std::atomic<scope_phase> phase_{scope_phase::cold};
    std::atomic<std::uint8_t> refs_{1};
};

static_assert(!std::is_polymorphic_v<scoped_task_header>);
static_assert(!std::is_polymorphic_v<scoped_task_node>);
static_assert(alignof(scoped_task_node) >= 2);

}  // namespace detail

}  // namespace ruvia
