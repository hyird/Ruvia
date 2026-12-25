#pragma once

#include <array>
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "ruvia/delivery_result.h"
#include "ruvia/detail/worker_capacity.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_completion_node.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

inline constexpr std::size_t no_dispatcher_node = static_cast<std::size_t>(-1);

struct dispatcher_waiter_node final {
    explicit dispatcher_waiter_node(move_only_function<void()>&& callback_value) noexcept :
        callback_(std::move(callback_value)) {}

    move_only_function<void()> callback_;
    dispatcher_waiter_node* next_{nullptr};
};

struct dispatcher_node final {
    move_only_function<void()> task_;
    std::size_t next_{no_dispatcher_node};
};

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct single_slot_storage final {
    static constexpr std::size_t alignment = 64;
    alignas(alignment) std::array<std::byte, 256> buffer_{};
    std::atomic_bool in_use_{false};
};

template <typename item_type>
class single_slot_allocator {
public:
    using value_type = item_type;
    template <typename other_type>
    struct rebind {
        using other = single_slot_allocator<other_type>;
    };

    explicit single_slot_allocator(single_slot_storage& storage) noexcept :
        storage_(&storage) {}
    template <typename other_type>
    single_slot_allocator(const single_slot_allocator<other_type>& other) noexcept :
        storage_(other.storage_) {}

    [[nodiscard]] value_type* allocate(std::size_t count) {
        if constexpr (alignof(value_type) <= single_slot_storage::alignment) {
            if (count <= storage_->buffer_.size() / sizeof(value_type) && !storage_->in_use_.exchange(true, std::memory_order_acq_rel)) {
                return static_cast<value_type*>(static_cast<void*>(storage_->buffer_.data()));
            }
        }
        return std::allocator<value_type>{}.allocate(count);
    }

    void deallocate(value_type* pointer, std::size_t count) noexcept {
        if (static_cast<const void*>(pointer) == static_cast<const void*>(storage_->buffer_.data())) {
            storage_->in_use_.store(false, std::memory_order_release);
            return;
        }
        std::allocator<value_type>{}.deallocate(pointer, count);
    }

    template <typename other_type>
    [[nodiscard]] bool operator==(const single_slot_allocator<other_type>& other) const noexcept {
        return storage_ == other.storage_;
    }

private:
    template <typename>
    friend class single_slot_allocator;

    single_slot_storage* storage_;
};

class resume_ring final {
public:
    explicit resume_ring(std::size_t initial_capacity) :
        ring_(initial_capacity) {}

    [[nodiscard]] bool empty() const noexcept {
        return count_ == 0;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return count_;
    }

    [[nodiscard]] std::size_t capacity() const noexcept {
        return ring_.size();
    }

    [[nodiscard]] bool has_space() const noexcept {
        return count_ + in_flight_ < ring_.size();
    }

    [[nodiscard]] std::size_t next_growth_capacity() const noexcept {
        const std::size_t current = ring_.size();
        const std::size_t max_size = ring_.max_size();
        return current > max_size / 2 ? max_size : current * 2;
    }

    // The caller releases the previous storage after unlocking.
    void adopt_grown_storage(std::vector<std::coroutine_handle<>>& next) noexcept {
        const std::size_t current = ring_.size();
        for (std::size_t i = 0; i < count_; ++i) {
            const std::size_t source = head_ + i;
            next[i] = ring_[source >= current ? source - current : source];
        }
        ring_.swap(next);
        head_ = 0;
    }

    void push_back_unchecked(std::coroutine_handle<> continuation) noexcept {
        const std::size_t cap = ring_.size();
        const std::size_t tail = head_ + count_;
        ring_[tail >= cap ? tail - cap : tail] = continuation;
        ++count_;
    }

    void push_front_unchecked(std::coroutine_handle<> continuation) noexcept {
        head_ = (head_ == 0 ? ring_.size() : head_) - 1;
        ring_[head_] = continuation;
        ++count_;
    }

    [[nodiscard]] std::coroutine_handle<> pop_front() noexcept {
        const auto continuation = ring_[head_];
        ++head_;
        if (head_ == ring_.size()) {
            head_ = 0;
        }
        --count_;
        return continuation;
    }

    void add_in_flight(std::size_t count) noexcept {
        in_flight_ += count;
    }

    void finish_in_flight(std::size_t count) noexcept {
        in_flight_ -= count;
    }

    [[nodiscard]] bool idle_for_reclaim() const noexcept {
        return count_ == 0 && in_flight_ == 0;
    }

    [[nodiscard]] std::vector<std::coroutine_handle<>> release_storage() noexcept {
        head_ = 0;
        count_ = 0;
        in_flight_ = 0;
        return std::move(ring_);
    }

private:
    std::vector<std::coroutine_handle<>> ring_;
    std::size_t head_{0};
    std::size_t count_{0};
    std::size_t in_flight_{0};
};

// Bounded MPSC task admission queue embedded in worker_dispatcher.
// All `*_locked` operations are serialized by worker_dispatcher::mutex_.
class bounded_task_queue final {
public:
    struct node_chain final {
        std::size_t head_{no_dispatcher_node};
        std::size_t tail_{no_dispatcher_node};
    };

    explicit bounded_task_queue(worker_queue_capacity capacity);

    bounded_task_queue(const bounded_task_queue&) = delete;
    bounded_task_queue& operator=(const bounded_task_queue&) = delete;

