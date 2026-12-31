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
#include <vector>

#include <asio/bind_executor.hpp>

#include "file/static_root_publisher.h"
#include "host/locked_vector_ops.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "server/http_server_internal.h"

namespace ruvia::detail {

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
    http_server_options options;
    options.set_server(std::move(config));
    options.worker_count_ = workers.size();
#if defined(RUVIA_ENABLE_HTTP3)
    directory_ = std::make_shared<http3_worker_directory>(workers.size());
#endif
    workers_.reserve(workers.size());
    for (std::size_t index = 0; index != workers.size(); ++index) {
#if defined(RUVIA_ENABLE_HTTP3)
        auto worker = std::make_shared<http_server_state>(workers[index], options, index, directory_);
#else
        auto worker = std::make_shared<http_server_state>(workers[index], options, index);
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
            .reserved_ = &staged_external_,
            .owns_socket_ = owns_socket,
            .check_stageable_ = check_stageable,
        },
        source, operation);
}

owned_listen_configs http_server_group_state::own_listener_configs(listen_config_source source) {
    const auto owns_socket = [this](native_socket socket) noexcept {
        return owns_staged_listener_socket(socket);
    };
    return detail::own_listener_configs(config_mutex_, source, owns_socket);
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

void http_server_group_state::edit_configuration(function_ref<void(app_configuration&)> edit) const {
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error("cannot change dispatch configuration after HTTP server group startup");
    }
    edit(*configuration_);
}

