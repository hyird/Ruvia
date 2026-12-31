#include <algorithm>
#include <atomic>
#include <chrono>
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

#include <asio/bind_executor.hpp>

#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "server/http_server_internal.h"

namespace ruvia::detail {
namespace {

std::vector<listener_entry> load_standalone(owned_listen_configs& input, bool external, listener_validation_options validation, std::chrono::steady_clock::time_point origin, bool routes_configured) {
    for (const auto& plan : input.plans()) {
        if (external && (plan.http3_ || plan.redirect_)) {
            throw std::invalid_argument("an externally accepted service cannot serve HTTP/3 or redirect");
        }
    }
    input.resolve_default_dispatch((routes_configured || !validation.request_stream_) ? http_dispatch::routes : http_dispatch::request_stream);
    auto loaded = input.load();
    for (auto& entry : loaded) {
        auto& definition = entry.definition_;
        if (external && definition.inherited_sockets_) {
            throw std::invalid_argument("an externally accepted service cannot inherit listening sockets");
        }
        validate_run_listener(definition, validation, origin);
        entry.external_ = external;
    }
    return loaded;
}

bool needs_tls_preparation(std::span<const std::unique_ptr<owned_listen_configs>> inputs, std::span<const listener_entry> existing) {
    for (const auto& input : inputs) {
        if (input->needs_tls_preparation()) {
            return true;
        }
    }
    for (const auto& entry : existing) {
        if (std::holds_alternative<http_server_listener_definition::tls>(entry.definition_.transport_)) {
            return true;
        }
    }
    return false;
}

void require_caller_accepting(const worker_ref& caller) {
    if (!caller.is_current() || !caller.accepting()) {
        throw std::logic_error("HTTP server caller is not running");
    }
}

}  // namespace

void close_server_group(const std::weak_ptr<http_server_group_state>& group) noexcept {
    if (const auto owner = group.lock()) {
        owner->close();
    }
}

void fail_server_group(const std::weak_ptr<http_server_group_state>& group, const std::exception_ptr& failure) noexcept {
    if (const auto owner = group.lock()) {
        owner->record_failure(failure);
    }
}

http_server_group_state::http_server_group_state(std::span<const worker_ref> workers, http_server_callbacks_factory callbacks, server_config config) :
    callbacks_factory_(std::move(callbacks))
#if defined(_WIN32)
    ,
    retiring_members_(workers.size())
#endif
    ,
    listener_validation_{.worker_count_ = workers.size(), .connection_ = false, .request_stream_ = false} {
    if (!callbacks_factory_) {
        throw std::invalid_argument("HTTP server group requires a callback factory");
    }
    if (workers.empty()) {
        throw std::invalid_argument("HTTP server group requires at least one event loop");
    }
    for (std::size_t index = 0; index != workers.size(); ++index) {
        if (!workers[index].valid() || !workers[index].accepting()) {
            throw std::invalid_argument("HTTP server group requires valid event loops");
        }
        for (std::size_t previous = 0; previous != index; ++previous) {
            if (workers[index].id() == workers[previous].id()) {
                throw std::invalid_argument("HTTP server group requires distinct event loops");
            }
        }
    }
#if defined(RUVIA_ENABLE_HTTP3)
    directory_ = std::make_shared<http3_worker_directory>(workers.size());
#endif
    workers_.reserve(workers.size());
    for (std::size_t index = 0; index != workers.size(); ++index) {
#if defined(RUVIA_ENABLE_HTTP3)
        auto worker = std::make_shared<http_server_state>(workers[index], config, index, workers.size(), directory_);
#else
        auto worker = std::make_shared<http_server_state>(workers[index], config, index, workers.size());
#endif
#if defined(RUVIA_ENABLE_HTTP3)
        directory_->bind_worker(index, worker->worker_);
#endif
        workers_.push_back(std::move(worker));
    }
#if defined(_WIN32)
    acceptor_ = std::make_unique<windows_acceptor>(std::span<const http_server_listener_definition>{}, workers.size(),
#if defined(RUVIA_ENABLE_HTTP3)
        directory_.get(),
#endif
        worker_failure_sink{.target_ = this, .invoke_ = [](void* target, const std::exception_ptr& error) noexcept {
        auto& self = *static_cast<http_server_group_state*>(target);
        http_server_state::fail(self.workers_.front().get(), error);
    }});
    for (std::size_t index = 0; index != workers_.size(); ++index) {
        workers_[index]->acceptor_ = acceptor_.get();
        workers_[index]->connections_.bind_acceptor(*acceptor_);
        auto target = workers_[index]->connections_.acceptor_target();
        target.lifetime_ = workers_[index];
        acceptor_->bind_worker(index, std::move(target));
    }
#endif
}

void http_server_group_state::bind_stop() {
    const auto group = weak_from_this();
    for (const auto& worker : workers_) {
        worker->group_ = group;
    }
    try {
        for (const auto& worker : workers_) {
            worker->bind_stop();
        }
    } catch (...) {
        close();
        throw;
    }
}

void http_server_group_state::stage(listen_config_source source, listener_stage operation) {
    const auto owns_socket = [this](native_socket socket) noexcept {
        return owns_staged_listener_socket(socket);
    };
    const auto check_stageable = [this, operation]() noexcept -> const char* {
        if (const char* reason = closed_reason()) {
            return reason;
        }
        if (startup_requested_) {
            return operation == listener_stage::replace ? "set_listeners() is only available before HTTP server group startup" : "append_listener() is only available before HTTP server group startup";
        }
        return nullptr;
    };
    stage_listeners(
        listener_staging_target{
            .mutex_ = config_mutex_,
            .staged_ = staged_,
            .loaded_ = &listeners_,
            .owns_socket_ = owns_socket,
            .check_stageable_ = check_stageable,
            .default_dispatch_ = http_dispatch::request_stream,
        },
        source, operation);
}

owned_listen_configs http_server_group_state::own_listener_configs(listen_config_source source) {
    const auto owns_socket = [this](native_socket socket) noexcept {
        return owns_staged_listener_socket(socket);
    };
    return detail::own_listener_configs(config_mutex_, source, owns_socket, http_dispatch::request_stream);
}

void http_server_group_state::clear_staged() {
    require_open();
    std::vector<std::unique_ptr<owned_listen_configs>> retired;
    bool rejected_started = false;
    {
        std::lock_guard lock(config_mutex_);
        require_open();
        if (startup_requested_) {
            rejected_started = true;
        } else {
            retired.swap(staged_);
        }
    }
    if (rejected_started) {
        throw std::logic_error("clear_listeners() is only available before HTTP server group startup");
    }
}

void http_server_group_state::edit_configuration(function_ref<void(app_configuration&)> edit) {
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error("cannot change dispatch configuration after HTTP server group startup");
    }
    edit(configuration_);
}

