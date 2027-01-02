#include "ruvia/stop_token.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>

#include "task/task_allocator.h"

namespace ruvia {

namespace detail {

// The full state one stop_source lazily shares with its tokens and registrations.
// Callbacks form an intrusive list under a mutex. request_stop() runs each one
// with the mutex released; unlinking a callback that is running on another
// thread waits for it to return, while a callback unlinking itself does not.
class stop_state final : public stop_state_header {
public:
    stop_state(const stop_state&) = delete;
    stop_state& operator=(const stop_state&) = delete;

    [[nodiscard]] static stop_state* create_for_source(bool initially_stopped) {
        return new stop_state(initially_stopped, 2);
    }

    void destroy_unshared() noexcept {
        delete this;
    }

    void mark_stopped_unshared() noexcept {
        flags_.store(source_flag | requested_flag, std::memory_order_relaxed);
    }

    void retire_source() noexcept {
        flags_.fetch_and(static_cast<std::uint8_t>(~source_flag), std::memory_order_acq_rel);
    }

    [[nodiscard]] bool request_stop() noexcept;
    // Returns false without linking if stop was requested, the source retired,
    // or registration was reset before linking.
    [[nodiscard]] bool link(stop_callback_node& node) noexcept;
    void unlink(stop_callback_node& node) noexcept;
    void unlink_locked(stop_callback_node& node, std::unique_lock<std::mutex>& lock) noexcept;

private:
    friend class stop_state_header;
    friend class ::ruvia::stop_registration;
    friend class ::ruvia::stop_group;
    friend class stop_callback_invocation;

    stop_state(bool initially_stopped, std::size_t initial_references) noexcept :
        stop_state_header(initially_stopped, initial_references) {}
    ~stop_state() = default;

    [[nodiscard]] bool begin_stop_locked() noexcept;
    [[nodiscard]] stop_state* drain_until_group(std::unique_lock<std::mutex>& lock) noexcept;
    // Requires mutex_ and a node still in the list.
    void detach_linked(stop_callback_node& node) noexcept;
    // Waits for a change to running_ or invocations_ with mutex_ held.
    void await_run_change(std::unique_lock<std::mutex>& lock) noexcept;
    void notify_run_change() noexcept;