void http_server_group_state::require_stopped(const char* running_message) const {
    std::lock_guard lock(config_mutex_);
    require_open();
    if (startup_requested_) {
        throw std::logic_error(running_message);
    }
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
    input.mark_external();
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
    if (!controls_.stopping_.request_stop()) {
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
    auto total = aggregate_stats(group_runtime_pin{*this});
    std::lock_guard lock(config_mutex_);
    if (static_root_) {
        total.static_root_refresh_failures_ = static_root_->failures();
    }
    return total;
}

http_server_group_state::group_runtime_pin http_server_group_state::pin_running_runtime(const char*) const {
    require_running();
    return {*this};
}

bool http_server_group_state::backend_running() const noexcept {
    return started_.load(std::memory_order_acquire) && closed_reason() == nullptr;
}

bool http_server_group_state::group_runtime_pin::post_worker_control(std::size_t index, move_only_function<void()> command) const {
    auto& worker = *group_.workers_[index];
    return worker.mark_worker_touched() && worker.worker_.defer_cleanup(std::move(command));
}

listener_run http_server_group_state::listener_settings(group_runtime_pin) {
    return {
        .validation_ = listener_validation_,
        .key_origin_ = key_origin_,
        .observe_client_hello_ = observe_client_hello_,
        .configuration_ = *configuration_,
        .active_plan_ = route_plan_,
        .static_root_ = static_root_,
    };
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

task<void> http_server_group_state::prepare_worker(worker_ref caller, std::shared_ptr<http_server_state> worker, const worker_capability_definitions& capabilities, http_server_listener_sessions sessions, http_client_ip_extractor* proxies) {
    return run_posted_control(
        std::move(caller), [worker](auto command) {
        return worker->mark_worker_touched() && worker->worker_.defer_cleanup(std::move(command));
    }, [this, worker, &capabilities, sessions = std::move(sessions), proxies](const auto& receipt) mutable {
        try {
            worker->require_open();
            if (proxies != nullptr) {
                worker->options_.trusted_proxies_ = std::move(*proxies);
            }
            auto finish = receipt;
            ++worker->controls_;
            try {
                auto operation = http_server_state::prepare_start_owned(worker, *this, capabilities, std::move(sessions));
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
    auto factory = std::move(callbacks_factory_);
    std::optional<std::uint32_t> presence;
    for (const auto& worker : workers_) {
        co_await control(caller, worker, [this, &factory, &presence](http_server_state& state) {
            state.callbacks_ = factory(state.worker_);
            state.require_open();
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
    const auto lease = co_await self->controls_.acquire(caller);
    self->require_open();
    std::vector<std::unique_ptr<owned_listen_configs>> inputs;
    std::vector<std::unique_ptr<owned_listen_configs>> external;
    std::optional<std::vector<http_client_ip_extractor>> trusted_proxies;
    {
        std::lock_guard lock(self->config_mutex_);
        if (self->startup_requested_) {
            throw std::logic_error("HTTP server group can only start once");
        }
        self->startup_requested_ = true;
        inputs.swap(self->staged_);
        external.swap(self->staged_external_);
        trusted_proxies.swap(self->staged_trusted_proxies_);
    }
    std::exception_ptr failure;
    try {
        const auto& configuration = *self->configuration_;
        if (configuration.schedules_static_root_refresh() && !self->member().worker_.blocking_pool()) {
            throw std::invalid_argument("document root refresh requires a blocking pool on the first worker");
        }
        const auto capabilities = configuration.compile_capabilities();
        co_await self->build_callbacks(caller);
        self->require_open();
        if (inputs.empty()) {
            inputs.swap(external);
        } else if (!external.empty()) {
            inputs.reserve(inputs.size() + external.size());
            for (auto& service : external) {
                inputs.push_back(std::move(service));
            }
        }
        const bool blocking = configuration.requires_static_root_scan() || std::ranges::any_of(inputs, [](const auto& input) {
            return input->needs_tls_preparation();
        });
        auto prepare = [self, inputs = std::move(inputs), precompress = self->member().options_.server_.compression_.has_value()]() mutable {
            auto entries = self->listeners_.load_staged(std::move(inputs));
            auto run = self->listener_settings({*self});
            run.static_root_ = run.configuration_.prepare_static_root(precompress);
            auto resources = prepare_listener_resources(entries, run);
            return std::pair{std::move(resources), std::move(run.static_root_)};
        };
        auto [resources, root] = blocking ? co_await run_listener_control_blocking(caller, self->controls_.stopping_.token(), std::move(prepare)) : prepare();
        self->require_open();
        {
            std::lock_guard lock(self->config_mutex_);
            self->static_root_.swap(root);
        }
        self->route_plan_ = std::move(resources.plan_);
        auto& sessions = resources.sessions_;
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
            co_await self->prepare_worker(caller, self->workers_[index], capabilities, std::move(prepared), trusted_proxies ? &(*trusted_proxies)[index] : nullptr);
        }
        self->listeners_.release_inherited_sockets();
        if (!caller.accepting()) {
            throw std::logic_error("HTTP server caller is stopping");
        }
        self->require_open();
        co_await open_prepared(self, caller);
        self->require_open();
        self->started_.store(true, std::memory_order_release);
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
    const auto lease = co_await self->controls_.acquire(caller);
    self->require_open();
    if (self->started_.load(std::memory_order_acquire)) {
        auto pin = group_runtime_pin{*self};
        co_await install_listeners(*self, pin, std::move(caller), std::move(input), {});
        co_return;
    }
    // The gate excludes start(); synchronous listener configuration on other
    // threads still participates in the same endpoint check under config_mutex_.
    auto service = std::make_unique<owned_listen_configs>(std::move(input));
    auto& external = self->staged_external_;
    with_locked_vector_capacity(
        self->config_mutex_, external,
        [&]() -> std::size_t {
        self->require_open();
        check_listener_endpoint_conflict(self->staged_, *service);
        check_listener_endpoint_conflict(external, *service);
        if (external.size() == external.capacity()) {
            return locked_vector_growth_capacity(external.capacity());
        }
        external.push_back(std::move(service));
        return 0;
    },
        [&self] {
        self->require_open();
    });
}

task<void> http_server_group_state::adopt_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller, std::size_t index, owned_endpoint endpoint, socket_owner socket, owned_adopt_options options) {
    const auto lease = co_await self->controls_.acquire(caller);
    self->require_running();
    if (index >= self->workers_.size()) {
        throw std::out_of_range("HTTP server group worker index");
    }
    co_await control(caller, self->workers_[index], [&socket, &endpoint, &options](http_server_state& state) {
        state.adopt(endpoint.view(), socket.release(), options.view());
    });
}

task<void> http_server_group_state::shutdown_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller) {
    if (!caller.is_current()) {
        throw std::logic_error("HTTP server shutdown must run on its caller worker");
    }
    self->close();
    // May run after caller admission closed. This host owns the gate through
    // the last join, so cleanup cannot be rejected by semaphore destruction.
    const auto lease = (co_await self->controls_.gate_.acquire_for_cleanup(caller)).take_value();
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
    route_plan_.reset();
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
    std::vector<std::unique_ptr<owned_listen_configs>> external;
    std::unique_ptr<app_configuration> configuration;
    std::shared_ptr<static_root_publisher_state> root;
    std::optional<std::vector<http_client_ip_extractor>> staged_proxies;
    {
        std::lock_guard lock(config_mutex_);
        staged.swap(staged_);
        external.swap(staged_external_);
        configuration.swap(configuration_);
        root.swap(static_root_);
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
    if (controls_.stopping_.stop_requested()) {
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
    if (!started_.load(std::memory_order_acquire)) {
        throw std::logic_error("HTTP server group is not started");
    }
}

}  // namespace ruvia::detail
