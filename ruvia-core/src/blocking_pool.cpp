#include "ruvia/blocking_pool.h"

#include <algorithm>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "intrusive_fifo.h"
#include "join_dependency.h"
#include "runtime_thread.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_capacity.h"
#include "worker_io_timer.h"

namespace ruvia {

namespace {

[[nodiscard]] std::size_t resolve_thread_count(std::size_t requested) noexcept {
    if (requested != 0) {
        return requested;
    }
    const auto hardware_threads = std::size_t{std::thread::hardware_concurrency()};
    const auto half_hardware_threads = hardware_threads / 2 + hardware_threads % 2;
    return std::clamp(half_hardware_threads, std::size_t{2}, std::size_t{8});
}

thread_local const void* g_current_blocking_pool = nullptr;

[[nodiscard]] const char* blocking_status_message(blocking_status status) noexcept {
    switch (status) {
        case blocking_status::completed:
            return "completed";
        case blocking_status::failed:
            return "blocking operation failed";
        case blocking_status::queue_full:
            return "blocking pool queue is full";
        case blocking_status::pool_stopped:
            return "blocking pool is stopped";
        case blocking_status::worker_stopping:
            return "worker is stopping";
        case blocking_status::cancelled:
            return "blocking operation was cancelled";
        case blocking_status::timed_out:
            return "blocking operation timed out";
        case blocking_status::unavailable:
            return "worker has no blocking pool";
        case blocking_status::moved_from:
            return "blocking result has been moved from";
    }
    return "unknown";
}

}  // namespace

blocking_pool_options detail::resolve_blocking_pool_options(blocking_pool_options options) {
    constexpr std::size_t default_per_thread_capacity = 64;
    constexpr auto maximum = (std::numeric_limits<std::size_t>::max)();
    options.thread_count_ = resolve_thread_count(options.thread_count_);
    if (options.queue_capacity_ == 0) {
        if (options.thread_count_ > maximum / default_per_thread_capacity) {
            throw std::invalid_argument("blocking pool storage capacity is out of range");
        }
        options.queue_capacity_ = options.thread_count_ * default_per_thread_capacity;
    }
    if (options.thread_count_ > maximum - options.queue_capacity_) {
        throw std::invalid_argument("blocking pool storage capacity is out of range");
    }
    return options;
}

std::string_view describe_blocking_status(blocking_status status) noexcept {
    return blocking_status_message(status);
}

// Only blocking_result::value() constructs this, after ruling out completed.
blocking_operation_rejected::blocking_operation_rejected(blocking_status status) :
    std::runtime_error(blocking_status_message(status)),
    status_(status) {}

struct blocking_pool::impl_type final {
    struct node_type final {
        move_only_function<void()> task_;
        node_type* next_{nullptr};
    };

    using reserved_post_scope = detail::join_dependency<impl_type>;

    enum class join_phase : std::uint8_t {
        pending,
        joining,
        joined,
    };

    explicit impl_type(blocking_pool_options options) :
        thread_count_(options.thread_count_),
        queue_capacity_(options.queue_capacity_),
        // Each running task keeps its node until its callable is destroyed.
        nodes_(queue_capacity_ + thread_count_) {
        for (auto& node : nodes_) {
            node.next_ = free_head_;
            free_head_ = &node;
        }
    }

    void start(const std::shared_ptr<impl_type>& self) {
        threads_.reserve(thread_count_);
        try {
            for (std::size_t i = 0; i < thread_count_; ++i) {
                threads_.emplace_back([owner = self]() noexcept {
                    owner->run();
                });
            }
        } catch (...) {
            // A pool that could not start all of its threads is not a pool the
            // caller asked for. Unwind the ones that did start before the
            // exception leaves construction.
            request_stop();
            join_threads(threads_);
            throw;
        }
    }

