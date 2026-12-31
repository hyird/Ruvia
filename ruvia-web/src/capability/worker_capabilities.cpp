#include "capability/worker_capabilities.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/execution_context.hpp>

#include "capability/worker_state.h"
#include "client/pool/http_client_registry.h"
#include "context/context_services.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/env.h"
#include "ruvia/http_client.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/web_worker.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "server/server_options.h"

namespace ruvia::detail {

class worker_retained_io_service final : public asio::execution_context::service {
public:
    static inline asio::execution_context::id id{};

    explicit worker_retained_io_service(asio::execution_context& owner) noexcept :
        asio::execution_context::service(owner) {}

    void shutdown() override {
        owner_ = nullptr;
        worker_id_ = 0;
        token_ = {};
    }

    void publish(const worker_capabilities* owner, const worker_ref& worker, retained_io_token token) noexcept {
        owner_ = owner;
        worker_id_ = worker.id();
        token_ = token;
    }

    void clear(const worker_capabilities* owner) noexcept {
        if (owner_ == owner) {
            owner_ = nullptr;
            worker_id_ = 0;
            token_ = {};
        }
    }

    [[nodiscard]] retained_io_token token(const worker_ref& worker) const noexcept {
        if (owner_ == nullptr || worker.id() != worker_id_) {
            return {};
        }
        return token_;
    }

private:
    const worker_capabilities* owner_{nullptr};
    worker_id worker_id_{0};
    retained_io_token token_{};
};

retained_io_token active_retained_io_token(asio::execution_context& context, const worker_ref& worker) noexcept {
    if (!worker.valid() || !worker.is_current() || !asio::has_service<worker_retained_io_service>(context)) {
        return {};
    }
    return asio::use_service<worker_retained_io_service>(context).token(worker);
}

namespace {

[[nodiscard]] worker_ref require_worker_capabilities_worker(const worker_ref& worker_value) {
    if (!worker_value.valid()) {
        throw std::invalid_argument("worker capabilities require a valid worker");
    }
    return worker_value;
}

}  // namespace

worker_capabilities::worker_capabilities(const event_loop_ref& loop, worker_capability_definitions definitions, const http_server_options& options) :
    worker_(require_worker_capabilities_worker(loop.worker())),
    io_(asio_context(loop)),
    runtime_(loop, std::move(definitions.plan_), options.server_.http_client_worker_),
    worker_state_definitions_(definitions.worker_states_),
    rate_limiter_(options.rate_limit_ ? std::optional<rate_limit_rule>(options.rate_limit_->rule_) : std::nullopt,
        route_rate_limit_presence::absent,
        options.rate_limit_ ? options.rate_limit_->capacity_per_worker_ : default_rate_limit_capacity_per_worker),
    worker_services_{
        .worker_ = worker_,
        .clients_ = worker_client_registry_view::detached(),
        .rate_limiter_ = &rate_limiter_,
        .env_ = options.env_,
        .max_decoded_body_bytes_ = options.server_.max_buffered_body_bytes_,
        .request_target_policy_ = options.server_.request_target_policy_,
        .precompressed_static_files_ = options.server_.compression_.has_value(),
        .file_io_timeout_ = options.server_.write_timeout_,
        .handler_timeout_ = options.server_.handler_timeout_,
        .connection_failure_ = &options.connection_failure_,
        .trusted_proxies_ = &options.trusted_proxies_,
    } {
}

worker_capabilities::~worker_capabilities() {
    release_retained_io();
    if (worker_states_) {
        std::terminate();
    }
}

task<void> worker_capabilities::start() {
    // 独立宿主在构造后、启动前才安装代理配置。
    if (worker_services_.trusted_proxies_->empty()) {
        worker_services_.trusted_proxies_ = nullptr;
    }
    worker_services_.states_ = &worker_states_.emplace(worker_state_definitions_);
    try {
        co_await runtime_.start();
        worker_services_.clients_ = runtime_.client_registries();
    } catch (...) {
        worker_services_.states_ = nullptr;
        worker_states_.reset();
        throw;
    }
}

bool worker_capabilities::has_live_peer_dependencies() const noexcept {
    return runtime_.has_live_peer_dependencies();
}

void worker_capabilities::activate_retained_io() {
    if (!has_live_peer_dependencies() || retained_io_) {
        return;
    }
    auto& service = asio::use_service<worker_retained_io_service>(io_);
    retained_io_lease lease(worker_);
    if (!lease) {
        return;
    }
    auto& active = retained_io_.emplace(std::move(lease));
    retained_io_service_ = &service;
    service.publish(this, worker_, active.token());
}

void worker_capabilities::release_retained_io() noexcept {
    if (!retained_io_) {
        return;
    }
    if (worker_.valid() && retained_io_service_ != nullptr) {
        retained_io_service_->clear(this);
    }
    retained_io_service_ = nullptr;
    auto retired = std::exchange(retained_io_, std::nullopt);
    retired.reset();
}

void worker_capabilities::close_now() noexcept {
    runtime_.close_now();
}

void worker_capabilities::retire_immediately() noexcept {
    runtime_.retire_immediately();
    release_retained_io();
    worker_services_.states_ = nullptr;
    worker_states_.reset();
}

task<void> worker_capabilities::stop() {
    try {
        co_await runtime_.stop();
    } catch (...) {
        worker_services_.states_ = nullptr;
        worker_states_.reset();
        throw;
    }
    worker_services_.states_ = nullptr;
    worker_states_.reset();
}

connection_context_services worker_capabilities::make_connection_context_services(const stop_token& stop_token_value) {
    return connection_context_services(worker_services_, stop_token_value);
}

const worker_state_registry* worker_capabilities::worker_states() const noexcept {
    return worker_services_.states_;
}

std::vector<borrowed_clients::binding_type>::const_iterator borrowed_clients::lower_bound(const void* key, std::string_view alias) const noexcept {
    return std::lower_bound(bindings_.begin(), bindings_.end(), key, [alias](const binding_type& item, const void* kind) {
        return item.key_ == kind ? item.alias_ < alias : std::less<const void*>{}(item.key_, kind);
    });
}

void borrowed_clients::bind(const worker_ref& worker, const borrowed_client_installer& binding) {
    if (worker.id() != binding.worker_) {
        throw std::invalid_argument("borrowed client must belong to the host worker");
    }
    const auto alias = binding.alias_.view();
    validate_capability_alias(alias, "borrowed client alias must not be empty");
    const auto pos = lower_bound(binding.key_, alias);
    if (pos != bindings_.end() && pos->key_ == binding.key_ && pos->alias_ == alias) {
        throw std::invalid_argument("borrowed client alias is already bound");
    }
    bindings_.insert(pos, binding_type{binding.key_, std::string(alias), binding.client_});
}

const void* borrowed_clients::find(const void* key, std::string_view alias) const noexcept {
    const auto pos = lower_bound(key, alias);
    return pos != bindings_.end() && pos->key_ == key && pos->alias_ == alias ? pos->client_ : nullptr;
}

}  // namespace ruvia::detail

