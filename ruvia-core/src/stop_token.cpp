#include "ruvia/stop_token.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace ruvia {

namespace detail {

// Keep claims on requester stacks. The registration's first state anchors
// claims from every later source, and waiters retain it across retirement.
class stop_callback_invocation final {
public:
    stop_callback_invocation(stop_state& state, stop_registration& registration, std::thread::id requester) noexcept :
        state_(state),
        requester_(requester),
        sequence_(++state_.invocation_sequence_),
        owner_(registration.invocation_owner_),
        previous_(&state_.invocations_),
        next_(state_.invocations_) {
        // The caller holds the anchor's mutex. Reusing an address after
        // destruction creates a different owner even if a claim still runs.
        if (owner_ == 0) {
            owner_ = sequence_;
            registration.invocation_owner_ = owner_;
        }
        if (next_ != nullptr) {
            next_->previous_ = &next_;
        }
        *previous_ = this;
    }

    ~stop_callback_invocation() {
        if (previous_ != nullptr) {
            std::lock_guard lock(state_.mutex_);
            unlink_locked();
            state_.notify_run_change();
        }
    }

    stop_callback_invocation(const stop_callback_invocation&) = delete;
    stop_callback_invocation& operator=(const stop_callback_invocation&) = delete;

    void unlink_locked() noexcept {
        if (previous_ == nullptr) {
            return;
        }
        *previous_ = next_;
        if (next_ != nullptr) {
            next_->previous_ = previous_;
        }
        previous_ = nullptr;
        next_ = nullptr;
    }

    [[nodiscard]] static bool has_foreign_locked(const stop_state& state, std::uint64_t owner, std::uint64_t through, std::thread::id caller) noexcept {
        if (owner == 0) {
            return false;
        }
        bool foreign = false;
        for (const auto* run = state.invocations_; run != nullptr; run = run->next_) {
            if (run->owner_ != owner || run->sequence_ > through) {
                continue;
            }
            if (run->requester_ == caller) {
                // Displaced callbacks can reset from their own threads.
                return false;
            }
            foreign = true;
        }
        return foreign;
    }

    static void wait(stop_state& state, std::uint64_t owner, std::uint64_t through, std::thread::id caller) noexcept {
        std::unique_lock lock(state.mutex_);
        while (has_foreign_locked(state, owner, through, caller)) {
            state.await_run_change(lock);
        }
    }

private:
    stop_state& state_;
    std::thread::id requester_;
    std::uint64_t sequence_;
    std::uint64_t owner_;
    stop_callback_invocation** previous_;
    stop_callback_invocation* next_;
};

stop_state* stop_state::create_for_source(bool initially_stopped) {
    return new stop_state(initially_stopped, 2);
}

void stop_state::destroy() noexcept {
    delete this;
}

bool stop_state::request_stop() noexcept {
    std::unique_lock lock(mutex_);
    if ((flags_.load(std::memory_order_relaxed) & requested_flag) != 0) {
        return false;
    }
    flags_.fetch_or(requested_flag, std::memory_order_release);
    requester_ = std::this_thread::get_id();
    while (head_ != nullptr) {
        auto* const anchor = head_->registration_.invocation_state_.load(std::memory_order_acquire);
        stop_state_ref held_anchor;
        std::unique_lock<std::mutex> anchor_lock;
        if (anchor != this) {
            anchor->retain();
            held_anchor = stop_state_ref(anchor);
            anchor_lock = std::unique_lock(anchor->mutex_, std::defer_lock);
            lock.unlock();
            std::lock(lock, anchor_lock);
            // Reset may have removed the head while we acquired both locks.
            // Only the state was retained, not the original node.
            if (head_ == nullptr || head_->registration_.invocation_state_.load(std::memory_order_acquire) != anchor) {
                continue;
            }
        }
        {
            auto& node = *head_;
            auto& registration = node.registration_;
            // Record the claim before reset can observe this slot as reusable.
            stop_callback_invocation invocation(*anchor, registration, requester_);
            detach_linked(node);
            running_ = &node;
            // Publish the claim before moving or invoking user code. A concurrent
            // reset that already owns teardown keeps its resetting phase.
            auto expected = stop_registration_phase::registered;
            (void)registration.phase_.compare_exchange_strong(expected, stop_registration_phase::claimed, std::memory_order_acq_rel, std::memory_order_acquire);
            if (anchor_lock.owns_lock()) {
                anchor_lock.unlock();
            }
            lock.unlock();
            // User code can destroy the node and registration. Completion only
            // touches the stack invocation record and this stop state.
            registration.invoke_claimed();
            if (anchor == this) {
                lock.lock();
                invocation.unlink_locked();
            }
        }
        if (!lock.owns_lock()) {
            lock.lock();
        }
        running_ = nullptr;
        notify_run_change();
    }
    return true;
}

bool stop_state::link(stop_callback_node& node) noexcept {
    std::lock_guard lock(mutex_);
    // Constructing the callback can request stop or retire its source.
    if (flags_.load(std::memory_order_relaxed) != source_flag) {
        return false;
    }
    auto& phase = node.registration_.phase_;
    auto expected = stop_registration_phase::registering;
    if (!phase.compare_exchange_strong(expected, stop_registration_phase::registered, std::memory_order_acq_rel, std::memory_order_acquire)) {
        if (expected != stop_registration_phase::reset_pending) {
            std::terminate();
        }
        return false;
    }
    node.next_ = head_;
    if (head_ != nullptr) {
        head_->previous_ = &node;
    }
    head_ = &node;
    return true;
}

void stop_state::detach_linked(stop_callback_node& node) noexcept {
    if (node.previous_ != nullptr) {
        node.previous_->next_ = node.next_;
    } else {
        head_ = node.next_;
    }
    if (node.next_ != nullptr) {
        node.next_->previous_ = node.previous_;
    }
    node.previous_ = nullptr;
    node.next_ = nullptr;
}

void stop_state::unlink(stop_callback_node& node) noexcept {
    std::unique_lock lock(mutex_);
    if (head_ == &node || node.previous_ != nullptr) {
        detach_linked(node);
        return;
    }
    // Never linked, or its run already returned.
    if (running_ != &node) {
        return;
    }
    // Destroyed from inside its own run: waiting would deadlock, and the
    // requester never touches the node after its run.
    if (requester_ == std::this_thread::get_id()) {
        return;
    }
    // The mutex orders the callback's effects before the observed running_ change.
    while (running_ == &node) {
        await_run_change(lock);
    }
}

void stop_state::await_run_change(std::unique_lock<std::mutex>& lock) noexcept {
    run_awaited_ = true;
    const auto epoch = run_epoch_.load(std::memory_order_relaxed);
    lock.unlock();
    run_epoch_.wait(epoch, std::memory_order_relaxed);
    lock.lock();
}

void stop_state::notify_run_change() noexcept {
    if (std::exchange(run_awaited_, false)) {
        run_epoch_.fetch_add(1, std::memory_order_relaxed);
        run_epoch_.notify_all();
    }
}

}  // namespace detail

