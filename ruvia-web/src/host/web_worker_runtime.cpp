#include "host/web_worker_runtime.h"

#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/bind_executor.hpp>
#include <asio/post.hpp>

#include "capability/worker_capabilities.h"
#include "context/context_access.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/http_client.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/web_worker.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "server/listener/server_listener.h"
#include "server/server_options.h"

namespace ruvia {

web_worker_context::web_worker_context(const worker_ref& worker_value, const worker_client_registry_view& client_registries, const detail::worker_state_registry* worker_states, const ::ruvia::stop_token& stop_token_value, const ruvia::env* env) :
    worker_(worker_value),
    stop_token_(stop_token_value),
    worker_states_(worker_states),
    client_registries_(client_registries),
    env_(env),
    operation_scope_(worker_) {}
const worker_ref& web_worker_context::worker() const& noexcept {
    return worker_;
}

::ruvia::stop_token web_worker_context::stop_token() const noexcept {
    return stop_token_;
}

::ruvia::stop_token web_worker_context::worker_stop_token() const noexcept {
    return stop_token_;
}

worker_services web_worker_context::services() const noexcept {
    return ::ruvia::worker_services(worker_, stop_token_, stop_token_, worker_states_, client_registries_, operation_scope_, nullptr, env_);
}

web_worker_ref::web_worker_ref(std::shared_ptr<detail::web_worker_dispatch> dispatch) noexcept :
    dispatch_(std::move(dispatch)) {}

bool web_worker_ref::valid() const noexcept {
    return dispatch_ && dispatch_->valid();
}

bool web_worker_ref::accepting() const noexcept {
    return dispatch_ && dispatch_->accepting();
}

bool web_worker_ref::is_current() const noexcept {
    return dispatch_ && dispatch_->is_current();
}

worker_id web_worker_ref::id() const noexcept {
    return dispatch_ ? dispatch_->id() : 0;
}

web_worker_stats web_worker_ref::stats() const noexcept {
    return dispatch_ ? dispatch_->stats() : web_worker_stats{};
}

web_worker_post_result web_worker_ref::post_task(move_only_function<task<void>(web_worker_context&)> task_value) const {
    if (dispatch_) {
        return dispatch_->post(std::move(task_value));
    }
    // A handle without a worker refuses with worker_stopping and returns the task.
    return worker_ref().post_payload(std::move(task_value), [](move_only_function<task<void>(web_worker_context&)>&&) -> move_only_function<void()> {
        std::terminate();  // An empty handle never admits.
    });
}

web_worker_submit_result web_worker_ref::submit_task(move_only_function<task<void>(web_worker_context&)> task_value) const {
    if (!task_value) {
        throw std::invalid_argument("web worker submit requires a callable");
    }
    if (!dispatch_) {
        return detail::delivery_access::reject<web_worker_submit_result>(post_status::stopping, std::move(task_value));
    }
    detail::web_worker_dispatch::completion_type completion;
    auto posted = dispatch_->post(std::move(task_value), &completion);
    if (!posted.accepted()) {
        return detail::delivery_access::reject<web_worker_submit_result>(posted.status(), std::move(posted).take_rejected());
    }
    return detail::delivery_access::accept<web_worker_submit_result>(detail::root_task_access::make(std::move(completion)));
}

}  // namespace ruvia

namespace ruvia::detail {

namespace {

// A move-safe reservation for the outstanding_ count post() takes before core
// admission. It rides inside the accepted job; unique_ptr move semantics keep
// exactly one owner as move_only_function relocates the closure. A started job
// release()s it and run() owns the decrement; a job core destroys unrun
// (rejected post, or a stopping worker abandoning queued work) reconciles here.
struct abandon_reservation_deleter final {
    void operator()(web_worker_dispatch* dispatch) const noexcept {
        dispatch->abandon();
    }
};
using abandon_reservation_type = std::unique_ptr<web_worker_dispatch, abandon_reservation_deleter>;

void cancel_queued_job(root_result_state<void>& completion) noexcept {
    try {
        completion.complete_failure(std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::operation_canceled), "web worker stopped before starting the job")), false);
    } catch (...) {
        completion.complete_failure(std::current_exception(), false);
    }
}

