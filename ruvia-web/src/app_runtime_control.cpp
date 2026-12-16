#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

#include <asio/ip/tcp.hpp>

#include "app_state.h"
#include "connection_lifecycle.h"
#include "rate_limit.h"
#include "route_table.h"
#include "runtime_control.h"
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/http_server.h"
#include "ruvia/move_only_function.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/tls_config.h"
#include "ruvia/worker_ref.h"
#include "server_listener.h"
#include "server_listener_backend.h"
#include "tls_server.h"
#include "web_worker_runtime.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "windows_acceptor.h"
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

class active_app_control final {
public:
    active_app_control(std::shared_ptr<detail::app_state> state, const char* not_running) :
        state_(std::move(state)) {
        std::lock_guard lock(state_->mutex_);
        runtime_ = &running_runtime(*state_, not_running);
        ++state_->runtime_controls_;
    }
    active_app_control(active_app_control&& other) noexcept :
        state_(std::move(other.state_)),
        runtime_(std::exchange(other.runtime_, nullptr)) {}
    ~active_app_control() {
        if (state_ != nullptr) {
            std::lock_guard lock(state_->mutex_);
            --state_->runtime_controls_;
            state_->lifecycle_changed_.notify_all();
        }
    }
    active_app_control(const active_app_control&) = delete;
    active_app_control& operator=(const active_app_control&) = delete;
    active_app_control& operator=(active_app_control&&) = delete;
    [[nodiscard]] detail::app_runtime_graph& runtime() const noexcept {
        return *runtime_;
    }

private:
    std::shared_ptr<detail::app_state> state_;
    detail::app_runtime_graph* runtime_{nullptr};
};

