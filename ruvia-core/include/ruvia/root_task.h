#pragma once

#include <chrono>
#include <concepts>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/delivery_result.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_completion_node.h"

namespace ruvia {

class worker_ref;

namespace detail {

class worker_dispatcher;
class worker_loop_gate;
class worker_stop_listener;
struct root_task_access;

// Enqueues a completion node onto a dispatcher or terminates on detachment.
void enqueue_root_completion(const std::shared_ptr<worker_dispatcher>& dispatcher, worker_completion_node& node) noexcept;

// One pending root keeps the worker's retirement gate open from admission to retirement.
class root_task_retirement final {
public:
    root_task_retirement() noexcept = default;
    explicit root_task_retirement(std::shared_ptr<worker_loop_gate> gate) noexcept;
    root_task_retirement(root_task_retirement&&) noexcept = default;
    ~root_task_retirement();

    [[nodiscard]] explicit operator bool() const noexcept {
        return gate_ != nullptr;
    }

private:
    std::shared_ptr<worker_loop_gate> gate_;
};

// Routes an unobserved root-task failure through the worker's failure sink.
void report_root_task_failure(const std::weak_ptr<worker_loop_gate>& gate, std::exception_ptr failure) noexcept;

class root_task_completion final {
public:
    root_task_completion(std::shared_ptr<worker_dispatcher> dispatcher, std::weak_ptr<worker_loop_gate> gate) noexcept;
    ~root_task_completion();

    root_task_completion(const root_task_completion&) = delete;
    root_task_completion& operator=(const root_task_completion&) = delete;

    [[nodiscard]] const std::shared_ptr<worker_dispatcher>& dispatcher() const noexcept {
        return dispatcher_;
    }
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] bool ready() const noexcept;
    [[nodiscard]] bool valid_and_ready() const noexcept;
    void wait() const;
    [[nodiscard]] bool wait_until(std::chrono::steady_clock::time_point deadline) const;
    void abandon() noexcept;
    void stage_failure(std::exception_ptr failure, bool report_failure = true) noexcept;
    [[nodiscard]] bool publish_completion() noexcept;
    void complete_failure(std::exception_ptr failure, bool report_failure = true) noexcept;
    [[nodiscard]] std::exception_ptr take_failure();

private:
    void require_foreign_thread() const;
    void report(std::exception_ptr failure) const noexcept;

    std::shared_ptr<worker_dispatcher> dispatcher_;
    std::weak_ptr<worker_loop_gate> gate_;
    mutable std::mutex mutex_;
    mutable std::condition_variable completed_;
    std::exception_ptr failure_;
    bool complete_{false};
    bool owner_alive_{true};
    bool report_failure_{true};
};

template <typename t_type>
class root_result_state {
public:
    root_result_state(std::shared_ptr<worker_dispatcher> dispatcher, std::weak_ptr<worker_loop_gate> gate = {}) :
        completion_(std::move(dispatcher), std::move(gate)) {}

    root_result_state(const root_result_state&) = delete;
    root_result_state& operator=(const root_result_state&) = delete;
    root_result_state(root_result_state&&) = delete;
    root_result_state& operator=(root_result_state&&) = delete;
    ~root_result_state() = default;

    [[nodiscard]] root_task_completion& completion() noexcept {
        return completion_;
    }
    [[nodiscard]] const root_task_completion& completion() const noexcept {
        return completion_;
    }

    template <typename value_type>
        requires std::same_as<std::remove_cvref_t<value_type>, std::remove_cv_t<t_type>>
    void stage_value(value_type&& value) {
        value_.emplace(std::forward<value_type>(value));
    }

    void complete_failure(std::exception_ptr failure, bool report_failure = true) noexcept {
        completion_.complete_failure(std::move(failure), report_failure);
    }

    t_type take_value() {
        auto failure = completion_.take_failure();
        if (failure) {
            std::rethrow_exception(failure);
        }
        struct retire_value final {
            explicit retire_value(std::optional<t_type>& value) noexcept :
                value_(value) {}
            retire_value(const retire_value&) = delete;
            retire_value& operator=(const retire_value&) = delete;
            ~retire_value() {
                value_.reset();
            }
            std::optional<t_type>& value_;
        } retire{value_};
        return std::move(*value_);
    }

protected:
    void discard_staged_value() noexcept {
        value_.reset();
    }

private:
    root_task_completion completion_;
    std::optional<t_type> value_;
};

template <>
class root_result_state<void> {
public:
    root_result_state(std::shared_ptr<worker_dispatcher> dispatcher, std::weak_ptr<worker_loop_gate> gate = {}) :
        completion_(std::move(dispatcher), std::move(gate)) {}

    root_result_state(const root_result_state&) = delete;
    root_result_state& operator=(const root_result_state&) = delete;
    root_result_state(root_result_state&&) = delete;
    root_result_state& operator=(root_result_state&&) = delete;
    ~root_result_state() = default;

