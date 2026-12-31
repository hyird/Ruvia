#pragma once

#include <cassert>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/worker_completion_node.h"

#if defined(_MSC_VER)
#define RUVIA_DETAIL_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define RUVIA_DETAIL_NOINLINE __attribute__((noinline))
#else
#define RUVIA_DETAIL_NOINLINE
#endif

namespace ruvia {

class capability_scope;
class worker_ref;
template <typename t_type>
class task;
template <typename t_type>
class task_awaiter;
class task_group;

namespace detail {
struct task_start_access;

template <typename t_type>
class root_task_state;
class event_loop_stop_listener;

template <typename t_type>
class task_promise;
template <typename t_type, typename handler_type>
class task_completion_state;

// 1-pointer inline header of a heap-allocated scoped_task_node (created only
// when a task is attached to a capability_scope). The full control block lives
// in src/scoped_task_node.h so task.h stays free of <atomic>, <memory>, and
// worker_ref.h while keeping coroutine_address() inline.
struct scoped_task_header {
    scoped_task_header(const scoped_task_header&) = delete;
    scoped_task_header& operator=(const scoped_task_header&) = delete;
    scoped_task_header(scoped_task_header&&) = delete;
    scoped_task_header& operator=(scoped_task_header&&) = delete;

    [[nodiscard]] void* coroutine_address() const noexcept {
        return coroutine_address_;
    }

    [[nodiscard]] bool has_live_frame() const noexcept;
    [[nodiscard]] bool forbids_owner_move() const noexcept;
    void mark_started() noexcept;

    [[noreturn]] static RUVIA_DETAIL_NOINLINE void terminate_contract_violation() noexcept;
    void check_start_worker(const worker_ref* destination = nullptr) const;
    void prepare_start() const;
    [[nodiscard]] const worker_ref& bound_worker() const noexcept;
    void prepare_completion() noexcept;
    void finish_completion() noexcept;
    void retire_owner() noexcept;

protected:
    explicit scoped_task_header(void* coroutine_address) noexcept :
        coroutine_address_(coroutine_address) {}
    ~scoped_task_header() = default;

    void* coroutine_address_{nullptr};
};
static_assert(sizeof(scoped_task_header) == sizeof(void*));
static_assert(alignof(scoped_task_header) >= 2);

[[nodiscard]] void* task_frame_allocate(std::size_t bytes_value, std::size_t alignment);
void task_frame_deallocate(void* pointer) noexcept;

struct task_group_completion_node final : worker_completion_node {
    task_group* scope_{nullptr};
    std::uintptr_t task_raw_{0};
};

void complete_task_group_child(task_group_completion_node& node) noexcept;

struct task_completion_callback final {
    void* state_{nullptr};
    void (*completion_)(void*) noexcept {nullptr};
};

enum class task_delivery_kind : std::uint8_t {
    none,
    continuation,
    callback,
    scope_child,
};

template <bool allow_scope_spawn>
union task_delivery_storage {
    constexpr task_delivery_storage() noexcept :
        empty_(0) {}

    std::uint8_t empty_;
    std::coroutine_handle<> continuation_;
    task_completion_callback callback_;
};

template <>
union task_delivery_storage<true> {
    constexpr task_delivery_storage() noexcept :
        empty_(0) {}

    std::uint8_t empty_;
    std::coroutine_handle<> continuation_;
    task_completion_callback callback_;
    task_group_completion_node scope_completion_;
};

static_assert(std::is_trivially_destructible_v<task_delivery_storage<false>>);
static_assert(std::is_trivially_destructible_v<task_delivery_storage<true>>);

// The frame is linear: cold frames may be discarded, started frames must finish.
// A started task uses at most one delivery mechanism, stored in a single union.
template <bool allow_scope_spawn>
class task_frame_control final {
public:
    task_frame_control() noexcept = default;
    task_frame_control(const task_frame_control&) = delete;
    task_frame_control& operator=(const task_frame_control&) = delete;
    task_frame_control(task_frame_control&&) = delete;
    task_frame_control& operator=(task_frame_control&&) = delete;

    [[nodiscard]] bool started() const noexcept {
        return started_;
    }

    void mark_started() noexcept {
        if (started_) [[unlikely]] {
            scoped_task_header::terminate_contract_violation();
        }
        started_ = true;
    }

