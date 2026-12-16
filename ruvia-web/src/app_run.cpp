#include <algorithm>
#include <csignal>
#include <cstddef>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/signal_set.hpp>

#include "app_state.h"
#include "route_table.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/controller.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_server.h"
#include "ruvia/worker_runtime.h"
#include "server_listener.h"
#include "server_options.h"
#include "static_root_index.h"
#include "static_root_publisher.h"
#include "web_worker_runtime.h"
#include "worker_capabilities.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "windows_acceptor.h"
#endif

namespace ruvia {

namespace {

void add_shutdown_signals(asio::signal_set& signals) {
    signals.add(SIGINT);
    signals.add(SIGTERM);
#if defined(SIGBREAK)
    signals.add(SIGBREAK);
#endif
}

void invoke_stop_hooks(detail::app_state& state_value) noexcept {
    for (auto& hook : state_value.on_stop_hooks_) {
        try {
            (*hook)();
        } catch (...) {
            ruvia::report_unhandled_failure("app stop hook", std::current_exception());
        }
    }
}

// Process shutdown signals for one run, on their own core runtime. The first
// signal restores the default disposition and requests the application's
// stop, so a repeated signal is not swallowed while the stop drains -- or
// while a slow startup hook still runs, before the stop can take effect.
class shutdown_signal_listener final {
public:
    explicit shutdown_signal_listener(application& owner) :
        runtime_({.queue_capacity_ = 1, .io_policy_ = worker_io_policy::single_owner}),
        signals_(asio_context(runtime_)) {
        runtime_.configure({
            .stop_admission_ =
                [this]() noexcept {
            std::error_code ignored;
            signals_.clear(ignored);
            signals_.cancel(ignored);
            runtime_.finalize();
        },
            .failure_ = [&owner](std::exception_ptr) noexcept {
            owner.request_stop();
        },
        });
        // A failed registration or thread start must join the runtime while
        // signals_ is alive: its stop hook still clears and cancels the set,
        // and member unwinding would destroy signals_ before runtime_.
        try {
            add_shutdown_signals(signals_);
            signals_.async_wait([this, &owner](const std::error_code& ec, int) {
                if (!ec) {
                    std::error_code ignored;
                    signals_.clear(ignored);
                    owner.request_stop();
                }
            });
            // Nothing else can reach this freshly built runtime, so no stop
            // can precede its launch.
            (void)runtime_.start();
        } catch (...) {
            stop();
            throw;
        }
    }

    ~shutdown_signal_listener() {
        stop();
    }

    shutdown_signal_listener(const shutdown_signal_listener&) = delete;
    shutdown_signal_listener& operator=(const shutdown_signal_listener&) = delete;

    void stop() noexcept {
        runtime_.request_stop();
        runtime_.join();
    }

    [[nodiscard]] std::exception_ptr failure() noexcept {
        return runtime_.observe_failure();
    }

private:
    worker_runtime runtime_;
    asio::signal_set signals_;
};

class app_run_coordinator final {
public:
    app_run_coordinator(application& owner_value, detail::app_state& state_value) :
        owner_(owner_value),
        state_(state_value) {}

