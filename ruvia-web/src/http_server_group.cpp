#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/bind_executor.hpp>
#include <asio/ip/tcp.hpp>

#include "http_server_internal.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"

namespace ruvia::detail {
namespace {

void append_listener_definitions(http_server_listener_definitions& result, owned_listen_configs& input, bool external, listener_validation_options validation, std::chrono::steady_clock::time_point origin) {
    for (auto& entry : input.configs_) {
        if (!entry.dispatch_) {
            if (validation.connection_ == validation.request_stream_) {
                throw std::invalid_argument("standalone listener requires an unambiguous callback or explicit dispatch");
            }
            entry.dispatch_ = validation.connection_ ? listener_dispatch::connection : listener_dispatch::request_stream;
        }
    }
    auto loaded = input.load();
    for (const auto& definition : loaded) {
        if (listener_uses_routes(definition)) {
            throw std::invalid_argument("HTTP server requires request_stream or connection dispatch");
        }
        if (external && (definition.http3_ || definition.inherited_sockets_ || std::holds_alternative<http_server_listener_definition::redirect_http_to_https>(definition.transport_))) {
            throw std::invalid_argument("an externally accepted service cannot own a listener or redirect");
        }
        check_listener_endpoint_conflict(result, definition);
        result.push_back(validate_run_listener(definition, validation, origin));
    }
}

bool needs_tls_preparation(std::span<const std::unique_ptr<owned_listen_configs>> inputs, const http_server_listener_definitions& existing = {}) {
    for (const auto& input : inputs) {
        if (input->needs_tls_preparation()) {
            return true;
        }
    }
    for (const auto& definition : existing) {
        if (std::holds_alternative<http_server_listener_definition::tls>(definition.transport_)) {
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

http_server_group_state::http_server_group_state(std::span<const event_loop_ref> loops, http_server_callbacks_factory callbacks, server_config config) :
    callbacks_factory_(std::move(callbacks))
#if defined(_WIN32)
    ,
    retiring_members_(loops.size())
#endif
    ,
    listener_validation_{.worker_count_ = loops.size(), .connection_ = false, .request_stream_ = false} {
    if (!callbacks_factory_) {
        throw std::invalid_argument("HTTP server group requires a callback factory");
    }
    if (loops.empty()) {
        throw std::invalid_argument("HTTP server group requires at least one event loop");
    }
    for (std::size_t index = 0; index != loops.size(); ++index) {
        if (!loops[index].valid() || !loops[index].worker().accepting()) {
            throw std::invalid_argument("HTTP server group requires valid event loops");
        }
        for (std::size_t previous = 0; previous != index; ++previous) {
            if (loops[index].worker().id() == loops[previous].worker().id()) {
                throw std::invalid_argument("HTTP server group requires distinct event loops");
            }
        }
    }
#if defined(RUVIA_ENABLE_HTTP3)
    directory_ = std::make_shared<http3_worker_directory>(loops.size());
#endif
    workers_.reserve(loops.size());
    for (std::size_t index = 0; index != loops.size(); ++index) {
#if defined(RUVIA_ENABLE_HTTP3)
        auto worker = std::make_shared<http_server_state>(loops[index], config, index, loops.size(), directory_);
#else
        auto worker = std::make_shared<http_server_state>(loops[index], config, index, loops.size());
#endif
#if defined(RUVIA_ENABLE_HTTP3)
        directory_->bind_worker(index, worker->worker_);
#endif
        workers_.push_back(std::move(worker));
    }
#if defined(_WIN32)
    acceptor_ = std::make_unique<windows_acceptor>(std::span<const http_server_listener_definition>{}, loops.size(),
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
            return operation == listener_stage::replace ? "set_listeners() is only available before HTTP server group startup" : "listen() is only available before HTTP server group startup";
        }
        return nullptr;
    };
    stage_listeners(
        listener_staging_target{
            .mutex_ = config_mutex_,
            .staged_ = staged_,
            .loaded_ = nullptr,
            .owns_socket_ = owns_socket,
            .check_stageable_ = check_stageable,
            .resolve_application_dispatch_ = false,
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
        throw std::logic_error("listen() is only available before HTTP server group startup");
    }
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

std::shared_ptr<listener_backend> http_server_group_state::make_listener_backend(std::shared_ptr<http_server_group_state> target) {
    return server_listener_backend<http_server_group_state>::make_listener_backend(std::move(target));
}

task<void> http_server_group_state::add(worker_ref caller, owned_listen_configs input, std::shared_ptr<prepared_listener_state> transaction) {
    return server_listener_backend<http_server_group_state>::add(std::move(caller), std::move(input), std::move(transaction));
}

task<void> http_server_group_state::remove(worker_ref caller, asio::ip::tcp::endpoint target, listener_remove_options options) {
    return server_listener_backend<http_server_group_state>::remove(std::move(caller), std::move(target), options);
}

task<void> http_server_group_state::wait_connections(worker_ref caller, asio::ip::tcp::endpoint target, operation_options options) {
    return server_listener_backend<http_server_group_state>::wait_connections(std::move(caller), std::move(target), std::move(options));
}

task<void> http_server_group_state::replace_tls(worker_ref caller, asio::ip::tcp::endpoint target, owned_tls_config config) {
    return server_listener_backend<http_server_group_state>::replace_tls(std::move(caller), std::move(target), std::move(config));
}

task<bool> http_server_group_state::close_connection(worker_ref caller, std::uint64_t connection_id) {
    return server_listener_backend<http_server_group_state>::close_connection(std::move(caller), connection_id);
}

#if !defined(_WIN32)
task<listener_sockets> http_server_group_state::duplicate(worker_ref caller, asio::ip::tcp::endpoint target) {
    return server_listener_backend<http_server_group_state>::duplicate(std::move(caller), std::move(target));
}
#endif

http_server_stats http_server_group_state::stats() const {
    return server_listener_backend<http_server_group_state>::stats();
}

bool http_server_group_state::owns_staged_listener_socket(native_socket socket) const noexcept {
    return std::ranges::any_of(staged_, [socket](const auto& input) {
        return input->owns_socket(socket);
    });
}

std::shared_ptr<http_server_group_state> http_server_group_state::pin_backend() const noexcept {
    return std::const_pointer_cast<http_server_group_state>(shared_from_this());
}

runtime_control_gate& http_server_group_state::control_gate() noexcept {
    return gate_;
}

http_server_group_state::empty_pin http_server_group_state::pin_running_runtime(const char*) const {
    require_running();
    return {};
}

http_server_group_state::empty_pin http_server_group_state::try_pin_stats_runtime() const noexcept {
    return {};
}

http_server_stats http_server_group_state::worker_stats(empty_pin, std::size_t worker_index) const {
    return workers_[worker_index]->stats();
}

void http_server_group_state::append_host_stats(empty_pin, http_server_stats& total) const {
#if defined(_WIN32)
    total.connections_refused_ += acceptor_->refused();
    total.accept_failures_ += acceptor_->accept_failures();
#else
    (void)total;
#endif
}

std::size_t http_server_group_state::backend_worker_count(empty_pin) const noexcept {
    return workers_.size();
}

bool http_server_group_state::backend_running(empty_pin) const noexcept {
    if (closing_.load(std::memory_order_acquire) || !started_) {
        return false;
    }
    return std::ranges::all_of(workers_, [](const auto& worker) {
        return worker->loop_.valid() && worker->loop_.worker().accepting();
    });
}

bool http_server_group_state::post_worker_control(empty_pin, std::size_t worker_index, move_only_function<void()> command) const {
    return workers_[worker_index]->mark_worker_touched() && workers_[worker_index]->loop_.defer_cleanup(std::move(command));
}

stop_token http_server_group_state::backend_stop_token(empty_pin) const noexcept {
    return workers_.front()->token_;
}

#if defined(_WIN32)
windows_acceptor* http_server_group_state::backend_acceptor(empty_pin) const noexcept {
    return acceptor_.get();
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
http3_worker_directory* http_server_group_state::backend_http3_directory(empty_pin) const noexcept {
    return directory_.get();
}
#endif

void http_server_group_state::validate_new_group_listeners(const http_server_listener_definitions& definitions_value) const {
    require_open();
    for (const auto& existing : group_listeners_) {
        if (existing.active_) {
            check_listener_endpoint_conflict(existing.definition_, definitions_value);
        }
    }
}

std::size_t http_server_group_state::find_group_listener(const asio::ip::tcp::endpoint& target) const {
    for (std::size_t index = 0; index != group_listeners_.size(); ++index) {
        if (group_listeners_[index].active_ && group_listeners_[index].definition_.endpoint_ == target) {
            return index;
        }
    }
    throw std::invalid_argument("no connection service serves this endpoint");
}

void http_server_group_state::collect_connection_waiters(empty_pin, const asio::ip::tcp::endpoint& target, std::vector<std::shared_ptr<connection_count>>& counts, std::vector<stop_token>& stops) const {
    require_running();
    counts.reserve(workers_.size());
    stops.reserve(workers_.size() + 1);
    for (const auto& worker : workers_) {
        counts.push_back(worker->connections_.listener_connections(target));
        stops.push_back(worker->token_);
    }
}

bool http_server_group_state::close_worker_connection(empty_pin, std::size_t worker_index, std::uint64_t id) const {
    return workers_[worker_index]->close_connection(id);
}

listener_slot_info http_server_group_state::resolve_listener_slot(empty_pin, const asio::ip::tcp::endpoint& target) const {
    require_running();
    const auto& entry = group_listeners_[find_group_listener(target)];
    return {
        .slot_ = entry.slot_,
        .is_https_ = std::holds_alternative<http_server_listener_definition::tls>(entry.definition_.transport_),
        .has_http3_ = entry.definition_.http3_.has_value(),
        .external_ = entry.external_,
    };
}

std::size_t http_server_group_state::validate_replace_tls(empty_pin, const asio::ip::tcp::endpoint& target, const tls_config& config) const {
    require_running();
    const auto& entry = group_listeners_[find_group_listener(target)];
    const auto* policy = std::get_if<http_server_listener_definition::tls>(&entry.definition_.transport_);
    if (policy == nullptr) {
        throw std::invalid_argument("the connection service does not use TLS");
    }
    ensure_same_http_server_tls_policy(*policy, config);
    return entry.slot_;
}

void http_server_group_state::adopt_worker_tls(empty_pin, std::size_t worker_index, std::size_t slot, const std::shared_ptr<const http_server_tls_identities>& identities) const {
    auto& state = *workers_[worker_index];
    state.require_running();
    state.connections_.adopt_tls_identities(slot, identities);
    std::get<http_server_listener_definition::tls>(state.services_[slot].definition_.transport_).identities_ = identities;
}

void http_server_group_state::commit_replace_tls(empty_pin, const asio::ip::tcp::endpoint& target, std::shared_ptr<const http_server_tls_identities> identities, std::shared_ptr<const http_server_tls_identities>& retired) {
    require_running();
    auto& entry = group_listeners_[find_group_listener(target)];
    auto& stored = std::get<http_server_listener_definition::tls>(entry.definition_.transport_).identities_;
    retired = std::exchange(stored, std::move(identities));
}

void http_server_group_state::remove_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot, std::shared_ptr<void> receipt, listener_remove_options options) const {
    auto& state = *workers_[worker_index];
    state.require_running();
    state.connections_.remove_listener(slot, std::move(receipt), options);
    state.services_[slot].active_ = false;
}

void http_server_group_state::commit_remove_listener(empty_pin, const asio::ip::tcp::endpoint& target, std::size_t, std::optional<http_server_listener_definition>& retired) {
    require_running();
    const auto index = find_group_listener(target);
    retired.emplace(std::move(group_listeners_[index].definition_));
    group_listeners_[index].active_ = false;
}

#if !defined(_WIN32)
listener_socket_duplicates http_server_group_state::duplicate_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot) const {
    auto& state = *workers_[worker_index];
    state.require_running();
    return state.connections_.duplicate_listener(slot);
}
#endif

task<http_server_listener_candidate> http_server_group_state::prepare_addition_candidate(empty_pin, worker_ref caller, owned_listen_configs input, bool external) {
    const auto validation = listener_validation_;
    const bool blocking = input.needs_tls_preparation();
    auto prepare_fn = [input = std::move(input), external, validation, origin = key_origin_, observe_client_hello = observe_client_hello_, prepare_sessions = started_]() mutable {
        http_server_listener_candidate candidate;
        append_listener_definitions(candidate.definitions_, input, external, validation, origin);
        // Before startup, an external service stages definitions only.
        if (prepare_sessions) {
            candidate.sessions_ = prepare_listener_sessions(candidate.definitions_, validation.worker_count_, observe_client_hello);
        }
        return candidate;
    };
    require_caller_accepting(caller);
    if (blocking) {
        co_return co_await run_listener_control_blocking(std::move(caller), std::move(prepare_fn));
    }
    co_return prepare_fn();
}

task<listener_addition_slots> http_server_group_state::allocate_addition_slots(empty_pin, worker_ref caller, http_server_listener_candidate& candidate, bool external) {
    require_running();
    validate_new_group_listeners(candidate.definitions_);
    group_listeners_.reserve(group_listeners_.size() + candidate.definitions_.size());
    listener_addition_slots slots;
    slots.first_slot_ = listener_slots_;
    slots.external_ = external;
    auto next_http3 = http3_slot_count_;
    slots.http3_slots_ = assign_http3_slots(candidate.definitions_, next_http3);
    // Reserve IDs only. Install each worker's entries in its prepare round
    // so the shared discard round also covers partial worker installation.
    if (!caller.accepting()) {
        throw std::logic_error("HTTP server caller is stopping");
    }
    listener_slots_ += candidate.definitions_.size();
    http3_slot_count_ = next_http3;
    co_return slots;
}

void http_server_group_state::prepare_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot, std::optional<std::size_t> http3_slot, http_server_listener_candidate& candidate, std::size_t definition_index, bool external) const {
    auto& state = *workers_[worker_index];
    state.require_open();
    auto definition = candidate.definitions_[definition_index].clone();
    // A failed batch can leave gaps on workers that did not prepare it.
    if (state.services_.size() <= slot) {
        state.services_.resize(slot + 1);
    }
#if defined(RUVIA_ENABLE_HTTP3)
    state.connections_.prepare_listener(slot, http3_slot, definition, external, std::move(candidate.sessions_[worker_index][definition_index]), directory_.get());
#else
    state.connections_.prepare_listener(slot, http3_slot, definition, external, std::move(candidate.sessions_[worker_index][definition_index]));
#endif
    definition.inherited_sockets_.reset();
    state.services_[slot] = {std::move(definition), external, true, http3_slot};
}

void http_server_group_state::open_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot) const noexcept {
    auto& state = *workers_[worker_index];
    if (!state.closing_.load(std::memory_order_acquire) && slot < state.services_.size() && state.services_[slot].active_) {
        state.connections_.open_listener(slot);
        state.services_[slot].published_ = true;
        state.started_ = true;
    }
}

void http_server_group_state::discard_worker_listener(empty_pin, std::size_t worker_index, std::size_t slot, std::shared_ptr<void> receipt) const noexcept {
    auto& state = *workers_[worker_index];
    state.connections_.discard_listener(slot, std::move(receipt));
    if (slot < state.services_.size()) {
        state.services_[slot] = {};
    }
}

bool http_server_group_state::commit_addition(empty_pin pin, http_server_listener_candidate& candidate, const listener_addition_slots& slots) noexcept {
    if (!backend_running(pin)) {
        return false;
    }
    static_assert(std::is_nothrow_move_constructible_v<group_listener_entry>);
    auto slot = slots.first_slot_;
    for (auto& definition : candidate.definitions_) {
        definition.inherited_sockets_.reset();
        group_listeners_.push_back({std::move(definition), slot++, slots.external_, true});
    }
    return true;
}

const http_server_listener_definition& http_server_group_state::addition_definition(const http_server_listener_candidate& candidate, std::size_t index) const noexcept {
    return candidate.definitions_[index];
}

std::size_t http_server_group_state::addition_definition_count(const http_server_listener_candidate& candidate) const noexcept {
    return candidate.definitions_.size();
}

template <typename function_type>
task<void> http_server_group_state::control(worker_ref caller, std::shared_ptr<http_server_state> worker, function_type function) {
    return run_posted_control(
        std::move(caller), [worker](auto command) {
        return worker->mark_worker_touched() && worker->loop_.defer_cleanup(std::move(command));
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

template <typename function_type>
task<void> http_server_group_state::async_control(worker_ref caller, std::shared_ptr<http_server_state> worker, function_type function) {
    return run_posted_control(
        std::move(caller), [worker](auto command) {
        return worker->mark_worker_touched() && worker->loop_.defer_cleanup(std::move(command));
    }, [worker, function = std::move(function)](const auto& receipt) mutable {
        try {
            worker->require_open();
            // Keep the callable address-stable until the task and
            // its completion callback have both been reclaimed.
            auto operation = std::make_shared<function_type>(std::move(function));
            auto finish = receipt;
            ++worker->controls_;
            try {
                ruvia::async_start((*operation)(worker), asio::bind_executor(asio_executor(worker->loop_), std::move(finish).bind([worker, operation](const auto& done, std::exception_ptr failure) {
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

task<void> http_server_group_state::open_prepared(std::shared_ptr<http_server_group_state> self, worker_ref caller, std::size_t first) {
    co_await run_worker_control_round(
        caller, self->workers_.size(),
        [self, first](std::size_t worker_index) noexcept {
        auto& worker = *self->workers_[worker_index];
        if (!worker.closing_.load(std::memory_order_acquire)) {
            for (auto index = first; index != worker.services_.size(); ++index) {
                if (worker.services_[index].active_) {
                    worker.connections_.open_listener(index);
                    worker.services_[index].published_ = true;
                }
            }
            worker.started_ = true;
        }
    },
        [self](std::size_t worker_index, move_only_function<void()> command) {
        return self->post_worker_control({}, worker_index, std::move(command));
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
        [self, first](const auto& receipt) noexcept {
        const auto& services = self->workers_.front()->services_;
        for (auto index = first; index != services.size(); ++index) {
            if (services[index].active_ && !services[index].external_) {
                self->acceptor_->open_listener(index);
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
        auto existing = std::make_shared<http_server_listener_candidate>();
        co_await control(caller, self->workers_.front(), [existing](http_server_state& state) {
            for (const auto& entry : state.services_) {
                existing->definitions_.push_back(entry.definition_.clone());
            }
        });
        const auto first = existing->definitions_.size();
        const auto validation = self->listener_validation_;
        const bool blocking = needs_tls_preparation(inputs, existing->definitions_);
        auto prepare_fn = [inputs = std::move(inputs), existing, validation, origin = self->key_origin_, observe_client_hello = self->observe_client_hello_]() mutable {
            http_server_listener_definitions loaded;
            for (const auto& input : inputs) {
                append_listener_definitions(loaded, *input, false, validation, origin);
            }
            check_listener_endpoint_conflict(existing->definitions_, loaded);
            for (auto& definition : loaded) {
                existing->definitions_.push_back(std::move(definition));
            }
            existing->sessions_ = prepare_listener_sessions(existing->definitions_, validation.worker_count_, observe_client_hello);
        };
        require_caller_accepting(caller);
        if (blocking) {
            co_await run_listener_control_blocking(caller, std::move(prepare_fn));
        } else {
            prepare_fn();
        }
        self->require_open();
        auto added = std::make_shared<http_server_listener_definitions>();
        for (auto index = first; index != existing->definitions_.size(); ++index) {
            added->push_back(existing->definitions_[index].clone());
        }
        for (std::size_t index = 0; index != self->workers_.size(); ++index) {
            co_await control(caller, self->workers_[index], [added, &trusted_proxies, index](http_server_state& state) {
                if (trusted_proxies) {
                    state.options_.trusted_proxies_ = std::move((*trusted_proxies)[index]);
                }
                state.append(*added, false);
            });
        }
        self->group_listeners_.reserve(existing->definitions_.size());
        self->http3_slot_count_ += count_http3_slots(std::span<const http_server_listener_definition>(existing->definitions_).subspan(first));
        for (auto index = first; index != existing->definitions_.size(); ++index) {
            auto stored = existing->definitions_[index].clone();
            stored.inherited_sockets_.reset();
            self->group_listeners_.push_back({std::move(stored), index, false, true});
        }
        self->listener_slots_ = existing->definitions_.size();
#if defined(_WIN32)
        self->require_open();
        co_await self->acceptor_->start(caller);
        co_await self->acceptor_->serve(caller);
#endif
        // Every owner prepares, but none admits before the final prepare.
        for (std::size_t index = 0; index != self->workers_.size(); ++index) {
            co_await async_control(caller, self->workers_[index], [prepared = std::move(existing->sessions_[index])](auto worker) mutable {
                return http_server_state::prepare_start_owned(std::move(worker), std::move(prepared));
            });
        }
        if (!caller.accepting()) {
            throw std::logic_error("HTTP server caller is stopping");
        }
        self->require_open();
        co_await open_prepared(self, caller, 0);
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
        co_await run_add_locked(*self, std::move(caller), std::move(input), true, {});
        co_return;
    }
    co_await self->build_callbacks(caller);
    auto candidate = co_await self->prepare_addition_candidate({}, caller, std::move(input), true);
    self->require_open();
    self->validate_new_group_listeners(candidate.definitions_);
    self->group_listeners_.reserve(self->group_listeners_.size() + candidate.definitions_.size());
    auto staged = std::make_shared<std::vector<std::vector<http_server_state::service>>>();
    staged->reserve(self->workers_.size());
    for (std::size_t worker = 0; worker != self->workers_.size(); ++worker) {
        auto& entries = staged->emplace_back();
        entries.reserve(candidate.definitions_.size());
        for (const auto& definition : candidate.definitions_) {
            entries.push_back({definition.clone(), true, true, std::nullopt});
        }
    }
    const auto first = self->listener_slots_;
    if (!caller.accepting()) {
        throw std::logic_error("HTTP server caller is stopping");
    }
    std::exception_ptr failure;
    try {
        for (std::size_t index = 0; index != self->workers_.size(); ++index) {
            co_await control(caller, self->workers_[index], [staged, index](http_server_state& state) {
                state.services_.reserve(state.services_.size() + (*staged)[index].size());
                for (auto& entry : (*staged)[index]) {
                    state.services_.push_back(std::move(entry));
                }
            });
        }
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure) {
        self->close();
        co_await self->join_closed(caller);
        std::rethrow_exception(failure);
    }
    for (std::size_t index = 0; index != candidate.definitions_.size(); ++index) {
        self->group_listeners_.push_back({std::move(candidate.definitions_[index]), first + index, true, true});
    }
    self->listener_slots_ += candidate.definitions_.size();
}

task<void> http_server_group_state::adopt_owned(std::shared_ptr<http_server_group_state> self, worker_ref caller, std::size_t index, owned_endpoint endpoint, socket_owner socket, owned_adopt_options options) {
    auto lease = co_await self->gate_.acquire(caller);
    self->require_running();
    if (index >= self->workers_.size()) {
        throw std::out_of_range("HTTP server group worker index");
    }
    co_await control(caller, self->workers_[index], [&socket, &endpoint, &options](http_server_state& state) {
        state.adopt(endpoint.view(), std::exchange(socket.socket_, invalid_native_socket), options.view());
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
    for (const auto& worker : workers_) {
        for (auto& entry : worker->services_) {
            entry.definition_.inherited_sockets_.reset();
        }
    }
#if defined(RUVIA_ENABLE_HTTP3) && !defined(_WIN32)
    const auto http3_slots = (std::max)(http3_slot_count_, workers_.front()->http3_slots_);
    for (std::size_t index = 0; index != http3_slots; ++index) {
        directory_->close_unclaimed_listener_sockets(index);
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
        if (!worker->loop_.valid() || !worker->loop_.worker().accepting()) {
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