struct queued_web_job final {
    abandon_reservation_type reservation_;
    web_worker_dispatch::completion_type completion_;
    web_worker_dispatch::job_type callback_;

    queued_web_job(abandon_reservation_type reservation, web_worker_dispatch::completion_type completion, web_worker_dispatch::job_type callback) noexcept :
        reservation_(std::move(reservation)),
        completion_(std::move(completion)),
        callback_(std::move(callback)) {}
    queued_web_job(const queued_web_job&) = delete;
    queued_web_job& operator=(const queued_web_job&) = delete;

    ~queued_web_job() {
        if (reservation_) {
            callback_ = nullptr;
            reservation_.reset();
            if (completion_) {
                cancel_queued_job(*completion_);
            }
        }
    }
};

}  // namespace

web_worker_dispatch::web_worker_dispatch(ruvia::worker_runtime& runtime, worker_capabilities& capabilities, task_group& jobs, const stop_token& stop_token_value) :
    worker_(runtime.worker()),
    runtime_(runtime),
    client_registries_(capabilities.client_registries()),
    capabilities_(capabilities),
    env_(capabilities.app_env()),
    jobs_(jobs),
    stop_token_(stop_token_value) {}

web_worker_ref web_worker_dispatch::make_ref(std::shared_ptr<web_worker_dispatch> dispatch) noexcept {
    return web_worker_ref(std::move(dispatch));
}

bool web_worker_dispatch::valid() const noexcept {
    return worker_.valid();
}

bool web_worker_dispatch::accepting() const noexcept {
    return worker_.accepting();
}

bool web_worker_dispatch::is_current() const noexcept {
    return worker_.is_current();
}

worker_id web_worker_dispatch::id() const noexcept {
    return worker_.id();
}

web_worker_post_result web_worker_dispatch::post(job_type job, completion_type* tracked) {
    // Reserve before entering the core queue; core invokes the factory only
    // for an accepted post and destroys an unrun job on abandonment.
    outstanding_.fetch_add(1, std::memory_order_acq_rel);
    abandon_reservation_type reservation(this);
    auto result = worker_.post_payload(std::move(job), [&](job_type&& admitted) -> move_only_function<void()> {
        auto completion = tracked != nullptr ? make_root_void_result(worker_) : completion_type{};
        auto queued = std::make_unique<queued_web_job>(std::move(reservation), completion, std::move(admitted));
        if (tracked != nullptr) {
            *tracked = std::move(completion);
        }
        auto runner = [ticket = std::move(queued)]() mutable {
            auto owned = std::move(ticket);
            auto* const dispatch = owned->reservation_.release();
            auto callback = std::move(owned->callback_);
            auto tracked_completion = std::move(owned->completion_);
            owned.reset();
            dispatch->start(std::move(callback), std::move(tracked_completion));
        };
        static_assert(move_only_function_fits_inline<decltype(runner)>);
        return runner;
    });
    switch (result.status()) {
        case post_status::accepted:
            accepted_.fetch_add(1, std::memory_order_relaxed);
            break;
        case post_status::queue_full:
            queue_full_.fetch_add(1, std::memory_order_relaxed);
            break;
        case post_status::stopping:
            worker_stopping_.fetch_add(1, std::memory_order_relaxed);
            break;
    }
    return result;
}

web_worker_stats web_worker_dispatch::stats() const noexcept {
    return web_worker_stats{
        .accepted_ = accepted_.load(std::memory_order_relaxed),
        .queue_full_ = queue_full_.load(std::memory_order_relaxed),
        .worker_stopping_ = worker_stopping_.load(std::memory_order_relaxed),
        .completed_ = completed_.load(std::memory_order_relaxed),
        .failed_ = failed_count_.load(std::memory_order_relaxed),
        .outstanding_ = outstanding_.load(std::memory_order_acquire),
    };
}