namespace ruvia {

bool worker_client_registry_view::attached() const noexcept {
    return borrowed_ != nullptr || (runtime_ && runtime_->published());
}

const void* worker_client_registry_view::find_borrowed(const void* kind_key, std::string_view alias) const noexcept {
    return borrowed_ == nullptr ? nullptr : borrowed_->find(kind_key, alias);
}

void* worker_client_registry_view::find_registry(const void* key) const noexcept {
    return runtime_ ? runtime_->find_registry(key) : nullptr;
}

http_executor worker_client_registry_view::http_client(capability_scope& capability_scope, const stop_token& stop_token_value) const {
    return http_client(default_capability_alias, capability_scope, stop_token_value);
}

http_executor worker_client_registry_view::http_client(std::string_view alias, capability_scope& capability_scope, const stop_token& stop_token_value) const {
    if (const auto* const borrowed = borrowed_extension<::ruvia::http_client>(alias)) {
        return borrowed->executor().bind_caller_scope(capability_scope, stop_token_value);
    }
    if (auto* const registry = capability_registry<detail::http_client_registry>()) {
        return registry->get(alias, capability_scope, stop_token_value);
    }
    throw http_client_error(make_error_code(http_client_errc::not_configured), "http client is not configured");
}

void* const_worker_services::worker_state_instance(const void* type_key) const {
    auto* instance = router_states_ == nullptr ? nullptr : router_states_->instance(type_key);
    if (instance == nullptr && worker_states_ != nullptr) {
        instance = worker_states_->instance(type_key);
    }
    if (instance == nullptr) {
        throw std::logic_error("worker state type is not registered: call application::use_worker_state<state_type>() or router::bind_worker_state()");
    }
    return instance;
}

const ruvia::env& const_worker_services::env() const noexcept {
    static const ruvia::env empty;
    return env_ != nullptr ? *env_ : empty;
}

http_executor const_worker_services::http_client() const {
    return http_client(default_capability_alias);
}

http_executor const_worker_services::http_client(std::string_view alias) const {
    if (const auto deadline = handler_deadline().timeout()) {
        return clients_.http_client(alias, *operation_scope_, *stop_token_).with_options({.timeout_ = deadline});
    }
    return clients_.http_client(alias, *operation_scope_, *stop_token_);
}

http_executor worker_services::http_client() const {
    return base_.http_client();
}

http_executor worker_services::http_client(std::string_view alias) const {
    return base_.http_client(alias);
}

template <typename host_type>
http_executor worker_services_access<host_type>::http_client() const& {
    return const_services().http_client();
}

template <typename host_type>
http_executor worker_services_access<host_type>::http_client(std::string_view alias) const& {
    return const_services().http_client(alias);
}

template http_executor worker_services_access<context>::http_client() const&;
template http_executor worker_services_access<context>::http_client(std::string_view) const&;
template http_executor worker_services_access<upgraded_context>::http_client() const&;
template http_executor worker_services_access<upgraded_context>::http_client(std::string_view) const&;
template http_executor worker_services_access<request_stream>::http_client() const&;
template http_executor worker_services_access<request_stream>::http_client(std::string_view) const&;
template http_executor worker_services_access<web_worker_context>::http_client() const&;
template http_executor worker_services_access<web_worker_context>::http_client(std::string_view) const&;
template http_executor worker_services_access<worker_capability_runtime>::http_client() const&;
template http_executor worker_services_access<worker_capability_runtime>::http_client(std::string_view) const&;

}  // namespace ruvia