class app_stats_pin final {
public:
    explicit app_stats_pin(std::shared_ptr<detail::app_state> state) :
        state_(std::move(state)) {
        std::lock_guard lock(state_->mutex_);
        if (!state_->runtime_) {
            state_.reset();
            return;
        }
        runtime_ = state_->runtime_.get();
        ++state_->runtime_controls_;
    }
    app_stats_pin(app_stats_pin&& other) noexcept :
        state_(std::move(other.state_)),
        runtime_(std::exchange(other.runtime_, nullptr)) {}
    ~app_stats_pin() {
        if (state_ != nullptr) {
            std::lock_guard lock(state_->mutex_);
            --state_->runtime_controls_;
            state_->lifecycle_changed_.notify_all();
        }
    }
    app_stats_pin(const app_stats_pin&) = delete;
    app_stats_pin& operator=(const app_stats_pin&) = delete;
    app_stats_pin& operator=(app_stats_pin&&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept {
        return runtime_ != nullptr;
    }
    [[nodiscard]] detail::app_runtime_graph& runtime() const noexcept {
        return *runtime_;
    }

private:
    std::shared_ptr<detail::app_state> state_;
    detail::app_runtime_graph* runtime_{nullptr};
};

// The stored definition of the listener serving `target`. The caller holds
// the application lock.
[[nodiscard]] std::size_t stored_listener_index(const detail::app_state& state_value, const asio::ip::tcp::endpoint& target) {
    for (std::size_t index = 0; index < state_value.listeners_.size(); ++index) {
        if (state_value.listeners_[index]->endpoint_ == target) {
            return index;
        }
    }
    throw std::invalid_argument("no listener serves this endpoint");
}

void ensure_new_stored_listener_endpoints(std::span<const std::unique_ptr<detail::http_server_listener_definition>> existing, std::span<const detail::http_server_listener_definition> added) {
    for (const auto& candidate : added) {
        for (const auto& listener : existing) {
            if (listener->endpoint_ == candidate.endpoint_) {
                throw std::invalid_argument("duplicate listener endpoint: " + candidate.endpoint_.address().to_string() + ":" + std::to_string(candidate.endpoint_.port()));
            }
            if (candidate.http3_.has_value() && listener->http3_.has_value() && listener->http3_->port_ == candidate.http3_->port_ && listener->endpoint_.address() == candidate.endpoint_.address()) {
                throw std::invalid_argument("duplicate HTTP/3 listen endpoint");
            }
        }
    }
}

// The slot every worker of the run serves `target` in. The caller holds the
// application lock, and the stored listeners name `target`.
[[nodiscard]] std::size_t runtime_listener_slot(const detail::app_runtime_graph& runtime, const asio::ip::tcp::endpoint& target) {
    for (std::size_t slot = 0; slot < runtime.listener_slots_.size(); ++slot) {
        if (runtime.listener_slots_[slot] == target) {
            return slot;
        }
    }
    throw std::logic_error("the running app serves no slot for a stored listener");
}

// A non-routed run materializes the same route plan and worker bindings as
// startup only when its first routed listener is requested. Every throwing
// step precedes adoption; owner controls replace the empty tables in place.
struct runtime_route_candidate final {
    detail::compiled_route_plan_ptr_type plan_;
    std::vector<detail::controller_store> controllers_;
    std::vector<std::unique_ptr<detail::route_table>> tables_;
    std::vector<std::unique_ptr<detail::rate_limiter>> rate_limiters_;
};

[[nodiscard]] runtime_route_candidate prepare_runtime_routes(const detail::app_state& state_value, std::size_t worker_count) {
    runtime_route_candidate result;
    const auto registrars = detail::seal_controller_registrars();
    auto& controllers = result.controllers_;
    auto& tables = result.tables_;
    auto& rate_limiters = result.rate_limiters_;
    controllers.reserve(worker_count);
    controllers.emplace_back(registrars);
    result.plan_ = detail::compile_route_plan(registrars, controllers.front(), state_value.configuration_);
    tables.reserve(worker_count);
    for (std::size_t index = 0; index < worker_count; ++index) {
        if (index != 0) {
            controllers.emplace_back(registrars);
        }
        tables.push_back(std::make_unique<detail::route_table>(*result.plan_, controllers.back()));
    }
    const auto& host_rate_limit = state_value.configuration_.rate_limit();
    if (tables.front()->has_route_rate_limit() && !host_rate_limit.has_value()) {
        rate_limiters.reserve(worker_count);
        for (std::size_t index = 0; index < worker_count; ++index) {
            rate_limiters.push_back(std::make_unique<detail::rate_limiter>(std::nullopt, detail::route_rate_limit_presence::present, default_rate_limit_capacity_per_worker));
        }
    }
    return result;
}

task<void> enable_runtime_routes(worker_ref caller, detail::app_runtime_graph& runtime, runtime_route_candidate& candidate) {
    detail::runtime_control_completion publication(caller);
    detail::listener_control_list controls;
    detail::build_worker_listener_controls(controls, runtime.workers_.size(), publication, [&runtime, &candidate](std::size_t index) noexcept {
        auto& controllers = candidate.controllers_;
        auto& tables = candidate.tables_;
        auto& rate_limiters = candidate.rate_limiters_;
        if (!rate_limiters.empty()) {
            runtime.workers_[index].runtime_->adopt_route_rate_limiter(*rate_limiters[index]);
        }
        std::swap(runtime.workers_[index].controllers_, controllers[index]);
        runtime.workers_[index].routes_->swap(*tables[index]);
    });
    // Retain both plans even if stopping makes some workers refuse adoption.
    // Once published, later additions reuse this run's compiled route ability,
    // including when binding the first routed listener subsequently fails.
    runtime.empty_route_plan_ = std::move(runtime.route_plan_);
    runtime.route_plan_ = std::move(candidate.plan_);
    runtime.routes_enabled_ = true;
    std::exception_ptr posting_failure;
    const bool posted = detail::dispatch_worker_listener_controls(controls, [&runtime](std::size_t index, move_only_function<void()> command) noexcept {
        return runtime.workers_[index].runtime_->runtime().post_control(std::move(command));
    }, posting_failure);
    co_await publication.wait();
    if (auto failure = detail::listener_control_round_failure(publication, posted, runtime.workers_.size(), "the app began stopping before every worker adopted the routes", posting_failure)) {
        std::rethrow_exception(failure);
    }
}

struct app_addition_candidate final {
    std::vector<detail::http_server_listener_definition> added_;
    std::vector<detail::http_server_listener_definition> prepared_;
    std::vector<std::vector<detail::prepared_http_server_session>> sessions_;
    std::optional<runtime_route_candidate> routes_;
};

class app_listener_backend final : public detail::server_listener_backend<app_listener_backend>, public std::enable_shared_from_this<app_listener_backend> {
public:
    explicit app_listener_backend(std::shared_ptr<detail::app_state> state) noexcept :
        state_(std::move(state)) {}

private:
    friend class detail::server_listener_backend<app_listener_backend>;

