#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/detail/route_registration.h"
#include "ruvia/dispatch_configuration.h"
#include "ruvia/env.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_error.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/move_only_function.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/request_stream.h"
#include "ruvia/routes.h"
#include "ruvia/server_connection.h"
#include "ruvia/server_observation.h"
#include "ruvia/static_root.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/web_worker.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

namespace detail {

struct app_state;

[[nodiscard]] std::size_t default_application_worker_count() noexcept;

}  // namespace detail

enum class process_signal_handler_policy : std::uint8_t {
    external_owner,
    install,
};

// The workers application::run() owns. Standalone hosts (http_server,
// http_server_group) run on the caller's event loops and have no counterpart.
struct application_worker_config final {
    // Business workers, each with its own event loop; a connection stays on
    // the worker that adopted it. POSIX workers accept on their own event
    // loops using SO_REUSEPORT, with a shared TCP accept queue on macOS. On
    // Windows one acceptor thread per application owns every listener
    // exclusively (SO_EXCLUSIVEADDRUSE) and hands each accepted socket to the
    // business worker holding the fewest connections; a socket that worker's
    // queue cannot admit is closed and counted in connections_refused_.
    std::size_t worker_count_{detail::default_application_worker_count()};
    // install: run() installs SIGINT/SIGTERM handlers that call request_stop().
    process_signal_handler_policy process_signal_handlers_{process_signal_handler_policy::external_owner};
    // Bound of each worker's cross-thread job queue.
    std::size_t worker_queue_capacity_{1024};
};

// A self-contained startup/shutdown callback, invoked on the application::run() caller.
// on_start runs after worker initialization, before TCP admission. on_stop
// runs after admission closes, before runtime join (including start-hook failure
// or cancellation). A self-contained callable is owned by the hook value;
// references captured by that callable must still
// outlive the registered hook. Invoking an empty hook is a programming error
// and throws std::logic_error.
// 空函数指针与目标析构重入的契约同 access_log_callback。
using app_hook = move_only_function<void()>;
// A background coroutine launched on an application worker after start hooks
// succeed and before TCP admission begins. It receives web_worker_context&
// (accessing worker DB/Redis/HTTP clients, env(), worker_state<T>(), and
// stop_token()) and is joined automatically during shutdown.
using app_background_task = move_only_function<task<void>(web_worker_context&)>;

