#include "worker/worker_lanes.h"

#include <algorithm>
#include <coroutine>
#include <cstddef>
#include <utility>
#include <vector>

namespace ruvia::detail {

bounded_task_queue::bounded_task_queue(worker_queue_capacity capacity) :
    capacity_(capacity.value()),
    nodes_(capacity.storage_size()) {
    for (std::size_t index = 0; index + 1 < nodes_.size(); ++index) {
        nodes_[index].next_ = index + 1;
    }
    free_head_ = 0;
}

void bounded_task_queue::push_ready_locked(std::size_t index) noexcept {
    nodes_[index].next_ = no_dispatcher_node;
    if (ready_tail_ == no_dispatcher_node) {
        ready_head_ = index;
    } else {
        nodes_[ready_tail_].next_ = index;
    }
    ready_tail_ = index;
    ++ready_count_;
}

bool bounded_task_queue::remove_ready_node_locked(std::size_t target) noexcept {
    std::size_t previous = no_dispatcher_node;
    std::size_t current = ready_head_;
    while (current != no_dispatcher_node) {
        if (current == target) {
            const auto next = nodes_[current].next_;
            if (previous == no_dispatcher_node) {
                ready_head_ = next;
            } else {
                nodes_[previous].next_ = next;
            }
            if (ready_tail_ == current) {
                ready_tail_ = previous;
            }
            nodes_[current].next_ = no_dispatcher_node;
            --ready_count_;
            return true;
        }
        previous = current;
        current = nodes_[current].next_;
    }
    return false;
}

bounded_task_queue::node_chain bounded_task_queue::take_ready_prefix_locked(std::size_t count) noexcept {
    node_chain taken{.head_ = ready_head_, .tail_ = ready_tail_};
    if (count == ready_count_) {
        ready_head_ = no_dispatcher_node;
        ready_tail_ = no_dispatcher_node;
    } else {
        taken.tail_ = taken.head_;
        for (std::size_t remaining = count - 1; remaining != 0; --remaining) {
            taken.tail_ = nodes_[taken.tail_].next_;
        }
        ready_head_ = nodes_[taken.tail_].next_;
        nodes_[taken.tail_].next_ = no_dispatcher_node;
    }
    ready_count_ -= count;
    return taken;
}

void bounded_task_queue::prepend_free_nodes_locked(node_chain chain) noexcept {
    nodes_[chain.tail_].next_ = free_head_;
    free_head_ = chain.head_;
}

post_status bounded_task_queue::reserve_locked(std::size_t& index) noexcept {
    if (pending_count_ == capacity_) {
        return post_status::queue_full;
    }
    index = free_head_;
    free_head_ = nodes_[index].next_;
    ++pending_count_;
    return post_status::accepted;
}

bool bounded_task_queue::publish_locked(std::size_t index, bool& need_post_drain) noexcept {
    if (abandoning()) {
        return false;
    }
    push_ready_locked(index);
    if (!drain_scheduled_) {
        drain_scheduled_ = true;
        need_post_drain = true;
    }
    return true;
}

void bounded_task_queue::rollback_drain_post_locked(std::size_t rollback_index, bool& removed, bool& has_orphaned_ready) noexcept {
    drain_scheduled_ = false;
    if (rollback_index != no_dispatcher_node) {
        removed = remove_ready_node_locked(rollback_index);
    }
    has_orphaned_ready = ready_count_ != 0 && !abandoning();
}

void bounded_task_queue::begin_abandon_locked() noexcept {
    drain_scheduled_ = false;
    abandon_drain_.store(true, std::memory_order_relaxed);
}

bool bounded_task_queue::release_abandoned_node_locked(std::size_t index, bool detached_and_closed, std::vector<dispatcher_node>& retired_nodes) noexcept {
    prepend_free_nodes_locked({.head_ = index, .tail_ = index});
    const bool all_pending_released = --pending_count_ == 0;
    if (all_pending_released) {
        retired_nodes = try_reclaim_detached_locked(detached_and_closed);
    }
    return all_pending_released;
}

std::size_t bounded_task_queue::take_all_ready_locked() noexcept {
    return take_ready_prefix_locked(ready_count_).head_;
}

void bounded_task_queue::take_drain_batch_locked(std::size_t max_batch, node_chain& batch, std::size_t& batch_count, bool& abandon) noexcept {
    if (abandoning()) {
        drain_scheduled_ = false;
        abandon = true;
        return;
    }
    if (ready_count_ == 0) {
        drain_scheduled_ = false;
        return;
    }
    batch_count = (std::min)(ready_count_, max_batch);
    batch = take_ready_prefix_locked(batch_count);
    pending_count_ -= batch_count;
    active_count_ += batch_count;
}

void bounded_task_queue::fail_drain_batch_locked(node_chain batch, std::size_t failed_index, std::size_t batch_count, std::size_t completed) noexcept {
    // The completed prefix through the failed node returns to the free list;
    // the unstarted remainder is pending again and is released like queued
    // work. The remainder can push pending past capacity, so admission closes
    // in the same critical section before any reservation observes it.
    prepend_free_nodes_locked({.head_ = batch.head_, .tail_ = failed_index});
    active_count_ -= batch_count;
    pending_count_ += batch_count - completed - 1;
}

void bounded_task_queue::finish_drain_batch_locked(node_chain batch, std::size_t batch_count, bool attached, bool accepting, bool& post_next_drain, bool& abandon, std::vector<dispatcher_node>& retired_nodes) noexcept {
    prepend_free_nodes_locked(batch);
    active_count_ -= batch_count;
    abandon = abandoning();
    if (!abandon && attached && ready_count_ != 0) {
        post_next_drain = true;
    } else {
        drain_scheduled_ = false;
        if (!abandon) {
            retired_nodes = try_reclaim_detached_locked(!attached && !accepting);
        }
    }
}

std::vector<dispatcher_node> bounded_task_queue::try_reclaim_detached_locked(bool detached_and_closed) noexcept {
    if (detached_and_closed && pending_count_ == 0 && active_count_ == 0 && !nodes_.empty()) {
        free_head_ = no_dispatcher_node;
        ready_head_ = no_dispatcher_node;
        ready_tail_ = no_dispatcher_node;
        ready_count_ = 0;
        return std::move(nodes_);
    }
    return {};
}

bool completion_lane::claim_wakeup_locked() noexcept {
    if (wakeup_scheduled_) {
        return false;
    }
    wakeup_scheduled_ = true;
    return true;
}

bool completion_lane::enqueue_node_locked(worker_completion_node& node) noexcept {
    completions_.push_back(node);
    ++completion_count_;
    return claim_wakeup_locked();
}

bool completion_lane::try_enqueue_resume_locked(std::coroutine_handle<> continuation, bool& need_wakeup) noexcept {
    if (!resumes_.has_space()) {
        return false;
    }
    resumes_.push_back_unchecked(continuation);
    need_wakeup = claim_wakeup_locked();
    return true;
}

bool completion_lane::finish_callable_completion_locked(bool on_context, bool attached, bool retirement_requested) noexcept {
    --callable_completions_;
    // A failed off-thread post can release the last reservation. Hand terminal
    // cleanup back to the runner, just like a successful post.
    if (!on_context && attached && retirement_requested && callable_completions_ == 0 && !wakeup_scheduled_) {
        wakeup_scheduled_ = true;
        return true;
    }
    return false;
}

completion_lane::drained_batch completion_lane::take_batch_locked() noexcept {
    drained_batch batch;
    batch.prefer_resume_ = prefer_resume_;
    // Reserve at most half for resumes, then give either FIFO the other's slack.
    const auto reserved = (std::min)(resumes_.size(), max_batch / 2);
    batch.completion_count_ = (std::min)(completion_count_, max_batch - reserved);
    batch.resume_count_ = (std::min)(resumes_.size(), max_batch - batch.completion_count_);
    if (batch.completion_count_ != 0) {
        batch.completions_ = completions_.take_prefix(batch.completion_count_, completion_count_);
        completion_count_ -= batch.completion_count_;
    }
    for (std::size_t i = 0; i < batch.resume_count_; ++i) {
        batch.resumes_[i] = resumes_.pop_front();
    }
    resumes_.add_in_flight(batch.resume_count_);
    return batch;
}

bool completion_lane::return_unconsumed_locked(drained_batch& batch, std::size_t resumed_count, bool next_prefer_resume, bool attached, std::vector<std::coroutine_handle<>>& retired_resumes) noexcept {
    prefer_resume_ = next_prefer_resume;
    resumes_.finish_in_flight(batch.resume_count_);
    for (std::size_t i = batch.resume_count_; i > resumed_count; --i) {
        resumes_.push_front_unchecked(batch.resumes_[i - 1]);
    }
    if (!batch.completions_.empty()) {
        completions_.splice_front(batch.completions_);
        completion_count_ += batch.completion_count_;
    }
    if (!completions_.empty() || !resumes_.empty()) {
        return true;
    }
    wakeup_scheduled_ = false;
    if (!attached && resumes_.idle_for_reclaim()) {
        retired_resumes = resumes_.release_storage();
    }
    return false;
}

std::vector<std::coroutine_handle<>> completion_lane::try_reclaim_detached_locked() noexcept {
    if (resumes_.idle_for_reclaim()) {
        return resumes_.release_storage();
    }
    return {};
}

}  // namespace ruvia::detail
