#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <variant>

#include "ruvia/move_only_function.h"

namespace ruvia {

class stop_token;
class stop_source;
class stop_registration;
class stop_group;

namespace detail {

class stop_state;
class stop_callback_node;
class stop_callback_invocation;

enum class stop_registration_phase : std::uint8_t {
    idle,
    registering,
    registered,
    claimed,
    reset_pending,
    resetting,
};

inline constexpr std::uintptr_t stop_source_unallocated_idle = 0;
inline constexpr std::uintptr_t stop_source_unallocated_stopped = 1;

// Shared ownership of one stop_state. Copies retain it; the last owner, on
// whichever thread it retires, returns the state to its memory resource.
class stop_state_ref final {
public:
    stop_state_ref() noexcept = default;
    stop_state_ref(const stop_state_ref& other) noexcept;
    stop_state_ref(stop_state_ref&& other) noexcept :
        state_(std::exchange(other.state_, nullptr)) {}
    stop_state_ref& operator=(stop_state_ref other) noexcept {
        std::swap(state_, other.state_);
        return *this;
    }
    ~stop_state_ref();

    [[nodiscard]] stop_state* operator->() const noexcept {
        return state_;
    }
    // Whether this refers to a stop state at all. Unlike stoppable(), this
    // stays true after the source died unstopped.
    [[nodiscard]] explicit operator bool() const noexcept {
        return state_ != nullptr;
    }
    [[nodiscard]] friend bool operator==(const stop_state_ref&, const stop_state_ref&) noexcept = default;

private:
    friend class stop_state;
    friend class ::ruvia::stop_source;
    friend class ::ruvia::stop_registration;

    // Adopts a reference the caller already holds.
    explicit stop_state_ref(stop_state* adopted) noexcept :
        state_(adopted) {}

    stop_state* state_{nullptr};
};

// The state one stop_source lazily shares with its tokens and registrations.
// It is allocated only when token() is requested, from the process-lifetime
// mimalloc resource, and lives until the source and every token and
// registration observing it retire, on whichever thread that is.
//
// Callbacks form an intrusive list under a mutex. request_stop() runs each one
// with the mutex released; unlinking a callback that is running on another
// thread waits for it to return, while a callback unlinking itself does not.
class alignas(8) stop_state final {
public:
    stop_state(const stop_state&) = delete;
    stop_state& operator=(const stop_state&) = delete;

    [[nodiscard]] static stop_state* create_for_source(bool initially_stopped);
    void destroy_unshared() noexcept {
        delete this;
    }
    void sync_requested_unshared(bool stopped) noexcept {
        flags_.store(static_cast<std::uint8_t>(source_flag | (stopped ? requested_flag : 0)), std::memory_order_relaxed);
    }
    void retain() noexcept {
        references_.fetch_add(1, std::memory_order_relaxed);
    }
    void release() noexcept {
        if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            destroy();
        }
    }

    [[nodiscard]] bool stop_requested() const noexcept {
        return (flags_.load(std::memory_order_acquire) & requested_flag) != 0;
    }
    // A stop is possible while the source lives or once it has been requested.
    [[nodiscard]] bool stop_possible() const noexcept {
        return flags_.load(std::memory_order_acquire) != 0;
    }
    void retire_source() noexcept {
        flags_.fetch_and(static_cast<std::uint8_t>(~source_flag), std::memory_order_acq_rel);
    }
    [[nodiscard]] bool request_stop() noexcept;

private:
    friend class ::ruvia::stop_registration;
    friend class ::ruvia::stop_group;
    friend class stop_callback_invocation;

    static constexpr std::uint8_t source_flag = 1;
    static constexpr std::uint8_t requested_flag = 2;

    stop_state(bool initially_stopped, std::size_t initial_references) noexcept :
        flags_(static_cast<std::uint8_t>(source_flag | (initially_stopped ? requested_flag : 0))),
        references_(initial_references) {}
    ~stop_state() = default;

    void destroy() noexcept;
    // Returns false without linking if stop was requested, the source retired,
    // or registration was reset before linking.
    [[nodiscard]] bool link(stop_callback_node& node) noexcept;
    void unlink(stop_callback_node& node) noexcept;
    void unlink_locked(stop_callback_node& node, std::unique_lock<std::mutex>& lock) noexcept;
    // Requires mutex_ and a node still in the list.
    void detach_linked(stop_callback_node& node) noexcept;
    // Waits for a change to running_ or invocations_ with mutex_ held.
    void await_run_change(std::unique_lock<std::mutex>& lock) noexcept;
    void notify_run_change() noexcept;

