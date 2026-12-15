#include "ruvia/event_loop.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <asio/bind_executor.hpp>
#include <asio/execution_context.hpp>
#include <asio/io_context.hpp>

#include "event_loop_state.h"
#include "fnv1a.h"
#include "join_dependency.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "worker_capacity.h"
#include "worker_dispatcher.h"

namespace ruvia {

namespace {

std::size_t default_loop_count() noexcept {
    return (std::max)(std::size_t{1}, static_cast<std::size_t>(std::thread::hardware_concurrency()));
}

[[nodiscard]] detail::event_loop_blocking_pool resolve_blocking_pool(const std::variant<blocking_pool_options, blocking_pool*>& choice) {
    if (const auto* const borrowed = std::get_if<blocking_pool*>(&choice)) {
        return *borrowed;
    }
    return std::make_shared<blocking_pool>(std::get<blocking_pool_options>(choice));
}

[[nodiscard]] blocking_pool* observe_blocking_pool(const detail::event_loop_blocking_pool& pool) noexcept {
    if (const auto* const owner = std::get_if<std::shared_ptr<blocking_pool>>(&pool)) {
        return owner->get();
    }
    return std::get<blocking_pool*>(pool);
}

}  // namespace

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
struct event_loop_pool::impl_type final {
    explicit impl_type(event_loop_pool_options options);
    void bind_callbacks(const std::shared_ptr<impl_type>& self);
    void report_failure(detail::event_loop_state& loop, std::exception_ptr failure) noexcept;
    void request_stop() noexcept;
    [[nodiscard]] std::exception_ptr join() noexcept;
    [[nodiscard]] const char* join_rejection() const noexcept;

