#pragma once

#include <atomic>
#include <concepts>
#include <cstdint>
#include <exception>
#include <memory>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

template <typename owner_type>
concept worker_cancellation_owner = requires(owner_type& owner, std::uint64_t operation_id) {
    { owner.cancel_operation_by_id(operation_id) } noexcept;
};

namespace detail {

class worker_cancellation_target_base : public std::enable_shared_from_this<worker_cancellation_target_base> {
public:
    worker_cancellation_target_base(const worker_cancellation_target_base&) = delete;
    worker_cancellation_target_base& operator=(const worker_cancellation_target_base&) = delete;
    worker_cancellation_target_base(worker_cancellation_target_base&&) = delete;
    worker_cancellation_target_base& operator=(worker_cancellation_target_base&&) = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return worker_;
    }
    const worker_ref& worker() const&& = delete;

    [[nodiscard]] std::uint64_t next_operation_id();
    [[nodiscard]] std::shared_ptr<worker_cancellation_target_base> retain() noexcept;
    void dispatch(std::uint64_t operation_id) noexcept;

protected:
    using cancel_fn_type = void (*)(void*, std::uint64_t) noexcept;

    worker_cancellation_target_base(void* owner_value, cancel_fn_type cancel_fn, const worker_ref& worker_value) noexcept :
        owner_(owner_value),
        cancel_(cancel_fn),
        worker_(worker_value) {}
    ~worker_cancellation_target_base() = default;

    void detach_owner(void* expected_owner) noexcept;

private:
    std::atomic<void*> owner_;
    cancel_fn_type cancel_;
    worker_ref worker_;
    std::uint64_t next_operation_id_{0};
};

// Only an owned target and its operation id may outlive a stop callback.
// Already admitted operations bypass the bounded user queue.
void defer_worker_cancellation(std::shared_ptr<worker_cancellation_target_base> retained, std::uint64_t operation_id) noexcept;
void defer_worker_cancellation_task(const worker_ref& worker, move_only_function<void()> task) noexcept;
void post_worker_cancellation(worker_cancellation_target_base* target, std::uint64_t operation_id) noexcept;

class worker_cancellation_registration_base final {
public:
    worker_cancellation_registration_base() noexcept = default;
    worker_cancellation_registration_base(const worker_cancellation_registration_base&) = delete;
    worker_cancellation_registration_base& operator=(const worker_cancellation_registration_base&) = delete;
    worker_cancellation_registration_base(worker_cancellation_registration_base&&) = delete;
    worker_cancellation_registration_base& operator=(worker_cancellation_registration_base&&) = delete;
    ~worker_cancellation_registration_base();

    void bind(worker_cancellation_target_base* target, std::uint64_t& identity);
    void bind(worker_cancellation_target_base* target, std::uint64_t& identity, std::uint64_t operation_id);

    [[nodiscard]] bool bound() const noexcept {
        return target_ != nullptr;
    }
    [[nodiscard]] std::uint64_t id() const noexcept {
        return id_;
    }
    void arm(const stop_token& token);
    void reset() noexcept;

private:
    worker_cancellation_target_base* target_{nullptr};
    std::uint64_t* identity_{nullptr};
    std::uint64_t id_{0};
    bool armed_{false};
    stop_registration registration_;
};

}  // namespace detail

// Owns only a detachable owner pointer and a stable worker_ref; queued work
// retains the target so that releasing it never depends on the owner's lifetime.
// `owner_type` may still be incomplete when a member holds a shared_ptr to its
// own target; `make_worker_cancellation_target` checks `worker_cancellation_owner`.
template <typename owner_type>
class worker_cancellation_target;

template <worker_cancellation_owner owner_type>
[[nodiscard]] inline std::shared_ptr<worker_cancellation_target<owner_type>> make_worker_cancellation_target(owner_type& owner_value, const worker_ref& worker_value);

template <typename owner_type>
class worker_cancellation_target final : public detail::worker_cancellation_target_base {
private:
    struct constructor_token final {};

public:
    worker_cancellation_target(constructor_token, owner_type& owner_value, const worker_ref& worker_value) noexcept :
        worker_cancellation_target_base(
            std::addressof(owner_value),
            [](void* owner, std::uint64_t operation_id) noexcept {
                static_assert(worker_cancellation_owner<owner_type>);
                static_cast<owner_type*>(owner)->cancel_operation_by_id(operation_id);
            },
            worker_value) {}
    worker_cancellation_target(const worker_cancellation_target&) = delete;
    worker_cancellation_target& operator=(const worker_cancellation_target&) = delete;
    worker_cancellation_target(worker_cancellation_target&&) = delete;
    worker_cancellation_target& operator=(worker_cancellation_target&&) = delete;

