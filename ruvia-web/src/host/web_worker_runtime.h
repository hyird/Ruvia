#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include <asio/io_context.hpp>

#include "capability/worker_capabilities.h"
#include "context/context_access.h"
#include "context/response_coding_policy.h"
#include "file/static_root_publisher.h"
#include "routing/rate_limit.h"
#include "routing/route_table.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_server.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/web_worker.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_runtime.h"
#include "ruvia/worker_signal.h"
#include "server/connection/worker_connections.h"
#include "server/listener/server_listener.h"
#include "server/server_options.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "server/http3/http3_endpoint.h"
#endif

// One server worker's runtime and the endpoint behind its web_worker_ref.
namespace ruvia::detail {

// The endpoint behind every web_worker_ref. Core owns admission: posts go
// through worker_ref::post_payload and accepted jobs start only while that
// worker accepts and its stop token is clear. Started jobs run in the worker's
// task_group, which the server worker joins before retiring capabilities.
//
// Escaped handles share this object so their terminal queries (valid,
// accepting, id, stats) remain safe after the server is gone. The borrowed
// server state below is touched only by jobs started on the worker; core
// abandons every other accepted job without running it.
class web_worker_dispatch final {
public:
    using job_type = move_only_function<ruvia::task<void>(web_worker_context&)>;
    using completion_type = std::shared_ptr<root_result_state<void>>;

    web_worker_dispatch(ruvia::worker_runtime& runtime, worker_capabilities& capabilities, task_group& jobs, const stop_token& stop_token_value);

    web_worker_dispatch(const web_worker_dispatch&) = delete;
    web_worker_dispatch& operator=(const web_worker_dispatch&) = delete;

    [[nodiscard]] static web_worker_ref make_ref(std::shared_ptr<web_worker_dispatch> dispatch) noexcept;
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] bool accepting() const noexcept;
    [[nodiscard]] bool is_current() const noexcept;
    [[nodiscard]] worker_id id() const noexcept;
    [[nodiscard]] web_worker_post_result post(job_type job, completion_type* tracked = nullptr);
    [[nodiscard]] web_worker_stats stats() const noexcept;

    // Reconciles the outstanding reservation of an accepted job that core
    // destroys without running. Public only for the reservation deleter.
    void abandon() noexcept;

private:
    void start(job_type job, completion_type completion);
    [[nodiscard]] ruvia::task<void> run(job_type job, completion_type completion);

    // A stable copy: queries stay valid after the server's runtime is gone.
    worker_ref worker_;
    ruvia::worker_runtime& runtime_;
    worker_client_registry_view client_registries_;
    const worker_capabilities& capabilities_;
    const env* env_;
    task_group& jobs_;
    const stop_token& stop_token_;
    std::atomic_uint64_t accepted_{0};
    std::atomic_uint64_t queue_full_{0};
    std::atomic_uint64_t worker_stopping_{0};
    std::atomic_uint64_t completed_{0};
    std::atomic_uint64_t failed_count_{0};
    std::atomic_size_t outstanding_{0};
};

class validated_http_server_configuration;
class web_worker_dispatch;

// One server worker: its core worker_runtime plus the HTTP domain state that
// runtime's hooks compose. Core owns the generic lifecycle (launch, ready/serve
// barrier, stop admission, finalization, join, first failure); application
// sequences every independently listening worker through one core worker_group.
class web_worker_runtime final {
public:
    // `pool` is the application pool the worker's event loop borrows for
    // every offload and client host lookup; null when the application
    // disabled it. It must outlive the worker. `worker_index` is this
    // worker's position among the application's workers.
    web_worker_runtime(const validated_http_server_configuration& configuration, const compiled_route_plan& plan, bool multi_worker, worker_capability_definitions capabilities, blocking_pool* pool, std::size_t worker_index
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        http3_worker_placement http3_placement
#endif
    );
    ~web_worker_runtime();

    web_worker_runtime(const web_worker_runtime&) = delete;
    web_worker_runtime& operator=(const web_worker_runtime&) = delete;

    [[nodiscard]] ruvia::worker_runtime& runtime() & noexcept {
        return runtime_;
    }
    ruvia::worker_runtime& runtime() && = delete;
    [[nodiscard]] stop_token cancellation() const noexcept {
        return stop_token_;
    }
    // Safe from any thread, at any point in the lifecycle.
    [[nodiscard]] http_server_stats stats() const;
    [[nodiscard]] worker_connections& connections() & noexcept {
        return connections_;
    }
    [[nodiscard]] web_worker_ref web_worker() const;
    // Owner thread, before admitting this run's first routed listener.
    void adopt_runtime_routes(const compiled_route_plan& plan, bool multi_worker, bool needs_route_rate_limiter, std::size_t rate_limit_capacity);

private:
    web_worker_runtime(std::span<const http_server_listener_definition> listeners, const compiled_route_plan& plan, bool multi_worker, worker_capability_definitions capabilities, http_server_options validated_options, blocking_pool* pool, std::size_t worker_index
#if defined(RUVIA_ENABLE_HTTP3)
        ,
        http3_worker_placement http3_placement
#endif
    );

    void serve_on_context();
    void stop_service_on_context() noexcept;
    void stop_admission_on_context() noexcept;
    void finalize_on_context() noexcept;
    task<void> run_worker();
    ruvia::worker_runtime runtime_;
    asio::io_context& io_context_;
    worker_signal stop_signal_;
    stop_source stop_source_;
    stop_token stop_token_{stop_source_.token()};
    const compiled_route_plan& initial_plan_;
    bool multi_worker_{false};
    // Constructed and destroyed on this worker's own thread inside run_worker().
    controller_store controllers_;
    std::unique_ptr<route_table> routes_;
    // Every connection's inbound buffers charge this worker-wide budget.
    inbound_buffer_budget inbound_budget_;
    // Borrowed through options_.codecs_ by requests and connections, which
    // all end before it is destroyed.
    worker_codecs codecs_;
    task_group background_tasks_;
    http_server_worker_state worker_state_{http_server_worker_state::fresh};
    bool service_stopped_{false};
    http_server_options options_;
    static_root_runtime static_roots_;
    event_loop_stop_registration loop_stop_;
    worker_capabilities capabilities_;
    worker_connections connections_;
    // Shared only with escaped public handles: their terminal queries outlive
    // this worker. Jobs run in background_tasks_ and are joined by run_worker.
    std::shared_ptr<web_worker_dispatch> web_worker_dispatch_;
    // Atomic because stats() reads them from the caller's thread while this
    // worker updates them. Relaxed: they are counters, and publish nothing.
    std::atomic<std::size_t> worker_failures_{0};
};

}  // namespace ruvia::detail