    std::shared_ptr<blocking_pool> owned_blocking_pool_;
    std::vector<std::shared_ptr<detail::event_loop_state>> loops_;
    worker_group group_;
    std::atomic_bool all_loops_stopped_{false};
    std::mutex failure_mutex_;
    bool joined_{false};
    alignas(64) std::atomic<std::size_t> next_index_{0};
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif

event_loop_pool::impl_type::impl_type(event_loop_pool_options options) {
    const auto count = options.loop_count_ == 0 ? default_loop_count() : options.loop_count_;
    const detail::worker_queue_capacity capacity(options.queue_capacity_);
    const auto pool = resolve_blocking_pool(options.blocking_pool_);
    if (const auto* const owner = std::get_if<std::shared_ptr<blocking_pool>>(&pool)) {
        owned_blocking_pool_ = *owner;
    }
    loops_.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        loops_.push_back(std::make_shared<detail::event_loop_state>(capacity.value(), options.io_policy_, pool));
        loops_.back()->install_shutdown_registration();
    }
}

void event_loop_pool::impl_type::bind_callbacks(const std::shared_ptr<impl_type>& self) {
    const std::weak_ptr<impl_type> weak_owner = self;
    for (const auto& loop : loops_) {
        const std::weak_ptr<detail::event_loop_state> weak_loop = loop;
        loop->failure_sink_ = [weak_owner, weak_loop](std::exception_ptr failure) noexcept {
            if (const auto owner = weak_owner.lock()) {
                if (const auto locked_loop = weak_loop.lock()) {
                    owner->report_failure(*locked_loop, std::move(failure));
                    return;
                }
            }
            report_unhandled_failure("event loop failure after pool retirement", std::move(failure));
        };
        auto* const stable_runtime = &loop->owned_runtime();
        stable_runtime->configure({
            .stop_admission_ = [weak_loop, stable_runtime]() noexcept {
            if (const auto locked_loop = weak_loop.lock()) {
                locked_loop->complete_stop_admission();
            } else {
                // Construction rollback can destroy an unpublished
                // state before its core owner drains this control.
                stable_runtime->finalize();
            }
        },
        });
        group_.add(*stable_runtime);
    }
}

void event_loop_pool::impl_type::report_failure(detail::event_loop_state& loop, std::exception_ptr failure) noexcept {
    if (!failure) {
        return;
    }
    if (group_.failure_admission_closed_.load(std::memory_order_acquire)) {
        report_unhandled_failure("event loop failure after pool retirement", std::move(failure));
        return;
    }
    if (!loop.owned_runtime().fail(failure)) {
        if (group_.failure_admission_closed_.load(std::memory_order_acquire)) {
            report_unhandled_failure("event loop failure after pool retirement", std::move(failure));
        } else if (!equivalent_failures(failure, loop.recorded_failure())) {
            report_unhandled_failure("additional event loop failure", std::move(failure));
        }
    }
    request_stop();
}

void event_loop_pool::impl_type::request_stop() noexcept {
    if (all_loops_stopped_.load(std::memory_order_acquire)) {
        return;
    }
    group_.request_stop();
    for (const auto& loop : loops_) {
        loop->stop();
    }
    all_loops_stopped_.store(true, std::memory_order_release);
}

std::exception_ptr event_loop_pool::impl_type::join() noexcept {
    auto failure = group_.join_members(nullptr);
    for (const auto& loop : loops_) {
        loop->dispatcher_.wait_for_reservations();
    }
    const std::lock_guard lock(failure_mutex_);
    if (joined_) {
        return nullptr;
    }
    joined_ = true;
    return failure;
}

const char* event_loop_pool::impl_type::join_rejection() const noexcept {
    if (const auto* rejection = group_.join_rejection()) {
        return rejection;
    }
    return owned_blocking_pool_ ? detail::blocking_pool_access::join_rejection(*owned_blocking_pool_) : nullptr;
}

event_loop_pool::event_loop_pool(event_loop_pool_options options) :
    impl_(std::make_shared<impl_type>(options)) {
    impl_->bind_callbacks(impl_);
}

event_loop_pool::~event_loop_pool() {
    if (impl_->join_rejection() != nullptr) {
        std::terminate();
    }
    impl_->request_stop();
    const auto failure = impl_->join();
    if (impl_->owned_blocking_pool_) {
        impl_->owned_blocking_pool_->join();
    }
    if (failure) {
        // Destroying a pool that was never joined explicitly makes this the
        // only place its first failure is ever observed, and a destructor
        // cannot rethrow it further. Report rather than end here.
        report_unhandled_failure("event loop pool", failure);
    }
}

void event_loop_pool::start() {
    impl_->group_.launch();
}

void event_loop_pool::request_stop() noexcept {
    impl_->request_stop();
}

void event_loop_pool::join() {
    if (const auto* rejection = impl_->join_rejection()) {
        throw std::logic_error(rejection);
    }
    impl_->request_stop();
    const auto failure = impl_->join();
    if (impl_->owned_blocking_pool_) {
        impl_->owned_blocking_pool_->join();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

std::size_t event_loop_pool::loop_count() const noexcept {
    return impl_->loops_.size();
}

event_loop event_loop_pool::loop(std::size_t index) const {
    if (index >= impl_->loops_.size()) {
        throw std::out_of_range("event loop index is out of range");
    }
    return event_loop(impl_->loops_[index]);
}

event_loop event_loop_pool::next_loop() noexcept {
    const auto index = impl_->next_index_.fetch_add(1, std::memory_order_relaxed);
    return event_loop(impl_->loops_[index % impl_->loops_.size()]);
}

event_loop event_loop_pool::loop_for(std::uint64_t key) const noexcept {
    return event_loop(impl_->loops_[key % impl_->loops_.size()]);
}

std::uint64_t worker_selection_hash(std::string_view key) noexcept {
    return detail::fnv1a_accumulate(detail::fnv1a_offset_basis, key);
}

event_loop event_loop_pool::loop_for(std::string_view key) const noexcept {
    return loop_for(worker_selection_hash(key));
}

namespace detail {

class external_context_attachment_service final : public asio::execution_context::service {
public:
    static asio::execution_context::id id;

    explicit external_context_attachment_service(asio::execution_context& context_value) :
        asio::execution_context::service(context_value) {}

    [[nodiscard]] bool claim() noexcept {
        const std::lock_guard lock(mutex_);
        if (claimed_) {
            return false;
        }
        claimed_ = true;
        return true;
    }

    void release_claim() noexcept {
        const std::lock_guard lock(mutex_);
        claimed_ = false;
    }

    void retain(std::shared_ptr<event_loop_state> state_value) noexcept {
        {
            const std::lock_guard lock(mutex_);
            state_.swap(state_value);
        }
    }

    void release_state(event_loop_state* state_value) noexcept {
        std::shared_ptr<event_loop_state> abandoned;
        {
            const std::lock_guard lock(mutex_);
            if (state_.get() != state_value) {
                return;
            }
            abandoned = std::move(state_);
            claimed_ = false;
        }
    }

private:
    void shutdown() override {
        std::shared_ptr<event_loop_state> state;
        {
            const std::lock_guard lock(mutex_);
            state = std::move(state_);
            claimed_ = false;
        }
        if (state) {
            // The context is entering Asio's service shutdown, so no new handler
            // may be queued here. Retire the worker before the context destroys
            // its scheduler. The state may still be held by event_loop/Attachment;
            // those handles become terminal and no longer expose a dangling
            // io_context reference.
            state->shutdown_external_context();
        }
    }

    std::mutex mutex_;
    bool claimed_{false};
    std::shared_ptr<event_loop_state> state_;
};

asio::execution_context::id external_context_attachment_service::id;

external_context_claim::external_context_claim(asio::io_context& io_context) :
    service_(&asio::use_service<external_context_attachment_service>(io_context)) {
    if (!service_->claim()) {
        throw std::invalid_argument("an io_context can have only one Ruvia event loop attachment");
    }
}

external_context_claim::~external_context_claim() {
    if (!retained_) {
        service_->release_claim();
    }
}

void external_context_claim::retain(std::shared_ptr<event_loop_state> state_value) noexcept {
    service_->retain(std::move(state_value));
    retained_ = true;
}

void external_context_claim::release(event_loop_state* state_value) noexcept {
    service_->release_state(state_value);
}

attached_context::attached_context(asio::io_context& io_context, worker_queue_capacity queue_capacity, blocking_pool* pool, move_only_function<void(std::exception_ptr) noexcept> failure) :
    claim_(io_context),
    dispatcher_(std::make_shared<worker_dispatcher>(io_context, queue_capacity, pool)),
    worker_(worker_dispatcher::make_ref(dispatcher_)),
    stop_(*dispatcher_),
    failure_(std::move(failure)) {}

attached_context::~attached_context() {
    dispatcher_->detach_context();
}

// The callback owner is kept alive by the completion handler until both the
// returned task frame and its completion chain have retired.
class event_loop_stop_listener final : public std::enable_shared_from_this<event_loop_stop_listener> {
public:
    event_loop_stop_listener(worker_ref worker_value, asio::io_context::executor_type executor, move_only_function<task<void>()> callback_value, std::weak_ptr<event_loop_state> loop) :
        worker_(std::move(worker_value)),
        executor_(std::move(executor)),
        callback_(std::move(callback_value)),
        loop_(std::move(loop)) {}

    void install_shutdown_registration() {
        if (!worker_.register_shutdown(shared_from_this(), &event_loop_stop_listener::shutdown_registration_)) {
            throw std::runtime_error("cannot register a stop callback on a stopping event loop");
        }
    }

    void cancel() noexcept {
        std::shared_ptr<event_loop_state> active_loop;
        {
            const std::lock_guard lock(mutex_);
            if (phase_ == phase::started || phase_ == phase::completed || phase_ == phase::cancelled) {
                return;
            }
            phase_ = phase::cancelled;
            active_loop.swap(active_loop_);
        }
        // Once cancelled, neither the stop notification nor a deferred
        // start can touch the callback while its target moves or retires.
        auto abandoned = std::move(callback_);
        abandoned = nullptr;
        if (active_loop) {
            active_loop->finish_work();
        }
    }

    [[nodiscard]] bool registered() const noexcept {
        if (!worker_.valid()) {
            return false;
        }
        const std::lock_guard lock(mutex_);
        return phase_ != phase::completed && phase_ != phase::cancelled;
    }

    void worker_stopping() noexcept {
        auto loop = loop_.lock();
        if (!loop) {
            return;
        }
        {
            const std::lock_guard lock(mutex_);
            if (phase_ != phase::registered) {
                return;
            }
            if (!loop->try_begin_work(loop_work::stop_callback)) {
                std::terminate();
            }
            active_loop_.swap(loop);
            phase_ = phase::queued;
        }
        worker_ref_access::defer_or_terminate(worker_, [self = shared_from_this()]() mutable noexcept {
            self->start_callback(std::move(self));
        });
    }

private:
    enum class phase : std::uint8_t {
        registered,
        queued,
        started,
        completed,
        cancelled,
    };

    void finish_callback(std::exception_ptr failure) noexcept {
        auto active_loop = std::move(active_loop_);
        {
            const std::lock_guard lock(mutex_);
            phase_ = phase::completed;
        }
        if (failure != nullptr) {
            active_loop->route_failure(std::move(failure), "event loop stop callback");
        }
        callback_ = nullptr;
        active_loop->finish_work();
    }

    void start_callback(std::shared_ptr<event_loop_stop_listener> self) noexcept {
        {
            const std::lock_guard lock(mutex_);
            if (phase_ != phase::queued) {
                return;
            }
            phase_ = phase::started;
        }
        try {
            auto task = callback_();
            // Keep the listener alive locally until initiation succeeds.
            async_start(std::move(task), asio::bind_executor(executor_, [self](std::exception_ptr failure) {
                self->finish_callback(std::move(failure));
            }));
        } catch (...) {
            finish_callback(std::current_exception());
        }
    }

    // First member: unlinks from the worker registry after every other member is gone.
    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    asio::io_context::executor_type executor_;
    // Protects phase_ and the retirement pin until cancellation or start claims it.
    mutable std::mutex mutex_;
    phase phase_{phase::registered};
    move_only_function<task<void>()> callback_;
    std::weak_ptr<event_loop_state> loop_;
    std::shared_ptr<event_loop_state> active_loop_;
};

event_loop_state::event_loop_state(std::size_t queue_capacity, worker_io_policy io_policy, event_loop_blocking_pool pool) :
    blocking_pool_(std::move(pool)),
    context_ownership_(std::in_place_type<worker_runtime>, worker_runtime_options{.queue_capacity_ = queue_capacity, .io_policy_ = io_policy, .blocking_pool_ = observe_blocking_pool(blocking_pool_)}),
    io_context_(asio_context(owned_runtime())),
    executor_(io_context_.get_executor()),
    dispatcher_(owned_runtime().dispatcher()),
    worker_(owned_runtime().worker()) {}

event_loop_state::event_loop_state(worker_runtime& runtime) :
    context_ownership_(std::in_place_type<borrowed_runtime>, runtime.impl_),
    io_context_(asio_context(runtime)),
    executor_(io_context_.get_executor()),
    dispatcher_(runtime.dispatcher()),
    worker_(runtime.worker()) {}

event_loop_state::event_loop_state(asio::io_context& external_context, worker_queue_capacity queue_capacity, event_loop_blocking_pool pool, move_only_function<void(std::exception_ptr) noexcept> failure) :
    blocking_pool_(std::move(pool)),
    context_ownership_(std::in_place_type<attached_context>, external_context, queue_capacity, observe_blocking_pool(blocking_pool_), std::move(failure)),
    io_context_(external_context),
    executor_(external_context.get_executor()),
    dispatcher_(*std::get_if<attached_context>(&context_ownership_)->dispatcher_),
    worker_(std::get_if<attached_context>(&context_ownership_)->worker_) {}

void event_loop_state::attach(const std::shared_ptr<event_loop_state>& self) {
    auto& attached = *std::get_if<attached_context>(&context_ownership_);
    const auto report_failure = [weak = weak_from_this()](std::exception_ptr failure) noexcept {
        if (const auto state = weak.lock()) {
            state->report_attached_failure(std::move(failure));
        } else {
            report_unhandled_failure("attached event loop failure after retirement", std::move(failure));
        }
    };
    failure_sink_ = report_failure;
    attached.stop_.configure({
        // Only stop() requests this chain, so its gate is already sealing.
        // Joining it keeps the chain from finalizing before the gate drains.
        .stop_admission_ =
            [this]() noexcept {
        complete_stop_admission();
    },
        // Releasing the claim can destroy this state together with its chain;
        // the chain then releases its work guard on the still-running context.
        .finalize_ = [this, &attached]() noexcept {
        dispatcher_.retire_context([this, &attached] {
            attached.claim_.release(this);
        });
    },
    });
    attached.claim_.retain(self);
    try {
        dispatcher_.enable_external_runner(report_failure);
    } catch (...) {
        attached.claim_.release(this);
        throw;
    }
}

void event_loop_state::track_stop_listener(const std::shared_ptr<event_loop_stop_listener>& listener) {
    if (!std::holds_alternative<attached_context>(context_ownership_)) {
        return;
    }
    const std::lock_guard lock(stop_listeners_mutex_);
    if (stop_listeners_.size() == stop_listeners_.capacity()) {
        std::erase_if(stop_listeners_, [](const std::weak_ptr<event_loop_stop_listener>& entry) noexcept {
            return entry.expired();
        });
    }
    stop_listeners_.emplace_back(listener);
}

void event_loop_state::cancel_unstarted_stop_listeners() noexcept {
    std::vector<std::weak_ptr<event_loop_stop_listener>> tracked;
    {
        const std::lock_guard lock(stop_listeners_mutex_);
        tracked.swap(stop_listeners_);
    }
    for (const auto& weak_listener : tracked) {
        if (const auto listener = weak_listener.lock()) {
            listener->cancel();
        }
    }
}

void event_loop_state::shutdown_external_context() noexcept {
    // Only attach() retains a state with this service, so it is an attached loop.
    auto& attached = *std::get_if<attached_context>(&context_ownership_);
    {
        const std::lock_guard lock(retirement_mutex_);
        phase_ = retirement_phase::closed;
    }
    attached.stop_.abandon();
    // Drain/abandon queued cold root tasks and unstarted stop listeners
    // before validating remaining retirement work.
    dispatcher_.detach_context();
    dispatcher_.wait_for_reservations();
    cancel_unstarted_stop_listeners();
    {
        const std::lock_guard lock(retirement_mutex_);
        if (pending_work_ == 0) {
            return;
        }
    }
    // Their frames and leases are owned by started tasks, started stop
    // callbacks, or cleanup handlers that this shutdown destroys without
    // running; nothing can retire them safely.
    std::exception_ptr failure;
    try {
        failure = std::make_exception_ptr(std::logic_error("io_context destroyed while its attached event loop still had root tasks, stop callbacks, or cleanup pending; keep running the context until the attachment retires"));
    } catch (...) {
        failure = std::current_exception();
    }
    report_unhandled_failure("attached event loop", std::move(failure));
    std::terminate();
}

void event_loop_state::install_shutdown_registration() {
    if (!worker_.register_shutdown(shared_from_this(), &event_loop_state::shutdown_registration_)) {
        throw std::runtime_error("cannot register an event loop on a stopping worker");
    }
}

void event_loop_state::worker_stopping_complete() noexcept {
    stop();
}

void event_loop_state::route_failure(std::exception_ptr failure, const char* unbound_context) noexcept {
    if (failure_sink_) {
        failure_sink_(std::move(failure));
        return;
    }
    report_unhandled_failure(unbound_context, std::move(failure));
}

void event_loop_state::report_attached_failure(std::exception_ptr failure) noexcept {
    stop();
    auto& receiver = std::get_if<attached_context>(&context_ownership_)->failure_;
    if (!receiver) {
        report_unhandled_failure("attached event loop failure", std::move(failure));
        return;
    }
    receiver(std::move(failure));
}

void event_loop_state::fail_teardown_start(std::exception_ptr failure) noexcept {
    route_failure(std::move(failure), "event loop teardown startup");
    std::terminate();
}

bool event_loop_state::try_begin_work(loop_work kind) noexcept {
    const std::lock_guard lock(retirement_mutex_);
    if (phase_ == retirement_phase::closed ||
        (kind == loop_work::root && phase_ != retirement_phase::open) ||
        (kind == loop_work::stop_callback && phase_ == retirement_phase::sealed)) {
        return false;
    }
    ++pending_work_;
    return true;
}

void event_loop_state::finish_work() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        if (pending_work_ == 0) {
            std::terminate();
        }
        if (--pending_work_ != 0 || phase_ != retirement_phase::sealed) {
            return;
        }
        phase_ = retirement_phase::closed;
    }
    defer_finalize_stop();
}

void event_loop_state::stop() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        if (phase_ != retirement_phase::open) {
            return;
        }
        phase_ = retirement_phase::stopping;
    }
    if (auto* attached = std::get_if<attached_context>(&context_ownership_)) {
        attached->stop_.request_stop();
    } else if (auto* borrowed = std::get_if<borrowed_runtime>(&context_ownership_)) {
        worker_runtime::request_stop(borrowed->impl_);
    } else {
        owned_runtime().request_stop();
    }
}