    void set_continuation(std::coroutine_handle<> continuation) noexcept {
        if (kind_ != task_delivery_kind::none) [[unlikely]] {
            scoped_task_header::terminate_contract_violation();
        }
        ::new (static_cast<void*>(&storage_.continuation_)) std::coroutine_handle<>(continuation);
        kind_ = task_delivery_kind::continuation;
    }

    void set_completion(void* state_value, void (*completion)(void*) noexcept) noexcept {
        if (kind_ != task_delivery_kind::none) [[unlikely]] {
            scoped_task_header::terminate_contract_violation();
        }
        ::new (static_cast<void*>(&storage_.callback_)) task_completion_callback{state_value, completion};
        kind_ = task_delivery_kind::callback;
    }

    void arm_scope_completion(task_group* scope, std::uintptr_t task_raw, void (*run)(worker_completion_node*) noexcept) noexcept
        requires(allow_scope_spawn)
    {
        if (kind_ != task_delivery_kind::none) [[unlikely]] {
            scoped_task_header::terminate_contract_violation();
        }
        auto* const node = ::new (static_cast<void*>(&storage_.scope_completion_)) task_group_completion_node{};
        node->next_ = nullptr;
        node->run_ = run;
        node->scope_ = scope;
        node->task_raw_ = task_raw;
        kind_ = task_delivery_kind::scope_child;
    }

    [[nodiscard]] std::coroutine_handle<> finish() noexcept {
        // Completion can destroy the containing coroutine frame. Snapshot every
        // input and never access this control again after invoking the callback.
        switch (kind_) {
            case task_delivery_kind::none:
                return std::noop_coroutine();
            case task_delivery_kind::continuation:
                return storage_.continuation_;
            case task_delivery_kind::callback: {
                const auto callback = storage_.callback_;
                if (callback.completion_ != nullptr) {
                    callback.completion_(callback.state_);
                }
                return std::noop_coroutine();
            }
            case task_delivery_kind::scope_child:
                if constexpr (allow_scope_spawn) {
                    complete_task_group_child(storage_.scope_completion_);
                    return std::noop_coroutine();
                } else {
                    scoped_task_header::terminate_contract_violation();
                }
        }
        return std::noop_coroutine();
    }

private:
    task_delivery_storage<allow_scope_spawn> storage_{};
    task_delivery_kind kind_{task_delivery_kind::none};
    bool started_{false};
};
static_assert(sizeof(task_frame_control<false>) == 3 * sizeof(void*));
static_assert(sizeof(task_frame_control<true>) == 5 * sizeof(void*));

struct task_final_awaiter final {
    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }

    template <typename promise_type>
    [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> coroutine) const noexcept {
        return coroutine.promise().control_.finish();
    }

    void await_resume() const noexcept {}
};

struct task_promise_pending final {};
struct task_promise_completed final {};

template <typename t_type>
struct task_promise_value final {
    template <typename input_type>
        requires(!std::same_as<std::remove_cvref_t<input_type>, task_promise_value>) && std::constructible_from<t_type, input_type&&>
    explicit task_promise_value(input_type&& value) noexcept(std::is_nothrow_constructible_v<t_type, input_type&&>) :
        value_(std::forward<input_type>(value)) {}

    t_type value_;
};

struct task_promise_failure final {
    std::exception_ptr exception_;
};

// Void changes only the successful alternative. Failure storage, publication
// and observation have one implementation, with no additional result moves.
template <typename result_type>
class task_promise_result final {
public:
    void complete() noexcept
        requires std::is_void_v<result_type>
    {
        state_.template emplace<completed_type>();
    }

    template <typename input_type>
        requires(!std::is_void_v<result_type> && std::constructible_from<result_type, input_type&&>)
    void complete(input_type&& value) noexcept(std::is_nothrow_constructible_v<result_type, input_type&&>) {
        state_.template emplace<completed_type>(std::forward<input_type>(value));
    }

    void fail() noexcept {
        state_.template emplace<task_promise_failure>(std::current_exception());
    }

    // Direct delivery owners transfer failures without unwinding their own stack.
    [[nodiscard]] std::exception_ptr take_failure() noexcept {
        if (auto* failure = std::get_if<task_promise_failure>(&state_)) {
            return std::move(failure->exception_);
        }
        assert(std::holds_alternative<completed_type>(state_));
        return {};
    }

    result_type result() {
        if (const auto* failure = std::get_if<task_promise_failure>(&state_)) [[unlikely]] {
            std::rethrow_exception(failure->exception_);
        }
        return take_value();
    }

