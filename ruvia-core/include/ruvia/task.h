#pragma once

#include <cassert>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

#if defined(_MSC_VER)
#define RUVIA_TASK_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define RUVIA_TASK_NOINLINE __attribute__((noinline))
#else
#define RUVIA_TASK_NOINLINE
#endif

namespace ruvia {

class operation_scope;
template <typename t_type>
class task;
template <typename t_type>
class task_awaiter;
class task_scope;

namespace detail {
template <typename t_type>
class root_task_state;

template <typename t_type>
class task_promise;
template <typename t_type, typename handler_type>
class task_completion_state;

template <typename t_type>
concept asio_task_result = std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>;

// Usually a prefix of the coroutine allocation; independently allocated if the
// compiler embeds the frame. Its fixed address lets scope retirement destroy
// a cold coroutine while leaving a valid control block for the task owner.
class alignas(alignof(std::max_align_t)) task_frame_header final {
public:
    enum class scope_phase : std::uint8_t {
        unscoped,
        cold,
        running,
        completing,
        retiring,
        complete,
        expired,
    };

    explicit task_frame_header(void* allocation) noexcept :
        allocation_(allocation) {}

    ~task_frame_header() {
        if (scope_ != nullptr || phase_ == scope_phase::running || phase_ == scope_phase::retiring) [[unlikely]] {
            terminate_contract_violation();
        }
    }

    task_frame_header(const task_frame_header&) = delete;
    task_frame_header& operator=(const task_frame_header&) = delete;
    task_frame_header(task_frame_header&&) = delete;
    task_frame_header& operator=(task_frame_header&&) = delete;

    [[nodiscard]] void* coroutine_address() const noexcept {
        return coroutine_address_;
    }

    [[nodiscard]] bool scoped() const noexcept {
        return phase_ != scope_phase::unscoped;
    }

    [[nodiscard]] bool started() const noexcept {
        return started_;
    }

    [[nodiscard]] bool forbids_owner_move() const noexcept {
        return phase_ == scope_phase::running || phase_ == scope_phase::retiring;
    }

    [[nodiscard]] bool can_start_unscoped_fast() const noexcept {
        return phase_ == scope_phase::unscoped && coroutine_address_ != nullptr && !started_;
    }

    void mark_started() noexcept {
        if (started_) [[unlikely]] {
            terminate_contract_violation();
        }
        if (phase_ != scope_phase::unscoped) [[unlikely]] {
            if (phase_ != scope_phase::cold) {
                terminate_contract_violation();
            }
            phase_ = scope_phase::running;
        }
        started_ = true;
    }

    [[noreturn]] static RUVIA_TASK_NOINLINE void terminate_contract_violation() noexcept;
    void bind_scope(operation_scope& scope);
    void prepare_start_slow() const;
    void prepare_completion() noexcept;
    void finish_completion() noexcept;
    void retire_owner() noexcept;
    void retire_from_scope() noexcept;

private:
    friend class ::ruvia::operation_scope;
    friend task_frame_header* acquire_task_frame_header(void* coroutine_address);
    friend void task_frame_deallocate_with_header(void* pointer) noexcept;

    void inc_ref() noexcept {
        ++refs_;
    }
    void dec_ref() noexcept;
    void destroy_coroutine_frame() noexcept;
    // Unlinks from the bound scope, if any, and lets it finish retirement.
    void leave_scope() noexcept;
    RUVIA_TASK_NOINLINE void retire_scoped_owner() noexcept;

    void* coroutine_address_{nullptr};
    operation_scope* scope_{nullptr};
    task_frame_header* previous_{nullptr};
    task_frame_header* next_{nullptr};
    void* allocation_;
    scope_phase phase_{scope_phase::unscoped};
    bool started_{false};
    std::uint8_t refs_{1};
};

[[nodiscard]] void* task_frame_allocate_with_header(std::size_t bytes_value, std::size_t alignment);
void task_frame_deallocate_with_header(void* pointer) noexcept;
[[nodiscard]] task_frame_header* acquire_task_frame_header(void* coroutine_address);

// The frame is linear: cold frames may be discarded, started frames must finish.
// Both promise signatures compose this exact control state; it never moves.
class task_frame_control final {
public:
    task_frame_control() noexcept = default;
    task_frame_control(const task_frame_control&) = delete;
    task_frame_control& operator=(const task_frame_control&) = delete;
    task_frame_control(task_frame_control&&) = delete;
    task_frame_control& operator=(task_frame_control&&) = delete;

    void set_continuation(std::coroutine_handle<> continuation) noexcept {
        continuation_ = continuation;
    }

    void set_completion(void* state_value, void (*completion)(void*) noexcept) noexcept {
        completion_state_ = state_value;
        completion_ = completion;
    }

