#include "host/web_worker_runtime.h"

#include <atomic>
#include <concepts>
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
#include "file/static_root_publisher.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/data_common.h"
#include "ruvia/function_ref.h"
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

post_status web_worker_ref::post_factory(function_ref<job_type()> prepare, completion_type* tracked) const {
    return dispatch_ ? dispatch_->post(prepare, tracked) : post_status::stopping;
}

template <typename result_type>
result_type web_worker_ref::deliver(job_type&& job) const {
    if (!job) {
        throw std::invalid_argument("web worker job requires a callable");
    }
    constexpr bool tracked = std::same_as<result_type, web_worker_submit_result>;
    completion_type completion;
    auto prepare = [&job]() noexcept {
        return std::move(job);
    };
    const auto status = post_factory(prepare, tracked ? &completion : nullptr);
    if (status != post_status::accepted) {
        return detail::delivery_access::reject<result_type>(status, std::move(job));
    }
    if constexpr (tracked) {
        return detail::delivery_access::accept<result_type>(detail::root_task_access::make(std::move(completion)));
    } else {
        return detail::delivery_access::accept<result_type>();
    }
}

template web_worker_post_result web_worker_ref::deliver<web_worker_post_result>(job_type&&) const;
template web_worker_submit_result web_worker_ref::deliver<web_worker_submit_result>(job_type&&) const;

}  // namespace ruvia

namespace ruvia::detail {

namespace {

[[nodiscard]] bool startup_cancelled(const std::error_code& error) noexcept {
#if defined(RUVIA_ENABLE_DATABASE) || defined(RUVIA_ENABLE_REDIS)
    if (error == make_error_code(backend_error_code::closing)) {
        return true;
    }
#endif
    return error == std::errc::operation_canceled || error == make_error_code(http_client_errc::closing);
}

void cancel_queued_job(root_result_state<void>& completion) noexcept {
    try {
        completion.complete_failure(std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::operation_canceled), "web worker stopped before starting the job")), false);
    } catch (...) {
        completion.complete_failure(std::current_exception(), false);
    }
}

}  // namespace

// The nonempty callback owns one outstanding admission. Its only move is
// into the cold frame; the queue and task_group subsequently move just the
// task handle. Destroying an unstarted frame cancels a tracked submission.
struct web_worker_dispatch::admitted_job final {
    admitted_job(web_worker_dispatch& dispatch, job_type&& callback, completion_type completion) noexcept :
        dispatch_(dispatch),
        callback_(std::move(callback)),
        completion_(std::move(completion)) {
        dispatch_.outstanding_.fetch_add(1, std::memory_order_acq_rel);
    }
    admitted_job(admitted_job&&) noexcept = default;
    ~admitted_job() {
        if (callback_) {
            retire();
            if (completion_) {
                cancel_queued_job(*completion_);
            }
        }
    }

    void retire() noexcept {
        function_access::retire(callback_);
        dispatch_.outstanding_.fetch_sub(1, std::memory_order_acq_rel);
    }

    web_worker_dispatch& dispatch_;
    job_type callback_;
    completion_type completion_;
};

web_worker_dispatch::web_worker_dispatch(ruvia::worker_runtime& runtime, worker_capabilities& capabilities, task_group& jobs, const stop_token& stop_token_value) :
    worker_(runtime.worker()),
    runtime_(runtime),
    capabilities_(capabilities),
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