    [[nodiscard]] detail::owned_listen_configs own_listener_configs(detail::listen_config_source source) {
        std::vector<native_socket> unowned_sockets;
        unowned_sockets.reserve(detail::owned_listen_configs::count_inherited_sockets(source));
        bool repeated = false;
        {
            std::lock_guard lock(state_->mutex_);
            const auto owns_socket = [this](native_socket socket) noexcept {
                return detail::owns_stopped_app_listener_socket(*state_, socket);
            };
            repeated = detail::owned_listen_configs::scan_inherited_sockets(source, owns_socket, unowned_sockets);
        }
        if (repeated) {
            detail::owned_listen_configs::discard_rejected_source(source, unowned_sockets);
            throw std::invalid_argument("a listener socket was handed over twice");
        }
        detail::owned_listen_configs input;
        input.acquire_unowned(source);
        return input;
    }

    [[nodiscard]] std::shared_ptr<app_listener_backend> pin_backend() const noexcept {
        return std::const_pointer_cast<app_listener_backend>(shared_from_this());
    }

    [[nodiscard]] detail::runtime_control_gate& control_gate() noexcept {
        return state_->runtime_control_gate_;
    }

    [[nodiscard]] active_app_control pin_running_runtime(const char* not_running_message) const {
        return active_app_control(state_, not_running_message);
    }

    [[nodiscard]] app_stats_pin try_pin_stats_runtime() const {
        return app_stats_pin(state_);
    }

    [[nodiscard]] std::size_t stats_worker_count(const app_stats_pin& pin) const noexcept {
        return pin.runtime().workers_.size();
    }

    [[nodiscard]] http_server_stats worker_stats(const app_stats_pin& pin, std::size_t worker_index) const {
        return pin.runtime().workers_[worker_index].runtime_->stats();
    }

    void append_host_stats(const app_stats_pin& pin, http_server_stats& total) const {
#if defined(_WIN32)
        // The acceptor refuses and fails accepts before any worker sees them.
        total.connections_refused_ += pin.runtime().acceptor_->refused();
        total.accept_failures_ += pin.runtime().acceptor_->accept_failures();
#endif
        // One application-wide refresher owns the count; workers only adopt.
        if (pin.runtime().document_root_) {
            total.document_root_refresh_failures_ = pin.runtime().document_root_->failures();
        }
    }

    [[nodiscard]] std::size_t backend_worker_count(const active_app_control& pin) const noexcept {
        return pin.runtime().workers_.size();
    }

    [[nodiscard]] bool backend_running(const active_app_control&) const {
        std::lock_guard lock(state_->mutex_);
        return state_->lifecycle_.running();
    }

    [[nodiscard]] bool post_worker_control(const active_app_control& pin, std::size_t worker_index, move_only_function<void()> command) const noexcept {
        return pin.runtime().workers_[worker_index].runtime_->runtime().post_control(std::move(command));
    }

    [[nodiscard]] stop_token backend_stop_token(const active_app_control& pin) const noexcept {
        return pin.runtime().workers_.front().runtime_->cancellation();
    }

#if defined(_WIN32)
    [[nodiscard]] detail::windows_acceptor* backend_acceptor(const active_app_control& pin) const noexcept {
        return pin.runtime().acceptor_.get();
    }
#endif

#if defined(RUVIA_ENABLE_HTTP3)
    [[nodiscard]] detail::http3_worker_directory* backend_http3_directory(const active_app_control& pin) const noexcept {
        return pin.runtime().http3_directory_.get();
    }
#endif

    void collect_connection_waiters(const active_app_control& pin, const asio::ip::tcp::endpoint& target, std::vector<std::shared_ptr<detail::connection_count>>& counts, std::vector<stop_token>& stops) const {
        auto& runtime = pin.runtime();
        counts.reserve(runtime.workers_.size());
        stops.reserve(runtime.workers_.size() + 1);
        {
            std::lock_guard lock(state_->mutex_);
            (void)running_runtime(*state_, "connections can be awaited only while the app is running");
        }
        for (const auto& worker : runtime.workers_) {
            counts.push_back(worker.runtime_->listener_connections(target));
            stops.push_back(worker.runtime_->cancellation());
        }
    }