void web_worker_dispatch::start(job_type job, completion_type completion) {
    // Stopping abandons queued jobs: retirement drains reserved queue
    // publication, which must not become new work against retiring state.
    if (!worker_.accepting() || stop_token_.stop_requested()) {
        job = nullptr;
        abandon();
        if (completion) {
            cancel_queued_job(*completion);
        }
        return;
    }
    try {
        jobs_.spawn(run(std::move(job), completion));
    } catch (...) {
        job = nullptr;
        abandon();
        if (completion) {
            completion->complete_failure(std::current_exception());
            return;
        }
        throw;
    }
}

ruvia::task<void> web_worker_dispatch::run(job_type job, completion_type completion) {
    std::exception_ptr failure;
    try {
        web_worker_context context(worker_, client_registries_, capabilities_.worker_states(), stop_token_, env_);
        co_await job(context);
    } catch (...) {
        failure = std::current_exception();
    }
    job = nullptr;
    completed_.fetch_add(1, std::memory_order_relaxed);
    outstanding_.fetch_sub(1, std::memory_order_acq_rel);
    if (failure != nullptr) {
        failed_count_.fetch_add(1, std::memory_order_relaxed);
    }
    if (completion) {
        if (failure) {
            completion->complete_failure(std::move(failure));
        } else {
            completion->complete_success();
        }
    } else if (failure) {
        // A failed job fails its worker, like any other worker-owned work.
        (void)runtime_.fail(std::move(failure));
    }
}

void web_worker_dispatch::abandon() noexcept {
    // Reconciles only post()'s reservation: this is not a completion, and a
    // rejected post is already counted by post().
    outstanding_.fetch_sub(1, std::memory_order_acq_rel);
}

web_worker_runtime::web_worker_runtime(const validated_http_server_configuration& configuration, const compiled_route_plan& plan, bool multi_worker, worker_capability_definitions capabilities, blocking_pool* pool, std::size_t worker_index
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    http3_worker_placement http3_placement
#endif
    ) :
    web_worker_runtime(configuration.listeners(), plan, multi_worker, capabilities, configuration.options(), pool, worker_index
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        http3_placement
#endif
    ) {
}

web_worker_runtime::web_worker_runtime(std::span<const http_server_listener_definition> listeners, const compiled_route_plan& plan, bool multi_worker, worker_capability_definitions capabilities, http_server_options validated_options, blocking_pool* pool, std::size_t worker_index
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    http3_worker_placement http3_placement
#endif
    ) :
    runtime_({.queue_capacity_ = validated_options.worker_queue_capacity_, .io_policy_ = ruvia::worker_io_policy::single_owner, .blocking_pool_ = pool}),
    io_context_(asio_context(runtime_)),
    stop_signal_(runtime_.worker()),
    initial_plan_(plan),
    multi_worker_(multi_worker),
    routes_(route_table::make_unbound(plan)),
    inbound_budget_(validated_options.server_.max_inbound_buffer_bytes_per_worker_),
    background_tasks_(runtime_.worker()),
    options_(std::move(validated_options)),
    static_roots_(options_, runtime_.worker(), worker_state_),
    loop_stop_(runtime_.worker().on_stop([this]() -> task<void> {
        stop_service_on_context();
        co_return;
    })),
    capabilities_(runtime_.worker(), capabilities, options_, *routes_),
    connections_(io_context_, runtime_.worker(), *routes_, capabilities_, options_, stop_token_, worker_state_, background_tasks_, listeners,
        worker_failure_sink{
            .target_ = &runtime_,
            .invoke_ =
                [](void* target, const std::exception_ptr& failure) noexcept {
                    (void)static_cast<ruvia::worker_runtime*>(target)->fail(failure);
                }
        },
        worker_index
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        http3_placement
#endif
        ),
    web_worker_dispatch_(std::make_shared<web_worker_dispatch>(runtime_, capabilities_, background_tasks_, stop_token_)) {
    options_.inbound_budget_ = &inbound_budget_;
    options_.codecs_ = &codecs_;
    runtime_.configure({
        .startup_ =
            [this] {
        worker_state_ = http_server_worker_state::running;
        // Startup runs before the context does; the task starts in its first turn.
        asio::post(io_context_, [this] {
            ruvia::async_start(run_worker(), asio::bind_executor(io_context_, [this](std::exception_ptr failure) noexcept {
                if (failure) {
                    (void)runtime_.fail(failure);
                }
            }));
        });
    },
        .serve_ =
            [this] {
        serve_on_context();
    },
        .stop_admission_ =
            [this]() noexcept {
        stop_admission_on_context();
    },
        .finalize_ =
            [this]() noexcept {
        finalize_on_context();
    },
        .failure_ =
            [this](std::exception_ptr failure) noexcept {
        stop_source_.request_stop();
        worker_failures_.fetch_add(1, std::memory_order_relaxed);
        options_.failure_.notify(failure);
    },
        .shutdown_ = [this]() noexcept {
        finalize_on_context();
        connections_.retire_tls();
        worker_state_ = http_server_worker_state::stopped;
    },
    });
}

