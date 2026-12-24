#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <variant>

#include "host/app_state.h"
#include "host/runtime_control.h"
#include "host/web_worker_runtime.h"
#include "routing/app_routes.h"
#include "routing/rate_limit.h"
#include "routing/route_table.h"
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/http_server.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "server/connection/worker_connections.h"
#include "server/listener/server_listener.h"
#include "server/listener/server_listener_backend.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "server/http3/http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "server/listener/windows_acceptor.h"
#endif

namespace ruvia {
namespace {

// The caller holds the application lock. Awaited controls may originate on
// any worker, including one of this run's own workers.
[[nodiscard]] detail::app_runtime_graph& running_runtime(detail::app_state& state_value, const char* not_running_message) {
    if (!state_value.lifecycle_.running() || state_value.runtime_ == nullptr) {
        throw std::logic_error(not_running_message);
    }
    return *state_value.runtime_;
}

class app_runtime_pin final {
public:
    [[nodiscard]] static app_runtime_pin require_running(const std::shared_ptr<detail::app_state>& state, const char* message) {
        std::lock_guard lock(state->mutex_);
        return app_runtime_pin(state, running_runtime(*state, message));
    }

    // Stats may sample a published runtime during startup and shutdown.
    [[nodiscard]] static app_runtime_pin try_acquire_for_stats(const std::shared_ptr<detail::app_state>& state) {
        std::lock_guard lock(state->mutex_);
        if (!state->runtime_) {
            return {};
        }
        return app_runtime_pin(state, *state->runtime_);
    }

    app_runtime_pin(app_runtime_pin&& other) noexcept :
        state_(std::move(other.state_)),
        runtime_(std::exchange(other.runtime_, nullptr)) {}
    ~app_runtime_pin() {
        if (state_ != nullptr) {
            std::lock_guard lock(state_->mutex_);
            --state_->runtime_controls_;
            state_->lifecycle_changed_.notify_all();
        }
    }
    app_runtime_pin(const app_runtime_pin&) = delete;
    app_runtime_pin& operator=(const app_runtime_pin&) = delete;
    app_runtime_pin& operator=(app_runtime_pin&&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept {
        return runtime_ != nullptr;
    }
    [[nodiscard]] detail::app_runtime_graph& runtime() const noexcept {
        return *runtime_;
    }
    [[nodiscard]] std::size_t worker_count() const noexcept {
        return runtime_->workers_.size();
    }
    [[nodiscard]] http_server_stats worker_stats(std::size_t index) const {
        return runtime_->workers_[index].runtime_->stats();
    }
    [[nodiscard]] detail::worker_connections& connections(std::size_t index) const noexcept {
        return runtime_->workers_[index].runtime_->connections();
    }
    [[nodiscard]] bool post_worker_control(std::size_t index, move_only_function<void()> command) const noexcept {
        return runtime_->workers_[index].runtime_->runtime().post_control(std::move(command));
    }
    [[nodiscard]] stop_token worker_stop_token(std::size_t index) const noexcept {
        return runtime_->workers_[index].runtime_->cancellation();
    }
#if defined(_WIN32)
    [[nodiscard]] detail::windows_acceptor& acceptor() const noexcept {
        return *runtime_->acceptor_;
    }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    [[nodiscard]] detail::http3_worker_directory* http3_directory() const noexcept {
        return runtime_->http3_directory_.get();
    }
#endif

private:
    app_runtime_pin() noexcept = default;
    // Both factories hold the application lock through acquisition.
    app_runtime_pin(const std::shared_ptr<detail::app_state>& state, detail::app_runtime_graph& runtime) noexcept :
        state_(state),
        runtime_(&runtime) {
        ++state_->runtime_controls_;
    }

    std::shared_ptr<detail::app_state> state_;
    detail::app_runtime_graph* runtime_{nullptr};
};

task<void> enable_runtime_routes(worker_ref caller, detail::app_runtime_graph& runtime, detail::prepared_routes& candidate) {
    return detail::run_worker_control_round(
        std::move(caller), runtime.workers_.size(),
        [&runtime, &candidate](std::size_t index) noexcept {
        auto& binding = candidate.bindings_[index];
        auto& worker = runtime.workers_[index];
        if (binding.limiter_) {
            worker.runtime_->adopt_route_rate_limiter(*binding.limiter_);
        }
        std::swap(worker.controllers_, binding.controllers_);
        worker.routes_->swap(*binding.routes_);
    },
        [&runtime](std::size_t index, move_only_function<void()> command) noexcept {
        return runtime.workers_[index].runtime_->runtime().post_control(std::move(command));
    },
        "the app began stopping before every worker adopted the routes",
        [&runtime, &candidate]() noexcept {
        // Retain both plans even if stopping makes some workers refuse adoption.
        // Once published, later additions reuse this run's compiled route ability,
        // including when binding the first routed listener subsequently fails.
        runtime.empty_route_plan_ = std::move(runtime.route_plan_);
        runtime.route_plan_ = std::move(candidate.plan_);
        runtime.routes_enabled_ = true;
    });
}

struct app_addition_candidate final {
    detail::listener_candidate listeners_;
    std::optional<detail::prepared_routes> routes_;
};

class app_listener_backend final : public detail::server_listener_backend<app_listener_backend>, public std::enable_shared_from_this<app_listener_backend> {
public:
    explicit app_listener_backend(std::shared_ptr<detail::app_state> state) noexcept :
        state_(std::move(state)) {}

private:
    friend class detail::server_listener_backend<app_listener_backend>;