    void run() {
        begin_run();

        try {
            build_and_publish_runtime();
        } catch (...) {
            // Rethrown to the run() caller, who owns reporting it.
            complete_unpublished_run();
            throw;
        }

        auto& group = state_.runtime_->group_;
        std::exception_ptr primary_failure;
        try {
            if (!stop_requested()) {
                start_signal_handling();
                // Two-phase start: every worker is ready (and on Windows the
                // acceptor holds every listener) before hooks; nothing
                // accepts until every hook has succeeded.
                bool started = group.start();
#if defined(_WIN32)
                started = started && state_.runtime_->acceptor_->start();
#endif
                if (started) {
                    publish_ready_workers();
                    run_start_hooks();
                    bool serving = !stop_requested() && group.serve();
#if defined(_WIN32)
                    serving = serving && state_.runtime_->acceptor_->serve();
#endif
                    if (serving) {
                        wait_for_stop();
                    }
                }
            }
        } catch (...) {
            primary_failure = std::current_exception();
            owner_.request_stop();
        }

        stop_signal_handling();
        // Direct disconnect, with no drain phase: admission stops, then every
        // worker's stop closes all of its connections at once. Stop hooks run
        // after admission closes and before any worker is finalized.
#if defined(_WIN32)
        auto& acceptor = *state_.runtime_->acceptor_;
        acceptor.stop_admission();
#endif
        group.request_stop();
        invoke_stop_hooks(state_);
        // The rethrown failure is chosen before the group reports the member
        // failures it supersedes, so the library reports no failure twice and
        // never the rethrown one, whose reporting belongs to the run() caller.
        const auto signal_failure = signals_.has_value() ? signals_->failure() : nullptr;
        auto rethrown = group.join(primary_failure != nullptr ? primary_failure : signal_failure);
#if defined(_WIN32)
        // The workers sent their last datagrams (QUIC CONNECTION_CLOSE)
        // through the acceptor until they joined; only now do its sockets close.
        acceptor.request_stop();
        acceptor.join();
        const auto acceptor_failure = acceptor.failure();
        if (rethrown == nullptr) {
            rethrown = acceptor_failure;
        }
#endif
        retire_runtime();
        if (signal_failure != nullptr && !ruvia::equivalent_failures(signal_failure, rethrown)) {
            ruvia::report_unhandled_failure("app signal handling", signal_failure);
        }
#if defined(_WIN32)
        if (acceptor_failure != nullptr && !ruvia::equivalent_failures(acceptor_failure, rethrown)) {
            ruvia::report_unhandled_failure("app acceptor", acceptor_failure);
        }
#endif
        if (rethrown != nullptr) {
            std::rethrow_exception(rethrown);
        }
    }

private:
    void begin_run() {
        std::lock_guard lock(state_.mutex_);
        detail::ensure_app_not_running(state_.lifecycle_.active(), "app is already running");
        if (!state_.lifecycle_.begin_run()) {
            std::terminate();
        }
    }

    struct compiled_runtime_routes final {
        std::vector<detail::controller_registrar> registrars_;
        detail::controller_store first_controllers_;
    };

    void load_staged_listeners() {
        // run() is the blocking host boundary; credential I/O belongs here,
        // before worker threads exist, never in the configuration setter.
        if (state_.staged_listeners_.empty()) {
            return;
        }
        auto inputs = std::exchange(state_.staged_listeners_, {});
        std::vector<detail::http_server_listener_definition> newly_loaded;
        for (auto& input : inputs) {
            auto listeners = input->load();
            detail::check_listener_endpoint_conflict(state_.listeners_, listeners);
            detail::check_listener_endpoint_conflict(newly_loaded, listeners);
            for (auto& listener : listeners) {
                newly_loaded.push_back(std::move(listener));
            }
        }
        state_.listeners_.reserve(state_.listeners_.size() + newly_loaded.size());
        for (auto& listener : newly_loaded) {
            state_.listeners_.push_back(std::make_unique<detail::http_server_listener_definition>(std::move(listener)));
        }
    }