void event_loop_state::complete_stop_admission() noexcept {
    stop();
    if (!worker_.valid()) {
        return;
    }
    const std::weak_ptr<event_loop_state> weak = weak_from_this();
    try {
        // A detached context ran shutdown_external_context(), which already
        // retired the stop chain this would seal.
        (void)dispatcher_.when_idle([weak] {
            if (const auto idle_state = weak.lock()) {
                idle_state->seal_retirement();
            }
        });
    } catch (...) {
        if (!worker_.valid()) {
            return;
        }
        fail_teardown_start(std::current_exception());
    }
}

void event_loop_state::seal_retirement() noexcept {
    {
        const std::lock_guard lock(retirement_mutex_);
        if (phase_ != retirement_phase::stopping) {
            return;
        }
        if (pending_work_ != 0) {
            phase_ = retirement_phase::sealed;
            return;
        }
        phase_ = retirement_phase::closed;
    }
    defer_finalize_stop();
}

void event_loop_state::defer_finalize_stop() noexcept {
    try {
        // A detached context ran shutdown_external_context(), which
        // already abandoned the stop chain this would finalize.
        (void)worker_.defer_completion([state_value = shared_from_this()] {
            state_value->finalize_stop();
        });
    } catch (...) {
        fail_teardown_start(std::current_exception());
    }
}