post_status web_worker_dispatch::post(function_ref<job_type()> prepare, completion_type* tracked) {
    const auto status = worker_.post_factory([this, prepare, tracked]() -> move_only_function<void()> {
        if (tracked) {
            *tracked = std::make_shared<root_result_state<void>>(worker_);
        }
        auto runner = [this, work = run(admitted_job(*this, prepare(), tracked ? *tracked : nullptr))]() mutable {
            // Closing admission drains queued work but cannot create new
            // borrowers of the server's retiring capabilities.
            if (worker_.accepting() && !stop_token_.stop_requested()) {
                jobs_.spawn(std::move(work));
            }
        };
        static_assert(move_only_function_fits_inline<decltype(runner)>);
        return runner;
    });
    switch (status) {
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
    return status;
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

task<void> web_worker_dispatch::run(admitted_job job) {
    auto& dispatch = job.dispatch_;
    std::exception_ptr failure;
    try {
        const auto& capabilities = dispatch.capabilities_;
        const auto clients = capabilities.client_registries();
        web_worker_context context(dispatch.worker_, clients, capabilities.worker_states(), dispatch.stop_token_, capabilities.app_env());
        co_await job.callback_(context);
    } catch (...) {
        failure = std::current_exception();
    }
    dispatch.completed_.fetch_add(1, std::memory_order_relaxed);
    if (failure) {
        dispatch.failed_count_.fetch_add(1, std::memory_order_relaxed);
    }
    job.retire();
    if (job.completion_) {
        if (failure) {
            job.completion_->complete_failure(std::move(failure));
        } else {
            job.completion_->complete_success();
        }
    } else if (failure) {
        (void)dispatch.runtime_.fail(std::move(failure));
    }
}

web_worker_runtime::web_worker_runtime(const validated_http_server_configuration& configuration, const compiled_route_plan* plan, worker_capability_definitions capabilities, std::shared_ptr<static_root_publisher_state> refresh, blocking_pool* pool, std::size_t worker_index
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    http3_worker_placement http3_placement
#endif
    ) :
    web_worker_runtime(configuration.listeners(), plan, std::move(capabilities), std::move(refresh), configuration.options(), pool, worker_index
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        http3_placement
#endif
    ) {
}

web_worker_runtime::web_worker_runtime(std::span<const http_server_listener_definition> listeners, const compiled_route_plan* plan, worker_capability_definitions capabilities, std::shared_ptr<static_root_publisher_state> refresh, http_server_options validated_options, blocking_pool* pool, std::size_t worker_index
#if defined(RUVIA_ENABLE_HTTP3)
    ,
    http3_worker_placement http3_placement
#endif
    ) :
    runtime_({.queue_capacity_ = validated_options.worker_queue_capacity_, .io_policy_ = ruvia::worker_io_policy::single_owner, .blocking_pool_ = pool}),
    io_context_(asio_context(runtime_)),
    stop_signal_(runtime_.worker()),
    initial_plan_(plan),
    initial_capabilities_(std::move(capabilities)),
    inbound_budget_(validated_options.server_.max_inbound_buffer_bytes_per_worker_),
    background_tasks_(runtime_.worker()),
    options_(std::move(validated_options)),
    loop_stop_(runtime_.worker().on_stop([this]() -> task<void> {
        stop_service_on_context();
        co_return;
    })),
    capabilities_(runtime_.worker(), options_),
    connections_(io_context_, runtime_.worker(), routes_, capabilities_, options_, stop_token_, worker_state_, background_tasks_, listeners,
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
            [this, refresh = std::move(refresh)] {
        if (refresh) {
            background_tasks_.spawn(static_root_publisher_state::run_periodic(refresh, runtime_.worker(), stop_token_));
        }
        connections_.open_admission();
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
            connections_.prepare(initial_plan_);
            co_await capabilities_.start(std::move(initial_capabilities_));
            if (!stop_token_.stop_requested()) {
                capabilities_.activate_retained_io();
            }
            // Ignored once stopping: core has already aborted the barrier.
            runtime_.mark_ready();
        }
    } catch (const std::system_error& error) {
        // Closing a pending connect is expected. An independent startup
        // failure must still reach run(), even when stop won the race.
        if (!stop_token_.stop_requested() || !startup_cancelled(error.code())) {
            (void)runtime_.fail(std::current_exception());
        }
    } catch (...) {
        (void)runtime_.fail(std::current_exception());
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
    routes_.reset();
    runtime_.finalize();
}

}  // namespace ruvia::detail
