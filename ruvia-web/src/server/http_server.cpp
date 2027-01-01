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

// The single host's callbacks are built once, for its one member.
http_server_callbacks_factory single_callbacks(http_server_callbacks callbacks) {
    return [callbacks = std::move(callbacks)](const worker_ref&) mutable {
        return std::move(callbacks);
    };
}

}  // namespace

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
    state_(std::make_shared<detail::http_server_group_state>(std::span<const worker_ref>(&worker, 1), single_callbacks(std::move(callbacks)), std::move(config))) {
    state_->bind_stop();
}
http_server::~http_server() {
    state_->close();
}
task<prepared_listener> http_server::prepare_listeners(argument_list<listen_config> configs) & {
    return listener_controls::prepare_listeners(worker(), configs.span());
}
task<void> http_server::add_listener(listen_config config) & {
    return listener_controls::add_listener(worker(), std::move(config));
}
task<void> http_server::remove_listener(const listener_endpoint& endpoint, listener_remove_options options) & {
    return listener_controls::remove_listener(worker(), endpoint, options);
}
task<void> http_server::replace_listener(const listener_endpoint& endpoint, listen_config config, listener_remove_options options) & {
    return listener_controls::replace_listener(worker(), endpoint, std::move(config), options);
}
task<void> http_server::wait_connections_closed(const listener_endpoint& endpoint, operation_options options) & {
    return listener_controls::wait_connections_closed(worker(), endpoint, std::move(options));
}
task<void> http_server::replace_tls_identities(const listener_endpoint& endpoint, server_tls_config config) & {
    return listener_controls::replace_tls_identities(worker(), endpoint, std::move(config));
}
task<bool> http_server::close_connection(std::uint64_t id) & {
    return listener_controls::close_connection(worker(), id);
}
#ifndef _WIN32
task<listener_sockets> http_server::duplicate_listener_sockets(const listener_endpoint& endpoint) const& {
    return listener_controls::duplicate_listener_sockets(worker(), endpoint);
}
#endif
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
void http_server::edit_configuration(function_ref<void(detail::app_configuration&)> edit) const {
    state_->edit_configuration(edit);
}
void http_server::require_stopped(const char* running_message) const {
    state_->require_stopped(running_message);
}

http_server_group::http_server_group(argument_list<worker_ref> workers) :
    http_server_group(workers.span(), [](const worker_ref&) {
        return http_server_callbacks{};
    }, server_config{}) {}
http_server_group::http_server_group(argument_list<worker_ref> workers, http_server_callbacks_factory callbacks, server_config config) :
    state_(std::make_shared<detail::http_server_group_state>(workers.span(), std::move(callbacks), std::move(config))) {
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
void http_server_group::edit_configuration(function_ref<void(detail::app_configuration&)> edit) const {
    state_->edit_configuration(edit);
}
void http_server_group::require_stopped(const char* running_message) const {
    state_->require_stopped(running_message);
}

template class listener_controls<http_server>;
template class listener_controls<http_server_group>;
template class standalone_host_configuration<http_server>;
template class standalone_host_configuration<http_server_group>;

}  // namespace ruvia