    result_type take_value() noexcept(std::is_void_v<result_type> || std::is_nothrow_move_constructible_v<result_type>) {
        if constexpr (std::is_void_v<result_type>) {
            assert(std::holds_alternative<completed_type>(state_));
        } else {
            auto* value = std::get_if<completed_type>(&state_);
            assert(value != nullptr);
            return std::move(value->value_);
        }
    }

private:
    using completed_type = std::conditional_t<std::is_void_v<result_type>, task_promise_completed, task_promise_value<result_type>>;
    std::variant<task_promise_pending, completed_type, task_promise_failure> state_;
};

// The coroutine protocol forbids declaring both return_value and return_void,
// so this base is the only part of the promise that differs between value and
// void tasks; every other promise member is stated once in task_promise.
template <typename t_type>
class task_promise_return {
public:
    template <typename u_type>
        requires std::constructible_from<t_type, u_type&&>
    void return_value(u_type&& value) noexcept(std::is_nothrow_constructible_v<t_type, u_type&&>) {
        state_.complete(std::forward<u_type>(value));
    }

protected:
    task_promise_result<t_type> state_;
};

template <>
class task_promise_return<void> {
public:
    void return_void() noexcept {
        state_.complete();
    }

protected:
    task_promise_result<void> state_;
};

template <typename t_type>
class task_promise final : public task_promise_return<t_type> {
public:
    static_assert(!std::is_reference_v<t_type>, "ruvia::task does not support reference result types");
    task_promise() noexcept = default;

    static void* operator new(std::size_t size) {
        return task_frame_allocate(size, alignof(task_promise));
    }
    static void operator delete(void* pointer, std::size_t) noexcept {
        task_frame_deallocate(pointer);
    }

    [[nodiscard]] task<t_type> get_return_object();
    [[nodiscard]] std::suspend_always initial_suspend() const noexcept {
        return {};
    }
    [[nodiscard]] task_final_awaiter final_suspend() noexcept {
        return {};
    }

    void unhandled_exception() noexcept {
        this->state_.fail();
    }
    // No [[nodiscard]]: the attribute is not portable on the void return.
    t_type result() & {
        return this->state_.result();
    }

private:
    template <typename>
    friend class ruvia::task;
    template <typename>
    friend class ruvia::task_awaiter;
    template <typename, typename>
    friend class task_completion_state;
    template <typename>
    friend class root_task_state;
    friend class event_loop_stop_listener;
    friend class ruvia::task_group;
    friend struct task_final_awaiter;

    [[nodiscard]] std::exception_ptr take_failure() noexcept {
        return this->state_.take_failure();
    }

    t_type take_value() noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) {
        return this->state_.take_value();
    }

    task_frame_control<std::is_void_v<t_type>> control_;
};

}  // namespace detail

// task is a pointer-sized, structured, lazy coroutine owner. A cold task may be
// discarded (and optionally attached to a capability_scope) and a completed
// task may be destroyed, but a started task must run to completion.
// Frame allocation happens when the coroutine is called; allocation failure
// throws std::bad_alloc before a task is returned.
// Over-aligned result types are supported. GCC 13/14 can misalign over-aligned
// coroutine locals independently of the promise allocator; keep such locals in
// separately allocated, owned storage rather than directly in the frame.
// Cancellation is cooperative: request it through the owning operation/scope
// and then await or join the task. Destroying a suspended frame would invalidate
// every external await registration that borrows it, so that contract violation
// terminates instead of manufacturing use-after-free cancellation semantics.
template <typename t_type>
class [[nodiscard]] task final {
public:
    using value_type = t_type;
    using promise_type = detail::task_promise<t_type>;
    using coroutine_type = std::coroutine_handle<promise_type>;

    task() = delete;

    task(const task&) = delete;
    task& operator=(const task&) = delete;

    task(task&& other) noexcept :
        raw_(take_raw(other)) {}
    task& operator=(task&&) = delete;

    ~task() {
        reset();
    }

    [[nodiscard]] bool valid() const noexcept {
        if (raw_ == 0 || raw_ == expired_raw) {
            return false;
        }
        if (is_scoped()) [[unlikely]] {
            return scoped_node()->has_live_frame();
        }
        return true;
    }

