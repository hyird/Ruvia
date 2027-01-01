#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "capability/worker_capabilities.h"
#include "host/runtime_control.h"
#include "host/web_worker_runtime.h"
#include "routing/route_table.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/env.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_connection.h"
#include "ruvia/server_observation.h"
#include "ruvia/worker_runtime.h"
#include "server/listener/server_listener.h"
#include "server/server_options.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "server/http3/http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "server/listener/windows_acceptor.h"
#endif

// The application singleton's state: its configuration, lifecycle state
// machine and the runtime graph of one run.
namespace ruvia::detail {

void load_dotenv_unlocked(std::mutex& mutex, env& target, const std::filesystem::path* path, dotenv_options options, function_ref<void()> ensure_stopped);

enum class app_lifecycle_state : std::uint8_t {
    stopped,
    preparing,
    starting,
    running,
    stopping,
};

enum class app_stop_request : std::uint8_t {
    ignored,
    // Startup was in progress: the runtime stops at once, rolling it back.
    startup,
    // The app was serving: the run() owner stops admission, then the runtime.
    serving,
};

// application owns the mutex protecting this state machine. application::run() is the sole
// lifecycle owner; other threads may only request the monotonic transition to
// stopping. A stop requested while stopped is latched and consumed by the next run.
class app_lifecycle final {
public:
    [[nodiscard]] bool active() const noexcept {
        return state_ != app_lifecycle_state::stopped;
    }

    [[nodiscard]] bool stop_requested() const noexcept {
        return state_ == app_lifecycle_state::stopping;
    }

    // Serving, with no stop requested yet.
    [[nodiscard]] bool running() const noexcept {
        return state_ == app_lifecycle_state::running;
    }

    [[nodiscard]] bool begin_run() noexcept {
        if (state_ != app_lifecycle_state::stopped) {
            return false;
        }
        state_ = stop_pending_ ? app_lifecycle_state::stopping : app_lifecycle_state::preparing;
        stop_pending_ = false;
        return true;
    }

    [[nodiscard]] bool publish_runtime() noexcept {
        if (state_ != app_lifecycle_state::preparing) {
            return false;
        }
        state_ = app_lifecycle_state::starting;
        return true;
    }

    [[nodiscard]] bool mark_running() noexcept {
        if (state_ != app_lifecycle_state::starting) {
            return false;
        }
        state_ = app_lifecycle_state::running;
        return true;
    }

    [[nodiscard]] app_stop_request request_stop() noexcept {
        switch (state_) {
            case app_lifecycle_state::preparing:
            case app_lifecycle_state::starting:
                state_ = app_lifecycle_state::stopping;
                return app_stop_request::startup;
            case app_lifecycle_state::running:
                state_ = app_lifecycle_state::stopping;
                return app_stop_request::serving;
            case app_lifecycle_state::stopped:
                stop_pending_ = true;
                return app_stop_request::ignored;
            case app_lifecycle_state::stopping:
                return app_stop_request::ignored;
        }
        return app_stop_request::ignored;
    }

    void complete_run() noexcept {
        state_ = app_lifecycle_state::stopped;
    }

private:
    app_lifecycle_state state_{app_lifecycle_state::stopped};
    bool stop_pending_{};
};

struct app_runtime_graph;

// Persists across runs. Only the lifecycle owner can consume staged inputs;
// after publication the listener catalog changes through guarded controls.
struct application_config final {
    // Unloaded configuration owns paths, secrets and inherited sockets until
    // run() prepares it; runtime controls operate only on loaded definitions.
    std::vector<std::unique_ptr<owned_listen_configs>> staged_listeners_;
    listener_catalog listeners_;
    // Heap-stable: options_ borrows its members. Replaced whole by callbacks().
    callback_registration<http_server_callbacks> callbacks_;
    http_server_options options_{};
    process_signal_handler_policy process_signal_handlers_{process_signal_handler_policy::external_owner};
    app_configuration configuration_;
    std::optional<blocking_pool_options> blocking_pool_{std::in_place};
    std::vector<callback_registration<app_hook>> on_start_hooks_;
    std::vector<callback_registration<app_hook>> on_stop_hooks_;
    std::vector<callback_registration<app_background_task>> background_tasks_;
    env env_{env::from_process()};
};

class app_runtime_pin;
struct listener_run;

struct app_state final {
    app_state();
    ~app_state();