void event_loop_state::finalize_stop() noexcept {
    if (auto* attached = std::get_if<attached_context>(&context_ownership_)) {
        attached->stop_.finalize();
    } else if (auto* borrowed = std::get_if<borrowed_runtime>(&context_ownership_)) {
        worker_runtime::finish_loop_stop_admission(borrowed->impl_);
    } else {
        owned_runtime().finalize();
    }
}

void report_root_task_failure(const std::weak_ptr<event_loop_state>& loop, std::exception_ptr failure) noexcept {
    if (const auto state_value = loop.lock()) {
        state_value->route_failure(std::move(failure), "unobserved event-loop root task");
        return;
    }
    report_unhandled_failure("unobserved event-loop root task", std::move(failure));
}

}  // namespace detail

event_loop_stop_registration::event_loop_stop_registration(std::shared_ptr<detail::event_loop_stop_listener> listener_value) noexcept :
    listener_(std::move(listener_value)) {}

event_loop_submit_rejected::event_loop_submit_rejected(post_status status) :
    std::runtime_error(status == post_status::queue_full ? "event loop root task queue is full" : "event loop is stopping"),
    status_(status) {}

event_loop_stop_registration::~event_loop_stop_registration() {
    reset();
}

event_loop_stop_registration& event_loop_stop_registration::operator=(event_loop_stop_registration&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    // Commit the incoming listener before retiring a callback that may own
    // the source registration or reenter this destination.
    event_loop_stop_registration retired(std::move(other));
    listener_.swap(retired.listener_);
    return *this;
}