    std::atomic<std::uint8_t> flags_{source_flag};
    std::atomic<std::size_t> references_{1};
    std::mutex mutex_;
    stop_callback_node* head_{nullptr};
    // The callback request_stop() is running with the mutex released, and the
    // thread running it.
    stop_callback_node* running_{nullptr};
    std::thread::id requester_;
    // Requester stack records for registrations anchored to this state.
    // The same mutex guards this list, its sequence, and the wait epoch.
    stop_callback_invocation* invocations_{nullptr};
    std::uint64_t invocation_sequence_{0};
    bool run_awaited_{false};
    std::atomic<std::uint64_t> run_epoch_{0};
};

inline stop_state_ref::stop_state_ref(const stop_state_ref& other) noexcept :
    state_(other.state_) {
    if (state_ != nullptr) {
        state_->retain();
    }
}

inline stop_state_ref::~stop_state_ref() {
    if (state_ != nullptr) {
        state_->release();
    }
}

// Both kinds of subscription share the parent's list and running slot.
// Only a rebindable registration needs callback storage and an invocation anchor.
class stop_callback_node final {
public:
    stop_callback_node() noexcept = default;
    explicit stop_callback_node(stop_registration& registration) noexcept :
        target_(&registration) {}

    stop_callback_node(const stop_callback_node&) = delete;
    stop_callback_node& operator=(const stop_callback_node&) = delete;
    stop_callback_node(stop_callback_node&&) = delete;
    stop_callback_node& operator=(stop_callback_node&&) = delete;

private:
    friend class ::ruvia::stop_registration;
    friend class ::ruvia::stop_group;
    friend class stop_state;

    // A group owns its downstream state until all parent links are detached.
    std::variant<stop_registration*, stop_state*> target_{};
    stop_callback_node** previous_{nullptr};
    stop_callback_node* next_{nullptr};
};

}  // namespace detail

class stop_registration final {
public:
    stop_registration() noexcept = default;
    // Unlike reset(), destruction never permits a retiring target to queue
    // another callback in this registration.
    ~stop_registration();

    stop_registration(const stop_registration&) = delete;
    stop_registration& operator=(const stop_registration&) = delete;
    stop_registration(stop_registration&&) = delete;
    stop_registration& operator=(stop_registration&&) = delete;

    // Unlinks the current callback and joins invocations already claimed on
    // other threads, including ones displaced by a rebind. A callback resetting
    // its own registration does not join displaced invocations.
    // Resetting an unfinished registration also discards a staged rebind.
    void reset() noexcept;

    // Reports whether the callback is still queued, not whether it is running.
    [[nodiscard]] bool registered() const noexcept {
        return phase_.load(std::memory_order_acquire) == registration_phase_type::registered;
    }

private:
    friend class stop_token;
    friend class detail::stop_state;
    friend class detail::stop_callback_invocation;

    using registration_phase_type = detail::stop_registration_phase;
    using callback_type = move_only_function<void() noexcept>;

    struct pending_callback;
    class callback_actions;
    enum class retirement : std::uint8_t {
        reuse,
        destroy,
    };
    enum class reset_claim : std::uint8_t {
        clear,
        busy,
        retire,
    };

    stop_registration(const detail::stop_state_ref& state, move_only_function<void() noexcept>&& callback_value) noexcept {
        register_callback(state, std::move(callback_value));
    }

    void replace_callback(const detail::stop_state_ref& state, callback_type&& callback_value) noexcept;
    void register_callback(const detail::stop_state_ref& state, callback_type&& callback_value) noexcept;
    void unlink_and_join(retirement mode) noexcept;
    [[nodiscard]] reset_claim claim_reset() noexcept;
    [[nodiscard]] bool retire_callback(retirement mode, bool already_unlinked = false) noexcept;
    [[nodiscard]] callback_type take_callback(pending_callback& pending) noexcept;
    void clear_callback() noexcept;
    void invoke_claimed() noexcept;

    std::atomic<registration_phase_type> phase_{registration_phase_type::idle};
    // Retains the first state used to construct a node until destruction.
    // Published before leaving idle; the state's mutex guards invocation_owner_.
    std::atomic<detail::stop_state*> invocation_state_{nullptr};
    std::uint64_t invocation_owner_{0};
    detail::stop_state_ref state_;
    detail::stop_callback_node node_{*this};
    std::optional<callback_type> callback_;
};

// A copyable reference to one cancellation state. Combining cancellation requires
// an explicit address-stable stop_group owner, not additional state in a token.
class stop_token final {
public:
    stop_token() noexcept = default;

    [[nodiscard]] bool stop_requested() const noexcept {
        return state_ && state_->stop_requested();
    }

    [[nodiscard]] bool stoppable() const noexcept {
        return state_ && state_->stop_possible();
    }