    [[nodiscard]] owned_listen_configs own_listener_configs(listen_config_source source);
    [[nodiscard]] http_server_stats stats();
    [[nodiscard]] app_runtime_pin pin_running_runtime(const char* message);
    [[nodiscard]] listener_catalog& catalog() noexcept {
        return config_.listeners_;
    }
    [[nodiscard]] bool backend_running() const;
    [[nodiscard]] listener_run listener_settings(const app_runtime_pin& pin) const noexcept;

    application_config config_;
    std::unique_ptr<app_runtime_graph> runtime_;

    mutable std::mutex mutex_;
    std::condition_variable lifecycle_changed_;
    app_lifecycle lifecycle_;
    // Controls never hold a mutex across suspension. The synchronous run()
    // owner keeps the published runtime and frozen configuration alive until
    // every queued or admitted control and every stop request in progress
    // has released its count.
    std::size_t runtime_controls_{};
};

inline void ensure_app_not_running(bool running, const char* message) {
    if (running) {
        throw std::logic_error(message);
    }
}

template <typename configure_type>
application& mutate_stopped_app(application& app, app_state& state_value, const char* running_message, configure_type&& configure) {
    std::lock_guard lock(state_value.mutex_);
    ensure_app_not_running(state_value.lifecycle_.active(), running_message);
    std::forward<configure_type>(configure)(state_value.config_);
    return app;
}

// The one stop chain for a published runtime: closes admission on the acceptor
// and every worker, synchronously running their stop callbacks on the calling
// thread. The caller must not hold app_state::mutex_ and must pin `runtime`
// through app_state::runtime_controls_; application::run owns retirement.
void request_runtime_stop(app_runtime_graph& runtime) noexcept;
[[nodiscard]] std::unique_ptr<app_runtime_graph> prepare_application_runtime(application& owner, application_config& config);

struct app_worker_slot final {
    explicit app_worker_slot(std::unique_ptr<web_worker_runtime> configured_runtime) :
        runtime_(std::move(configured_runtime)) {}

    app_worker_slot(app_worker_slot&&) noexcept = default;
    app_worker_slot& operator=(app_worker_slot&&) noexcept = default;
    app_worker_slot(const app_worker_slot&) = delete;
    app_worker_slot& operator=(const app_worker_slot&) = delete;

    std::unique_ptr<web_worker_runtime> runtime_;
};

struct app_runtime_graph final {
    app_runtime_graph() = default;

    listener_control controls_;

    // Declared before workers so it is destroyed after suspended worker tasks.
    std::unique_ptr<blocking_pool> blocking_pool_;
    // Prepared once per run, even when the first routed listener is added later.
    std::shared_ptr<static_root_publisher_state> static_root_;
    // Null until the first routed listener commits. Workers borrow this
    // immutable plan for the rest of the run, even after listener removal.
    compiled_route_plan_ptr_type route_plan_;
#if defined(RUVIA_ENABLE_HTTP3)
    // Hands QUIC datagrams to the worker that owns their connection; null
    // without an HTTP/3 listener. Declared before the workers and the
    // acceptor, whose queued hand-overs reference it.
    std::unique_ptr<http3_worker_directory> http3_directory_;
#endif
#if defined(_WIN32)
    // The one thread that owns every listener and hands sockets and datagrams
    // to the workers. Declared before them: they send their datagrams
    // through it until they joined, so it is destroyed after them.
    std::unique_ptr<windows_acceptor> acceptor_;
#endif
    std::vector<app_worker_slot> workers_;
    // The one lifecycle over every independently listening worker. It borrows
    // their core runtimes, so it is declared after them.
    worker_group group_;
    // Guarded by the application mutex. Worker handles are published only
    // once every worker is ready, so a posted job never meets a starting worker.
    bool workers_ready_{false};
    // Where every TLS listener's ticket key epochs start, so a listener
    // added while the run serves rotates with the others.
    std::chrono::steady_clock::time_point tls_key_origin_{};
};

}  // namespace ruvia::detail