    [[nodiscard]] std::coroutine_handle<> finish() const noexcept {
        // Completion can destroy the containing coroutine frame. Snapshot every
        // input and never access this control again after invoking the callback.
        const auto completion = completion_;
        if (completion != nullptr) {
            const auto state_value = completion_state_;
            completion(state_value);
            return std::noop_coroutine();
        }
        return continuation_;
    }

private:
    std::coroutine_handle<> continuation_{std::noop_coroutine()};
    void* completion_state_{nullptr};
    void (*completion_)(void*) noexcept {nullptr};
};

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
        return task_frame_allocate_with_header(size, alignof(task_promise));
    }
    static void operator delete(void* pointer, std::size_t) noexcept {
        task_frame_deallocate_with_header(pointer);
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
    friend class ruvia::task_scope;
    friend struct task_final_awaiter;

    [[nodiscard]] std::exception_ptr take_failure() noexcept {
        return this->state_.take_failure();
    }

    t_type take_value() noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) {
        return this->state_.take_value();
    }

    task_frame_control control_;
};

}  // namespace detail

template <typename t_type, typename completion_token_type>
    requires detail::asio_task_result<t_type>
auto async_start(task<t_type> task_value, completion_token_type&& token);

// task is a pointer-sized, structured, lazy coroutine owner. A cold task may be
// discarded (and optionally attached to an operation_scope) and a completed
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
        header_(take_header(other)) {}
    task& operator=(task&&) = delete;

    ~task() {
        reset();
    }

    [[nodiscard]] bool valid() const noexcept {
        return header_ != nullptr && header_->coroutine_address() != nullptr;
    }

    [[nodiscard]] task_awaiter<t_type> operator co_await() &&;
    [[nodiscard]] task_awaiter<t_type> operator co_await() & = delete;
    [[nodiscard]] task_awaiter<t_type> operator co_await() const& = delete;
    [[nodiscard]] task_awaiter<t_type> operator co_await() const&& = delete;

private:
    friend class operation_scope;
    template <typename>
    friend class detail::task_promise;
    template <typename>
    friend class task_awaiter;
    template <typename, typename>
    friend class detail::task_completion_state;
    template <typename>
    friend class detail::root_task_state;
    template <typename u_type, typename completion_token_type>
        requires detail::asio_task_result<u_type>
    friend auto async_start(task<u_type>, completion_token_type&&);
    friend class task_scope;

    explicit task(detail::task_frame_header* header) noexcept :
        header_(header) {}

    [[nodiscard]] static detail::task_frame_header* take_header(task& other) noexcept {
        if (other.header_ != nullptr && other.header_->forbids_owner_move()) [[unlikely]] {
            detail::task_frame_header::terminate_contract_violation();
        }
        return std::exchange(other.header_, nullptr);
    }

    [[nodiscard]] coroutine_type coroutine() const noexcept {
        return coroutine_type::from_address(header_->coroutine_address());
    }

    void prepare_direct_start() const {
        if (header_ == nullptr) [[unlikely]] {
            throw std::logic_error("cannot start an empty ruvia::task");
        }
        if (!header_->can_start_unscoped_fast()) [[unlikely]] {
            header_->prepare_start_slow();
        }
    }

    void set_completion(void* state_value, void (*completion)(void*) noexcept) noexcept {
        coroutine().promise().control_.set_completion(state_value, completion);
    }

    void start() noexcept {
        const auto coroutine_value = coroutine();
        header_->mark_started();
        coroutine_value.resume();
    }

    void prepare_direct_completion() noexcept {
        if (header_ != nullptr && header_->scoped()) [[unlikely]] {
            header_->prepare_completion();
        }
    }

    void finish_direct_completion() noexcept {
        if (header_ != nullptr) {
            auto* header = std::exchange(header_, nullptr);
            header->finish_completion();
        }
    }

    void reset() noexcept {
        if (header_ != nullptr) {
            auto* header = std::exchange(header_, nullptr);
            header->retire_owner();
        }
    }

    detail::task_frame_header* header_{nullptr};
};

}  // namespace ruvia

namespace ruvia::detail {

template <typename t_type>
[[nodiscard]] task<t_type> task_promise<t_type>::get_return_object() {
    return task<t_type>{acquire_task_frame_header(std::coroutine_handle<task_promise>::from_promise(*this).address())};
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
        return task_.coroutine().done();
    }

    [[nodiscard]] std::coroutine_handle<> await_suspend(std::coroutine_handle<> continuation) noexcept {
        const auto callee = task_.coroutine();
        callee.promise().control_.set_continuation(continuation);
        task_.header_->mark_started();
        return callee;
    }

    t_type await_resume() {
        if (task_.header_->scoped()) [[unlikely]] {
            return await_resume_scoped();
        }
        if (!task_.header_->started()) [[unlikely]] {
            task_.header_->mark_started();
        }
        return task_.coroutine().promise().result();
    }

private:
    friend class task<t_type>;

    RUVIA_TASK_NOINLINE t_type await_resume_scoped() {
        if (!task_.header_->started()) [[unlikely]] {
            task_.header_->mark_started();
        }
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

#undef RUVIA_TASK_NOINLINE
