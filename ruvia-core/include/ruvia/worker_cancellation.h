#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

#include "ruvia/failure_report.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

template <typename owner_type>
concept worker_cancellation_owner = requires(owner_type& owner, std::uint64_t operation_id) {
    { owner.cancel_operation_by_id(operation_id) } noexcept;
};

// Owns only a detachable owner pointer and a stable worker_ref; queued work
// retains the target so that releasing it never depends on the owner's lifetime.
// `owner_type` may still be incomplete when a member holds a shared_ptr to its
// own target; `make_worker_cancellation_target` checks `worker_cancellation_owner`.
template <typename owner_type>
class worker_cancellation_target;

template <worker_cancellation_owner owner_type>
[[nodiscard]] inline std::shared_ptr<worker_cancellation_target<owner_type>> make_worker_cancellation_target(owner_type& owner_value, const worker_ref& worker_value);

template <typename owner_type>
class worker_cancellation_target final : public std::enable_shared_from_this<worker_cancellation_target<owner_type>> {
private:
    struct constructor_token final {};

public:
    worker_cancellation_target(constructor_token, owner_type& owner_value, const worker_ref& worker_value) noexcept :
        owner_(&owner_value),
        worker_(worker_value) {}
    worker_cancellation_target(const worker_cancellation_target&) = delete;
    worker_cancellation_target& operator=(const worker_cancellation_target&) = delete;
    worker_cancellation_target(worker_cancellation_target&&) = delete;
    worker_cancellation_target& operator=(worker_cancellation_target&&) = delete;
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return worker_;
    }
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] std::uint64_t next_operation_id() {
        if (!worker_.is_current()) {
            throw std::logic_error("worker cancellation operation id must be allocated on its bound worker");
        }
        if (++next_operation_id_ == 0) {
            ++next_operation_id_;
        }
        return next_operation_id_;
    }
    [[nodiscard]] std::shared_ptr<worker_cancellation_target> retain() noexcept {
        auto target = this->weak_from_this().lock();
        if (!target) {
            std::terminate();
        }
        return target;
    }
    void dispatch(std::uint64_t operation_id) noexcept {
        static_assert(worker_cancellation_owner<owner_type>);
        if (auto* owner = owner_.load(std::memory_order_acquire)) {
            owner->cancel_operation_by_id(operation_id);
        }
    }
    void detach(owner_type& owner_value) noexcept {
        auto* previous = owner_.exchange(nullptr, std::memory_order_acq_rel);
        if (previous && previous != &owner_value) {
            std::terminate();
        }
    }

private:
    template <worker_cancellation_owner target_owner_type>
    friend std::shared_ptr<worker_cancellation_target<target_owner_type>> make_worker_cancellation_target(target_owner_type&, const worker_ref&);

    // Construction is restricted to make_worker_cancellation_target via constructor_token.
    std::atomic<owner_type*> owner_;
    worker_ref worker_;
    std::uint64_t next_operation_id_{0};
};

template <worker_cancellation_owner owner_type>
[[nodiscard]] inline std::shared_ptr<worker_cancellation_target<owner_type>> make_worker_cancellation_target(owner_type& owner_value, const worker_ref& worker_value) {
    using target_type = worker_cancellation_target<owner_type>;
    return std::make_shared<target_type>(typename target_type::constructor_token{}, owner_value, worker_value);
}

template <typename target_type>
class worker_cancellation_dispatch final {
public:
    worker_cancellation_dispatch(std::shared_ptr<target_type> target, std::uint64_t operation_id) noexcept :
        target_(std::move(target)),
        operation_id_(operation_id) {}
    void operator()() noexcept {
        target_->dispatch(operation_id_);
    }

private:
    std::shared_ptr<target_type> target_;
    std::uint64_t operation_id_;
};

namespace detail {

// Only an owned target and its operation id may outlive a stop callback.
// Already admitted operations bypass the bounded user queue.
template <typename target_type>
inline void defer_worker_cancellation(std::shared_ptr<target_type> retained, std::uint64_t operation_id) noexcept {
    const auto worker = retained->worker();
    try {
        (void)worker.defer_completion(worker_cancellation_dispatch<target_type>(std::move(retained), operation_id));
    } catch (...) {
        report_unhandled_failure("worker cancellation dispatch", std::current_exception());
        std::terminate();
    }
}

}  // namespace detail