void http_server_group_state::require_stopped(const char* running_message) const {
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error(running_message);
    }
}

worker_capability_catalog http_server_group_state::capabilities() const {
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error("cannot configure capability after HTTP server group startup");
    }
    return capability_extensions_;
}

bool http_server_group_state::try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) {
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error("cannot configure capability after HTTP server group startup");
    }
    return capability_extensions_.try_swap(expected, replacement);
}

void http_server_group_state::register_routes(route_configurator configure) {
    require_open();
    if (!configure) {
        throw std::invalid_argument("route configurator must not be empty");
    }
    {
        std::lock_guard lock(config_mutex_);
        require_open();
        if (startup_requested_) {
            throw std::logic_error("routes() is only available before HTTP server group startup");
        }
    }
    route_collection staged;
    auto builder = routes_access::make(staged);
    configure(builder);
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error("routes() is only available before HTTP server group startup");
    }
    staged_routes_.merge_from(std::move(staged));
    routes_configured_ = true;
}

void http_server_group_state::clear_routes() {
    require_open();
    route_collection retired;
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error("clear_routes() is only available before HTTP server group startup");
    }
    retired = std::move(staged_routes_);
    staged_routes_.clear();
    routes_configured_ = false;
}

void http_server_group_state::set_static_root(::ruvia::static_root_publisher publisher) {
    require_open();
    auto publisher_state = document_root_publisher_access::state(publisher);
    if (!publisher_state) {
        throw std::invalid_argument("static root publisher must be valid");
    }
    std::shared_ptr<standalone_document_root_publisher_state> retired;
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error("cannot change static root after HTTP server group startup");
    }
    retired = std::exchange(document_root_, std::move(publisher_state));
}

void http_server_group_state::clear_static_root() {
    require_open();
    std::shared_ptr<standalone_document_root_publisher_state> retired;
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error("cannot change static root after HTTP server group startup");
    }
    retired = std::exchange(document_root_, nullptr);
}