    // Distinguishes an unspecified token from a state whose source has retired.
    [[nodiscard]] bool has_state() const noexcept {
        return static_cast<bool>(state_);
    }

    [[nodiscard]] friend bool operator==(const stop_token&, const stop_token&) noexcept = default;

    // The registration embeds one intrusive node; registration adds no allocation.
    // Registration may race with request_stop(). If stop was already requested,
    // the callback runs synchronously before registration returns.
    // request_stop() may invoke the callback on the requesting thread; callbacks
    // that affect worker-owned state must post only an id/generation to that
    // worker and let the owner validate it there.
    // Callback retirement or moves may destroy this token; retain its entry state.
    [[nodiscard]] stop_registration register_callback(move_only_function<void() noexcept> callback_value) const noexcept {
        const auto state = state_;
        return stop_registration(state, std::move(callback_value));
    }

    // Reuses caller-owned registration storage, replacing any earlier
    // registration. This is for awaiters that can only form their cancellation
    // callback after an operation has published its id/generation in
    // await_suspend; it preserves the embedded, zero-allocation node
    // representation.
    // A same-thread rebind during a target move is committed after the storage
    // can be safely reused. Already-stopped callbacks still run synchronously.
    // A nested reset or rebind can supersede the replacement; a foreign reset
    // that cancels the in-progress registration also cancels its staged rebind.
    void register_callback(stop_registration& registration, move_only_function<void() noexcept> callback_value) const noexcept {
        const auto state = state_;
        registration.replace_callback(state, std::move(callback_value));
    }

private:
    friend class stop_source;
    friend class stop_group;

    explicit stop_token(detail::stop_state_ref state_value) noexcept :
        state_(std::move(state_value)) {}

    detail::stop_state_ref state_;
};

// Owns one cancellation signal and lazily allocates shared stop_state on the
// first token() call. Sources whose token() is never observed incur zero heap
// allocations across construction, request_stop(), and destruction. Once
// allocated, the state comes from the process-lifetime mimalloc resource and
// lives until this source and every token and registration observing it retire.
class stop_source final {
public:
    constexpr stop_source() noexcept = default;
    ~stop_source();
    stop_source(const stop_source&) = delete;
    stop_source& operator=(const stop_source&) = delete;
    stop_source(stop_source&&) = delete;
    stop_source& operator=(stop_source&&) = delete;

    // Transitions the source to stopped once; returns true on the first call
    // and false if stop was already requested. Callbacks run on this thread
    // before it returns, and one of them may destroy this source.
    bool request_stop() noexcept;

    [[nodiscard]] bool stop_requested() const noexcept {
        const auto raw = state_.load(std::memory_order_acquire);
        if (raw == detail::stop_source_unallocated_idle) {
            return false;
        }
        if (raw == detail::stop_source_unallocated_stopped) {
            return true;
        }
        return reinterpret_cast<const detail::stop_state*>(raw)->stop_requested();
    }

    [[nodiscard]] stop_token token() const&;
    stop_token token() const&& = delete;

private:
    mutable std::atomic<std::uintptr_t> state_{detail::stop_source_unallocated_idle};
};

static_assert(alignof(detail::stop_state) >= 2);

// Address-stable owner of parent registrations and one downstream cancellation
// state. Keep it alive until all operations using token() have completed/joined.
// Zero/one distinct stoppable parent is passed through without a new state.
// Multiple parents share one output state, so duplicate/nested sources notify
// each downstream registration once. Only parent counts above two allocate
// registration storage; ordinary stop_registration always contains one node.
// Destruction first unregisters parents (waiting for callbacks on other threads).
class stop_group final {
public:
    explicit stop_group(std::span<const stop_token> parents);
    stop_group(std::initializer_list<stop_token> parents) :
        stop_group(std::span<const stop_token>(parents.begin(), parents.size())) {}

    stop_group(const stop_group&) = delete;
    stop_group& operator=(const stop_group&) = delete;
    stop_group(stop_group&&) = delete;
    stop_group& operator=(stop_group&&) = delete;

    [[nodiscard]] stop_token token() const& noexcept {
        return output_;
    }
    stop_token token() const&& = delete;

private:
    friend class linked_operation_options;

    // linked_operation_options borrows discontiguous tokens only during construction.
    explicit stop_group(std::span<const stop_token* const> parents);
    template <typename parent_type>
    void connect(std::span<const parent_type> parents);
    void attach(std::span<const stop_token* const> distinct);

    struct parent_link final {
        ~parent_link();

        detail::stop_state_ref state_;
        detail::stop_callback_node node_;
    };

    stop_source source_;
    stop_token output_;
    std::array<parent_link, 2> parents_;
    std::unique_ptr<parent_link[]> extra_parents_;
};

}  // namespace ruvia