bool event_loop_stop_registration::registered() const noexcept {
    return listener_ != nullptr && listener_->registered();
}

void event_loop_stop_registration::reset() noexcept {
    if (auto listener = std::move(listener_)) {
        listener->cancel();
    }
}

event_loop::event_loop(std::shared_ptr<detail::event_loop_state> state_value) noexcept :
    state_(std::move(state_value)) {}

bool event_loop::valid() const noexcept {
    return worker().valid();
}

namespace detail {

struct event_loop_access final {
    static detail::event_loop_state& require_attached(const event_loop& loop) {
        if (!loop.state_) {
            throw std::logic_error("cannot access a default-constructed event loop");
        }
        if (!loop.state_->worker_.valid()) {
            throw std::logic_error("event loop execution context is detached");
        }
        return *loop.state_;
    }
};

}  // namespace detail

asio::io_context& asio_context(const event_loop& loop) {
    return detail::event_loop_access::require_attached(loop).io_context_;
}

asio::io_context::executor_type asio_executor(const event_loop& loop) {
    return detail::event_loop_access::require_attached(loop).executor_;
}

const worker_ref& event_loop::worker() const& noexcept {
    if (state_) {
        return state_->worker_;
    }
    static const worker_ref empty_worker;
    return empty_worker;
}