    [[nodiscard]] detail::validated_http_server_configuration prepare_runtime_options_and_services(detail::app_runtime_graph& runtime) {
        runtime.routes_enabled_ = std::ranges::any_of(state_.listeners_, [](const auto& listener) noexcept {
            return detail::listener_uses_routes(*listener);
        });
        auto prepared_options = state_.options_;
        prepared_options.env_ = &state_.env_;
        prepared_options.rate_limit_ = state_.configuration_.rate_limit();
        prepared_options.failure_ = detail::worker_failure_sink{
            .target_ = &owner_,
            .invoke_ = [](void* target, const std::exception_ptr&) noexcept {
            static_cast<application*>(target)->request_stop();
        },
        };

        if (state_.document_root_config_.has_value()) {
            const auto& document_root = *state_.document_root_config_;
            // Periodic refresh reads the filesystem on the blocking pool.
            if (document_root.refresh_interval_.has_value() && !state_.blocking_pool_.has_value()) {
                throw std::invalid_argument("document root refresh cannot run while the blocking pool is disabled");
            }
            // Precompressed variants are negotiated by the compression policy,
            // so without it the refresher never builds them.
            const auto precompression = prepared_options.compression_.has_value() ? document_root.precompression_ : detail::static_root_precompression_options{};
            runtime.document_root_ = std::make_unique<detail::static_root_publisher>(document_root.root_, document_root.static_options_, document_root.refresh_interval_, precompression, document_root.resident_, state_.options_.worker_count_);
            prepared_options.document_root_ = detail::http_server_options::document_root_state::refreshing(*runtime.document_root_);
        }
        if (state_.blocking_pool_.has_value()) {
            runtime.blocking_pool_ = std::make_unique<blocking_pool>(*state_.blocking_pool_);
        }

        std::vector<detail::http_server_listener_definition> configured_listeners;
        configured_listeners.reserve(state_.listeners_.size());
        for (const auto& listener : state_.listeners_) {
            configured_listeners.push_back(listener->clone());
        }
        auto validated_configuration = detail::validate_http_server_configuration(configured_listeners, std::move(prepared_options));
        // Workers number the listeners, and their HTTP/3 services, in this order.
        runtime.listener_slots_.reserve(validated_configuration.listeners().size());
        for (const auto& listener : validated_configuration.listeners()) {
            runtime.listener_slots_.emplace_back(listener.endpoint_);
        }
        runtime.http3_slot_count_ = detail::count_http3_slots(validated_configuration.listeners());
        runtime.tls_key_origin_ = validated_configuration.tls_key_origin();
        return validated_configuration;
    }

    [[nodiscard]] compiled_runtime_routes compile_runtime_routes(detail::app_runtime_graph& runtime) {
        // Non-routed listeners borrow an explicitly empty plan: unused global
        // controllers, routes and middleware must neither be sealed nor built.
        std::vector<detail::controller_registrar> registrars;
        if (runtime.routes_enabled_) {
            registrars = detail::seal_controller_registrars();
        }
        detail::controller_store first_controllers(registrars);
        if (runtime.routes_enabled_) {
            runtime.route_plan_ = detail::compile_route_plan(registrars, first_controllers, state_.configuration_);
        } else {
            runtime.route_plan_ = std::make_unique<detail::compiled_route_plan>();
        }
        return {std::move(registrars), std::move(first_controllers)};
    }

    void build_workers_and_acceptors(detail::app_runtime_graph& runtime, const detail::validated_http_server_configuration& validated_configuration, compiled_runtime_routes& compiled_routes) {
#if defined(RUVIA_ENABLE_HTTP3)
        if (runtime.http3_slot_count_ > 0) {
            runtime.http3_directory_ = std::make_unique<detail::http3_worker_directory>(state_.options_.worker_count_);
        }
#endif
#if defined(_WIN32)
        runtime.acceptor_ = std::make_unique<detail::windows_acceptor>(validated_configuration.listeners(), state_.options_.worker_count_,
#if defined(RUVIA_ENABLE_HTTP3)
            runtime.http3_directory_.get(),
#endif
            validated_configuration.options().failure_);
#endif
        runtime.workers_.reserve(state_.options_.worker_count_);
        for (std::size_t i = 0; i < state_.options_.worker_count_; ++i) {
            auto controllers = i == 0 ? std::move(compiled_routes.first_controllers_) : detail::controller_store(compiled_routes.registrars_);
            auto routes_value = std::make_unique<detail::route_table>(*runtime.route_plan_, controllers);
            const detail::worker_capability_definitions capabilities{
                .extensions_ = std::span<const worker_capability_extension>(state_.capability_extensions_),
                .worker_states_ = state_.configuration_.worker_states(),
                .http_clients_ = std::span<const detail::http_client_definition_type>(state_.http_clients_),
            };
#if defined(RUVIA_ENABLE_HTTP3)
            auto worker_value = std::make_unique<detail::web_worker_runtime>(validated_configuration, *routes_value, capabilities, runtime.blocking_pool_.get(), i,
                detail::http3_worker_placement{
                    .directory_ = runtime.http3_directory_.get(),
                    .worker_index_ = i,
#if defined(_WIN32)
                    .acceptor_ = runtime.acceptor_.get(),
#endif
                });
            if (runtime.http3_directory_ != nullptr) {
                runtime.http3_directory_->bind_worker(i, worker_value->runtime().worker());
            }
#else
            auto worker_value = std::make_unique<detail::web_worker_runtime>(validated_configuration, *routes_value, capabilities, runtime.blocking_pool_.get(), i);
#endif
#if defined(_WIN32)
            runtime.acceptor_->bind_worker(i, worker_value->acceptor_target());
#endif
            runtime.workers_.emplace_back(std::move(controllers), std::move(routes_value), std::move(worker_value));
        }

        for (auto& slot : runtime.workers_) {
            runtime.group_.add(slot.runtime_->runtime());
        }
    }