template <typename target_type>
class worker_cancellation_post final {
public:
    worker_cancellation_post(target_type* target, std::uint64_t operation_id) noexcept :
        target_(target),
        operation_id_(operation_id) {
        if (!target_) {
            std::terminate();
        }
    }
    void operator()() noexcept {
        if (target_->worker().is_current()) {
            target_->dispatch(operation_id_);
            return;
        }
        detail::defer_worker_cancellation<target_type>(target_->retain(), operation_id_);
    }

private:
    target_type* target_;
    std::uint64_t operation_id_;
};

template <typename target_type>
inline constexpr bool worker_cancellation_post_is_inline = move_only_function_fits_inline<worker_cancellation_post<target_type>> && move_only_function_fits_inline<worker_cancellation_dispatch<target_type>>;

// Worker-affine registration owns the supplied identity until reset(). Bind
// owner state before arm(), which may deliver an already-requested stop inline.
// reset() joins the callback before clearing its identity; a late posted
// cancellation cannot address a reused slot.
// The target is borrowed without retaining it; its owner must keep it alive
// until reset() has joined the callback.
template <typename target_type>
class worker_cancellation_registration final {
    static_assert(worker_cancellation_post_is_inline<target_type>);

public:
    worker_cancellation_registration(const std::shared_ptr<target_type>& target RUVIA_LIFETIMEBOUND, std::uint64_t& identity RUVIA_LIFETIMEBOUND) :
        target_(target.get()),
        identity_(&identity),
        id_(require_target(target).next_operation_id()) {
        identity = id_;
    }
    worker_cancellation_registration(const std::shared_ptr<target_type>& target RUVIA_LIFETIMEBOUND, std::uint64_t& identity RUVIA_LIFETIMEBOUND, std::uint64_t operation_id) :
        target_(target.get()),
        identity_(&identity),
        id_(require_operation_id(require_target(target), operation_id)) {
        identity = id_;
    }
    worker_cancellation_registration(std::shared_ptr<target_type>&&, std::uint64_t&) = delete;
    worker_cancellation_registration(const std::shared_ptr<target_type>&&, std::uint64_t&) = delete;
    worker_cancellation_registration(std::shared_ptr<target_type>&&, std::uint64_t&, std::uint64_t) = delete;
    worker_cancellation_registration(const std::shared_ptr<target_type>&&, std::uint64_t&, std::uint64_t) = delete;
    worker_cancellation_registration(const worker_cancellation_registration&) = delete;
    worker_cancellation_registration& operator=(const worker_cancellation_registration&) = delete;
    worker_cancellation_registration(worker_cancellation_registration&&) = delete;
    worker_cancellation_registration& operator=(worker_cancellation_registration&&) = delete;
    ~worker_cancellation_registration() {
        reset();
    }
    [[nodiscard]] std::uint64_t id() const noexcept {
        return id_;
    }
    void arm(const stop_token& token) {
        if (!target_ || armed_) {
            throw std::logic_error("worker cancellation registration cannot be armed");
        }
        armed_ = true;
        if (token.stoppable()) {
            // stop_token delivers an already-requested stop inline and invokes
            // a linked callback at most once. A second stop_requested dispatch
            // would duplicate cancellation and race a foreign queued delivery.
            token.register_callback(registration_, worker_cancellation_post<target_type>(target_, id_));
        }
    }
    void reset() noexcept {
        registration_.reset();
        if (identity_ && *identity_ == id_) {
            *identity_ = 0;
        }
        identity_ = nullptr;
        target_ = nullptr;
    }

private:
    static target_type& require_target(const std::shared_ptr<target_type>& target) {
        if (!target) {
            throw std::invalid_argument("worker cancellation registration requires a valid target");
        }
        return *target;
    }
    static std::uint64_t require_operation_id(target_type& target, std::uint64_t operation_id) {
        if (!target.worker().is_current()) {
            throw std::logic_error("worker cancellation registration must run on its bound worker");
        }
        if (operation_id == 0) {
            throw std::invalid_argument("worker cancellation operation id must be non-zero");
        }
        return operation_id;
    }
    target_type* target_;
    std::uint64_t* identity_{};
    std::uint64_t id_;
    bool armed_{};
    stop_registration registration_;
};

}  // namespace ruvia