struct stop_registration::pending_callback final {
    detail::stop_state_ref state_;
    callback_type callback_;
    bool changed_{false};
};

// Only the thread moving a target can reenter its registration here. The
// source and destination of a target move must remain untouched until both
// the move constructor and the moved-from destructor have returned.
class stop_registration::callback_actions final {
public:
    explicit callback_actions(stop_registration& registration, pending_callback* pending = nullptr) noexcept :
        registration_(registration),
        pending_(pending),
        previous_(std::exchange(current_, this)) {}

    ~callback_actions() {
        current_ = previous_;
    }

    callback_actions(const callback_actions&) = delete;
    callback_actions& operator=(const callback_actions&) = delete;

    [[nodiscard]] static callback_actions* reenter(const stop_registration& registration) noexcept {
        for (auto* actions = current_; actions != nullptr; actions = actions->previous_) {
            if (&actions->registration_ == &registration) {
                actions->reentered_ = true;
                return actions;
            }
        }
        return nullptr;
    }

    void stage(const detail::stop_state_ref& state, callback_type&& callback) noexcept {
        pending_callback newer;
        {
            // Staged targets can themselves move or retire user state. Any
            // further rebind is recorded independently and takes precedence.
            callback_actions actions(registration_, &newer);
            pending_->changed_ = true;
            pending_->state_ = state;
            pending_->callback_ = std::move(callback);
        }
        if (newer.changed_) {
            stage(newer.state_, std::move(newer.callback_));
        }
    }

private:
    friend class stop_registration;

    stop_registration& registration_;
    pending_callback* pending_;
    callback_actions* previous_;
    bool reentered_{false};

    static inline thread_local callback_actions* current_{nullptr};
};

stop_registration::~stop_registration() {
    // Adopt the registration's reference before a callback target retires.
    const detail::stop_state_ref anchor(invocation_state_.load(std::memory_order_relaxed));
    unlink_and_join(retirement::destroy);
}

void stop_registration::reset() noexcept {
    unlink_and_join(retirement::reuse);
}