    [[nodiscard]] detail::owned_listen_configs own_listener_configs(detail::listen_config_source source) {
        const auto owns_socket = [this](native_socket socket) noexcept {
            return detail::owns_stopped_app_listener_socket(*state_, socket);
        };
        return detail::own_listener_configs(state_->mutex_, source, owns_socket, http_dispatch::routes);
    }

    [[nodiscard]] http_server_stats stats() const {
        auto pin = app_runtime_pin::try_acquire_for_stats(state_);
        if (!pin) {
            return {};
        }
        auto total = aggregate_stats(pin);
        if (pin.runtime().document_root_) {
            total.document_root_refresh_failures_ = pin.runtime().document_root_->failures();
        }
        return total;
    }

    [[nodiscard]] detail::runtime_control_gate& control_gate() noexcept {
        return state_->runtime_control_gate_;
    }

    [[nodiscard]] app_runtime_pin pin_running_runtime(const char* not_running_message) const {
        return app_runtime_pin::require_running(state_, not_running_message);
    }

    [[nodiscard]] detail::listener_catalog& catalog() const noexcept {
        return state_->config_.listeners_;
    }

    [[nodiscard]] bool backend_running() const {
        std::lock_guard lock(state_->mutex_);
        return state_->lifecycle_.running();
    }

    [[nodiscard]] task<detail::listener_candidate> prepare_addition_candidate(const app_runtime_pin& pin, worker_ref caller, detail::owned_listen_configs input, bool) const {
        auto& runtime = pin.runtime();
        const auto worker_count = runtime.workers_.size();
        const auto key_origin = runtime.tls_key_origin_;
        const bool needs_routes = !runtime.routes_enabled_;
        const bool inexpensive = std::ranges::none_of(input.plans(), [needs_routes](const auto& plan) {
            const auto* dispatch = std::get_if<http_dispatch>(&plan.dispatch_);
            return plan.tls_ || (needs_routes && dispatch && *dispatch == http_dispatch::routes);
        });
        const detail::listener_validation_options validation{.worker_count_ = worker_count, .connection_ = static_cast<bool>(state_->config_.options_.connection_), .request_stream_ = static_cast<bool>(state_->config_.options_.request_stream_)};
        const bool observe_client_hello = static_cast<bool>(state_->config_.options_.tls_client_hello_);
        auto prepare = [state = state_, validation, key_origin, observe_client_hello, needs_routes, input = std::move(input)]() mutable {
            app_addition_candidate result;
            auto& entries = result.listeners_.entries_;
            entries = input.load();
            for (auto& entry : entries) {
                detail::validate_run_listener(entry.definition_, validation, key_origin);
            }
            result.listeners_.sessions_ = detail::prepare_listener_sessions(entries, validation.worker_count_, observe_client_hello);
            if (needs_routes && std::ranges::any_of(entries, detail::listener_uses_routes, &detail::listener_entry::definition_)) {
                result.routes_.emplace(detail::prepare_routes(state->config_.configuration_, validation.worker_count_, detail::route_preparation::first_listener));
            }
            return result;
        };
        // Pure plaintext additions need no file/PEM/route work and still work on
        // callers whose blocking pool is disabled.
        auto candidate = inexpensive ? prepare() : co_await detail::run_listener_control_blocking(caller, std::move(prepare));
        if (!backend_running()) {
            throw std::logic_error("listeners can be added only while the app is running");
        }
        if (candidate.routes_) {
            co_await enable_runtime_routes(std::move(caller), runtime, *candidate.routes_);
        }
#if defined(RUVIA_ENABLE_HTTP3)
        // The gate serializes directory creation, and the pin keeps the
        // directory alive through every worker and acceptor receipt.
        if (!runtime.http3_directory_ && std::ranges::any_of(candidate.listeners_.entries_, [](const auto& entry) {
            return entry.definition_.http3_.has_value();
        })) {
            auto directory = std::make_unique<detail::http3_worker_directory>(worker_count);
            for (std::size_t index = 0; index < worker_count; ++index) {
                directory->bind_worker(index, runtime.workers_[index].runtime_->runtime().worker());
            }
            runtime.http3_directory_ = std::move(directory);
        }
#endif
        co_return std::move(candidate.listeners_);
    }

    std::shared_ptr<detail::app_state> state_;
};

}  // namespace

std::shared_ptr<detail::listener_backend> detail::make_app_listener_backend(std::shared_ptr<detail::app_state> state) {
    return app_listener_backend::make_listener_backend(std::make_shared<app_listener_backend>(std::move(state)));
}

}  // namespace ruvia
