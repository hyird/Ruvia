#pragma once

#include <concepts>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/async_semaphore.h"
#include "ruvia/failure_report.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/task.h"
#include "ruvia/worker_completion_node.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

// Receipts cover execution AND destruction of posted controls. Waiting never
// cancels early: borrowed command state cannot retire before every receipt.
class runtime_control_completion final {
    struct state final : worker_completion_node {
        explicit state(worker_ref caller) :
            worker_completion_node{nullptr, &resume},
            caller_(std::move(caller)) {}
        ~state() {
            if (failure_ && !observed_) {
                report_unhandled_failure("runtime control", failure_);
            }
        }
        static void resume(worker_completion_node* node) noexcept {
            static_cast<state*>(node)->released_.continuation().resume();
        }

        void release() noexcept {
            {
                const std::lock_guard lock(mutex_);
                if (!released_.complete()) {
                    return;
                }
            }
            caller_.enqueue_completion_or_terminate(*this);
        }

        worker_ref caller_;
        std::mutex mutex_;
        std::exception_ptr failure_;
        suspend_race_state<void> released_;
        std::size_t completed_{};
        bool observed_{};
    };

public:
    template <typename function_type>
    class command;
    class receipt final {
    public:
        void complete(std::exception_ptr failure = {}) const noexcept {
            std::exception_ptr first;
            {
                std::lock_guard lock(state_->mutex_);
                ++state_->completed_;
                if (!failure) {
                    return;
                }
                if (!state_->failure_) {
                    state_->failure_ = failure;
                    return;
                }
                first = state_->failure_;
            }
            if (!equivalent_failures(first, failure)) {
                report_unhandled_failure("runtime control", std::move(failure));
            }
        }
        template <typename function_type>
        [[nodiscard]] command<std::decay_t<function_type>> bind(function_type function) && {
            return command<std::decay_t<function_type>>(std::move(*this), std::move(function));
        }

    private:
        explicit receipt(std::shared_ptr<state> lifetime) noexcept :
            state_(std::move(lifetime)) {}
        std::shared_ptr<state> state_;
        friend class runtime_control_completion;
    };

    // Capture lists do not specify closure member declaration order. Keep the
    // receipt in a named first member so command payload destruction completes
    // before its final receipt can resume another worker.
    template <typename function_type>
    class command final {
    public:
        command(receipt completion, function_type function) :
            completion_(std::move(completion)),
            function_(std::move(function)) {}
        command(const command&) = delete;
        command& operator=(const command&) = delete;
        command(command&&) noexcept(std::is_nothrow_move_constructible_v<function_type>) = default;
        command& operator=(command&&) = delete;
        template <typename... args_type>
            requires std::invocable<function_type&, const receipt&, args_type...>
        decltype(auto) operator()(args_type&&... args) {
            return std::invoke(function_, std::as_const(completion_), std::forward<args_type>(args)...);
        }

    private:
        receipt completion_;
        function_type function_;
    };

    class wait_operation final {
    public:
        wait_operation(const wait_operation&) = delete;
        wait_operation& operator=(const wait_operation&) = delete;
        void operator&() const = delete;
        ~wait_operation() {
            if (started_ && !resumed_) {
                std::terminate();
            }
        }
        bool await_ready() {
            if (!state_->caller_.is_current()) {
                throw std::logic_error("runtime control completion must be awaited on its caller worker");
            }
            started_ = true;
            return false;
        }
        bool await_suspend(std::coroutine_handle<> continuation) noexcept {
            const std::lock_guard lock(state_->mutex_);
            return state_->released_.suspend(continuation);
        }
        void await_resume() noexcept {
            state_->released_.take_value();
            resumed_ = true;
        }

    private:
        explicit wait_operation(std::shared_ptr<state> value) noexcept :
            state_(std::move(value)) {}
        std::shared_ptr<state> state_;
        bool started_{};
        bool resumed_{};
        friend class runtime_control_completion;
    };
    explicit runtime_control_completion(worker_ref caller) :
        state_(std::make_shared<state>(std::move(caller))),
        lifetime_(state_.get(), [value = state_](state*) noexcept {
            value->release();
        }) {}
    runtime_control_completion(const runtime_control_completion&) = delete;
    runtime_control_completion& operator=(const runtime_control_completion&) = delete;
    // Commands and asynchronous work retained by them share one release
    // barrier. Only commands need a receipt that can report a result.
    [[nodiscard]] std::shared_ptr<state> retain() const {
        if (!lifetime_) {
            throw std::logic_error("runtime control completion is already waiting");
        }
        return lifetime_;
    }
    [[nodiscard]] receipt make_receipt() const {
        return receipt(retain());
    }
    template <typename function_type>
    [[nodiscard]] command<std::decay_t<function_type>> make_command(function_type function) const {
        return make_receipt().bind(std::move(function));
    }
    [[nodiscard]] wait_operation wait() & {
        if (!state_->caller_.is_current()) {
            throw std::logic_error("runtime control must wait on its caller worker");
        }
        if (!lifetime_) {
            throw std::logic_error("runtime control completion can only wait once");
        }
        lifetime_.reset();
        return wait_operation(state_);
    }
    wait_operation wait() && = delete;
    [[nodiscard]] std::size_t completed() const noexcept {
        std::lock_guard lock(state_->mutex_);
        return state_->completed_;
    }
    [[nodiscard]] std::exception_ptr failure() const noexcept {
        std::lock_guard lock(state_->mutex_);
        state_->observed_ = true;
        return state_->failure_;
    }

private:
    std::shared_ptr<state> state_;
    std::shared_ptr<state> lifetime_;
};

// One run, one serialization order. Stop revokes pending admission and
// preparation, but never a committed publication, rollback or cleanup.
struct listener_control final {
    async_semaphore gate_{1};
    stop_source stopping_;

    [[nodiscard]] task<async_semaphore::permit> acquire(worker_ref caller) const&;
};

}  // namespace ruvia::detail