    void run() noexcept {
        // Native thread-local destructors run after this entry point returns.
        // Keep the marker set until then so a TLS destructor still sees a
        // self-join as a pool-thread call.
        g_current_blocking_pool = this;
        std::unique_lock lock(mutex_);
        for (;;) {
            condition_.wait(lock, [this] {
                return stopping_ || queued_ != 0;
            });
            if (stopping_) {
                // Stopping discards every task that has not already been
                // picked up. A worker must never start queued work after
                // the stop request becomes visible.
                return;
            }
            auto& node = queue_.pop_front();
            --queued_;
            ++running_;
            lock.unlock();

            try {
                node.task_();
            } catch (...) {
                // The blocking wrapper catches the callable's exceptions and
                // hands them back to the waiter, so reaching this is a raw
                // post() whose task threw with nobody to receive it.
                report_unhandled_failure("blocking pool task", std::current_exception());
            }
            detail::function_access::retire_task(node.task_);

            lock.lock();
            node.next_ = free_head_;
            free_head_ = &node;
            --running_;
            ++completed_;
        }
    }

    void request_stop() noexcept {
        // Only the first stop caller owns the drain. In particular, a queued
        // task's destructor may call request_stop() again; letting that call recurse
        // into the drain would grow the stack once per queued task.
        node_type* discarded = nullptr;
        {
            std::lock_guard lock(mutex_);
            if (stopping_) {
                return;
            }
            stopping_ = true;
            discarded_ += std::exchange(queued_, 0);
            discarded = queue_.take_all();
            if (discarded != nullptr) {
                stop_drain_thread_ = std::this_thread::get_id();
            }
        }
        condition_.notify_all();
        if (discarded == nullptr) {
            return;
        }

        // The first caller owns the detached chain. Destroy its callables
        // outside the mutex: they may reenter stats(), request_stop(), or post().
        while (discarded != nullptr) {
            auto* const node = discarded;
            discarded = node->next_;
            detail::function_access::retire_task(node->task_);
        }
        {
            std::lock_guard lock(mutex_);
            stop_drain_thread_ = {};
        }
        condition_.notify_all();
    }