void http_server_group_state::set_env(ruvia::env environment) {
    require_open();
    ruvia::env retired = std::move(environment);
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error("cannot change env after HTTP server group startup");
    }
    std::swap(env_, retired);
}

const ruvia::env& http_server_group_state::env() const noexcept {
    return env_;
}

void http_server_group_state::clear_trusted_proxies() {
    {
        std::lock_guard lock(config_mutex_);
        require_open();
        if (startup_requested_) {
            throw std::logic_error("cannot change trusted proxies after HTTP server group startup");
        }
    }
    std::vector<http_client_ip_extractor> candidates(workers_.size());
    std::optional<std::vector<http_client_ip_extractor>> retired;
    {
        std::lock_guard lock(config_mutex_);
        require_open();
        if (startup_requested_) {
            throw std::logic_error("cannot change trusted proxies after HTTP server group startup");
        }
        retired = std::exchange(staged_trusted_proxies_, std::move(candidates));
    }
}

void http_server_group_state::trusted_proxies(trusted_proxy_config config) {
    {
        std::lock_guard lock(config_mutex_);
        require_open();
        if (startup_requested_) {
            throw std::logic_error("cannot change trusted proxies after HTTP server group startup");
        }
    }
    http_server_options validated;
    validated.set_trusted_proxies(config);
    std::vector<http_client_ip_extractor> candidates;
    candidates.reserve(workers_.size());
    for (std::size_t index = 0; index != workers_.size(); ++index) {
        candidates.emplace_back();
        candidates.back() = validated.trusted_proxies_;
    }
    std::optional<std::vector<http_client_ip_extractor>> retired;
    {
        std::lock_guard lock(config_mutex_);
        require_open();
        if (startup_requested_) {
            throw std::logic_error("cannot change trusted proxies after HTTP server group startup");
        }
        retired = std::exchange(staged_trusted_proxies_, std::move(candidates));
    }
}

task<void> http_server_group_state::start(worker_ref caller) {
    return start_owned(shared_from_this(), std::move(caller));
}

task<void> http_server_group_state::add_connection_service(worker_ref caller, owned_listen_configs input) {
    return add_connection_service_owned(shared_from_this(), std::move(caller), std::move(input));
}

task<void> http_server_group_state::adopt(worker_ref caller, std::size_t index, owned_endpoint endpoint, socket_owner socket, owned_adopt_options options) {
    return adopt_owned(shared_from_this(), std::move(caller), index, std::move(endpoint), std::move(socket), std::move(options));
}

task<void> http_server_group_state::shutdown(worker_ref caller) {
    return shutdown_owned(shared_from_this(), std::move(caller));
}

void http_server_group_state::record_failure(const std::exception_ptr& failure) noexcept {
    {
        std::lock_guard lock(failure_mutex_);
        if (!failure_) {
            failure_ = failure;
        }
    }
    close();
}