    [[nodiscard]] std::shared_ptr<worker_cancellation_target> retain() noexcept {
        return std::static_pointer_cast<worker_cancellation_target>(worker_cancellation_target_base::retain());
    }
    void detach(owner_type& owner_value) noexcept {
        detach_owner(std::addressof(owner_value));
    }

private:
    template <worker_cancellation_owner target_owner_type>
    friend std::shared_ptr<worker_cancellation_target<target_owner_type>> make_worker_cancellation_target(target_owner_type&, const worker_ref&);
};

template <worker_cancellation_owner owner_type>
[[nodiscard]] inline std::shared_ptr<worker_cancellation_target<owner_type>> make_worker_cancellation_target(owner_type& owner_value, const worker_ref& worker_value) {
    using target_type = worker_cancellation_target<owner_type>;
    return std::make_shared<target_type>(typename target_type::constructor_token{}, owner_value, worker_value);
}

namespace detail {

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
        if constexpr (std::derived_from<target_type, detail::worker_cancellation_target_base>) {
            detail::post_worker_cancellation(target_, operation_id_);
        } else {
            if (target_->worker().is_current()) {
                target_->dispatch(operation_id_);
                return;
            }
            detail::defer_worker_cancellation_task(target_->worker(), worker_cancellation_dispatch<target_type>(target_->retain(), operation_id_));
        }
    }

private:
    target_type* target_;
    std::uint64_t operation_id_;
};

template <typename target_type>
inline constexpr bool worker_cancellation_post_is_inline = move_only_function_fits_inline<worker_cancellation_post<target_type>> && move_only_function_fits_inline<worker_cancellation_dispatch<target_type>>;

}  // namespace detail

// Worker-affine registration owns the supplied identity until reset(). Bind
// owner state before arm(), which may deliver an already-requested stop inline.
// reset() joins the callback before clearing its identity; a late posted
// cancellation cannot address a reused slot.
// The target is borrowed without retaining it; its owner must keep it alive
// until reset() has joined the callback.
template <typename target_type>
class worker_cancellation_registration final {
    static_assert(std::derived_from<target_type, detail::worker_cancellation_target_base>);
    static_assert(detail::worker_cancellation_post_is_inline<target_type>);

public:
    worker_cancellation_registration() noexcept = default;
    worker_cancellation_registration(const std::shared_ptr<target_type>& target RUVIA_LIFETIMEBOUND, std::uint64_t& identity RUVIA_LIFETIMEBOUND) {
        base_.bind(target.get(), identity);
    }
    worker_cancellation_registration(const std::shared_ptr<target_type>& target RUVIA_LIFETIMEBOUND, std::uint64_t& identity RUVIA_LIFETIMEBOUND, std::uint64_t operation_id) {
        base_.bind(target.get(), identity, operation_id);
    }
    worker_cancellation_registration(std::shared_ptr<target_type>&&, std::uint64_t&) = delete;
    worker_cancellation_registration(const std::shared_ptr<target_type>&&, std::uint64_t&) = delete;
    worker_cancellation_registration(std::shared_ptr<target_type>&&, std::uint64_t&, std::uint64_t) = delete;
    worker_cancellation_registration(const std::shared_ptr<target_type>&&, std::uint64_t&, std::uint64_t) = delete;
    worker_cancellation_registration(const worker_cancellation_registration&) = delete;
    worker_cancellation_registration& operator=(const worker_cancellation_registration&) = delete;
    worker_cancellation_registration(worker_cancellation_registration&&) = delete;
    worker_cancellation_registration& operator=(worker_cancellation_registration&&) = delete;
    ~worker_cancellation_registration() = default;

    void bind(const std::shared_ptr<target_type>& target RUVIA_LIFETIME_CAPTURE_BY_THIS, std::uint64_t& identity RUVIA_LIFETIME_CAPTURE_BY_THIS) & {
        base_.bind(target.get(), identity);
    }
    void bind(const std::shared_ptr<target_type>& target RUVIA_LIFETIME_CAPTURE_BY_THIS, std::uint64_t& identity RUVIA_LIFETIME_CAPTURE_BY_THIS, std::uint64_t operation_id) & {
        base_.bind(target.get(), identity, operation_id);
    }
    void bind(std::shared_ptr<target_type>&&, std::uint64_t&) & = delete;
    void bind(const std::shared_ptr<target_type>&&, std::uint64_t&) & = delete;
    void bind(std::shared_ptr<target_type>&&, std::uint64_t&, std::uint64_t) & = delete;
    void bind(const std::shared_ptr<target_type>&&, std::uint64_t&, std::uint64_t) & = delete;
    void bind(const std::shared_ptr<target_type>&, std::uint64_t&) && = delete;
    void bind(const std::shared_ptr<target_type>&, std::uint64_t&, std::uint64_t) && = delete;

    [[nodiscard]] bool bound() const noexcept {
        return base_.bound();
    }
    [[nodiscard]] std::uint64_t id() const noexcept {
        return base_.id();
    }
    void arm(const stop_token& token) {
        base_.arm(token);
    }
    void reset() noexcept {
        base_.reset();
    }

private:
    detail::worker_cancellation_registration_base base_;
};

}  // namespace ruvia