    [[nodiscard]] task_awaiter<t_type> operator co_await() &&;
    [[nodiscard]] task_awaiter<t_type> operator co_await() & = delete;
    [[nodiscard]] task_awaiter<t_type> operator co_await() const& = delete;
    [[nodiscard]] task_awaiter<t_type> operator co_await() const&& = delete;

private:
    friend class capability_scope;
    friend struct detail::task_start_access;
    template <typename>
    friend class detail::task_promise;
    template <typename>
    friend class task_awaiter;
    template <typename, typename>
    friend class detail::task_completion_state;
    template <typename>
    friend class detail::root_task_state;
    friend class detail::event_loop_stop_listener;
    friend class task_group;

    static constexpr std::uintptr_t scoped_tag_bit = 1;
    static constexpr std::uintptr_t expired_raw = scoped_tag_bit;

    explicit task(std::uintptr_t raw) noexcept :
        raw_(raw) {}

    [[nodiscard]] bool is_scoped() const noexcept {
        return (raw_ & scoped_tag_bit) != 0;
    }

    [[nodiscard]] detail::scoped_task_header* scoped_node() const noexcept {
        return reinterpret_cast<detail::scoped_task_header*>(raw_ ^ scoped_tag_bit);
    }

    [[nodiscard]] void* unscoped_coroutine_address() const noexcept {
        return reinterpret_cast<void*>(raw_);
    }

    void set_scoped_node(detail::scoped_task_header* node) noexcept {
        raw_ = reinterpret_cast<std::uintptr_t>(node) | scoped_tag_bit;
    }

    void set_expired() noexcept {
        raw_ = expired_raw;
    }

    [[nodiscard]] std::uintptr_t release_raw() noexcept {
        return std::exchange(raw_, 0);
    }

    [[nodiscard]] static std::uintptr_t take_raw(task& other) noexcept {
        if (other.raw_ != 0 && other.raw_ != expired_raw) {
            if (other.is_scoped()) [[unlikely]] {
                if (other.scoped_node()->forbids_owner_move()) [[unlikely]] {
                    detail::scoped_task_header::terminate_contract_violation();
                }
            } else if (other.control().started() && !other.coroutine().done()) [[unlikely]] {
                detail::scoped_task_header::terminate_contract_violation();
            }
        }
        return std::exchange(other.raw_, 0);
    }

    [[nodiscard]] coroutine_type coroutine() const noexcept {
        void* address = is_scoped() ? scoped_node()->coroutine_address() : unscoped_coroutine_address();
        return coroutine_type::from_address(address);
    }

    [[nodiscard]] detail::task_frame_control<std::is_void_v<t_type>>& control() const noexcept {
        return coroutine().promise().control_;
    }

    void prepare_direct_start() const {
        if (raw_ == 0) [[unlikely]] {
            throw std::logic_error("cannot start an empty ruvia::task");
        }
        if (raw_ == expired_raw) [[unlikely]] {
            throw std::logic_error("capability operation scope has expired");
        }
        if (is_scoped()) [[unlikely]] {
            scoped_node()->prepare_start();
            return;
        }
        if (control().started() || coroutine().done()) [[unlikely]] {
            throw std::logic_error("capability operation can only be awaited once");
        }
    }

    void mark_started() noexcept {
        if (is_scoped()) [[unlikely]] {
            scoped_node()->mark_started();
            return;
        }
        control().mark_started();
    }

    void set_completion(void* state_value, void (*completion)(void*) noexcept) noexcept {
        control().set_completion(state_value, completion);
    }

    void start() noexcept {
        const auto coroutine_value = coroutine();
        mark_started();
        coroutine_value.resume();
    }

    void prepare_direct_completion() noexcept {
        if (raw_ != 0 && raw_ != expired_raw && is_scoped()) [[unlikely]] {
            scoped_node()->prepare_completion();
        }
    }

    // Only completion paths that already accessed the finished promise call this.
    void finish_direct_completion() noexcept {
        const auto raw = std::exchange(raw_, 0);
        if ((raw & scoped_tag_bit) != 0) [[unlikely]] {
            reinterpret_cast<detail::scoped_task_header*>(raw ^ scoped_tag_bit)->finish_completion();
            return;
        }
        coroutine_type::from_address(reinterpret_cast<void*>(raw)).destroy();
    }