void http_server_group_state::close() noexcept {
#if defined(_WIN32)
    acceptor_->stop_admission();
#endif
    if (closing_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const auto group = shared_from_this();
    for (const auto& worker : workers_) {
        worker->request_close(group);
    }
}

std::size_t http_server_group_state::worker_count() const noexcept {
    return workers_.size();
}

const worker_ref& http_server_group_state::worker(std::size_t index) const {
    return workers_.at(index)->worker_;
}

http_server_state& http_server_group_state::member() const noexcept {
    return *workers_.front();
}

bool http_server_group_state::owns_staged_listener_socket(native_socket socket) const noexcept {
    return std::ranges::any_of(staged_, [socket](const auto& input) {
        return input->owns_socket(socket);
    });
}

http_server_stats http_server_group_state::stats() const {
    return aggregate_stats(group_runtime_pin{*this});
}

runtime_control_gate& http_server_group_state::control_gate() noexcept {
    return gate_;
}

http_server_group_state::group_runtime_pin http_server_group_state::pin_running_runtime(const char*) const {
    require_running();
    return {*this};
}

bool http_server_group_state::backend_running() const noexcept {
    return started_ && closed_reason() == nullptr;
}

bool http_server_group_state::group_runtime_pin::post_worker_control(std::size_t index, move_only_function<void()> command) const {
    auto& worker = *group_.workers_[index];
    return worker.mark_worker_touched() && worker.worker_.defer_cleanup(std::move(command));
}

task<listener_candidate> http_server_group_state::prepare_addition_candidate(group_runtime_pin, worker_ref caller, owned_listen_configs input, bool external) {
    const auto validation = listener_validation_;
    const bool blocking = input.needs_tls_preparation();
    auto prepare_fn = [input = std::move(input), external, validation, origin = key_origin_, observe_client_hello = observe_client_hello_, prepare_sessions = started_, routes_configured = routes_configured_]() mutable {
        listener_candidate candidate;
        candidate.entries_ = load_standalone(input, external, validation, origin, routes_configured);
        // Before startup, an external service stages definitions only.
        if (prepare_sessions) {
            candidate.sessions_ = prepare_listener_sessions(candidate.entries_, validation.worker_count_, observe_client_hello);
        }
        return candidate;
    };
    require_caller_accepting(caller);
    if (blocking) {
        co_return co_await run_listener_control_blocking(std::move(caller), std::move(prepare_fn));
    }
    co_return prepare_fn();
}

template <typename function_type>
task<void> http_server_group_state::control(worker_ref caller, std::shared_ptr<http_server_state> worker, function_type function) {
    return run_posted_control(
        std::move(caller), [worker](auto command) {
        return worker->mark_worker_touched() && worker->worker_.defer_cleanup(std::move(command));
    }, [worker, function = std::move(function)](const auto& receipt) mutable {
        try {
            worker->require_open();
            http_server_state::activity active(*worker);
            function(*worker);
            receipt.complete();
        } catch (...) {
            receipt.complete(std::current_exception());
        }
    }, "HTTP server group worker has retired");
}

task<void> http_server_group_state::prepare_worker(worker_ref caller, std::shared_ptr<http_server_state> worker, std::span<const listener_entry> entries, http_server_listener_sessions sessions, http_client_ip_extractor* proxies, worker_start_payload payload) {
    return run_posted_control(
        std::move(caller), [worker](auto command) {
        return worker->mark_worker_touched() && worker->worker_.defer_cleanup(std::move(command));
    }, [worker, entries, sessions = std::move(sessions), proxies, payload = std::move(payload)](const auto& receipt) mutable {
        try {
            worker->require_open();
            if (proxies != nullptr) {
                worker->options_.trusted_proxies_ = std::move(*proxies);
            }
            auto finish = receipt;
            ++worker->controls_;
            try {
                auto operation = http_server_state::prepare_start_owned(worker, entries, std::move(sessions), std::move(payload));
                ruvia::async_start(std::move(operation), asio::bind_executor(asio_executor(worker->worker_), std::move(finish).bind([worker](const auto& done, std::exception_ptr failure) {
                    --worker->controls_;
                    worker->changed_.notify();
                    done.complete(failure);
                })));
            } catch (...) {
                --worker->controls_;
                worker->changed_.notify();
                throw;
            }
        } catch (...) {
            receipt.complete(std::current_exception());
        }
    }, "HTTP server group worker has retired");
}

task<void> http_server_group_state::build_callbacks(worker_ref caller) {
    if (!callbacks_factory_) {
        co_return;
    }
    std::optional<std::uint32_t> presence;
    std::exception_ptr failure;
    try {
        for (const auto& worker : workers_) {
            co_await control(caller, worker, [this, &presence](http_server_state& state) {
                state.callbacks_ = callbacks_factory_(state.worker_);
                const auto current_presence = callbacks_presence(state.callbacks_);
                if (!presence) {
                    presence = current_presence;
                    listener_validation_.connection_ = static_cast<bool>(state.callbacks_.connection_);
                    listener_validation_.request_stream_ = static_cast<bool>(state.callbacks_.request_stream_);
                    observe_client_hello_ = static_cast<bool>(state.callbacks_.tls_client_hello_);
                } else if (*presence != current_presence) {
                    throw std::invalid_argument("HTTP server group callbacks must have identical presence");
                }
                state.options_.use_callbacks(state.callbacks_);
            });
        }
    } catch (...) {
        failure = std::current_exception();
    }
    callbacks_factory_ = {};
    if (failure) {
        close();
        co_await join_closed(caller);
        if (const auto fatal = observe_failure()) {
            std::rethrow_exception(fatal);
        }
        std::rethrow_exception(failure);
    }
}

task<void> http_server_group_state::open_prepared(std::shared_ptr<http_server_group_state> self, worker_ref caller) {
    co_await run_worker_control_round(
        caller, self->workers_.size(),
        [self](std::size_t worker_index) noexcept {
        auto& worker = *self->workers_[worker_index];
        if (!worker.closing_.load(std::memory_order_acquire)) {
            worker.connections_.open_admission();
            worker.started_ = true;
        }
    },
        [pin = group_runtime_pin{*self}](std::size_t worker_index, move_only_function<void()> command) {
        return pin.post_worker_control(worker_index, std::move(command));
    },
        "HTTP server group worker has retired",
        [self] {
        self->require_open();
    });
    self->require_open();
#if defined(_WIN32)
    co_await run_posted_control(
        caller,
        [self](move_only_function<void()> command) {
        return self->acceptor_->post_control(std::move(command));
    },
        [self](const auto& receipt) noexcept {
        for (const auto& entry : self->listeners_.entries()) {
            if (!entry.external_) {
                self->acceptor_->open_listener(entry.slot_);
            }
        }
        receipt.complete();
    },
        "HTTP server acceptor is stopping");
    self->require_open();
#endif
}

task<void> http_server_group_state::start_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller) {
    auto lease = co_await self->gate_.acquire(caller);
    self->require_open();
    std::vector<std::unique_ptr<owned_listen_configs>> inputs;
    std::optional<std::vector<http_client_ip_extractor>> trusted_proxies;
    {
        std::lock_guard lock(self->config_mutex_);
        if (self->startup_requested_) {
            throw std::logic_error("HTTP server group can only start once");
        }
        self->startup_requested_ = true;
        inputs.swap(self->staged_);
        trusted_proxies.swap(self->staged_trusted_proxies_);
    }
    co_await self->build_callbacks(caller);
    std::exception_ptr failure;
    try {
        const bool multi_worker = self->workers_.size() > 1U;
        const worker_capability_plan capability_plan = self->capability_extensions_.compile();
        self->compiled_route_plan_ = std::shared_ptr<const compiled_route_plan>(compile_route_plan(self->staged_routes_, self->configuration_, multi_worker));
        const bool blocking = needs_tls_preparation(inputs, self->listeners_.entries());
        auto prepare = [self, inputs = std::move(inputs)]() mutable {
            auto& catalog = self->listeners_;
            for (const auto& input : inputs) {
                catalog.check_conflict(*input);
                auto entries = load_standalone(*input, false, self->listener_validation_, self->key_origin_, self->routes_configured_);
                catalog.allocate(entries);
                catalog.commit(entries);
            }
            return prepare_listener_sessions(catalog.entries(), self->workers_.size(), self->observe_client_hello_);
        };
        require_caller_accepting(caller);
        auto sessions = blocking ? co_await run_listener_control_blocking(caller, std::move(prepare)) : prepare();
        self->require_open();
#if defined(_WIN32)
        co_await self->acceptor_->start(caller);
        co_await self->acceptor_->serve(caller);
        runtime_control_completion completion(caller);
        auto& acceptor = *self->acceptor_;
        const bool posted = acceptor.post_control(build_acceptor_listener_control(acceptor, completion, [self](windows_acceptor&) {
            prepare_acceptor_listeners(group_runtime_pin{*self}, self->listeners_.entries());
        }));
        co_await completion.wait();
        if (auto error = listener_control_round_failure(completion, posted, 1, "HTTP server acceptor is stopping")) {
            std::rethrow_exception(error);
        }
#endif
        // All workers share the one immutable compiled route plan and capability
        // plan, constructing their own controllers, middleware, and capability
        // instances on their own loops.
        for (std::size_t index = 0; index != self->workers_.size(); ++index) {
            auto prepared = sessions.empty() ? http_server_listener_sessions{} : std::move(sessions[index]);
            worker_start_payload payload{
                .route_plan_ = self->compiled_route_plan_,
                .multi_worker_ = multi_worker,
                .capabilities_ = {
                    .plan_ = capability_plan,
                    .worker_states_ = self->configuration_.worker_states(),
                },
                .env_ = &self->env_,
                .rate_limit_ = self->configuration_.rate_limit(),
                .document_root_ = self->document_root_,
            };
            co_await prepare_worker(caller, self->workers_[index], self->listeners_.entries(), std::move(prepared), trusted_proxies ? &(*trusted_proxies)[index] : nullptr, std::move(payload));
        }
        self->listeners_.release_inherited_sockets();
        if (!caller.accepting()) {
            throw std::logic_error("HTTP server caller is stopping");
        }
        self->require_open();
        co_await open_prepared(self, caller);
        self->require_open();
        self->started_ = true;
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure) {
        self->close();
        co_await self->join_closed(caller);
        if (const auto fatal = self->observe_failure()) {
            std::rethrow_exception(fatal);
        }
        std::rethrow_exception(failure);
    }
}