    [[nodiscard]] bool close_worker_connection(const active_app_control& pin, std::size_t worker_index, std::uint64_t connection_id) const noexcept {
        return pin.runtime().workers_[worker_index].runtime_->close_connection(connection_id);
    }

    [[nodiscard]] detail::listener_slot_info resolve_listener_slot(const active_app_control& pin, const asio::ip::tcp::endpoint& target) const {
        std::lock_guard lock(state_->mutex_);
        (void)running_runtime(*state_, "listener control requires a running app");
        const auto& stored = *state_->listeners_[stored_listener_index(*state_, target)];
        return {
            .slot_ = runtime_listener_slot(pin.runtime(), target),
            .is_https_ = std::holds_alternative<detail::http_server_listener_definition::tls>(stored.transport_),
            .has_http3_ = stored.http3_.has_value(),
            .external_ = false,
        };
    }

    [[nodiscard]] std::size_t validate_replace_tls(const active_app_control&, const asio::ip::tcp::endpoint& target, const tls_config& config) const {
        std::lock_guard lock(state_->mutex_);
        (void)running_runtime(*state_, "TLS identities can be replaced only while the app is running");
        const auto index = stored_listener_index(*state_, target);
        const auto* tls = std::get_if<detail::http_server_listener_definition::tls>(&state_->listeners_[index]->transport_);
        if (tls == nullptr) {
            throw std::invalid_argument("the listener on this endpoint does not serve HTTPS");
        }
        detail::ensure_same_http_server_tls_policy(*tls, config);
        return index;
    }

    void adopt_worker_tls(const active_app_control& pin, std::size_t worker_index, std::size_t slot, const std::shared_ptr<const detail::http_server_tls_identities>& identities) const noexcept {
        pin.runtime().workers_[worker_index].runtime_->adopt_tls_identities(slot, identities);
    }

    void commit_replace_tls(const active_app_control&, const asio::ip::tcp::endpoint& target, std::shared_ptr<const detail::http_server_tls_identities> identities, std::shared_ptr<const detail::http_server_tls_identities>& retired) const {
        std::lock_guard lock(state_->mutex_);
        if (!state_->lifecycle_.running()) {
            throw std::logic_error("the app began stopping before every worker adopted the TLS identities");
        }
        const auto index = stored_listener_index(*state_, target);
        auto& stored = std::get<detail::http_server_listener_definition::tls>(state_->listeners_[index]->transport_).identities_;
        retired = std::exchange(stored, std::move(identities));
    }

    void remove_worker_listener(const active_app_control& pin, std::size_t worker_index, std::size_t slot, std::shared_ptr<void> receipt, listener_remove_options options) const noexcept {
        pin.runtime().workers_[worker_index].runtime_->remove_listener(slot, std::move(receipt), options);
    }

    void commit_remove_listener(const active_app_control& pin, const asio::ip::tcp::endpoint& target, std::size_t slot, std::optional<detail::http_server_listener_definition>& retired) const {
        std::unique_ptr<detail::http_server_listener_definition> retired_slot;
        {
            std::lock_guard lock(state_->mutex_);
            if (!state_->lifecycle_.running()) {
                throw std::logic_error("the app began stopping before every worker removed the listener");
            }
            const auto index = stored_listener_index(*state_, target);
            retired_slot = std::move(state_->listeners_[index]);
            state_->listeners_.erase(state_->listeners_.begin() + static_cast<std::ptrdiff_t>(index));
            pin.runtime().listener_slots_[slot].reset();
        }
        if (retired_slot != nullptr) {
            retired.emplace(std::move(*retired_slot));
        }
    }

#if !defined(_WIN32)
    [[nodiscard]] detail::listener_socket_duplicates duplicate_worker_listener(const active_app_control& pin, std::size_t worker_index, std::size_t slot) const {
        return pin.runtime().workers_[worker_index].runtime_->duplicate_listener(slot);
    }
#endif