void stop_registration::unlink_and_join(retirement mode) noexcept {
    auto* const actions = callback_actions::reenter(*this);
    if (actions != nullptr && actions->pending_ != nullptr) {
        actions->stage({}, {});
        return;
    }

    auto* anchor = invocation_state_.load(std::memory_order_acquire);
    if (anchor == nullptr) {
        if (phase_.load(std::memory_order_acquire) == registration_phase_type::idle) {
            return;
        }
        // Entering a non-idle phase publishes the anchor first.
        anchor = invocation_state_.load(std::memory_order_acquire);
    }

    const auto caller = std::this_thread::get_id();
    detail::stop_state_ref held_anchor;
    std::unique_lock lock(anchor->mutex_);
    const auto owner = anchor->invocations_ != nullptr ? invocation_owner_ : 0;
    const auto through = anchor->invocation_sequence_;
    const auto claim = claim_reset();
    bool already_unlinked = false;
    if (claim == reset_claim::retire && callback_->state_.operator->() == anchor) {
        auto& node = *callback_;
        if (anchor->head_ == &node || node.previous_ != nullptr) {
            anchor->detach_linked(node);
        } else if (anchor->running_ == &node && anchor->requester_ != caller) {
            while (anchor->running_ == &node) {
                anchor->await_run_change(lock);
            }
        }
        already_unlinked = true;
    }
    const bool need_wait = detail::stop_callback_invocation::has_foreign_locked(*anchor, owner, through, caller);
    if (need_wait) {
        anchor->retain();
        held_anchor = detail::stop_state_ref(anchor);
    }
    lock.unlock();
    if (claim == reset_claim::retire) {
        (void)retire_callback(mode, already_unlinked);
    }
    // Retirement can run user code that destroys or rebinds the registration.
    // Join only the invocations claimed at this reset's phase decision.
    if (held_anchor) {
        detail::stop_callback_invocation::wait(*anchor, owner, through, caller);
    }
}

