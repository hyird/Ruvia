#pragma once

#include <atomic>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include <asio/associated_allocator.hpp>
#include <asio/associated_executor.hpp>
#include <asio/async_result.hpp>
#include <asio/awaitable.hpp>
#include <asio/bind_allocator.hpp>
#include <asio/bind_executor.hpp>
#include <asio/disposition.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/use_awaitable.hpp>

#include "ruvia/blocking_pool_options.h"
#include "ruvia/failure_report.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

class blocking_pool;

namespace detail {
class worker_dispatcher;
}  // namespace detail

// The completion argument of async_start(). Void tasks complete with
// std::exception_ptr, which satisfies Asio's disposition concept directly;
// value-returning tasks complete with the value first and the failure second,
// passed by rvalue reference so over-aligned results are never passed by value
// on MSVC.
template <typename t_type>
using task_completion_result = std::conditional_t<std::is_void_v<t_type>, std::exception_ptr, std::variant<t_type, std::exception_ptr>>;

// Asio completion signatures always provide an error code and may also provide
// a result that remains meaningful on partial failure (for example transferred
// bytes). The completion therefore owns both fields. Void completions carry
// only the error code: the value accessors and the two-argument constructor
// exist only for a non-void result_type.
template <typename result_type>
class asio_completion final {
    using result_storage_type = std::conditional_t<std::is_void_v<result_type>, std::monostate, result_type>;

public:
    explicit asio_completion(std::error_code code) noexcept
        requires std::is_void_v<result_type>
        :
        error_code_(code),
        result_{} {}

    asio_completion(std::error_code code, result_storage_type value) noexcept(std::is_nothrow_move_constructible_v<result_storage_type>)
        requires(!std::is_void_v<result_type>)
        :
        error_code_(code),
        result_(std::move(value)) {}

    asio_completion(const asio_completion&) = default;
    asio_completion(asio_completion&&) noexcept(std::is_void_v<result_type> || std::is_nothrow_move_constructible_v<result_type>) = default;
    asio_completion& operator=(const asio_completion&) = delete;
    asio_completion& operator=(asio_completion&&) = delete;

    [[nodiscard]] std::error_code code() const noexcept {
        return error_code_;
    }

    [[nodiscard]] bool ok() const noexcept {
        return !error_code_;
    }

    [[nodiscard]] bool failed() const noexcept {
        return static_cast<bool>(error_code_);
    }

    [[nodiscard]] const result_storage_type& value() const& noexcept RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<result_type>)
    {
        return result_;
    }
    const result_storage_type& value() const&& = delete;

    [[nodiscard]] result_storage_type take_value() && noexcept(std::is_nothrow_move_constructible_v<result_storage_type>)
        requires(!std::is_void_v<result_type>)
    {
        return std::move(result_);
    }

private:
    std::error_code error_code_;
    [[no_unique_address]] result_storage_type result_;
};

class asio_abandoned_completion final : public std::runtime_error {
public:
    asio_abandoned_completion() :
        std::runtime_error("Asio completion handler was abandoned without being invoked") {}
};

// The single-use awaiter of one completion-based Asio operation, as returned
// by async_asio(). It owns the initiation and the completion state until the
// operation finishes, and is neither copyable, movable, nor addressable; an
// owner that keeps it beyond one await-expression constructs it in place
// (for example std::optional::emplace) from the initiation. Destroying it
// while a completion handler is still in flight or before a suspended await
// enters await_resume() terminates.
template <typename result_type, typename initiate_type, bool worker_bound = false>
class asio_completion_awaiter final {
    struct empty_worker final {};

public:
    explicit asio_completion_awaiter(initiate_type initiate) noexcept(std::is_nothrow_move_constructible_v<initiate_type>)
        requires(!worker_bound)
        :
        initiate_(std::move(initiate)) {}

    asio_completion_awaiter(worker_ref worker, initiate_type initiate) noexcept(std::is_nothrow_move_constructible_v<initiate_type>)
        requires worker_bound
        :
        initiate_(std::move(initiate)),
        worker_(std::move(worker)) {}

    ~asio_completion_awaiter() {
        const auto current = phase_.load(std::memory_order_acquire);
        if (current == phase::initiating || current == phase::suspended || current == phase::ready_after_suspend) {
            std::terminate();
        }
    }