    static void join_threads(std::vector<detail::runtime_thread>& threads) {
        for (auto& thread : threads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    [[nodiscard]] const char* join_rejection() const noexcept {
        if (g_current_blocking_pool == this) {
            return "cannot join a blocking pool from one of its threads";
        }
        if (reserved_post_scope::contains(*this)) {
            return "cannot join a blocking pool while posting to it";
        }
        return nullptr;
    }

    void join() noexcept {
        request_stop();
        std::vector<detail::runtime_thread> joining_threads;
        std::unique_lock lock(mutex_);
        condition_.wait(lock, [this] {
            return join_phase_ != join_phase::joining;
        });
        if (join_phase_ == join_phase::pending) {
            join_phase_ = join_phase::joining;
            joining_threads.swap(threads_);
            lock.unlock();
            try {
                join_threads(joining_threads);
            } catch (...) {
                report_unhandled_failure("blocking pool join", std::current_exception());
                std::terminate();
            }
            lock.lock();
            join_phase_ = join_phase::joined;
            condition_.notify_all();
        }
        condition_.wait(lock, [this] {
            return (stop_drain_thread_ == std::thread::id{} || stop_drain_thread_ == std::this_thread::get_id()) && reserved_ == 0;
        });
    }

    template <typename prepare_type, typename settle_type>
    auto post(prepare_type prepare, settle_type settle);

    void release_reservation(node_type& node) noexcept {
        bool notify = false;
        {
            std::lock_guard lock(mutex_);
            --reserved_;
            if (stopping_) {
                notify = reserved_ == 0;
            } else {
                node.next_ = free_head_;
                free_head_ = &node;
            }
        }
        if (notify) {
            condition_.notify_all();
        }
    }

    const std::size_t thread_count_;
    const std::size_t queue_capacity_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    // Queue operations move only pointers under mutex_. A claimed node stays
    // exclusive while user callable moves/destruction run outside the lock.
    detail::intrusive_fifo<node_type> queue_;
    std::vector<node_type> nodes_;
    std::vector<detail::runtime_thread> threads_;
    node_type* free_head_{nullptr};
    std::size_t queued_{0};
    std::size_t reserved_{0};
    std::size_t running_{0};
    std::uint64_t completed_{0};
    std::uint64_t rejected_{0};
    std::uint64_t discarded_{0};
    bool stopping_{false};
    // A nonempty ID owns the stop drain, including destructor reentry.
    std::thread::id stop_drain_thread_{};
    join_phase join_phase_{join_phase::pending};
};

blocking_pool::blocking_pool(blocking_pool_options options) :
    impl_(std::make_shared<impl_type>(detail::resolve_blocking_pool_options(options))) {
    impl_->start(impl_);
}

blocking_pool::~blocking_pool() {
    if (detail::blocking_pool_access::join_rejection(*this) != nullptr) {
        std::terminate();
    }
    const auto owner = impl_;
    owner->join();
}

std::size_t blocking_pool::thread_count() const noexcept {
    return impl_->thread_count_;
}

std::size_t blocking_pool::queue_capacity() const noexcept {
    return impl_->queue_capacity_;
}

blocking_pool_stats blocking_pool::stats() const noexcept {
    std::lock_guard lock(impl_->mutex_);
    return blocking_pool_stats{
        .queued_ = impl_->queued_,
        .running_ = impl_->running_,
        .completed_ = impl_->completed_,
        .rejected_ = impl_->rejected_,
        .discarded_ = impl_->discarded_,
    };
}

template <typename prepare_type, typename settle_type>
auto blocking_pool::impl_type::post(prepare_type prepare, settle_type settle) {
    node_type* node = nullptr;
    std::optional<post_status> refused;
    {
        std::lock_guard lock(mutex_);
        if (stopping_) {
            ++discarded_;
            refused = post_status::stopping;
        } else if (queued_ + reserved_ >= queue_capacity_) {
            ++rejected_;
            refused = post_status::queue_full;
        } else {
            node = free_head_;
            free_head_ = node->next_;
            ++reserved_;
        }
    }
    if (refused) {
        return settle(*refused, nullptr);
    }
    try {
        const reserved_post_scope reservation(*this);
        prepare(node->task_);
    } catch (...) {
        // Preparation can throw before it stores a callable in the node.
        release_reservation(*node);
        throw;
    }
    if (!node->task_) {
        release_reservation(*node);
        return settle(post_status::stopping, nullptr);
    }
    bool stopped = false;
    {
        std::lock_guard lock(mutex_);
        stopped = stopping_;
        if (stopped) {
            ++discarded_;
        } else {
            --reserved_;
            queue_.push_back(*node);
            ++queued_;
        }
    }
    if (stopped) {
        // Keep the reservation visible to join() until the rejected callable
        // has been returned or destroyed, without holding the queue mutex.
        auto rejected = [&] {
            const reserved_post_scope reservation(*this);
            return settle(post_status::stopping, &node->task_);
        }();
        release_reservation(*node);
        return rejected;
    }
    condition_.notify_one();
    return settle(post_status::accepted, nullptr);
}

post_result<> blocking_pool::post(move_only_function<void()> work) {
    if (!work) {
        throw std::invalid_argument("blocking pool requires a callable task");
    }
    const auto owner = impl_;
    return owner->post([&work](move_only_function<void()>& slot) noexcept {
        slot = std::move(work);
    }, [&work](post_status status, move_only_function<void()>* rejected) {
        if (status == post_status::accepted) {
            return detail::delivery_access::accept<post_result<>>();
        }
        return detail::delivery_access::reject<post_result<>>(status, std::move(rejected == nullptr ? work : *rejected));
    });
}

post_status detail::blocking_pool_access::post_factory(std::shared_ptr<state_type> owner, function_ref<move_only_function<void()>()> factory) {
    return owner->post([factory](move_only_function<void()>& slot) {
        slot = factory();
    }, [](post_status status, move_only_function<void()>* rejected) noexcept {
        if (rejected != nullptr) {
            function_access::retire_task(*rejected);
        }
        return status;
    });
}

const char* detail::blocking_pool_access::join_rejection(const blocking_pool& pool) noexcept {
    if (const auto* rejection = pool.impl_->join_rejection()) {
        return rejection;
    }
    if (worker_ref::current().blocking_pool() == &pool) {
        return "cannot join a blocking pool from a worker bound to it";
    }
    return nullptr;
}

void blocking_pool::request_stop() noexcept {
    const auto owner = impl_;
    owner->request_stop();
}

void blocking_pool::join() {
    if (const auto* rejection = detail::blocking_pool_access::join_rejection(*this)) {
        throw std::logic_error(rejection);
    }
    const auto owner = impl_;
    owner->join();
}

namespace detail {

static_assert(!std::is_polymorphic_v<blocking_offload_state_base>);
static_assert(!std::is_polymorphic_v<blocking_offload_wait_base>);

blocking_offload_state_base::blocking_offload_state_base(worker_ref worker_value, operation_deadline deadline, stop_token stop_token_value, blocking_wait_mode mode) noexcept :
    worker_(std::move(worker_value)),
    deadline_(deadline),
    stop_token_(std::move(stop_token_value)),
    mode_(mode) {}

blocking_offload_state_base::~blocking_offload_state_base() noexcept = default;

operation_options blocking_offload_state_base::wait_options() const noexcept {
    return {.timeout_ = deadline_.timeout(), .stop_token_ = stop_token_};
}

void blocking_offload_state_base::worker_stopping() noexcept {
    blocking_offload_wait_base* wake = nullptr;
    {
        const std::lock_guard lock(mutex_);
        if (phase_ != blocking_offload_phase::pending &&
            !(phase_ == blocking_offload_phase::running && mode_ != blocking_wait_mode::join)) {
            return;
        }
        wake = finish_without_payload_locked(blocking_offload_phase::worker_stopping, blocking_status::worker_stopping);
    }
    if (wake != nullptr) {
        wake->wake();
    }
}

bool blocking_offload_state_base::try_start() noexcept {
    blocking_offload_wait_base* wake = nullptr;
    {
        const std::lock_guard lock(mutex_);
        if (phase_ != blocking_offload_phase::pending) {
            return false;
        }
        if (!worker_accepts_locked()) {
            wake = finish_without_payload_locked(blocking_offload_phase::worker_stopping, blocking_status::worker_stopping);
        } else if (stop_token_.stop_requested()) {
            wake = finish_without_payload_locked(blocking_offload_phase::cancelled, blocking_status::cancelled);
        } else if (deadline_.expired()) {
            wake = finish_without_payload_locked(blocking_offload_phase::timed_out, blocking_status::timed_out);
        } else {
            phase_ = blocking_offload_phase::running;
            return true;
        }
    }
    if (wake != nullptr) {
        wake->wake();
    }
    return false;
}

bool blocking_offload_state_base::register_shutdown(const std::shared_ptr<blocking_offload_state_base>& state) {
    return state->worker_.register_shutdown(state, &blocking_offload_state_base::shutdown_registration_);
}

bool blocking_offload_state_base::begin_publish() noexcept {
    blocking_offload_wait_base* wake = nullptr;
    bool can_publish = false;
    {
        const std::lock_guard lock(mutex_);
        can_publish = can_publish_locked(wake);
    }
    if (wake != nullptr) {
        wake->wake();
    }
    return can_publish;
}

bool blocking_offload_state_base::commit_publish() noexcept {
    blocking_offload_wait_base* wake = nullptr;
    bool committed = false;
    {
        const std::lock_guard lock(mutex_);
        if (can_publish_locked(wake)) {
            committed = true;
            if (waiter_ != nullptr) {
                phase_ = blocking_offload_phase::consumed;
                auto* const waiter = std::exchange(waiter_, nullptr);
                wake = waiter->complete_result(blocking_status::completed) ? waiter : nullptr;
            } else {
                phase_ = blocking_offload_phase::ready;
            }
        }
    }
    if (wake != nullptr) {
        wake->wake();
    }
    return committed;
}

bool blocking_offload_state_base::worker_accepts_locked() const noexcept {
    return mode_ == blocking_wait_mode::retained_io || worker_.accepting();
}

bool blocking_offload_state_base::mandatory_drain_locked() const noexcept {
    return mode_ == blocking_wait_mode::join && phase_ == blocking_offload_phase::running;
}

blocking_offload_wait_base* blocking_offload_state_base::finish_without_payload_locked(blocking_offload_phase next_phase, blocking_status outcome) noexcept {
    phase_ = next_phase;
    if (auto* const waiter = std::exchange(waiter_, nullptr)) {
        return waiter->complete_result(outcome) ? waiter : nullptr;
    }
    return nullptr;
}

bool blocking_offload_state_base::can_publish_locked(blocking_offload_wait_base*& wake) noexcept {
    if (phase_ != blocking_offload_phase::running && phase_ != blocking_offload_phase::pending) {
        return false;
    }
    if (mode_ == blocking_wait_mode::join && phase_ == blocking_offload_phase::running) {
        return true;
    }
    if (!worker_accepts_locked()) {
        wake = finish_without_payload_locked(blocking_offload_phase::worker_stopping, blocking_status::worker_stopping);
        return false;
    }
    if (stop_token_.stop_requested()) {
        wake = finish_without_payload_locked(blocking_offload_phase::cancelled, blocking_status::cancelled);
        return false;
    }
    if (deadline_.expired()) {
        wake = finish_without_payload_locked(blocking_offload_phase::timed_out, blocking_status::timed_out);
        return false;
    }
    return true;
}

blocking_offload_wait_base::blocking_offload_wait_base(std::shared_ptr<blocking_offload_state_base> state_value) noexcept :
    worker_completion_node{nullptr, &run_completion},
    state_(std::move(state_value)),
    bounds_(state_->wait_options()) {}

blocking_offload_wait_base::~blocking_offload_wait_base() noexcept = default;

bool blocking_offload_wait_base::teardown_unsettled() noexcept {
    if (settled_) {
        return false;
    }
    stop_registration_.reset();
    if (!state_) {
        return false;
    }
    bool discard_payload = false;
    {
        const std::lock_guard lock(state_->mutex_);
        if (completion_.unconsumed_after_suspend()) {
            std::terminate();
        }
        if (state_->waiter_ == this) {
            state_->waiter_ = nullptr;
            if (state_->phase_ == blocking_offload_phase::pending) {
                state_->phase_ = blocking_offload_phase::abandoned;
            }
        }
        if (const auto ready = completion_.take_ready_before_suspend(); ready && *ready == blocking_status::completed) {
            discard_payload = true;
        }
    }
    bounds_.cancel_deadline();
    settled_ = true;
    return discard_payload;
}

bool blocking_offload_wait_base::await_ready() {
    bounds_.start(state_->worker(), "blocking work must be awaited on its bound worker");
    const std::lock_guard lock(state_->mutex_);
    switch (state_->phase_) {
        case blocking_offload_phase::ready:
            state_->phase_ = blocking_offload_phase::consumed;
            (void)complete_result(blocking_status::completed);
            return true;
        case blocking_offload_phase::cancelled:
            (void)complete_result(blocking_status::cancelled);
            return true;
        case blocking_offload_phase::timed_out:
            (void)complete_result(blocking_status::timed_out);
            return true;
        case blocking_offload_phase::worker_stopping:
            (void)complete_result(blocking_status::worker_stopping);
            return true;
        case blocking_offload_phase::consumed:
        case blocking_offload_phase::abandoned:
            std::terminate();
        case blocking_offload_phase::pending:
        case blocking_offload_phase::running:
            break;
    }
    const bool mandatory_drain = state_->mandatory_drain_locked();
    if (!mandatory_drain) {
        if (const auto ended = bounds_.ended()) {
            const auto status = *ended == wait_status::cancelled ? blocking_status::cancelled : blocking_status::timed_out;
            const auto phase = *ended == wait_status::cancelled ? blocking_offload_phase::cancelled : blocking_offload_phase::timed_out;
            state_->phase_ = phase;
            (void)complete_result(status);
            return true;
        }
    }
    arm_bounds_ = !mandatory_drain;
    state_->waiter_ = this;
    return false;
}

bool blocking_offload_wait_base::await_suspend(std::coroutine_handle<> continuation) {
    bool armed = true;
    if (arm_bounds_) {
        try {
            if (state_->mode_ == blocking_wait_mode::retained_io) {
                armed = wait_bounds_access::arm_io_deadline<blocking_offload_wait_base, &blocking_offload_wait_base::on_end>(bounds_, *this);
            } else {
                armed = bounds_.arm_deadline<blocking_offload_wait_base, &blocking_offload_wait_base::on_end>(*this);
            }
        } catch (...) {
            auto failure = std::current_exception();
            const std::lock_guard lock(state_->mutex_);
            if (state_->mode_ == blocking_wait_mode::join && state_->phase_ != blocking_offload_phase::pending) {
                // Already claimed by a pool thread: transition this waiter
                // into mandatory-drain mode and rethrow after drain finishes.
                infra_failure_ = std::move(failure);
                return completion_.suspend(continuation);
            }
            if (state_->waiter_ == this) {
                state_->waiter_ = nullptr;
                state_->phase_ = blocking_offload_phase::abandoned;
                throw;
            }
            return completion_.suspend(continuation);
        }
    }

    bool cancel_timer = false;
    bool register_stop = false;
    bool suspended = false;
    {
        const std::lock_guard lock(state_->mutex_);
        if (!armed) {
            if (state_->waiter_ == this && !state_->mandatory_drain_locked()) {
                state_->waiter_ = nullptr;
                state_->phase_ = blocking_offload_phase::worker_stopping;
                (void)complete_result(blocking_status::worker_stopping);
            }
        } else if (arm_bounds_ && (state_->waiter_ != this || state_->mandatory_drain_locked())) {
            cancel_timer = true;
        }
        suspended = completion_.suspend(continuation);
        if (!suspended) {
            cancel_timer = arm_bounds_;
        } else if (arm_bounds_ && armed && state_->waiter_ == this && !state_->mandatory_drain_locked()) {
            register_stop = bounds_.token().stoppable();
        }
    }
    if (cancel_timer) {
        bounds_.cancel_deadline();
    }
    if (register_stop) {
        bounds_.token().register_callback(stop_registration_, [this]() noexcept {
            on_end(wait_status::cancelled);
        });
    }
    return suspended;
}

blocking_status blocking_offload_wait_base::prepare_resume() {
    stop_registration_.reset();
    const auto outcome = completion_.take_value();
    if (outcome != blocking_status::completed) {
        settled_ = true;
        if (infra_failure_) {
            std::rethrow_exception(infra_failure_);
        }
    }
    return outcome;
}

void blocking_offload_wait_base::rethrow_infra_failure() {
    settled_ = true;
    std::rethrow_exception(infra_failure_);
}

void blocking_offload_wait_base::run_completion(worker_completion_node* node) {
    auto* const waiter = static_cast<blocking_offload_wait_base*>(node);
    waiter->bounds_.cancel_deadline();
    waiter->completion_.continuation().resume();
}

bool blocking_offload_wait_base::complete_result(blocking_status status) noexcept {
    return completion_.complete(std::move(status));
}

void blocking_offload_wait_base::wake() noexcept {
    const auto worker = state_->worker();
    this->next_ = nullptr;
    worker.enqueue_completion_or_terminate(*this);
}

void blocking_offload_wait_base::on_end(wait_status status) noexcept {
    blocking_offload_wait_base* wake_target = nullptr;
    {
        const std::lock_guard lock(state_->mutex_);
        if (state_->waiter_ != this || state_->mandatory_drain_locked()) {
            return;
        }
        const auto outcome = status == wait_status::cancelled
            ? blocking_status::cancelled
            : (status == wait_status::timed_out ? blocking_status::timed_out : blocking_status::worker_stopping);
        const auto next_phase = status == wait_status::cancelled
            ? blocking_offload_phase::cancelled
            : (status == wait_status::timed_out ? blocking_offload_phase::timed_out : blocking_offload_phase::worker_stopping);
        wake_target = state_->finish_without_payload_locked(next_phase, outcome);
    }
    if (wake_target != nullptr) {
        wake_target->wake();
    }
}

blocking_admission_result prepare_blocking_admission(
    const worker_ref& worker_value,
    operation_options& options,
    blocking_wait_mode mode,
    const std::optional<std::weak_ptr<blocking_pool_access::state_type>>& explicit_pool,
    const retained_io_token* retained_io,
    blocking_state_factory make_state,
    function_ref<move_only_function<void()>(const std::shared_ptr<blocking_offload_state_base>&)> make_job) {
    const auto reject = [](blocking_status status) noexcept -> blocking_admission_result {
        return {.state_ = {}, .status_ = status};
    };
    const operation_deadline deadline(options.timeout_);

    // Every outcome the wait would decide without the callable is decided
    // first, so a misplaced, cancelled, or expired call never occupies a pool
    // thread or queue slot for a result nobody receives.
    if (!worker_value.is_current()) {
        throw std::logic_error("blocking work must be awaited on its bound worker");
    }
    // Only an omitted pool selects the worker's pool. Expiry is a stopped
    // explicit destination, not permission to post elsewhere.
    auto* const bound_pool = explicit_pool ? nullptr : worker_value.blocking_pool();
    if (!explicit_pool && bound_pool == nullptr) {
        return reject(blocking_status::unavailable);
    }
    if (options.stop_token_.stop_requested()) {
        return reject(blocking_status::cancelled);
    }
    if (deadline.expired()) {
        return reject(blocking_status::timed_out);
    }
    const bool retain_io = mode == blocking_wait_mode::retained_io;
    if (retained_io != nullptr) {
        if (!retained_io_available(*retained_io) || retained_io_worker(*retained_io).id() != worker_value.id() || !deadline.deadline()) {
            return reject(blocking_status::worker_stopping);
        }
    } else if (retain_io) {
        if (!deadline.deadline() || !retained_io_available(worker_value)) {
            return reject(blocking_status::worker_stopping);
        }
    } else if (!worker_value.accepting()) {
        return reject(blocking_status::worker_stopping);
    }

    auto pool = explicit_pool ? explicit_pool->lock() : blocking_pool_access::state(*bound_pool);
    if (!pool) {
        return reject(blocking_status::pool_stopped);
    }

    // Reserve pool capacity before allocating exchange/shutdown state so a
    // saturated or stopped pool pays zero heap allocations or hook locks.
    std::shared_ptr<blocking_offload_state_base> state;
    bool worker_stopped_during_admission = false;
    auto prepare = [&worker_value, deadline, &options, mode, retain_io, make_state, make_job, &state, &worker_stopped_during_admission]() -> move_only_function<void()> {
        auto candidate = make_state(worker_value, deadline, std::move(options.stop_token_), mode);
        if (!retain_io && !blocking_offload_state_base::register_shutdown(candidate)) {
            worker_stopped_during_admission = true;
            return {};
        }
        auto job = make_job(candidate);
        state = std::move(candidate);
        return job;
    };
    const auto posted = blocking_pool_access::post_factory(std::move(pool), prepare);
    if (worker_stopped_during_admission) {
        return reject(blocking_status::worker_stopping);
    }
    if (posted != post_status::accepted) {
        return reject(posted == post_status::queue_full ? blocking_status::queue_full : blocking_status::pool_stopped);
    }
    return {.state_ = std::move(state), .status_ = blocking_status::completed};
}

}  // namespace detail

}  // namespace ruvia