    void reset() noexcept {
        const auto raw = std::exchange(raw_, 0);
        if (raw == 0 || raw == expired_raw) {
            return;
        }
        if ((raw & scoped_tag_bit) != 0) [[unlikely]] {
            reinterpret_cast<detail::scoped_task_header*>(raw ^ scoped_tag_bit)->retire_owner();
            return;
        }
        const auto handle = coroutine_type::from_address(reinterpret_cast<void*>(raw));
        if (!handle.done() && handle.promise().control_.started()) [[unlikely]] {
            detail::scoped_task_header::terminate_contract_violation();
        }
        handle.destroy();
    }

    std::uintptr_t raw_{0};
};

}  // namespace ruvia

namespace ruvia::detail {

// Check only whether taking ownership is safe. Empty and expired tasks are
// still diagnosed by the eventual starter, not by a submission or adapter.
struct task_start_access final {
    template <typename t_type>
    [[nodiscard]] static bool is_empty(const task<t_type>& task_value) noexcept {
        return task_value.raw_ == 0;
    }

    template <typename t_type>
    static void check_worker(const task<t_type>& task_value, const worker_ref* destination = nullptr) {
        if (task_value.raw_ != task<t_type>::expired_raw && task_value.is_scoped()) [[unlikely]] {
            task_value.scoped_node()->check_start_worker(destination);
        }
    }
};

template <typename t_type>
[[nodiscard]] task<t_type> task_promise<t_type>::get_return_object() {
    void* address = std::coroutine_handle<task_promise>::from_promise(*this).address();
    assert((reinterpret_cast<std::uintptr_t>(address) & 1u) == 0);
    return task<t_type>{reinterpret_cast<std::uintptr_t>(address)};
}

}  // namespace ruvia::detail

namespace ruvia {

// The awaiter of `co_await std::move(task_value)`: it owns the started task
// for the duration of one await-expression and is neither movable nor
// addressable. Serves value-returning tasks and task<void> alike.
template <typename t_type>
class task_awaiter final {
public:
    task_awaiter(const task_awaiter&) = delete;
    task_awaiter& operator=(const task_awaiter&) = delete;
    task_awaiter(task_awaiter&&) = delete;
    task_awaiter& operator=(task_awaiter&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready() const noexcept {
        // prepare_direct_start() already rejected any started or done task;
        // a cold task is always suspended at initial_suspend().
        return false;
    }

    [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> continuation) {
        // A retained awaiter still owns a cold task. Its scope may have
        // retired the frame since operator co_await() transferred ownership.
        if (task_.is_scoped()) [[unlikely]] {
            task_.scoped_node()->prepare_start();
        }
        const auto callee = task_.coroutine();
        callee.promise().control_.set_continuation(continuation);
        task_.mark_started();
        return callee;
    }

    [[nodiscard]] t_type await_resume()
        requires(!std::is_void_v<t_type>)
    {
        return resume_impl();
    }

    void await_resume()
        requires std::is_void_v<t_type>
    {
        resume_impl();
    }

private:
    friend class task<t_type>;

    t_type resume_impl() {
        if (task_.is_scoped()) [[unlikely]] {
            return await_resume_scoped();
        }
        return task_.coroutine().promise().result();
    }

    RUVIA_DETAIL_NOINLINE t_type await_resume_scoped() {
        task_.prepare_direct_completion();
        struct complete_guard final {
            explicit complete_guard(task_awaiter& awaiter) noexcept :
                awaiter_(awaiter) {}
            complete_guard(const complete_guard&) = delete;
            complete_guard& operator=(const complete_guard&) = delete;
            ~complete_guard() {
                awaiter_.task_.finish_direct_completion();
            }
            task_awaiter& awaiter_;
        } complete_value{*this};
        return task_.coroutine().promise().result();
    }

    explicit task_awaiter(task<t_type>&& task_value) :
        task_(take_ready_to_start(std::move(task_value))) {}

    [[nodiscard]] static task<t_type>&& take_ready_to_start(task<t_type>&& task_value) {
        task_value.prepare_direct_start();
        return std::move(task_value);
    }

    task<t_type> task_;
};

template <typename t_type>
[[nodiscard]] task_awaiter<t_type> task<t_type>::operator co_await() && {
    return task_awaiter<t_type>{std::move(*this)};
}

static_assert(sizeof(task<int>) == sizeof(void*));
static_assert(sizeof(task<void>) == sizeof(void*));

}  // namespace ruvia

#undef RUVIA_DETAIL_NOINLINE