web_worker_runtime::~web_worker_runtime() {
    runtime_.request_stop();
    runtime_.join();
}

http_server_stats web_worker_runtime::stats() const {
    auto stats = connections_.stats();
    stats.worker_failures_ = worker_failures_.load(std::memory_order_relaxed);
    return stats;
}

web_worker_ref web_worker_runtime::web_worker() const {
    return web_worker_dispatch::make_ref(web_worker_dispatch_);
}

void web_worker_runtime::adopt_runtime_routes(const compiled_route_plan& plan, bool multi_worker, bool needs_route_rate_limiter, std::size_t rate_limit_capacity) {
    controller_store next_controllers(plan, multi_worker);
    auto next_routes = std::make_unique<route_table>(plan, next_controllers);
    if (needs_route_rate_limiter) {
        rate_limiter prepared(std::nullopt, route_rate_limit_presence::present, rate_limit_capacity);
        capabilities_.adopt_route_rate_limiter(prepared);
    }
    routes_->swap(*next_routes);
    std::swap(controllers_, next_controllers);
    next_routes.reset();
    next_controllers.reset();
}

void web_worker_runtime::serve_on_context() {
    if (static_roots_.enabled()) {
        background_tasks_.spawn(static_roots_.refresh(stop_token_));
    }
    connections_.open_admission();
}

void web_worker_runtime::stop_service_on_context() noexcept {
    if (std::exchange(service_stopped_, true)) {
        return;
    }
    worker_state_ = http_server_worker_state::stopped;
    stop_source_.request_stop();
    connections_.stop();
}

void web_worker_runtime::stop_admission_on_context() noexcept {
    stop_service_on_context();
    capabilities_.close_now();
    stop_signal_.notify();
    if (!capabilities_.has_retained_io()) {
        runtime_.finalize();
    }
}

void web_worker_runtime::finalize_on_context() noexcept {
    capabilities_.release_retained_io();
}

task<void> web_worker_runtime::run_worker() {
    try {
        // A stop applied before this task first runs has already stopped the
        // worker timers; starting the scanner or capability I/O would fail.
        if (!stop_token_.stop_requested()) {
            controllers_ = controller_store(initial_plan_, multi_worker_);
            routes_->bind(initial_plan_, controllers_);
            connections_.prepare();
            co_await capabilities_.start();
            if (!stop_token_.stop_requested() && capabilities_.has_live_peer_dependencies()) {
                capabilities_.activate_retained_io();
            }
            // Ignored once stopping: core has already aborted the barrier.
            runtime_.mark_ready();
        }
    } catch (...) {
        // A stop during startup closes the capabilities whose connect is still
        // pending; that abort is the requested cancellation, not a failure.
        if (!stop_token_.stop_requested()) {
            (void)runtime_.fail(std::current_exception());
        }
    }
    // Keep worker-local state until sessions and capabilities have joined.
    co_await stop_signal_.wait();
    try {
        co_await background_tasks_.join();
    } catch (...) {
        (void)runtime_.fail(std::current_exception());
    }
    try {
        co_await capabilities_.stop();
    } catch (...) {
        (void)runtime_.fail(std::current_exception());
    }
    // Retire worker-local middleware and controllers on this owning worker
    // thread after every request task has finished.
    routes_->reset();
    controllers_.reset();
    runtime_.finalize();
}

}  // namespace ruvia::detail