task<void> http_server_group_state::add_connection_service_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller, owned_listen_configs input) {
    auto lease = co_await self->gate_.acquire(caller);
    self->require_open();
    if (self->started_) {
        co_await install_listeners(*self, std::move(caller), std::move(input), true, {});
        co_return;
    }
    co_await self->build_callbacks(caller);
    {
        std::lock_guard lock(self->config_mutex_);
        self->listeners_.check_conflict(input);
        check_listener_endpoint_conflict(self->staged_, input);
    }
    auto candidate = co_await self->prepare_addition_candidate({*self}, caller, std::move(input), true);
    self->require_open();
    require_caller_accepting(caller);
    self->listeners_.allocate(candidate.entries_);
    {
        std::lock_guard lock(self->config_mutex_);
        self->listeners_.commit(candidate.entries_);
    }
}

task<void> http_server_group_state::adopt_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller, std::size_t index, owned_endpoint endpoint, socket_owner socket, owned_adopt_options options) {
    auto lease = co_await self->gate_.acquire(caller);
    self->require_running();
    if (index >= self->workers_.size()) {
        throw std::out_of_range("HTTP server group worker index");
    }
    co_await control(caller, self->workers_[index], [&socket, &endpoint, &options](http_server_state& state) {
        state.adopt(endpoint.view(), socket.release(), options.view());
    });
}

