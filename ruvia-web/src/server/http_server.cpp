#include "ruvia/http_server.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <utility>

#include "server/http_server_internal.h"
#include "server/listener/server_listener.h"

namespace ruvia {
namespace {

// The one add chain of every host: inputs are owned before the cold task
// exists, so a dropped task still closes inherited sockets and cleanses secrets.
template <typename backend_type, typename config_arg>
task<prepared_listener> prepare_owned(backend_type& backend, worker_ref caller, config_arg&& configs) {
    auto input = [&] {
        if constexpr (std::same_as<backend_type, detail::http_server_group_state>) {
            return backend.own_listener_configs(std::forward<config_arg>(configs));
        } else {
            return backend.own(std::forward<config_arg>(configs));
        }
    }();
    auto transaction = detail::prepared_listener_access::make(caller);
    return detail::prepared_listener_access::launch(transaction, backend.add(std::move(caller), std::move(input), transaction));
}

// The single host's callbacks are built once, for its one member.
http_server_callbacks_factory single_callbacks(http_server_callbacks callbacks) {
    return [callbacks = std::move(callbacks)](const worker_ref&) mutable {
        return std::move(callbacks);
    };
}

}  // namespace

namespace detail {

listener_controls_base::listener_controls_base(std::shared_ptr<listener_backend> backend) noexcept :
    backend_(std::move(backend)) {}
listener_controls_base::~listener_controls_base() = default;
task<prepared_listener> listener_controls_base::do_prepare_listeners(worker_ref caller, argument_list<listen_config> configs) & {
    return prepare_owned(*backend_, std::move(caller), configs.span());
}
task<void> listener_controls_base::do_add_listener(worker_ref caller, listen_config config) & {
    return prepared_listener_access::add(prepare_owned(*backend_, std::move(caller), std::ref(config)));
}
task<void> listener_controls_base::do_remove_listener(worker_ref caller, const listener_endpoint& endpoint, listener_remove_options options) & {
    return backend_->remove(std::move(caller), listener_target(endpoint), options);
}
task<void> listener_controls_base::do_replace_listener(worker_ref caller, const listener_endpoint& endpoint, listen_config config, listener_remove_options options) & {
    auto input = backend_->own(std::ref(config));
    return backend_->replace(std::move(caller), listener_target(endpoint), std::move(input), options);
}
task<void> listener_controls_base::do_wait_connections_closed(worker_ref caller, const listener_endpoint& endpoint, operation_options options) & {
    return backend_->wait_connections(std::move(caller), listener_target(endpoint), std::move(options));
}
task<void> listener_controls_base::do_replace_tls_identities(worker_ref caller, const listener_endpoint& endpoint, server_tls_config config) & {
    return backend_->replace_tls(std::move(caller), listener_target(endpoint), owned_tls_config(std::move(config)));
}
task<bool> listener_controls_base::do_close_connection(worker_ref caller, std::uint64_t connection_id) & {
    return backend_->close_connection(std::move(caller), connection_id);
}
#ifndef _WIN32
task<listener_sockets> listener_controls_base::do_duplicate_listener_sockets(worker_ref caller, const listener_endpoint& endpoint) const& {
    return backend_->duplicate(std::move(caller), listener_target(endpoint));
}
#endif
http_server_stats listener_controls_base::stats() const {
    return backend_->stats();
}

}  // namespace detail

template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::append_listener(listen_config config) & {
    auto& self = static_cast<derived_type&>(*this);
    const auto state = self.state_;
    state->stage(std::ref(config), detail::listener_stage::append);
    return self;
}
template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::set_listeners(argument_list<listen_config> configs) & {
    auto& self = static_cast<derived_type&>(*this);
    const auto state = self.state_;
    state->stage(configs.span(), detail::listener_stage::replace);
    return self;
}
template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::clear_listeners() & {
    auto& self = static_cast<derived_type&>(*this);
    const auto state = self.state_;
    state->clear_staged();
    return self;
}
template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::apply_routes(route_configurator configure) & {
    auto& self = static_cast<derived_type&>(*this);
    self.state_->register_routes(configure);
    return self;
}
template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::clear_routes() & {
    auto& self = static_cast<derived_type&>(*this);
    self.state_->clear_routes();
    return self;
}
template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::set_trusted_proxies(trusted_proxy_config config) & {
    auto& self = static_cast<derived_type&>(*this);
    self.state_->trusted_proxies(std::move(config));
    return self;
}
template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::clear_trusted_proxies() & {
    auto& self = static_cast<derived_type&>(*this);
    self.state_->clear_trusted_proxies();
    return self;
}
template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::set_static_root(static_root_publisher publisher) & {
    auto& self = static_cast<derived_type&>(*this);
    self.state_->set_static_root(std::move(publisher));
    return self;
}
template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::clear_static_root() & {
    auto& self = static_cast<derived_type&>(*this);
    self.state_->clear_static_root();
    return self;
}
template <typename derived_type>
derived_type& standalone_host_configuration<derived_type>::set_env(ruvia::env environment) & {
    auto& self = static_cast<derived_type&>(*this);
    self.state_->set_env(std::move(environment));
    return self;
}
template <typename derived_type>
const ruvia::env& standalone_host_configuration<derived_type>::env() const& noexcept {
    return static_cast<const derived_type&>(*this).state_->env();
}
template <typename derived_type>
void standalone_host_configuration<derived_type>::request_stop() & noexcept {
    static_cast<derived_type&>(*this).state_->close();
}

http_server::http_server(worker_ref worker) :
    http_server(std::move(worker), http_server_callbacks{}, server_config{}) {}
http_server::http_server(worker_ref worker, http_server_callbacks callbacks, server_config config) :
    http_server(std::make_shared<detail::http_server_group_state>(std::span<const worker_ref>(&worker, 1), single_callbacks(std::move(callbacks)), config)) {}
http_server::http_server(std::shared_ptr<detail::http_server_group_state> state) :
    listener_controls<http_server, true>(detail::http_server_group_state::make_listener_backend(state)),
    state_(std::move(state)) {
    state_->bind_stop();
}
http_server::~http_server() {
    state_->close();
}
task<void> http_server::add_connection_service(listen_config config) & {
    const auto state = state_;
    auto input = state->own_listener_configs(std::ref(config));
    return state->add_connection_service(worker(), std::move(input));
}
task<void> http_server::adopt(const listener_endpoint& service, native_socket socket, adopt_options options) & {
    const auto state = state_;
    detail::socket_owner owner(socket);
    return state->adopt(worker(), 0, detail::owned_endpoint(service), std::move(owner), detail::owned_adopt_options(options));
}
task<void> http_server::start() & {
    const auto state = state_;
    return state->start(worker());
}
task<void> http_server::shutdown() & {
    const auto state = state_;
    return state->shutdown(worker());
}
const worker_ref& http_server::worker() const& noexcept {
    return state_->member().worker();
}
void http_server::edit_configuration(function_ref<void(detail::app_configuration&)> edit) {
    state_->edit_configuration(edit);
}
void http_server::require_stopped(const char* running_message) const {
    state_->require_stopped(running_message);
}
worker_capability_catalog http_server::capabilities() const {
    return state_->capabilities();
}
bool http_server::try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) & {
    return state_->try_set_capabilities(expected, std::move(replacement));
}