    [[nodiscard]] task<app_addition_candidate> prepare_addition_candidate(const active_app_control& pin, worker_ref caller, detail::owned_listen_configs input, bool) const {
        auto& runtime = pin.runtime();
        const auto worker_count = runtime.workers_.size();
        const auto key_origin = runtime.tls_key_origin_;
        const bool needs_routes = !runtime.routes_enabled_;
        const bool inexpensive = std::ranges::none_of(input.configs_, [needs_routes](const auto& config) {
            return config.https_.has_value() || (needs_routes && config.dispatch_ == listener_dispatch::routes);
        });
        const detail::listener_validation_options validation{.worker_count_ = worker_count, .connection_ = static_cast<bool>(state_->options_.connection_), .request_stream_ = static_cast<bool>(state_->options_.request_stream_)};
        const bool observe_client_hello = static_cast<bool>(state_->options_.tls_client_hello_);
        auto prepare = [state = state_, validation, key_origin, observe_client_hello, needs_routes, input = std::move(input)]() mutable {
            app_addition_candidate result;
            result.added_ = input.load();
            result.prepared_.reserve(result.added_.size());
            for (const auto& definition : result.added_) {
                result.prepared_.push_back(detail::validate_run_listener(definition, validation, key_origin));
            }
            result.sessions_ = detail::prepare_listener_sessions(result.prepared_, validation.worker_count_, observe_client_hello);
            if (needs_routes && std::ranges::any_of(result.added_, [](const auto& listener) {
                return !listener.connection_.has_value() && !listener.request_stream_ && !std::holds_alternative<detail::http_server_listener_definition::redirect_http_to_https>(listener.transport_);
            })) {
                result.routes_.emplace(prepare_runtime_routes(*state, validation.worker_count_));
            }
            return result;
        };
        // Pure plaintext additions need no file/PEM/route work and still work on
        // callers whose blocking pool is disabled.
        if (inexpensive) {
            co_return prepare();
        }
        co_return co_await detail::run_listener_control_blocking(std::move(caller), std::move(prepare));
    }

    [[nodiscard]] task<detail::listener_addition_slots> allocate_addition_slots(const active_app_control& pin, worker_ref caller, app_addition_candidate& candidate, bool) const {
        auto& runtime = pin.runtime();
        auto& added = candidate.added_;
        auto& prepared = candidate.prepared_;
#if defined(RUVIA_ENABLE_HTTP3)
        // The control gate serializes every writer of http3_directory_, so the
        // directory is built and bound before the lock and only published under it.
        std::unique_ptr<detail::http3_worker_directory> created_directory;
        if (runtime.http3_directory_ == nullptr && std::ranges::any_of(prepared, [](const auto& definition) {
            return definition.http3_.has_value();
        })) {
            created_directory = std::make_unique<detail::http3_worker_directory>(runtime.workers_.size());
            for (std::size_t index = 0; index < runtime.workers_.size(); ++index) {
                created_directory->bind_worker(index, runtime.workers_[index].runtime_->runtime().worker());
            }
        }
#endif
        {
            std::lock_guard lock(state_->mutex_);
            (void)running_runtime(*state_, "listeners can be added only while the app is running");
            ensure_new_stored_listener_endpoints(state_->listeners_, added);
        }
        if (candidate.routes_) {
            co_await enable_runtime_routes(std::move(caller), runtime, *candidate.routes_);
        }
        detail::listener_addition_slots slots;
        std::vector<std::optional<std::size_t>> relative_http3_slots;
        relative_http3_slots.reserve(prepared.size());
        std::size_t added_http3_count = 0;
        for (const auto& definition : prepared) {
            relative_http3_slots.push_back(definition.http3_.has_value() ? std::optional<std::size_t>(added_http3_count++) : std::nullopt);
        }
        slots.http3_slots_.reserve(added.size());
        for (;;) {
            std::vector<std::unique_ptr<detail::http_server_listener_definition>> grown_listeners;
            std::vector<std::optional<asio::ip::tcp::endpoint>> grown_slots;
            std::size_t needed_listeners = 0;
            std::size_t needed_slots = 0;
            {
                std::lock_guard lock(state_->mutex_);
                (void)running_runtime(*state_, "listeners can be added only while the app is running");
                ensure_new_stored_listener_endpoints(state_->listeners_, added);
                needed_listeners = state_->listeners_.size() + added.size();
                needed_slots = runtime.listener_slots_.size() + added.size();
                if (state_->listeners_.capacity() >= needed_listeners && runtime.listener_slots_.capacity() >= needed_slots) {
#if defined(RUVIA_ENABLE_HTTP3)
                    if (created_directory != nullptr) {
                        runtime.http3_directory_ = std::move(created_directory);
                    }
#endif
                    slots.first_slot_ = runtime.listener_slots_.size();
                    runtime.listener_slots_.resize(needed_slots);
                    const auto base_http3 = runtime.http3_slot_count_;
                    runtime.http3_slot_count_ += added_http3_count;
                    for (const auto relative_slot : relative_http3_slots) {
                        slots.http3_slots_.push_back(relative_slot ? std::optional<std::size_t>(base_http3 + *relative_slot) : std::nullopt);
                    }
                    co_return slots;
                }
            }
            grown_listeners.reserve(needed_listeners);
            grown_slots.reserve(needed_slots);
            std::vector<std::unique_ptr<detail::http_server_listener_definition>> retired_listeners;
            std::vector<std::optional<asio::ip::tcp::endpoint>> retired_slots;
            {
                std::lock_guard lock(state_->mutex_);
                (void)running_runtime(*state_, "listeners can be added only while the app is running");
                if (state_->listeners_.capacity() < grown_listeners.capacity()) {
                    for (auto& existing : state_->listeners_) {
                        grown_listeners.push_back(std::move(existing));
                    }
                    retired_listeners.swap(state_->listeners_);
                    state_->listeners_.swap(grown_listeners);
                }
                if (runtime.listener_slots_.capacity() < grown_slots.capacity()) {
                    for (const auto& existing : runtime.listener_slots_) {
                        grown_slots.push_back(existing);
                    }
                    retired_slots.swap(runtime.listener_slots_);
                    runtime.listener_slots_.swap(grown_slots);
                }
            }
        }
    }