    void build_and_publish_runtime() {
        load_staged_listeners();
        auto runtime = std::make_unique<detail::app_runtime_graph>();
        const auto validated_configuration = prepare_runtime_options_and_services(*runtime);
        auto compiled_routes = compile_runtime_routes(*runtime);
        build_workers_and_acceptors(*runtime, validated_configuration, compiled_routes);

        std::lock_guard lock(state_.mutex_);
        state_.runtime_ = std::move(runtime);
        if (!state_.lifecycle_.publish_runtime() && !state_.lifecycle_.stop_requested()) {
            std::terminate();
        }
    }

    void complete_unpublished_run() noexcept {
        release_inherited_listener_sockets();
        std::lock_guard lock(state_.mutex_);
        if (state_.runtime_ != nullptr) {
            std::terminate();
        }
        state_.lifecycle_.complete_run();
    }

    // The run consumed every inherited listener socket, whatever its outcome,
    // so later runs bind; unclaimed ones close with their last owner. Only
    // the run() owner touches the stored listeners while the app is neither
    // stopped nor running.
    void release_inherited_listener_sockets() noexcept {
        for (auto& listener : state_.listeners_) {
            listener->inherited_sockets_.reset();
        }
    }

    [[nodiscard]] bool stop_requested() const {
        std::lock_guard lock(state_.mutex_);
        return state_.lifecycle_.stop_requested();
    }

    void start_signal_handling() {
        if (state_.process_signal_handlers_ == process_signal_handler_policy::install) {
            signals_.emplace(owner_);
        }
    }

    void publish_ready_workers() {
        std::lock_guard lock(state_.mutex_);
        state_.runtime_->workers_ready_ = true;
    }

    void run_start_hooks() {
        for (auto& hook : state_.on_start_hooks_) {
            if (stop_requested()) {
                return;
            }
            (*hook)();
        }
    }

    void wait_for_stop() {
        std::unique_lock lock(state_.mutex_);
        if (!state_.lifecycle_.mark_running()) {
            return;
        }
        state_.lifecycle_changed_.wait(lock, [this] {
            return state_.lifecycle_.stop_requested();
        });
    }

    void stop_signal_handling() noexcept {
        if (signals_.has_value()) {
            signals_->stop();
        }
    }

    void retire_runtime() noexcept {
        std::unique_ptr<detail::app_runtime_graph> retired;
        {
            // run()/request_stop() remain synchronous main-thread lifecycle drivers.
            // Controls suspend their callers; only this owner waits to retire
            // their borrowed runtime and frozen configuration after joining.
            std::unique_lock lock(state_.mutex_);
            state_.lifecycle_changed_.wait(lock, [this] {
                return state_.runtime_controls_ == 0;
            });
            retired = std::move(state_.runtime_);
        }
        retired.reset();
        release_inherited_listener_sockets();
        {
            std::lock_guard lock(state_.mutex_);
            state_.lifecycle_.complete_run();
        }
    }

    application& owner_;
    detail::app_state& state_;
    // Constructed only for process_signal_handler_policy::install.
    std::optional<shutdown_signal_listener> signals_;
};

}  // namespace

void application::run() & {
    app_run_coordinator(*this, *state_).run();
}

void detail::request_runtime_stop(app_runtime_graph& runtime) noexcept {
    runtime.group_.request_stop();
#if defined(_WIN32)
    runtime.acceptor_->request_stop();
#endif
}

}  // namespace ruvia
