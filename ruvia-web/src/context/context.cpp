#include "ruvia/context.h"

#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "context/context_access.h"
#include "context/context_services.h"
#include "ruvia/connection_info.h"
#include "ruvia/http_request.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

context::context(detail::context_request_storage& storage) :
    request_storage_(storage),
    operation_scope_(storage.services_.worker()) {}

context::~context() = default;

std::exception_ptr context::exception() const noexcept {
    return request_storage_.dispatch_.error_;
}

void context::store_error(std::exception_ptr exception) noexcept {
    request_storage_.dispatch_.error_ = std::move(exception);
}

ruvia::request_state& context::state() & noexcept {
    return request_storage_.dispatch_.state_;
}

const ruvia::request_state& context::state() const& noexcept {
    return request_storage_.dispatch_.state_;
}

detail::context_services& context::runtime_services() noexcept {
    return request_storage_.services_;
}

const detail::context_services& context::runtime_services() const noexcept {
    return request_storage_.services_;
}

worker_services context::services() const noexcept {
    const auto& runtime = runtime_services();
    const auto& policy = runtime.worker_policy();
    const auto base = ::ruvia::worker_services(runtime.worker(), runtime.stop_token(), runtime.worker_stop_token(), policy.states_, policy.clients_, operation_scope_, runtime.io_metrics(), policy.env_);
    const auto& router = runtime.router();
    return base.overlay(router.clients_, router.states_);
}

ruvia::request_state& upgraded_context::state() & noexcept {
    return context_->state();
}

const ruvia::request_state& upgraded_context::state() const& noexcept {
    return context_->state();
}

const worker_ref& upgraded_context::worker() const& noexcept {
    return context_->worker();
}

::ruvia::stop_token upgraded_context::stop_token() const noexcept {
    return context_->stop_token();
}

::ruvia::stop_token upgraded_context::worker_stop_token() const noexcept {
    return context_->worker_stop_token();
}

ruvia::worker_services upgraded_context::services() const noexcept {
    return context_->services();
}

const connection_info& upgraded_context::connection() const& noexcept {
    return context_->connection();
}

std::shared_ptr<void> upgraded_context::connection_state() const noexcept {
    return context_->connection_state();
}

void upgraded_context::abort_connection() noexcept {
    context_->abort_connection();
}

bool upgraded_context::early_data() const noexcept {
    return context_->early_data();
}

std::string upgraded_context::url_for(std::string_view pattern, argument_list<std::string_view> values) const {
    return context_->url_for(pattern, values.span());
}

detail::request_bindings& context::request_bindings() noexcept {
    return request_storage_.dispatch_.state_.bindings_;
}

const detail::request_bindings& context::request_bindings() const noexcept {
    return request_storage_.dispatch_.state_.bindings_;
}

connection_info detail::context_services::resolve_connection_info(
    const http_request& request) const noexcept {
    auto resolved = get_connection_info();
    if (!peer_trusted() || worker_policy().trusted_proxies_ == nullptr) {
        return resolved;
    }
    const auto forwarded = worker_policy().trusted_proxies_->resolve(resolved.remote().address(), request);
    if (forwarded.from_forwarded_header()) {
        resolved.apply_forwarded(forwarded.address(), forwarded.scheme());
    }
    return resolved;
}

namespace detail {

upgraded_context& require_route_websocket_context(context& context_value) {
    return context_access::services(context_value).response_output().session<websocket>().upgraded();
}

websocket& require_route_websocket(context& context_value) {
    return context_access::services(context_value).response_output().session<websocket>().session();
}

upgraded_context& require_route_tunnel_context(context& context_value) {
    return context_access::services(context_value).response_output().session<http_tunnel>().upgraded();
}

http_tunnel& require_route_tunnel(context& context_value) {
    return context_access::services(context_value).response_output().session<http_tunnel>().session();
}

}  // namespace detail

}  // namespace ruvia