    std::mutex mutex_;
    stop_callback_node* head_{nullptr};
    // The callback request_stop() is running with the mutex released, and the
    // thread running it.
    stop_callback_node* running_{nullptr};
    std::thread::id requester_;
    // Only the winning requester walks this chain. Each suspended parent
    // keeps its running_ claim until the downstream state finishes.
    stop_state* upstream_{nullptr};
    // Requester stack records for registrations anchored to this state.
    // The same mutex guards this list, its sequence, and the wait epoch.
    stop_callback_invocation* invocations_{nullptr};
    std::uint64_t invocation_sequence_{0};
    bool run_awaited_{false};
    std::atomic<std::uint32_t> run_epoch_{0};
};

static_assert(!std::is_polymorphic_v<stop_state_header>);
static_assert(!std::is_polymorphic_v<stop_state>);

[[nodiscard]] stop_state* as_stop_state(stop_state_header* header) noexcept {
    return static_cast<stop_state*>(header);
}

void stop_state_header::destroy() noexcept {
    delete static_cast<stop_state*>(this);
}

// Keep claims on requester stacks. The registration's first state anchors
// claims from every later source, and waiters retain it across retirement.
class stop_callback_invocation final {
public:
    stop_callback_invocation(stop_state& state, stop_registration& registration, std::thread::id requester) noexcept :
        requester_(requester),
        sequence_(++state.invocation_sequence_),
        owner_(registration.invocation_owner_),
        previous_(&state.invocations_),
        next_(state.invocations_) {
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

    stop_callback_invocation(const stop_callback_invocation&) = delete;
    stop_callback_invocation& operator=(const stop_callback_invocation&) = delete;

    void unlink_locked() noexcept {
        *previous_ = next_;
        if (next_ != nullptr) {
            next_->previous_ = previous_;
        }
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
    std::thread::id requester_;
    std::uint64_t sequence_;
    std::uint64_t owner_;
    stop_callback_invocation** previous_;
    stop_callback_invocation* next_;
};

bool stop_state::begin_stop_locked() noexcept {
    if ((flags_.load(std::memory_order_relaxed) & requested_flag) != 0) {
        return false;
    }
    flags_.fetch_or(requested_flag, std::memory_order_release);
    requester_ = std::this_thread::get_id();
    return true;
}

bool stop_state::request_stop() noexcept {
    std::unique_lock lock(mutex_);
    if (!begin_stop_locked()) {
        return false;
    }

    // Walk nested groups depth first without growing the requester stack or
    // allocating during cancellation. The caller pins the root; each group
    // edge pins its destination even if a callback destroys the whole chain.
    auto* current = this;
    for (;;) {
        if (auto* downstream = current->drain_until_group(lock)) {
            lock = std::unique_lock(downstream->mutex_);
            if (downstream->begin_stop_locked()) {
                downstream->upstream_ = current;
                current = downstream;
                continue;
            }
            lock.unlock();
            downstream->release();
        } else {
            if (current == this) {
                return true;
            }
            auto* parent = std::exchange(current->upstream_, nullptr);
            lock.unlock();
            current->release();
            current = parent;
        }
        lock = std::unique_lock(current->mutex_);
        current->running_ = nullptr;
        current->notify_run_change();
    }
}

// Returns a pinned child with the parent unlocked, or null with the lock held.
stop_state* stop_state::drain_until_group(std::unique_lock<std::mutex>& lock) noexcept {
    const auto head_anchor = [this]() noexcept -> stop_state* {
        const auto* registration = head_->registration_target();
        return registration != nullptr ? as_stop_state(registration->invocation_state_.load(std::memory_order_acquire)) : nullptr;
    };
    while (head_ != nullptr) {
        auto* const anchor = head_anchor();
        stop_state_ref held_anchor;
        std::unique_lock<std::mutex> anchor_lock;
        if (anchor != nullptr && anchor != this) {
            anchor->retain();
            held_anchor = stop_state_ref(anchor);
            anchor_lock = std::unique_lock(anchor->mutex_, std::defer_lock);
            lock.unlock();
            std::lock(lock, anchor_lock);
            // Reset may have removed the head while we acquired both locks.
            // Only the state was retained, not the original node. Its last
            // release can reenter either source through operator delete.
            if (head_ == nullptr || head_anchor() != anchor) {
                anchor_lock.unlock();
                lock.unlock();
                held_anchor = {};
                lock.lock();
                continue;
            }
        }
        auto& node = *head_;
        detach_linked(node);
        running_ = &node;
        if (anchor == nullptr) {
            // Downstream callbacks may destroy the group, including this link.
            // Pin the destination under the parent lock; never revisit the node.
            auto* const downstream = as_stop_state(node.state_target());
            downstream->retain();
            lock.unlock();
            return downstream;
        } else {
            auto& registration = *node.registration_target();
            // Record the claim before reset can observe this slot as reusable.
            stop_callback_invocation invocation(*anchor, registration, requester_);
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
            // Other sources can splice a neighbour into or out of the anchor
            // list while the callback runs. Even reading its links needs the lock.
            auto& invocation_lock = anchor == this ? lock : anchor_lock;
            invocation_lock.lock();
            invocation.unlink_locked();
            if (anchor != this) {
                anchor->notify_run_change();
                anchor_lock.unlock();
                // The callback may have destroyed its own registration.
                // Drop the anchor before reacquiring the requesting state.
                held_anchor = {};
            }
        }
        if (!lock.owns_lock()) {
            lock.lock();
        }
        running_ = nullptr;
        notify_run_change();
    }
    return nullptr;
}

bool stop_state::link(stop_callback_node& node) noexcept {
    std::lock_guard lock(mutex_);
    // Constructing the callback can request stop or retire its source.
    if (flags_.load(std::memory_order_relaxed) != source_flag) {
        return false;
    }
    if (auto* const registration = node.registration_target()) {
        auto& phase = registration->phase_;
        auto expected = stop_registration_phase::registering;
        if (!phase.compare_exchange_strong(expected, stop_registration_phase::registered, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (expected != stop_registration_phase::reset_pending) {
                std::terminate();
            }
            return false;
        }
    }
    node.previous_ = &head_;
    node.next_ = head_;
    if (head_ != nullptr) {
        head_->previous_ = &node.next_;
    }
    head_ = &node;
    return true;
}

void stop_state::detach_linked(stop_callback_node& node) noexcept {
    *node.previous_ = node.next_;
    if (node.next_ != nullptr) {
        node.next_->previous_ = node.previous_;
    }
    node.previous_ = nullptr;
    node.next_ = nullptr;
}

void stop_state::unlink(stop_callback_node& node) noexcept {
    std::unique_lock lock(mutex_);
    unlink_locked(node, lock);
}

void stop_state::unlink_locked(stop_callback_node& node, std::unique_lock<std::mutex>& lock) noexcept {
    if (node.previous_ != nullptr) {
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
    const detail::stop_state_ref anchor(invocation_state_.load(std::memory_order_acquire));
    unlink_and_join(retirement::destroy);
    if (anchor) {
        // Even an idle registration can own its first source's last reference.
        // Its deallocator may reenter reset or try to link this dying node.
        phase_.store(registration_phase_type::resetting, std::memory_order_release);
        invocation_state_.store(nullptr, std::memory_order_release);
    }
}

void stop_registration::reset() noexcept {
    unlink_and_join(retirement::reuse);
}

detail::stop_state_ref stop_registration::unlink_and_join(retirement mode) noexcept {
    auto* const actions = callback_actions::reenter(*this);
    if (actions != nullptr && actions->pending_ != nullptr) {
        actions->stage({}, {});
        return {};
    }

    auto* anchor_header = invocation_state_.load(std::memory_order_acquire);
    if (anchor_header == nullptr && phase_.load(std::memory_order_acquire) != registration_phase_type::idle) {
        // A racing registration publishes its anchor before leaving idle.
        // Destruction clears it permanently before the last release.
        anchor_header = invocation_state_.load(std::memory_order_acquire);
    }
    if (anchor_header == nullptr) {
        return {};
    }

    auto* const anchor = detail::as_stop_state(anchor_header);
    const auto caller = std::this_thread::get_id();
    detail::stop_state_ref held_anchor;
    std::unique_lock lock(anchor->mutex_);
    const auto owner = anchor->invocations_ != nullptr ? invocation_owner_ : 0;
    const auto through = anchor->invocation_sequence_;
    const auto claim = claim_reset();
    bool already_unlinked = false;
    if (claim == reset_claim::retire && state_.operator->() == anchor_header) {
        anchor->unlink_locked(node_, lock);
        already_unlinked = true;
    }
    const bool need_wait = detail::stop_callback_invocation::has_foreign_locked(*anchor, owner, through, caller);
    if (need_wait) {
        anchor->retain();
        held_anchor = detail::stop_state_ref(anchor);
    }
    lock.unlock();
    detail::stop_state_ref retired;
    if (claim == reset_claim::retire) {
        if (!already_unlinked) {
            detail::as_stop_state(state_.operator->())->unlink(node_);
        }
        // The caller may still need to withdraw a queued worker delivery
        // before releasing the last reference can run a deallocation hook.
        retired = std::move(state_);
        (void)retire_callback(mode);
    }
    // Retirement can run user code that destroys or rebinds the registration.
    // Join only the invocations claimed at this reset's phase decision.
    if (held_anchor) {
        detail::stop_callback_invocation::wait(*anchor, owner, through, caller);
    }
    return retired;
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

bool stop_registration::retire_callback(retirement mode) noexcept {
    if (mode == retirement::destroy) {
        // Keep the resetting phase through target destruction. Publishing
        // idle here would let a capture link this dying node into another list.
        clear_callback();
        return false;
    }
    callback_actions actions(*this);
    {
        pending_callback pending;
        auto retired = take_callback(pending);
        clear_callback();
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
    // The last release of a displaced source can rebind or destroy this
    // registration. Publish the replacement before allowing that reentry.
    detail::stop_state_ref retired;
    switch (claim_reset()) {
        case reset_claim::retire:
            detail::as_stop_state(state_.operator->())->unlink(node_);
            retired = std::move(state_);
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
        detail::stop_state_header* no_anchor = nullptr;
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
        state_ = state;
        callback_ = std::move(callback_value);
    }
    if (!pending.changed_ && detail::as_stop_state(state.operator->())->link(node_)) {
        return;
    }

    auto callback = take_callback(pending);
    clear_callback();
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
    return std::move(callback_);
}

void stop_registration::clear_callback() noexcept {
    detail::function_access::retire(callback_);
    state_ = {};
}

void stop_registration::invoke_claimed() noexcept {
    std::optional<pending_callback> pending(std::in_place);
    auto callback = take_callback(*pending);
    if (pending->changed_) {
        auto expected = registration_phase_type::claimed;
        if (phase_.compare_exchange_strong(expected, registration_phase_type::resetting, std::memory_order_acq_rel, std::memory_order_acquire)) {
            // The node was already detached and we are the requester.
            clear_callback();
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
        auto* const state = detail::as_stop_state(reinterpret_cast<detail::stop_state_header*>(raw));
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
        auto* const state = detail::as_stop_state(reinterpret_cast<detail::stop_state_header*>(raw));
        state->retain();
        const detail::stop_state_ref held(state);
        return state->request_stop();
    }
}

stop_token stop_source::token() const& {
    auto raw = state_.load(std::memory_order_acquire);
    if (raw > detail::stop_source_unallocated_stopped) {
        auto* const existing = reinterpret_cast<detail::stop_state_header*>(raw);
        existing->retain();
        return stop_token(detail::stop_state_ref(existing));
    }
    auto* candidate = detail::stop_state::create_for_source(raw == detail::stop_source_unallocated_stopped);
    detail::stop_state_header* const candidate_header = candidate;
    while (!state_.compare_exchange_strong(raw, reinterpret_cast<std::uintptr_t>(candidate_header), std::memory_order_acq_rel, std::memory_order_acquire)) {
        if (raw == detail::stop_source_unallocated_stopped) {
            // request_stop() won before publication. This is the only
            // transition between unallocated states, so retry at most once.
            candidate->mark_stopped_unshared();
            continue;
        }
        // Deleting the losing candidate can reenter and retire the source.
        auto* const winner = reinterpret_cast<detail::stop_state_header*>(raw);
        winner->retain();
        candidate->destroy_unshared();
        return stop_token(detail::stop_state_ref(winner));
    }
    return stop_token(detail::stop_state_ref(candidate_header));
}

namespace {

// Until every parent is pinned the input span is borrowed. A replaceable
// operator new can reenter and invalidate even the unread suffix, so grow the
// scratch table directly through Core's storage backend, like a task frame.
struct parent_table final {
    explicit parent_table(std::size_t size) {
        if (size > (std::numeric_limits<std::size_t>::max)() / sizeof(stop_token)) {
            throw std::bad_array_new_length();
        }
        auto* storage = detail::allocate_task_storage(size * sizeof(stop_token), alignof(stop_token));
        entries_ = std::span(::new (storage) stop_token[size], size);
    }
    parent_table(const parent_table&) = delete;
    parent_table& operator=(const parent_table&) = delete;
    ~parent_table() {
        std::destroy_n(entries_.data(), entries_.size());
        detail::free_task_storage(entries_.data());
    }

    std::span<stop_token> entries_;
};

[[nodiscard]] std::size_t hash_stop_state(const detail::stop_state_header* state) noexcept {
    auto value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(state));
    value ^= value >> 33U;
    value *= 0xff51afd7ed558ccdULL;
    value ^= value >> 33U;
    return static_cast<std::size_t>(value);
}

}  // namespace

stop_group::parent_link::~parent_link() {
    if (state_) {
        detail::as_stop_state(state_.operator->())->unlink(node_);
    }
}

stop_group::stop_group(std::span<const stop_token> parents) {
    // A stopped parent wins before deduplication or any allocation.
    if (const auto stopped = std::ranges::find_if(parents, &stop_token::stop_requested); stopped != parents.end()) {
        output_ = *stopped;
        return;
    }

    // Own each selected state: allocation of the output or parent links can
    // reenter the caller and replace tokens in the input span.
    std::array<stop_token, 8> local;
    std::size_t count = 0;
    std::size_t index = 0;
    for (; index < parents.size(); ++index) {
        const auto& parent = parents[index];
        const auto seen = std::span(local).first(count);
        if (!parent.stoppable() || std::ranges::find(seen, parent) != seen.end()) {
            continue;
        }
        if (count == local.size()) {
            break;
        }
        local[count++] = parent;
    }
    if (index == parents.size()) {
        attach(std::span(local).first(count));
        return;
    }

    // At most half full. The table itself becomes the list of links to install.
    const auto insert = [](std::span<stop_token> table, auto&& parent) noexcept {
        const auto mask = table.size() - 1;
        auto slot = hash_stop_state(parent.state_.operator->()) & mask;
        while (table[slot].has_state()) {
            if (table[slot] == parent) {
                return false;
            }
            slot = (slot + 1) & mask;
        }
        table[slot] = std::forward<decltype(parent)>(parent);
        return true;
    };
    constexpr std::size_t max_initial_parents = 128;
    parent_table storage(2 * std::bit_ceil((std::min)(parents.size(), max_initial_parents)));
    auto& table = storage.entries_;
    for (auto& parent : local) {
        (void)insert(table, std::move(parent));
    }
    for (; index < parents.size(); ++index) {
        const auto& parent = parents[index];
        if (!parent.stoppable() || !insert(table, parent)) {
            continue;
        }
        if (++count > table.size() / 2) {
            parent_table larger(2 * table.size());
            for (auto& entry : table) {
                if (entry.has_state()) {
                    (void)insert(larger.entries_, std::move(entry));
                }
            }
            std::swap(table, larger.entries_);
        }
    }
    const auto end = std::remove(table.begin(), table.end(), stop_token{});
    attach(table.first(static_cast<std::size_t>(end - table.begin())));
}

void stop_group::attach(std::span<stop_token> distinct) {
    if (distinct.size() < 2) {
        if (!distinct.empty()) {
            output_ = std::move(distinct.front());
        }
        return;
    }
    if (distinct.size() > parents_.size()) {
        extra_parents_ = std::make_unique<parent_link[]>(distinct.size() - parents_.size());
    }
    output_ = source_.token();
    for (std::size_t i = 0; i < distinct.size(); ++i) {
        auto& link = i < parents_.size() ? parents_[i] : extra_parents_[i - parents_.size()];
        auto& state = distinct[i].state_;
        link.node_.set_state(output_.state_.operator->());
        if (detail::as_stop_state(state.operator->())->link(link.node_)) {
            link.state_ = std::move(state);
        } else if (state->stop_requested()) {
            // A request won the race with publication of this parent link.
            (void)source_.request_stop();
            return;
        }
    }
}

}  // namespace ruvia