    asio_completion_awaiter(const asio_completion_awaiter&) = delete;
    asio_completion_awaiter& operator=(const asio_completion_awaiter&) = delete;
    asio_completion_awaiter(asio_completion_awaiter&&) = delete;
    asio_completion_awaiter& operator=(asio_completion_awaiter&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }

    // A successful initiation delivers or abandons its single-use move-only
    // handler; a throwing initiation must neither retain nor invoke the
    // handler. The two parties publish the result and the suspension
    // independently: only a handler arriving second resumes.
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        if (phase_.load(std::memory_order_relaxed) != phase::cold) {
            throw std::logic_error("Asio completion cannot be awaited twice");
        }
        if constexpr (worker_bound) {
            if (!worker_.is_current()) {
                throw std::logic_error("worker-bound async_asio must be awaited on its bound worker");
            }
            auto executor = asio_executor(worker_);
            phase_.store(phase::initiating, std::memory_order_relaxed);
            try {
                initiate_(completion_handler(this, continuation, std::move(executor)));
            } catch (...) {
                rollback_failed_initiation();
                throw;
            }
        } else {
            phase_.store(phase::initiating, std::memory_order_relaxed);
            try {
                initiate_(completion_handler(this, continuation));
            } catch (...) {
                rollback_failed_initiation();
                throw;
            }
        }
        auto expected = phase::initiating;
        return phase_.compare_exchange_strong(expected, phase::suspended, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    [[nodiscard]] asio_completion<result_type> await_resume() {
        const auto current = phase_.load(std::memory_order_acquire);
        if (current != phase::ready_before_suspend && current != phase::ready_after_suspend) {
            std::terminate();
        }
        phase_.store(phase::consumed, std::memory_order_relaxed);
        if (const auto* failure = std::get_if<0>(&outcome_)) {
            std::rethrow_exception(*failure);
        }
        return std::move(std::get<1>(outcome_));
    }

private:
    enum class phase : std::uint8_t {
        cold,
        initiating,
        ready_before_suspend,
        suspended,
        ready_after_suspend,
        consumed,
    };

    struct handler_executor_empty {};

    struct handler_executor_bound {
        using executor_type = asio::io_context::executor_type;

        explicit handler_executor_bound(executor_type executor) noexcept :
            executor_(std::move(executor)) {}

        [[nodiscard]] executor_type get_executor() const noexcept {
            return executor_;
        }

        executor_type executor_;
    };

    using handler_base_type = std::conditional_t<worker_bound, handler_executor_bound, handler_executor_empty>;

    // Not final: asio::bind_executor wraps handlers in asio::executor_binder,
    // which derives publicly from the wrapped handler type.
    struct completion_handler : handler_base_type {
        completion_handler(asio_completion_awaiter* owner, std::coroutine_handle<> continuation) noexcept
            requires(!worker_bound)
            :
            owner_(owner),
            continuation_(continuation) {}

        completion_handler(asio_completion_awaiter* owner, std::coroutine_handle<> continuation, asio::io_context::executor_type executor) noexcept
            requires worker_bound
            :
            handler_base_type(std::move(executor)),
            owner_(owner),
            continuation_(continuation) {}

        completion_handler(const completion_handler&) = delete;
        completion_handler& operator=(const completion_handler&) = delete;
        completion_handler(completion_handler&& other) noexcept :
            handler_base_type(std::move(static_cast<handler_base_type&>(other))),
            owner_(std::exchange(other.owner_, nullptr)),
            continuation_(other.continuation_) {}
        completion_handler& operator=(completion_handler&&) = delete;
        ~completion_handler() {
            if (auto* const owner = std::exchange(owner_, nullptr)) {
                owner->on_handler_abandoned(continuation_);
            }
        }

        void operator()(std::error_code ec, auto&&...)
            requires std::is_void_v<result_type>
        {
            auto* const owner = std::exchange(owner_, nullptr);
            if (owner == nullptr) {
                std::terminate();
            }
            owner->outcome_.template emplace<1>(ec);
            owner->publish(continuation_);
        }

        template <typename value_type = result_type>
            requires(!std::is_void_v<result_type> && std::constructible_from<result_type, value_type&&>)
        void operator()(std::error_code ec, value_type&& value) {
            auto* const owner = std::exchange(owner_, nullptr);
            if (owner == nullptr) {
                std::terminate();
            }
            try {
                owner->outcome_.template emplace<1>(ec, std::forward<value_type>(value));
            } catch (...) {
                owner->outcome_.template emplace<0>(std::current_exception());
            }
            owner->publish(continuation_);
        }

        asio_completion_awaiter* owner_;
        std::coroutine_handle<> continuation_;
    };

    void rollback_failed_initiation() noexcept {
        if (phase_.load(std::memory_order_acquire) != phase::ready_before_suspend || !abandoned_) {
            std::terminate();
        }
        phase_.store(phase::consumed, std::memory_order_relaxed);
    }

    void on_handler_abandoned(std::coroutine_handle<> continuation) noexcept {
        abandoned_ = true;
        try {
            outcome_.template emplace<0>(std::make_exception_ptr(asio_abandoned_completion{}));
        } catch (...) {
            outcome_.template emplace<0>(std::current_exception());
        }
        publish(continuation);
    }

    void publish(std::coroutine_handle<> continuation) noexcept {
        auto expected = phase::initiating;
        if (phase_.compare_exchange_strong(expected, phase::ready_before_suspend, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
        if (expected == phase::suspended && phase_.compare_exchange_strong(expected, phase::ready_after_suspend, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if constexpr (worker_bound) {
                const auto worker = worker_;
                worker.defer_resume(continuation);
            } else {
                continuation.resume();
            }
            return;
        }
        std::terminate();
    }

    initiate_type initiate_;
    [[no_unique_address]] std::conditional_t<worker_bound, worker_ref, empty_worker> worker_{};
    std::variant<std::exception_ptr, asio_completion<result_type>> outcome_;
    bool abandoned_{false};
    std::atomic<phase> phase_{phase::cold};
};

// Adapts a completion-based Asio operation for a Ruvia coroutine. The
// initiation receives one handler taking (std::error_code[, result_type]).
template <typename result_type = void, typename initiate_type>
[[nodiscard]] asio_completion_awaiter<result_type, std::decay_t<initiate_type>> async_asio(initiate_type&& initiate) {
    return asio_completion_awaiter<result_type, std::decay_t<initiate_type>>(std::forward<initiate_type>(initiate));
}

// Worker-affine Asio completion awaiter. Supplies a single-use move-only
// handler whose associated executor is worker's io_context executor and always
// resumes the awaiting coroutine through worker's completion lane.
template <typename result_type = void, typename initiate_type>
[[nodiscard]] asio_completion_awaiter<result_type, std::decay_t<initiate_type>, true> async_asio(const worker_ref& worker, initiate_type&& initiate) {
    return asio_completion_awaiter<result_type, std::decay_t<initiate_type>, true>(worker, std::forward<initiate_type>(initiate));
}

// The worker's io_context executor for native I/O bound to that worker. It
// borrows the runtime's io_context: finish its operations before the runtime
// or attachment retires. Empty or detached worker refs throw std::logic_error;
// stopping workers still expose it so already admitted operations can finish.
[[nodiscard]] asio::io_context::executor_type asio_executor(const worker_ref& worker);

class worker_runtime;
[[nodiscard]] asio::io_context& asio_context(worker_runtime& runtime RUVIA_LIFETIMEBOUND) noexcept;
asio::io_context& asio_context(worker_runtime&&) = delete;

// The loop's underlying io_context and executor for native Asio interop.
// Both borrow the loop's physical context storage, so the loop owner must
// outlive any I/O bound to them. Empty or retired loops throw std::logic_error.
[[nodiscard]] asio::io_context& asio_context(const event_loop_ref& loop RUVIA_LIFETIMEBOUND);
asio::io_context& asio_context(event_loop_ref&&) = delete;
asio::io_context& asio_context(const event_loop_ref&&) = delete;
[[nodiscard]] asio::io_context::executor_type asio_executor(const event_loop_ref& loop);

struct event_loop_attachment_options final {
    std::size_t queue_capacity_{1024};
    // Pool for run_blocking() and client host lookups on this loop. Options
    // make the attachment own one; a pointer borrows a caller-owned pool that
    // must outlive the attachment; nullptr leaves the loop without one.
    std::variant<blocking_pool_options, blocking_pool*> blocking_pool_{blocking_pool_options{.thread_count_ = 1}};
    // Owns the receiver for each reported failure (including abandoned root
    // tasks and failed stop callbacks). Empty uses report_unhandled_failure.
    // Invoked synchronously, outside runtime locks, on the reporting thread:
    // normally the context thread, but report_failure() or abandoning an
    // already-completed root may report from another thread. Calls may overlap
    // or reenter; the receiver must synchronize any shared mutable state.
    // Requests attachment stop before invocation. The receiver may destroy
    // the attachment or loop handles; its target stays alive through invocation
    // and is retained until the last loop-state owner releases it. Borrowed
    // captures must remain alive that long; do not capture an owning loop.
    move_only_function<void(std::exception_ptr) noexcept> failure_{};
};

// Binds a worker to an io_context the caller owns. The caller drives that
// context on exactly one thread, either with event_loop_attachment::run() or
// by holding an event_loop_runner_guard while driving the io_context directly.
// The attachment never calls io_context::stop() and never restarts or joins a
// context it does not own.
//
// Retirement runs the same stop/finalize sequence as an worker_pool loop.
// request_stop(), or destroying the attachment, closes admission at once, from any
// thread, including while another thread is inside run(). Stop callbacks,
// root tasks, and deferred cleanup then drain, timers are cancelled, and the
// worker retires on the context's thread. Until then the attachment holds
// work on the context, so the caller keeps running it: a plain run() returns
// once retirement and the caller's own work are done. valid() turns false
// when retirement completes, for callers whose own work keeps run() busy.
//
// Destroying the io_context before retirement completes is valid only while
// no started task, accepted intrusive completion/resume, stop callback, or
// deferred cleanup is outstanding; the context's shutdown then retires the
// worker synchronously. With such work outstanding the shutdown reports a
// std::logic_error to the unhandled-failure diagnostic and terminates,
// because that work is owned by handlers that will never run.
//
// After retirement, event_loop_ref handles become invalid; asio_context() and
// asio_executor() throw std::logic_error. The external io_context remains owned
// by its caller.
class event_loop_attachment final {
public:
    // Attach a Ruvia worker to a caller-owned io_context. The caller retains
    // ownership of the context's unrelated work and stop/restart policy;
    // request_stop() retires only Ruvia-managed work and never cancels
    // unrelated operations.
    explicit event_loop_attachment(asio::io_context& io_context RUVIA_LIFETIMEBOUND, event_loop_attachment_options options = {});
    ~event_loop_attachment();

    event_loop_attachment(const event_loop_attachment&) = delete;
    event_loop_attachment& operator=(const event_loop_attachment&) = delete;
    // Move construction transfers one attachment without touching its context.
    // Move assignment would implicitly stop the target attachment, so it stays
    // deleted and ownership transfer remains explicit.
    event_loop_attachment(event_loop_attachment&&) noexcept = default;
    event_loop_attachment& operator=(event_loop_attachment&& other) = delete;

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] event_loop_ref loop() const& noexcept RUVIA_LIFETIMEBOUND;
    event_loop_ref loop() const&& = delete;
    // Runs the attached context on the current thread with Ruvia's worker
    // identity installed. A callback may destroy the attachment during run();
    // the caller-owned context must remain alive until this call returns.
    void run() &;
    void run() && = delete;
    void request_stop() noexcept;

private:
    std::shared_ptr<detail::event_loop_state> state_;
    friend class event_loop_runner_guard;
};

// Installs Ruvia's worker identity on the current thread while the caller
// drives an attached external io_context directly instead of calling
// event_loop_attachment::run().
class event_loop_runner_guard final {
public:
    explicit event_loop_runner_guard(const event_loop_attachment& attachment);
    explicit event_loop_runner_guard(const event_loop_ref& loop);
    ~event_loop_runner_guard();

    event_loop_runner_guard(const event_loop_runner_guard&) = delete;
    event_loop_runner_guard& operator=(const event_loop_runner_guard&) = delete;
    event_loop_runner_guard(event_loop_runner_guard&&) = delete;
    event_loop_runner_guard& operator=(event_loop_runner_guard&&) = delete;

private:
    explicit event_loop_runner_guard(std::shared_ptr<detail::event_loop_state> state);

    std::shared_ptr<detail::event_loop_state> state_;
    const detail::worker_dispatcher* previous_{nullptr};
};

}  // namespace ruvia

namespace ruvia::detail {

// Owns the started task and completion handler, allocated with the handler's
// associated allocator. A worker-bound frame retires on its starting worker;
// only the extracted result crosses to the handler's associated executor.
template <typename t_type, typename handler_type>
class task_completion_state final : private worker_completion_node {
public:
    using value_type = t_type;
    using handler_allocator_type = asio::associated_allocator_t<handler_type>;
    using state_allocator_type = typename std::allocator_traits<handler_allocator_type>::template rebind_alloc<task_completion_state>;
    using state_allocator_traits_type = std::allocator_traits<state_allocator_type>;

    static task_completion_state* create(task<t_type>&& task_value, handler_type&& handler_value) {
        // A deferred token may initiate after a scoped cold task's scope closes.
        task_value.prepare_direct_start();
        handler_allocator_type handler_allocator(asio::get_associated_allocator(handler_value));
        state_allocator_type state_allocator(handler_allocator);
        auto* state_value = state_allocator_traits_type::allocate(state_allocator, 1);
        try {
            state_allocator_traits_type::construct(state_allocator, state_value, std::move(task_value), std::forward<handler_type>(handler_value), std::move(handler_allocator));
        } catch (...) {
            state_allocator_traits_type::deallocate(state_allocator, state_value, 1);
            throw;
        }
        return state_value;
    }

    task_completion_state(task<t_type>&& task_value, handler_type&& handler_value, handler_allocator_type allocator_value) :
        task_(std::move(task_value)),
        handler_(std::forward<handler_type>(handler_value)),
        allocator_(std::move(allocator_value)),
        handler_work_(asio::get_associated_executor(handler_)) {}

    void start() {
        // Allocator and handler setup may retire a scoped cold frame.
        try {
            task_.prepare_direct_start();
        } catch (...) {
            state_deleter_type{state_allocator_type(allocator_)}(this);
            throw;
        }
        // A scoped task knows its worker even when the host drives an
        // attached io_context directly, without a thread-local runner guard.
        start_worker_ = task_.is_scoped() ? task_.scoped_node()->bound_worker() : worker_ref::current();
        if (start_worker_.valid()) {
            worker_ref_access::retain_task_worker(start_worker_);
            run_ = [](worker_completion_node* node) noexcept {
                extract_and_post(static_cast<task_completion_state*>(node));
            };
        }
        task_.set_completion(this, &task_completion_state::complete);
        task_.start();
    }

    static void complete(void* raw) noexcept {
        auto* state_value = static_cast<task_completion_state*>(raw);
        if (state_value->run_ != nullptr && !state_value->start_worker_.is_current()) {
            const auto worker = state_value->start_worker_;
            worker.enqueue_completion_or_terminate(*state_value);
            return;
        }
        extract_and_post(state_value);
    }

private:
    static void extract_and_post(task_completion_state* state_value) noexcept {
        state_value->task_.prepare_direct_completion();
        try {
            auto& promise = state_value->task_.coroutine().promise();
            auto failure = promise.take_failure();
            if constexpr (std::is_void_v<value_type>) {
                state_value->result_.emplace(std::move(failure));
            } else {
                if (failure) {
                    state_value->result_.emplace(std::in_place_index<1>, std::move(failure));
                } else {
                    try {
                        state_value->result_.emplace(std::in_place_index<0>, promise.take_value());
                    } catch (...) {
                        state_value->result_.emplace(std::in_place_index<1>, std::current_exception());
                    }
                }
            }
            state_value->task_.finish_direct_completion();
            auto worker = std::move(state_value->start_worker_);
            const bool bound = state_value->run_ != nullptr;
            auto executor = state_value->handler_work_.get_executor();
            auto completion_allocator = state_value->allocator_;
            state_owner_type owner_value(state_value, state_deleter_type{state_allocator_type(state_value->allocator_)});
            asio::post(executor, asio::bind_allocator(std::move(completion_allocator), [owner_value = std::move(owner_value)]() mutable {
                deliver(std::move(owner_value));
            }));
            if (bound) {
                worker_ref_access::release_task_worker(worker);
            }
        } catch (...) {
            report_unhandled_failure("asio task completion dispatch", std::current_exception());
            std::terminate();
        }
    }

    struct state_deleter_type final {
        void operator()(task_completion_state* state_value) noexcept {
            state_allocator_traits_type::destroy(allocator_, state_value);
            state_allocator_traits_type::deallocate(allocator_, state_value, 1);
        }

        state_allocator_type allocator_;
    };

    using state_owner_type = std::unique_ptr<task_completion_state, state_deleter_type>;

    static void deliver(state_owner_type owner_value) {
        // The delivery owner outlives the result and every callback argument.
        // An owning completion handler can publish external readiness in its
        // destructor only after moved-from result storage has been reclaimed.
        auto handler = std::move(owner_value->handler_);
        if constexpr (std::is_void_v<value_type>) {
            auto result_value = std::move(*owner_value->result_);
            owner_value.reset();
            std::move(handler)(std::move(result_value));
        } else {
            std::optional<task_completion_result<value_type>> result_value;
            try {
                result_value.emplace(std::move(*owner_value->result_));
            } catch (...) {
                result_value.emplace(std::in_place_index<1>, std::current_exception());
            }
            owner_value.reset();
            std::move(handler)(std::move(*result_value));
        }
    }

    task<t_type> task_;
    worker_ref start_worker_;
    handler_type handler_;
    handler_allocator_type allocator_;
    asio::executor_work_guard<asio::associated_executor_t<handler_type>> handler_work_;
    std::optional<task_completion_result<t_type>> result_;
};

template <typename t_type>
    requires(!std::is_void_v<t_type>)
[[nodiscard]] asio::awaitable<t_type> await_non_void_task(task<t_type> task_value) {
    std::optional<t_type> value;
    co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::exception_ptr)>([](auto&& handler, task<t_type>&& started_task, std::optional<t_type>* destination) {
        auto executor = asio::get_associated_executor(handler);
        auto allocator = asio::get_associated_allocator(handler);
        // Asio's handler must not move T into its frame. Store it in this
        // awaitable's frame first and resume Asio with only the disposition.
        auto deliver = [destination, completion = std::forward<decltype(handler)>(handler)](task_completion_result<t_type>&& result) mutable {
            std::exception_ptr failure;
            if (result.index() == 1) {
                failure = std::move(std::get<1>(result));
            } else {
                try {
                    destination->emplace(std::move(std::get<0>(result)));
                } catch (...) {
                    failure = std::current_exception();
                }
            }
            std::move(completion)(std::move(failure));
        };
        async_start(std::move(started_task), asio::bind_allocator(std::move(allocator), asio::bind_executor(std::move(executor), std::move(deliver))));
    }, asio::use_awaitable, std::move(task_value), &value);
    co_return std::move(*value);
}

}  // namespace ruvia::detail

namespace ruvia {

// Starts a lazy task as an Asio asynchronous operation. The task starts
// inline on the initiating thread. If it starts on a worker, that worker
// stays live through result extraction and frame reclamation, regardless of
// where the task last resumed. The handler receives the extracted result on
// its own associated executor.
// A live scoped task must be handed off and initiated on its bound worker.
// An affinity rejection before handoff leaves the task with the caller.
template <typename t_type, typename completion_token_type>
auto async_start(task<t_type>&& task_value, completion_token_type&& token) {
    detail::task_start_access::check_worker(task_value);
    using completion_signature_type = std::conditional_t<std::is_void_v<t_type>, void(std::exception_ptr), void(task_completion_result<t_type>&&)>;
    return asio::async_initiate<completion_token_type, completion_signature_type>([](auto&& handler, task<t_type>&& started_task) {
        using handler_type = std::decay_t<decltype(handler)>;
        auto* state_value = detail::task_completion_state<t_type, handler_type>::create(std::move(started_task), std::forward<decltype(handler)>(handler));
        state_value->start();
    }, token, std::move(task_value));
}

// Adapts a lazy task for an Asio coroutine owner such as co_spawn. A failed
// task rethrows its exception from the awaitable. Void tasks use Asio's
// std::exception_ptr disposition, so use_awaitable produces the awaitable<void>
// directly without a wrapper coroutine frame.
// Adapt and await a live scoped task on its bound worker.
template <typename t_type>
[[nodiscard]] asio::awaitable<t_type> as_awaitable(task<t_type>&& task_value) {
    if constexpr (std::is_void_v<t_type>) {
        return async_start(std::move(task_value), asio::use_awaitable);
    } else {
        detail::task_start_access::check_worker(task_value);
        return detail::await_non_void_task(std::move(task_value));
    }
}

}  // namespace ruvia