// Runtime listener controls (add_listener(), remove_listener(), ...) are the
// listener_controls members; they require a running app, and listeners they
// add or remove stay so for later run()s. stats() is all zero before run()
// starts the workers and after it returns, and is safe from a stop hook.
// Middleware, worker state, fallback handlers and the rate limit are the
// dispatch_configuration members; they require a stopped app.
class application final : public listener_controls, public dispatch_configuration<application> {
public:
    [[nodiscard]] const ruvia::env& env() const& noexcept RUVIA_LIFETIMEBOUND;
    const ruvia::env& env() const&& = delete;
    application& load_dotenv(dotenv_options options = {}) & RUVIA_LIFETIMEBOUND;
    application& load_dotenv(const std::filesystem::path& path, dotenv_options options = {}) & RUVIA_LIFETIMEBOUND;
    // Assembles domain route declarations (`void(ruvia::routes&)`) into this
    // application before run(). Callable multiple times to compose route
    // modules; clear_routes() drops previously registered routes while stopped.
    template <detail::route_configurator_callable fn_type>
    application& routes(fn_type&& configure) & RUVIA_LIFETIMEBOUND {
        auto&& ref = configure;
        return apply_routes(detail::bind_route_configurator(ref));
    }
    application& clear_routes() & RUVIA_LIFETIMEBOUND;
    // Validated as one unit; a stopped app only, like every setter below.
    application& set_workers(application_worker_config config) & RUVIA_LIFETIMEBOUND;
    application& set_server_config(server_config config) & RUVIA_LIFETIMEBOUND;
    // Owns configuration without reading credential files. run() loads and
    // validates TLS credentials before starting workers; loading failure
    // propagates there. append_listener(config) appends one staged listener;
    // set_listeners() atomically replaces all staged/loaded listeners;
    // clear_listeners() clears them (cleansing secrets and closing unconsumed inherited sockets).
    application& append_listener(listen_config config) & RUVIA_LIFETIMEBOUND;
    application& set_listeners(argument_list<listen_config> configs) & RUVIA_LIFETIMEBOUND;
    application& clear_listeners() & RUVIA_LIFETIMEBOUND;
    application& set_static_root(static_root_publisher_config config) & RUVIA_LIFETIMEBOUND;
    application& clear_static_root() & RUVIA_LIFETIMEBOUND;
    // Configures the process-wide ordinary-thread pool every worker's event
    // loop borrows for worker_services_access::run_blocking(), file reads, large
    // buffered-response compression, static-root refreshes and the DNS
    // lookups of registered clients. It is enabled by default with bounded
    // CPU-based sizing; disable_blocking_pool() explicitly disables it: run_blocking() then
    // reports blocking_status::unavailable, buffered responses above
    // sync_bytes_ stay identity (or 406 when identity is refused), a file
    // response is answered with 503 before its head instead of blocking a
    // worker on file I/O, and run() fails for a static root or for a
    // registered client whose host is not an IP literal. On
    // Windows plain TCP a single file range above 16 KiB still leaves through
    // TransmitFile, which needs no pool. run() starts the threads before the
    // first request; after workers stop, running callables are not awaited and
    // may finish on the pool's detached state.
    application& set_blocking_pool(blocking_pool_options config) & RUVIA_LIFETIMEBOUND;
    application& disable_blocking_pool() & RUVIA_LIFETIMEBOUND;
    // Peers whose forwarding headers name the real client. Accepts addresses
    // and CIDR blocks ("10.0.0.0/8", "2001:db8::/32", "127.0.0.1"); a malformed
    // entry throws std::invalid_argument at configuration time rather than
    // silently trusting nothing.
    //
    // Empty by default, and that default is the safe one: X-Forwarded-For is
    // client-controlled, so believing it from an arbitrary peer would let any
    // caller pick its own rate-limit key and claim a secure scheme. Configure
    // this ONLY with the addresses of proxies you operate. The client is the
    // last untrusted hop in the forwarding list, not the leftmost value the
    // caller can prepend. A hop that names no IP address (no RFC 7239 `for`,
    // `unknown`, an obfuscated name) ends the walk without naming a client:
    // client() is then the nearest trusted address after it, or remote().
    application& set_trusted_proxies(trusted_proxy_config config) & RUVIA_LIFETIMEBOUND;
    application& clear_trusted_proxies() & RUVIA_LIFETIMEBOUND;
    // Replaces the whole host callback set (see http_server_callbacks); empty
    // members clear. Stopped app only (std::logic_error while running). The
    // previous set is destroyed after releasing the application configuration
    // lock, so a target's destructor may call request_stop() or query app state. A
    // service that needs an absent request_stream_ or connection_
    // fails run() with std::invalid_argument.
    application& set_callbacks(http_server_callbacks callbacks) & RUVIA_LIFETIMEBOUND;
    // Runs on the run() caller after worker capabilities are ready, before
    // TCP admission. All hooks must succeed before serving; failure or a
    // stop request rolls back startup. Ready workers can execute posted jobs.
    application& add_start_hook(app_hook hook) & RUVIA_LIFETIMEBOUND;
    // Runs on the run() caller once every worker was told to stop -- admission
    // closed and its connections closing, with handlers possibly still
    // unwinding -- before runtime join. Also runs when published startup is
    // cancelled or a start hook fails. A hook must not throw: a failure is
    // reported, not rethrown.
    application& add_stop_hook(app_hook hook) & RUVIA_LIFETIMEBOUND;
    // Clearing retires the old hooks after releasing the application
    // configuration lock, as set_callbacks() does.
    application& clear_start_hooks() & RUVIA_LIFETIMEBOUND;
    application& clear_stop_hooks() & RUVIA_LIFETIMEBOUND;
    // Registers a long-lived coroutine task launched on an application worker
    // after start hooks succeed. Stopped via ctx.stop_token() and joined on
    // shutdown. Stopped app only (std::logic_error while running).
    application& add_background_task(app_background_task task) & RUVIA_LIFETIMEBOUND;
    application& clear_background_tasks() & RUVIA_LIFETIMEBOUND;
    void require_stopped(const char* running_message = "cannot configure capability while app is running") const;
    // An immutable snapshot, privately editable by the caller. Publication
    // fails without overwriting another writer's intervening registration.
    [[nodiscard]] worker_capability_catalog capabilities() const;
    [[nodiscard]] bool try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) &;
    // The app's start + wait: binds and serves until request_stop(), then returns
    // after every worker retired (a host's start() then shutdown()). May run again
    // after it returns. The first preparation, startup, or worker failure is
    // rethrown to the caller, who is responsible for printing it; run() does
    // not report it. Failures it supersedes are reported to stderr, with
    // equivalent worker failures collapsed into one line with their count.
    void run() &;
    // Safe from any thread. A request_stop() issued while the app is not running is
    // kept for the next run(), which then returns without serving. A stop
    // during startup rolls it back at once. A serving app stops by direct
    // disconnect, with no drain phase: admission stops (pending accepts and
    // QUIC receives are cancelled), then every connection is closed at once
    // -- HTTP/1, HTTP/2, WebSocket and tunnel sockets close without a final
    // response, GOAWAY or close handshake, and each HTTP/3 connection sends
    // CONNECTION_CLOSE(H3_NO_ERROR) -- and handlers observe their stop token
    // (context::stop_token()); then worker I/O stops before background
    // operations are joined.
    void request_stop() & noexcept;
    // The blocking pool's counters, or all zero when no pool is configured or
    // the app is not running. Queue depth and the rejected count are what a
    // deployment sizes thread_count/queue_capacity from. Safe from any thread.
    [[nodiscard]] ::ruvia::blocking_pool_stats blocking_pool_stats() const;
    // Worker handles, published once every worker is ready (before on_start
    // hooks run) and until run() returns. Empty or invalid otherwise.
    [[nodiscard]] std::vector<web_worker_ref> worker_refs() const;
    [[nodiscard]] web_worker_ref worker_for(std::uint64_t key) const;
    [[nodiscard]] web_worker_ref worker_for(std::string_view key) const;

private:
    friend application& app();
    friend class dispatch_configuration<application>;

    // The dispatch_configuration guard: the app lock, and a stopped app.
    application& apply_routes(route_configurator configure) &;
    void edit_configuration(function_ref<void(detail::app_configuration&)> edit);

    struct activation;
    static application& instance();
    application();
    ~application();

    application(const application&) = delete;
    application& operator=(const application&) = delete;

    std::shared_ptr<detail::app_state> state_;
};

application& app();

}  // namespace ruvia