http_server_group::http_server_group(argument_list<worker_ref> workers) :
    http_server_group(workers.span(), [](const worker_ref&) {
        return http_server_callbacks{};
    }, server_config{}) {}
http_server_group::http_server_group(argument_list<worker_ref> workers, http_server_callbacks_factory callbacks, server_config config) :
    http_server_group(std::make_shared<detail::http_server_group_state>(workers.span(), std::move(callbacks), config)) {}
http_server_group::http_server_group(std::shared_ptr<detail::http_server_group_state> state) :
    listener_controls<http_server_group>(detail::http_server_group_state::make_listener_backend(state)),
    state_(std::move(state)) {
    state_->bind_stop();
}
http_server_group::~http_server_group() {
    state_->close();
}
task<void> http_server_group::add_connection_service(worker_ref caller, listen_config config) & {
    const auto state = state_;
    auto input = state->own_listener_configs(std::ref(config));
    return state->add_connection_service(std::move(caller), std::move(input));
}
task<void> http_server_group::start(worker_ref caller) & {
    const auto state = state_;
    return state->start(std::move(caller));
}
task<void> http_server_group::adopt(worker_ref caller, std::size_t index, const listener_endpoint& endpoint, native_socket socket, adopt_options options) & {
    const auto state = state_;
    detail::socket_owner owner(socket);
    return state->adopt(std::move(caller), index, detail::owned_endpoint(endpoint), std::move(owner), detail::owned_adopt_options(options));
}
task<void> http_server_group::shutdown(worker_ref caller) & {
    const auto state = state_;
    return state->shutdown(std::move(caller));
}
std::size_t http_server_group::worker_count() const noexcept {
    return state_->worker_count();
}
const worker_ref& http_server_group::worker(std::size_t index) const& {
    return state_->worker(index);
}
void http_server_group::edit_configuration(function_ref<void(detail::app_configuration&)> edit) {
    state_->edit_configuration(edit);
}
void http_server_group::require_stopped(const char* running_message) const {
    state_->require_stopped(running_message);
}
worker_capability_catalog http_server_group::capabilities() const {
    return state_->capabilities();
}
bool http_server_group::try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) & {
    return state_->try_set_capabilities(expected, std::move(replacement));
}

template class standalone_host_configuration<http_server>;
template class standalone_host_configuration<http_server_group>;

}  // namespace ruvia