task<void> http_server_group_state::shutdown_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller) {
    self->close();
    auto lease = co_await self->gate_.acquire(caller);
    co_await self->join_closed(caller);
    if (const auto failure = self->observe_failure()) {
        std::rethrow_exception(failure);
    }
}

task<void> http_server_group_state::join_closed(worker_ref caller) {
    runtime_control_completion completion(caller);
    std::exception_ptr registration_failure;
    try {
        for (const auto& worker : workers_) {
            worker->subscribe_closed(completion.make_receipt());
        }
    } catch (...) {
        registration_failure = std::current_exception();
    }
    co_await completion.wait();
    (void)completion.failure();
    if (registration_failure) {
        std::rethrow_exception(registration_failure);
    }
    // An explicitly joined cold host may never have consumed its factory.
    callbacks_factory_ = {};
    listener_catalog retired;
    retired.swap(listeners_);
#if defined(RUVIA_ENABLE_HTTP3) && !defined(_WIN32)
    for (const auto& entry : retired.entries()) {
        if (entry.http3_slot_) {
            directory_->close_unclaimed_listener_sockets(*entry.http3_slot_);
        }
    }
#endif
    std::vector<std::unique_ptr<owned_listen_configs>> staged;
    std::optional<std::vector<http_client_ip_extractor>> staged_proxies;
    {
        std::lock_guard lock(config_mutex_);
        staged.swap(staged_);
        staged_proxies.swap(staged_trusted_proxies_);
    }
}

std::exception_ptr http_server_group_state::observe_failure() noexcept {
    std::exception_ptr failure;
    {
        std::lock_guard lock(failure_mutex_);
        if (!failure_observed_) {
            failure = failure_;
        }
        failure_observed_ = true;
    }
    for (const auto& worker : workers_) {
        std::exception_ptr unobserved;
        {
            std::lock_guard lock(worker->failure_mutex_);
            if (!worker->failure_observed_) {
                unobserved = worker->failure_;
            }
            worker->failure_observed_ = true;
        }
        if (!unobserved) {
            continue;
        }
        if (!failure) {
            failure = std::move(unobserved);
        } else if (!equivalent_failures(unobserved, failure)) {
            report_unhandled_failure("HTTP server", std::move(unobserved));
        }
    }
    return failure;
}

const char* http_server_group_state::closed_reason() const noexcept {
    if (closing_.load(std::memory_order_acquire)) {
        return "HTTP server group is closing";
    }
    for (const auto& worker : workers_) {
        if (!worker->worker_.valid() || !worker->worker_.accepting()) {
            return "HTTP server group worker is stopping";
        }
    }
    return nullptr;
}

void http_server_group_state::require_open() const {
    if (const char* reason = closed_reason()) {
        throw std::logic_error(reason);
    }
}

void http_server_group_state::require_running() const {
    require_open();
    if (!started_) {
        throw std::logic_error("HTTP server group is not started");
    }
}

}  // namespace ruvia::detail