void event_loop::report_failure(std::exception_ptr failure) const noexcept {
    if (!failure) {
        return;
    }
    if (const auto state_value = state_) {
        state_value->route_failure(std::move(failure), "event loop failure");
    } else {
        report_unhandled_failure("invalid event loop failure", std::move(failure));
    }
}

detail::root_task_retirement::root_task_retirement(std::shared_ptr<event_loop_state> state) noexcept {
    if (state && state->try_begin_work(loop_work::root)) {
        state_ = std::move(state);
    }
}

detail::root_task_retirement::~root_task_retirement() {
    if (state_) {
        state_->finish_work();
    }
}

bool event_loop::defer_cleanup_task(move_only_function<move_only_function<void()>()> prepare) const {
    if (!state_ || !state_->try_begin_work(detail::loop_work::cleanup)) {
        return false;
    }
    struct cleanup_control final {
        // Destroy inputs and finish the retirement gate before releasing the
        // context owner. Do not rely on lambda capture member destruction order.
        std::shared_ptr<detail::event_loop_state> state_;
        move_only_function<void()> task_;

        explicit cleanup_control(std::shared_ptr<detail::event_loop_state> state_value) noexcept :
            state_(std::move(state_value)) {}
        cleanup_control(cleanup_control&&) noexcept = default;
        ~cleanup_control() {
            if (state_) {
                detail::function_access::retire_task(task_);
                state_->finish_work();
            }
        }
        void operator()() {
            task_();
        }
    };
    const detail::join_dependency reservation(state_->dispatcher_);
    cleanup_control control(state_);
    control.task_ = prepare();
    return state_->worker_.defer_completion(std::move(control));
}