stop_registration::reset_claim stop_registration::claim_reset() noexcept {
    auto phase = phase_.load(std::memory_order_acquire);
    for (;;) {
        if (phase == registration_phase_type::idle) {
            return reset_claim::clear;
        }
        if (phase == registration_phase_type::reset_pending || phase == registration_phase_type::resetting) {
            return reset_claim::busy;
        }
        if (phase == registration_phase_type::registering) {
            if (phase_.compare_exchange_weak(phase, registration_phase_type::reset_pending, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return reset_claim::busy;
            }
            continue;
        }
        if (phase_.compare_exchange_weak(phase, registration_phase_type::resetting, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return reset_claim::retire;
        }
    }
}

bool stop_registration::retire_callback(retirement mode, bool already_unlinked) noexcept {
    // Unlink (and join a foreign invocation) before touching the target.
    if (!already_unlinked) {
        callback_->state_->unlink(*callback_);
    }
    if (mode == retirement::destroy) {
        // Keep the resetting phase through target destruction. Publishing
        // idle here would let a capture link this dying node into another list.
        callback_.reset();
        return false;
    }
    callback_actions actions(*this);
    {
        pending_callback pending;
        auto retired = take_callback(pending);
        callback_.reset();
        phase_.store(registration_phase_type::idle, std::memory_order_release);
        if (pending.changed_) {
            actions.reentered_ = true;
            register_callback(pending.state_, std::move(pending.callback_));
        }
        // The final destructor runs with the node reusable. A rebind it
        // performs takes precedence over any earlier replacement.
    }
    return actions.reentered_;
}

void stop_registration::replace_callback(const detail::stop_state_ref& state, callback_type&& callback_value) noexcept {
    auto* const actions = callback_actions::reenter(*this);
    if (actions != nullptr && actions->pending_ != nullptr) {
        if (callback_value && state && state->stop_possible()) {
            if (!state->stop_requested()) {
                actions->stage(state, std::move(callback_value));
                return;
            }
            actions->stage({}, {});
            callback_value();
        } else {
            actions->stage({}, {});
        }
        return;
    }
    switch (claim_reset()) {
        case reset_claim::retire:
            if (retire_callback(retirement::reuse)) {
                break;
            }
            [[fallthrough]];
        case reset_claim::clear:
            register_callback(state, std::move(callback_value));
            break;
        case reset_claim::busy:
            // Another thread owns retirement. It can cancel a rebind whose
            // callback is not yet linked, but no storage is needed to deliver a
            // callback on an already-stopped token.
            if (callback_value && state && state->stop_requested()) {
                callback_value();
            }
            break;
    }
}

void stop_registration::register_callback(const detail::stop_state_ref& state, callback_type&& callback_value) noexcept {
    if (!callback_value || !state || !state->stop_possible()) {
        return;
    }
    if (state->stop_requested()) {
        callback_value();
        return;
    }

    if (invocation_state_.load(std::memory_order_acquire) == nullptr) {
        detail::stop_state* no_anchor = nullptr;
        auto* const anchor = state.operator->();
        anchor->retain();
        if (!invocation_state_.compare_exchange_strong(no_anchor, anchor, std::memory_order_release, std::memory_order_relaxed)) {
            anchor->release();
        }
    }
    auto expected = registration_phase_type::idle;
    if (!phase_.compare_exchange_strong(expected, registration_phase_type::registering, std::memory_order_acq_rel, std::memory_order_acquire)) {
        std::terminate();
    }
    pending_callback pending;
    {
        callback_actions actions(*this, &pending);
        callback_.emplace(state, *this, std::move(callback_value));
    }
    if (!pending.changed_ && state->link(*callback_)) {
        return;
    }

    auto callback = take_callback(pending);
    callback_.reset();
    const auto previous_phase = phase_.exchange(registration_phase_type::idle, std::memory_order_acq_rel);
    if (previous_phase == registration_phase_type::reset_pending) {
        return;
    }
    if (pending.changed_) {
        register_callback(pending.state_, std::move(pending.callback_));
    } else if (state->stop_requested()) {
        callback();
    }
}

stop_registration::callback_type stop_registration::take_callback(pending_callback& pending) noexcept {
    callback_actions actions(*this, &pending);
    return std::move(callback_->callback_);
}

void stop_registration::invoke_claimed() noexcept {
    std::optional<pending_callback> pending(std::in_place);
    auto callback = take_callback(*pending);
    if (pending->changed_) {
        auto expected = registration_phase_type::claimed;
        if (phase_.compare_exchange_strong(expected, registration_phase_type::resetting, std::memory_order_acq_rel, std::memory_order_acquire)) {
            // The node was already detached and we are the requester.
            callback_.reset();
            phase_.store(registration_phase_type::idle, std::memory_order_release);
            register_callback(pending->state_, std::move(pending->callback_));
        }
        // When a foreign reset has won retirement, this discards any
        // not-yet-linked rebind before the claimed callback runs.
        pending.reset();
    }
    // The target can reset, reuse, or destroy this registration from its body.
    callback();
}

stop_source::~stop_source() {
    const auto raw = state_.load(std::memory_order_acquire);
    if (raw > detail::stop_source_unallocated_stopped) {
        auto* const state = reinterpret_cast<detail::stop_state*>(raw);
        state->retire_source();
        state->release();
    }
}

bool stop_source::request_stop() noexcept {
    auto raw = state_.load(std::memory_order_acquire);
    for (;;) {
        if (raw == detail::stop_source_unallocated_idle) {
            if (state_.compare_exchange_weak(raw, detail::stop_source_unallocated_stopped, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
            continue;
        }
        if (raw == detail::stop_source_unallocated_stopped) {
            return false;
        }
        auto* const state = reinterpret_cast<detail::stop_state*>(raw);
        state->retain();
        const detail::stop_state_ref held(state);
        return held->request_stop();
    }
}

stop_token stop_source::token() const& {
    auto raw = state_.load(std::memory_order_acquire);
    if (raw > detail::stop_source_unallocated_stopped) {
        auto* const existing = reinterpret_cast<detail::stop_state*>(raw);
        existing->retain();
        return stop_token(detail::stop_state_ref(existing));
    }
    auto* candidate = detail::stop_state::create_for_source(raw == detail::stop_source_unallocated_stopped);
    while (raw <= detail::stop_source_unallocated_stopped) {
        candidate->sync_requested_unshared(raw == detail::stop_source_unallocated_stopped);
        if (state_.compare_exchange_weak(raw, reinterpret_cast<std::uintptr_t>(candidate), std::memory_order_acq_rel, std::memory_order_acquire)) {
            return stop_token(detail::stop_state_ref(candidate));
        }
    }
    candidate->destroy_unshared();
    auto* const winner = reinterpret_cast<detail::stop_state*>(raw);
    winner->retain();
    return stop_token(detail::stop_state_ref(winner));
}

namespace {

[[nodiscard]] std::size_t hash_stop_state(const detail::stop_state* state) noexcept {
    auto value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(state));
    value ^= value >> 33U;
    value *= 0xff51afd7ed558ccdULL;
    value ^= value >> 33U;
    return static_cast<std::size_t>(value);
}

[[nodiscard]] bool insert_seen_state(std::span<const detail::stop_state*> table, const detail::stop_state* state) noexcept {
    const std::size_t mask = table.size() - 1;
    std::size_t slot = hash_stop_state(state) & mask;
    for (;;) {
        const auto* const entry = table[slot];
        if (entry == state) {
            return false;
        }
        if (entry == nullptr) {
            table[slot] = state;
            return true;
        }
        slot = (slot + 1) & mask;
    }
}

}  // namespace

stop_group::stop_group(std::span<const stop_token> parents) {
    const stop_token* first = nullptr;
    const stop_token* second = nullptr;
    while (!parents.empty()) {
        const auto& parent = parents.front();
        parents = parents.subspan(1);
        if (parent.stop_requested()) {
            output_ = parent;
            return;
        }
        if (!parent.stoppable() || (first != nullptr && parent == *first)) {
            continue;
        }
        if (first != nullptr) {
            second = &parent;
            break;
        }
        first = &parent;
    }
    if (second == nullptr) {
        if (first != nullptr) {
            output_ = *first;
        }
        return;
    }

    while (!parents.empty()) {
        const auto& parent = parents.front();
        if (parent.stop_requested()) {
            output_ = parent;
            return;
        }
        if (parent.stoppable() && parent != *first && parent != *second) {
            break;
        }
        parents = parents.subspan(1);
    }

    for (std::size_t index = 1; index < parents.size(); ++index) {
        if (parents[index].stop_requested()) {
            output_ = parents[index];
            return;
        }
    }

    // Capture the state, never this: downstream callbacks may destroy the
    // group, including the parent registration currently invoking us.
    const auto register_parent = [this](const stop_token& parent, stop_registration& registration) {
        parent.register_callback(registration, [state = output_.state_]() noexcept {
            (void)state->request_stop();
        });
    };

    if (parents.empty()) {
        source_.emplace();
        output_ = source_->token();
        register_parent(*first, parents_[0]);
        register_parent(*second, parents_[1]);
        return;
    }

    if (parents.size() == 1) {
        extra_parents_ = std::vector<stop_registration>(1);
        source_.emplace();
        output_ = source_->token();
        register_parent(*first, parents_[0]);
        register_parent(*second, parents_[1]);
        register_parent(parents[0], extra_parents_[0]);
        return;
    }

    static constexpr std::size_t inline_extra_limit = 8;
    if (parents.size() <= inline_extra_limit) {
        std::array<const detail::stop_state*, 32> seen{};
        std::array<const stop_token*, inline_extra_limit> unique_extra{};
        (void)insert_seen_state(seen, first->state_.operator->());
        (void)insert_seen_state(seen, second->state_.operator->());
        (void)insert_seen_state(seen, parents[0].state_.operator->());
        unique_extra[0] = &parents[0];
        std::size_t extra_count = 1;
        for (std::size_t index = 1; index < parents.size(); ++index) {
            const auto& parent = parents[index];
            if (parent.stoppable() && insert_seen_state(seen, parent.state_.operator->())) {
                unique_extra[extra_count++] = &parent;
            }
        }
        extra_parents_ = std::vector<stop_registration>(extra_count);
        source_.emplace();
        output_ = source_->token();
        register_parent(*first, parents_[0]);
        register_parent(*second, parents_[1]);
        for (std::size_t slot = 0; slot != extra_count; ++slot) {
            register_parent(*unique_extra[slot], extra_parents_[slot]);
        }
        return;
    }

    std::size_t table_size = 32;
    const std::size_t needed = parents.size() + 2;
    while (table_size / 2 < needed) {
        table_size <<= 1U;
    }
    std::vector<const detail::stop_state*> seen(table_size, nullptr);
    std::vector<const stop_token*> unique_extra;
    unique_extra.reserve(parents.size());
    (void)insert_seen_state(seen, first->state_.operator->());
    (void)insert_seen_state(seen, second->state_.operator->());
    (void)insert_seen_state(seen, parents[0].state_.operator->());
    unique_extra.push_back(&parents[0]);
    for (std::size_t index = 1; index < parents.size(); ++index) {
        const auto& parent = parents[index];
        if (parent.stoppable() && insert_seen_state(seen, parent.state_.operator->())) {
            unique_extra.push_back(&parent);
        }
    }
    seen.clear();
    seen.shrink_to_fit();

    extra_parents_ = std::vector<stop_registration>(unique_extra.size());
    source_.emplace();
    output_ = source_->token();
    register_parent(*first, parents_[0]);
    register_parent(*second, parents_[1]);
    for (std::size_t slot = 0; slot != unique_extra.size(); ++slot) {
        register_parent(*unique_extra[slot], extra_parents_[slot]);
    }
}

}  // namespace ruvia