    void prepare_worker_listener(const active_app_control& pin, std::size_t worker_index, std::size_t slot, std::optional<std::size_t> http3_slot, app_addition_candidate& candidate, std::size_t definition_index, bool) const {
        auto& worker = *pin.runtime().workers_[worker_index].runtime_;
#if defined(RUVIA_ENABLE_HTTP3)
        worker.prepare_listener(slot, http3_slot, candidate.prepared_[definition_index], std::move(candidate.sessions_[worker_index][definition_index]), pin.runtime().http3_directory_.get());
#else
        worker.prepare_listener(slot, http3_slot, candidate.prepared_[definition_index], std::move(candidate.sessions_[worker_index][definition_index]));
#endif
    }

    void open_worker_listener(const active_app_control& pin, std::size_t worker_index, std::size_t slot) const noexcept {
        pin.runtime().workers_[worker_index].runtime_->open_listener(slot);
    }

    void discard_worker_listener(const active_app_control& pin, std::size_t worker_index, std::size_t slot, std::shared_ptr<void> receipt) const noexcept {
        pin.runtime().workers_[worker_index].runtime_->discard_listener(slot, std::move(receipt));
    }

    void commit_addition(const active_app_control& pin, app_addition_candidate& candidate, const detail::listener_addition_slots& slots, std::vector<std::shared_ptr<detail::inherited_listener_sockets>>& released_sockets) const {
        auto& added = candidate.added_;
        released_sockets.reserve(added.size());
        std::vector<std::unique_ptr<detail::http_server_listener_definition>> stored_added;
        stored_added.reserve(added.size());
        for (auto& item : added) {
            released_sockets.push_back(std::move(item.inherited_sockets_));
            stored_added.push_back(std::make_unique<detail::http_server_listener_definition>(std::move(item)));
        }
        std::lock_guard lock(state_->mutex_);
        if (!state_->lifecycle_.running()) {
            throw std::logic_error("the app began stopping before every worker accepted the listeners");
        }
        for (std::size_t index = 0; index < stored_added.size(); ++index) {
            pin.runtime().listener_slots_[slots.first_slot_ + index] = stored_added[index]->endpoint_;
            state_->listeners_.push_back(std::move(stored_added[index]));
        }
    }

    [[nodiscard]] const detail::http_server_listener_definition& addition_definition(const app_addition_candidate& candidate, std::size_t index) const noexcept {
        return candidate.prepared_[index];
    }

    [[nodiscard]] std::size_t addition_definition_count(const app_addition_candidate& candidate) const noexcept {
        return candidate.prepared_.size();
    }

    std::shared_ptr<detail::app_state> state_;
};

}  // namespace

std::shared_ptr<detail::listener_backend> detail::make_app_listener_backend(std::shared_ptr<detail::app_state> state) {
    return app_listener_backend::make_listener_backend(std::make_shared<app_listener_backend>(std::move(state)));
}

}  // namespace ruvia