    [[nodiscard]] dispatcher_node& node_at(std::size_t index) noexcept {
        return nodes_[index];
    }
    [[nodiscard]] single_slot_storage& drain_wakeup_slot() noexcept {
        return drain_wakeup_slot_;
    }
    [[nodiscard]] bool idle_locked() const noexcept {
        return pending_count_ == 0 && active_count_ == 0;
    }
    [[nodiscard]] bool has_reservations_locked() const noexcept {
        return pending_count_ != 0;
    }

    [[nodiscard]] post_status reserve_locked(std::size_t& index) noexcept;
    [[nodiscard]] bool publish_locked(std::size_t index, bool& need_post_drain) noexcept;
    void rollback_drain_post_locked(std::size_t rollback_index, bool& removed, bool& has_orphaned_ready) noexcept;
    void begin_abandon_locked() noexcept;
    // Returns true when pending_count_ reaches zero.
    [[nodiscard]] bool release_abandoned_node_locked(std::size_t index, bool detached_and_closed, std::vector<dispatcher_node>& retired_nodes) noexcept;
    [[nodiscard]] std::size_t take_all_ready_locked() noexcept;
    void take_drain_batch_locked(std::size_t max_batch, node_chain& batch, std::size_t& batch_count, bool& abandon) noexcept;
    void fail_drain_batch_locked(node_chain batch, std::size_t failed_index, std::size_t batch_count, std::size_t completed) noexcept;
    void finish_drain_batch_locked(node_chain batch, std::size_t batch_count, bool attached, bool accepting, bool& post_next_drain, bool& abandon, std::vector<dispatcher_node>& retired_nodes) noexcept;
    [[nodiscard]] std::vector<dispatcher_node> try_reclaim_detached_locked(bool detached_and_closed) noexcept;

private:
    void push_ready_locked(std::size_t index) noexcept;
    [[nodiscard]] bool remove_ready_node_locked(std::size_t target) noexcept;
    [[nodiscard]] node_chain take_ready_prefix_locked(std::size_t count) noexcept;
    void prepend_free_nodes_locked(node_chain chain) noexcept;

    const std::size_t capacity_;
    std::vector<dispatcher_node> nodes_;
    std::size_t free_head_{no_dispatcher_node};
    std::size_t ready_head_{no_dispatcher_node};
    std::size_t ready_tail_{no_dispatcher_node};
    std::size_t ready_count_{0};
    std::size_t pending_count_{0};
    std::size_t active_count_{0};
    bool drain_scheduled_{false};
    bool abandon_drain_{false};
    single_slot_storage drain_wakeup_slot_{};
};

// Completion & coroutine-resume lane embedded in worker_dispatcher.
// All `*_locked` operations are serialized by worker_dispatcher::mutex_.
class completion_lane final {
public:
    static constexpr std::size_t max_batch = 128;
    using completion_fifo_type = intrusive_fifo<worker_completion_node, &worker_completion_node::next_>;

    struct drained_batch final {
        completion_fifo_type completions_{};
        std::size_t completion_count_{0};
        std::array<std::coroutine_handle<>, max_batch> resumes_{};
        std::size_t resume_count_{0};
        bool prefer_resume_{false};
    };

    explicit completion_lane(std::size_t initial_resume_capacity) :
        resumes_(initial_resume_capacity) {}

    completion_lane(const completion_lane&) = delete;
    completion_lane& operator=(const completion_lane&) = delete;

    [[nodiscard]] single_slot_storage& wakeup_slot() noexcept {
        return wakeup_slot_;
    }
    [[nodiscard]] bool idle_locked() const noexcept {
        return !wakeup_scheduled_ && callable_completions_ == 0;
    }
    [[nodiscard]] bool wakeup_scheduled_locked() const noexcept {
        return wakeup_scheduled_;
    }
    [[nodiscard]] bool has_pending_work_locked() const noexcept {
        return wakeup_scheduled_ || callable_completions_ != 0;
    }
    [[nodiscard]] std::size_t resume_capacity_locked() const noexcept {
        return resumes_.capacity();
    }
    [[nodiscard]] std::size_t next_resume_growth_capacity_locked() const noexcept {
        return resumes_.next_growth_capacity();
    }
    void adopt_grown_resumes_locked(std::vector<std::coroutine_handle<>>& candidate) noexcept {
        resumes_.adopt_grown_storage(candidate);
    }
    void begin_callable_completion_locked() noexcept {
        ++callable_completions_;
    }

    [[nodiscard]] bool enqueue_node_locked(worker_completion_node& node) noexcept;
    [[nodiscard]] bool try_enqueue_resume_locked(std::coroutine_handle<> continuation, bool& need_wakeup) noexcept;
    [[nodiscard]] bool finish_callable_completion_locked(bool on_context, bool attached, bool retirement_requested) noexcept;
    [[nodiscard]] drained_batch take_batch_locked() noexcept;
    [[nodiscard]] bool return_unconsumed_locked(drained_batch& batch, std::size_t resumed_count, bool next_prefer_resume, bool attached, std::vector<std::coroutine_handle<>>& retired_resumes) noexcept;
    [[nodiscard]] std::vector<std::coroutine_handle<>> try_reclaim_detached_locked() noexcept;

private:
    [[nodiscard]] bool claim_wakeup_locked() noexcept;

    completion_fifo_type completions_{};
    std::size_t completion_count_{0};
    resume_ring resumes_;
    bool prefer_resume_{false};
    bool wakeup_scheduled_{false};
    std::size_t callable_completions_{0};
    single_slot_storage wakeup_slot_{};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

}  // namespace ruvia::detail