event_loop_stop_registration event_loop::register_stop_callback(move_only_function<task<void>()> callback_value) const {
    if (!valid()) {
        throw std::logic_error("cannot register a stop callback on an invalid event loop");
    }
    if (!callback_value) {
        throw std::invalid_argument("event loop stop callback must be callable");
    }
    if (!state_->worker_.accepting()) {
        throw std::runtime_error("cannot register a stop callback on a stopping event loop");
    }
    auto listener_value = std::make_shared<detail::event_loop_stop_listener>(state_->worker_, state_->executor_, std::move(callback_value), state_);
    // Once linked, the worker may start this callback immediately. Complete
    // the fallible bookkeeping before publishing it to the shutdown registry.
    state_->track_stop_listener(listener_value);
    listener_value->install_shutdown_registration();
    return event_loop_stop_registration(std::move(listener_value));
}

event_loop_attachment::event_loop_attachment(asio::io_context& io_context, event_loop_attachment_options options) {
    const detail::worker_queue_capacity capacity(options.queue_capacity_);
    auto state_value = std::make_shared<detail::event_loop_state>(io_context, capacity, resolve_blocking_pool(options.blocking_pool_), std::move(options.failure_));
    state_value->install_shutdown_registration();
    state_value->attach(state_value);
    state_ = std::move(state_value);
}

event_loop_attachment::~event_loop_attachment() {
    request_stop();
}

bool event_loop_attachment::valid() const noexcept {
    return state_ != nullptr && state_->worker_.valid();
}

event_loop event_loop_attachment::loop() const& noexcept {
    return event_loop(state_);
}

void event_loop_attachment::run() & {
    auto state_value = state_;
    if (!state_value) {
        throw std::logic_error("cannot run an invalid event loop attachment");
    }
    if (!state_value->worker_.valid()) {
        throw std::logic_error("event loop execution context is detached");
    }
    state_value->dispatcher_.run_context({}, {}, {});
}

void event_loop_attachment::request_stop() noexcept {
    if (state_) {
        state_->stop();
    }
}

event_loop_runner_guard::event_loop_runner_guard(const event_loop_attachment& attachment) :
    event_loop_runner_guard(attachment.state_) {}

event_loop_runner_guard::event_loop_runner_guard(const event_loop& loop) :
    event_loop_runner_guard(loop.state_) {}

event_loop_runner_guard::event_loop_runner_guard(std::shared_ptr<detail::event_loop_state> state) :
    state_(std::move(state)) {
    if (!state_) {
        throw std::logic_error("cannot guard a default-constructed event loop");
    }
    if (!state_->worker_.valid()) {
        throw std::logic_error("event loop execution context is detached");
    }
    previous_ = state_->dispatcher_.enter_worker();
}

event_loop_runner_guard::~event_loop_runner_guard() {
    state_->dispatcher_.leave_worker(previous_);
}

}  // namespace ruvia