    [[nodiscard]] root_task_completion& completion() noexcept {
        return completion_;
    }
    [[nodiscard]] const root_task_completion& completion() const noexcept {
        return completion_;
    }

    void complete_success() noexcept {
        (void)completion_.publish_completion();
    }

    void complete_failure(std::exception_ptr failure, bool report_failure = true) noexcept {
        completion_.complete_failure(std::move(failure), report_failure);
    }

    void take_value() {
        auto failure = completion_.take_failure();
        if (failure) {
            std::rethrow_exception(failure);
        }
    }

protected:
    void discard_staged_value() noexcept {}

private:
    root_task_completion completion_;
};

[[nodiscard]] std::shared_ptr<root_result_state<void>> make_root_void_result(const worker_ref& worker_value);

template <typename t_type>
class root_task_state final : public root_result_state<t_type>, private worker_completion_node {
public:
    root_task_state(std::shared_ptr<worker_dispatcher> dispatcher, std::weak_ptr<worker_loop_gate> gate, task<t_type>&& task_value, root_task_retirement&& lease_value) :
        root_result_state<t_type>(std::move(dispatcher), std::move(gate)),
        retirement_lease_(std::move(lease_value)),
        task_(std::move(task_value)) {}

    void start(std::shared_ptr<root_task_state> self) noexcept {
        try {
            task_->prepare_direct_start();
            task_->set_completion(this, &root_task_state::on_complete);
            self_pin_ = std::move(self);
            task_->start();
        } catch (...) {
            const auto lease = std::move(retirement_lease_);
            self_pin_.reset();
            task_.reset();
            this->completion().complete_failure(std::current_exception());
        }
    }

    void abandon_unstarted() noexcept;

    static void launch_worker_task(const worker_ref& worker_value, task<void>&& task_value, move_only_function<void(std::exception_ptr) noexcept> on_complete)
        requires std::is_void_v<t_type>
    {
        launch_worker_task_impl(worker_value, std::move(task_value), std::move(on_complete));
    }

private:
    static void launch_worker_task_impl(const worker_ref& worker_value, task<void>&& task_value, move_only_function<void(std::exception_ptr) noexcept> on_complete);

    static void on_complete(void* raw) noexcept {
        auto* state = static_cast<root_task_state*>(raw);
        const auto dispatcher = state->completion().dispatcher();
        state->run_ = &root_task_state::run_completion;
        enqueue_root_completion(dispatcher, *state);
    }

    static void run_completion(worker_completion_node* node) noexcept {
        auto* const state = static_cast<root_task_state*>(node);
        auto self = std::move(state->self_pin_);
        auto lease = std::move(self->retirement_lease_);
        self->deliver_and_retire();
        self.reset();
    }

    void deliver_and_retire() noexcept {
        task_->prepare_direct_completion();
        auto& promise = task_->coroutine().promise();
        if (auto failure = promise.take_failure()) {
            this->completion().stage_failure(std::move(failure));
        } else if constexpr (!std::is_void_v<t_type>) {
            try {
                this->stage_value(promise.take_value());
            } catch (...) {
                this->completion().stage_failure(std::current_exception());
            }
        }
        task_->finish_direct_completion();
        task_.reset();
        if (!this->completion().publish_completion()) {
            this->discard_staged_value();
        }
    }

    root_task_retirement retirement_lease_;
    std::optional<task<t_type>> task_;
    std::shared_ptr<root_task_state> self_pin_;
};

template <>
void root_task_state<void>::launch_worker_task_impl(const worker_ref& worker_value, task<void>&& task_value, move_only_function<void(std::exception_ptr) noexcept> on_complete);

}  // namespace detail

template <typename t_type>
class [[nodiscard]] root_task final {
public:
    root_task(const root_task&) = delete;
    root_task& operator=(const root_task&) = delete;
    root_task(root_task&&) noexcept = default;

    root_task& operator=(root_task&& other) noexcept {
        if (this != &other) {
            root_task incoming(std::move(other));
            state_.swap(incoming.state_);
        }
        return *this;
    }

    ~root_task() {
        reset();
    }

    [[nodiscard]] bool valid() const noexcept {
        return state_ && state_->completion().valid();
    }

    [[nodiscard]] bool ready() const noexcept {
        return state_ && state_->completion().valid_and_ready();
    }

    void wait() const {
        require_state().completion().wait();
    }

    [[nodiscard]] bool wait_for(operation_timeout timeout) const {
        return require_state().completion().wait_until(timeout.deadline_from(std::chrono::steady_clock::now()));
    }

    [[nodiscard]] t_type take_value() &&
        requires(!std::is_void_v<t_type>)
    {
        return take_result();
    }
    void take_value() &&
        requires std::is_void_v<t_type>
    {
        take_result();
    }
    void take_value() & = delete;
    void take_value() const& = delete;
    void take_value() const&& = delete;

private:
    explicit root_task(std::shared_ptr<detail::root_result_state<t_type>> state_value) noexcept :
        state_(std::move(state_value)) {}

    t_type take_result() {
        if (!state_) {
            throw std::logic_error("root task has no result");
        }
        auto state_value = state_;
        struct retire_state final {
            retire_state(std::shared_ptr<detail::root_result_state<t_type>>& state, const std::shared_ptr<detail::root_result_state<t_type>>& expected) noexcept :
                state_(state),
                expected_(expected) {}
            retire_state(const retire_state&) = delete;
            retire_state& operator=(const retire_state&) = delete;
            ~retire_state() {
                if (state_ == expected_ && !expected_->completion().valid()) {
                    state_.reset();
                }
            }
            std::shared_ptr<detail::root_result_state<t_type>>& state_;
            const std::shared_ptr<detail::root_result_state<t_type>>& expected_;
        } retire{state_, state_value};
        return state_value->take_value();
    }

    [[nodiscard]] const detail::root_result_state<t_type>& require_state() const {
        if (!state_) {
            throw std::logic_error("root task has no state");
        }
        return *state_;
    }

    void reset() noexcept {
        if (auto state_value = std::exchange(state_, nullptr)) {
            state_value->completion().abandon();
        }
    }

    std::shared_ptr<detail::root_result_state<t_type>> state_;
    friend struct detail::root_task_access;
};

// Failure of an admitted root task whose launch was discarded because the
// worker stopped before running it; status() carries its post_status.
class worker_submit_rejected final : public std::runtime_error {
public:
    [[nodiscard]] post_status status() const noexcept {
        return status_;
    }

private:
    friend class worker_ref;
    template <typename>
    friend class detail::root_task_state;

    explicit worker_submit_rejected(post_status status);

    post_status status_;
};

// Outcome of worker_ref::submit(): accepted owns the started root_task;
// rejection owns the unconsumed cold task with its post_status.
template <typename t_type>
using worker_submit_result = delivery_result<task<t_type>, post_status, post_status::accepted, root_task<t_type>>;

class worker_stop_registration final {
public:
    worker_stop_registration() noexcept = default;
    ~worker_stop_registration();

    worker_stop_registration(const worker_stop_registration&) = delete;
    worker_stop_registration& operator=(const worker_stop_registration&) = delete;
    worker_stop_registration(worker_stop_registration&&) noexcept = default;
    worker_stop_registration& operator=(worker_stop_registration&& other) noexcept;

    [[nodiscard]] bool registered() const noexcept;
    void reset() noexcept;

private:
    explicit worker_stop_registration(std::shared_ptr<detail::worker_stop_listener> listener_value) noexcept;

    std::shared_ptr<detail::worker_stop_listener> listener_;
    friend class worker_ref;
};

namespace detail {

struct root_task_access final {
    template <typename t_type>
    [[nodiscard]] static root_task<t_type> make(std::shared_ptr<root_result_state<t_type>> state) noexcept {
        return root_task<t_type>(std::move(state));
    }

    template <typename t_type>
    [[nodiscard]] static root_task<t_type> make(std::shared_ptr<root_task_state<t_type>> state) noexcept {
        return root_task<t_type>(std::shared_ptr<root_result_state<t_type>>(std::move(state)));
    }
};

template <typename t_type>
inline void root_task_state<t_type>::abandon_unstarted() noexcept {
    const auto lease = std::move(retirement_lease_);
    task_.reset();
    std::exception_ptr failure;
    try {
        failure = std::make_exception_ptr(worker_submit_rejected(post_status::stopping));
    } catch (...) {
        failure = std::current_exception();
    }
    this->completion().complete_failure(std::move(failure));
}

template <typename t_type>
struct root_task_launch_guard final {
    std::shared_ptr<detail::root_task_state<t_type>> completion_;

    explicit root_task_launch_guard(std::shared_ptr<detail::root_task_state<t_type>> state_value) noexcept :
        completion_(std::move(state_value)) {}
    root_task_launch_guard(const root_task_launch_guard&) = delete;
    root_task_launch_guard& operator=(const root_task_launch_guard&) = delete;
    root_task_launch_guard(root_task_launch_guard&&) noexcept = default;
    root_task_launch_guard& operator=(root_task_launch_guard&&) = delete;
    ~root_task_launch_guard() {
        if (completion_ != nullptr) {
            completion_->abandon_unstarted();
        }
    }
    [[nodiscard]] std::shared_ptr<detail::root_task_state<t_type>> take() noexcept {
        return std::exchange(completion_, nullptr);
    }
};

}  // namespace detail

}  // namespace ruvia
