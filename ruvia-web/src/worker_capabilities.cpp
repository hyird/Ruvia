#include "worker_capabilities.h"

#include <algorithm>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/execution_context.hpp>

#include "context_services.h"
#include "http_client_pool.h"
#include "route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/env.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_client.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/web_worker.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "server_options.h"
#include "worker_state.h"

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

[[nodiscard]] void* find_slot_by_key(std::span<const worker_capability_slot> slots, const void* key) noexcept {
    for (const auto& slot : slots) {
        if (slot.key_ == key) {
            return slot.registry_.raw();
        }
    }
    return nullptr;
}

[[nodiscard]] void* lookup_extension_slot(void* lookup_context, const void* key) noexcept {
    auto& slots = *static_cast<worker_capability_slot_list*>(lookup_context);
    const auto provider = std::ranges::find(slots, key, &worker_capability_slot::key_);
    if (provider == slots.end()) {
        return nullptr;
    }
    if (provider->peer_use_ == worker_capability_slot::peer_use::none) {
        provider->peer_use_ = worker_capability_slot::peer_use::probed;
    }
    return provider->registry_.raw();
}

void destroy_http_client_registry(void* instance) noexcept {
    std::default_delete<http_client_registry>{}(static_cast<http_client_registry*>(instance));
}

bool http_client_registry_empty(const void*) noexcept {
    return true;
}

void http_client_registry_close_now(void* instance) noexcept {
    static_cast<http_client_registry*>(instance)->close_now();
}

task<void> http_client_registry_join(void* instance) {
    return static_cast<http_client_registry*>(instance)->join();
}

inline constexpr erased_capability_ops http_client_capability_ops{
    .destroy_ = &destroy_http_client_registry,
    .empty_ = &http_client_registry_empty,
    .connect_ = nullptr,
    .close_now_ = &http_client_registry_close_now,
    .join_ = &http_client_registry_join,
};

[[nodiscard]] worker_capability_slot_list build_capability_extensions(const event_loop_ref& loop, worker_capability_definitions definitions, const http_client_worker_services& http_client_services) {
    std::vector<const worker_capability_extension*> ordered;
    ordered.reserve(definitions.extensions_.size());
    for (const auto& def : definitions.extensions_) {
        if (def.key_ != nullptr && def.create_ != nullptr && def.app_config_ != nullptr) {
            ordered.push_back(&def);
        }
    }
    std::ranges::stable_sort(ordered, [](const worker_capability_extension* left, const worker_capability_extension* right) noexcept {
        return left->start_order_ < right->start_order_;
    });

    worker_capability_slot_list slots;
    slots.reserve(1U + ordered.size());
    auto client_registry = std::make_unique<http_client_registry>(asio_context(loop), loop.worker(), definitions.http_clients_, http_client_services);
    slots.push_back(worker_capability_slot{
        .key_ = http_client_capability_key(),
        .registry_ = erased_capability_registry(client_registry.release(), &http_client_capability_ops),
    });
    for (const auto* def : ordered) {
        void* const instance = def->create_(loop, def->app_config_.get(), &lookup_extension_slot, &slots);
        // Only an installed dependant can retain a provider during shutdown.
        for (auto& slot : slots) {
            if (slot.peer_use_ == worker_capability_slot::peer_use::probed) {
                slot.peer_use_ = instance == nullptr ? worker_capability_slot::peer_use::none : worker_capability_slot::peer_use::retained;
            }
        }
        if (instance != nullptr) {
            slots.push_back(worker_capability_slot{
                .key_ = def->key_,
                .registry_ = erased_capability_registry(instance, &def->ops_),
            });
        }
    }
    return slots;
}

[[nodiscard]] worker_ref require_worker_capabilities_worker(const worker_ref& worker_value) {
    if (!worker_value.valid()) {
        throw std::invalid_argument("worker capabilities require a valid worker");
    }
    return worker_value;
}

}  // namespace

worker_capabilities::worker_capabilities(const event_loop_ref& loop, worker_capability_definitions definitions, const http_server_options& options, const route_table& routes) :
    worker_(require_worker_capabilities_worker(loop.worker())),
    io_(asio_context(loop)),
    http_client_services_(make_http_client_worker_services(options.server_.http_client_worker_)),
    extensions_(build_capability_extensions(loop, definitions, http_client_services_)),
    worker_state_definitions_(definitions.worker_states_),
    rate_limiter_(options.rate_limit_ ? std::optional<rate_limit_rule>(options.rate_limit_->rule_) : std::nullopt,
        routes.has_route_rate_limit() ? route_rate_limit_presence::present : route_rate_limit_presence::absent,
        options.rate_limit_ ? options.rate_limit_->capacity_per_worker_ : default_rate_limit_capacity_per_worker),
    worker_services_{
        .worker_ = worker_,
        .clients_ = client_registries(),
        .rate_limiter_ = &rate_limiter_,
        .env_ = options.env_,
        .max_decoded_body_bytes_ = options.server_.max_buffered_body_bytes_,
        .request_target_policy_ = options.server_.request_target_policy_,
        .precompressed_static_files_ = options.compression_.has_value(),
        .file_io_timeout_ = options.server_.write_timeout_,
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
    std::exception_ptr failure;
    try {
        for (auto& slot : extensions_) {
            if (!slot.registry_.empty()) {
                co_await slot.registry_.connect();
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure != nullptr) {
        try {
            co_await stop();
        } catch (...) {
            report_unhandled_failure("worker capability teardown", std::current_exception());
        }
        std::rethrow_exception(failure);
    }
    ready_ = true;
}

bool worker_capabilities::has_live_peer_dependencies() const noexcept {
    return ready_ && std::ranges::any_of(extension_slots(), [](const worker_capability_slot& slot) {
        return slot.peer_use_ == worker_capability_slot::peer_use::retained;
    });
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
    for (auto it = extensions_.rbegin(); it != extensions_.rend(); ++it) {
        if (!ready_ || it->peer_use_ != worker_capability_slot::peer_use::retained) {
            it->close();
        }
    }
}

void worker_capabilities::retire_immediately() noexcept {
    stopped_ = true;
    for (auto it = extensions_.rbegin(); it != extensions_.rend(); ++it) {
        it->close();
    }
    release_retained_io();
    worker_services_.states_ = nullptr;
    worker_states_.reset();
}

task<void> worker_capabilities::stop() {
    if (std::exchange(stopped_, true)) {
        co_return;
    }
    close_now();
    std::exception_ptr failure;
    for (auto it = extensions_.rbegin(); it != extensions_.rend(); ++it) {
        it->close();
        if (it->registry_.has_join()) {
            try {
                co_await it->registry_.join();
            } catch (...) {
                if (failure == nullptr) {
                    failure = std::current_exception();
                }
            }
        }
    }
    worker_services_.states_ = nullptr;
    worker_states_.reset();
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

connection_context_services worker_capabilities::make_connection_context_services(const stop_token& stop_token_value) {
    return connection_context_services(worker_services_, stop_token_value);
}

worker_client_registry_view worker_capabilities::client_registries() noexcept {
    return worker_client_registry_view(extensions_.data(), extensions_.size());
}

const worker_state_registry* worker_capabilities::worker_states() const noexcept {
    return worker_services_.states_;
}

namespace {

void require_borrowed_client_worker(const worker_ref& router_worker, const worker_ref& client_worker) {
    if (client_worker.id() != router_worker.id()) {
        throw std::invalid_argument("a router borrows only clients bound to its own worker");
    }
}

}  // namespace

borrowed_clients::borrowed_clients() = default;
bool borrowed_clients::empty() const noexcept {
    return extensions_.empty() && parent_ == nullptr;
}

void borrowed_clients::set_parent(const borrowed_clients* parent) noexcept {
    parent_ = parent;
}

const borrowed_clients* borrowed_clients::parent() const noexcept {
    return parent_;
}

void borrowed_clients::set_host_extensions(std::span<const worker_capability_slot> slots) noexcept {
    host_extensions_ = slots;
}

std::span<const worker_capability_slot> borrowed_clients::host_extensions() const noexcept {
    return host_extensions_;
}

void borrowed_clients::bind_http_client(const worker_ref& worker, std::string_view alias, const http_client& client) {
    bind_extension(borrowed_http_client_kind_key(), worker, client.worker(), alias, &client);
}

const http_client* borrowed_clients::http_clients(std::string_view alias) const noexcept {
    return static_cast<const http_client*>(find_extension(borrowed_http_client_kind_key(), alias));
}

void borrowed_clients::bind_extension(const void* kind_key, const worker_ref& router_worker, const worker_ref& client_worker, std::string_view alias, const void* client) {
    require_borrowed_client_worker(router_worker, client_worker);
    validate_capability_alias(alias, "borrowed client alias must not be empty");
    for (const auto& entry : extensions_) {
        if (entry.kind_key_ == kind_key && std::string_view(entry.alias_) == alias) {
            throw std::invalid_argument("borrowed client alias is already bound");
        }
    }
    extensions_.push_back(extension_entry{kind_key, std::string(alias), client});
}

const void* borrowed_clients::find_extension(const void* kind_key, std::string_view alias) const noexcept {
    for (const auto* current = this; current != nullptr; current = current->parent_) {
        for (const auto& entry : current->extensions_) {
            if (entry.kind_key_ == kind_key && std::string_view(entry.alias_) == alias) {
                return entry.client_;
            }
        }
    }
    return nullptr;
}

}  // namespace ruvia::detail

namespace ruvia {

const void* worker_client_registry_view::borrowed_extension(const void* kind_key, std::string_view alias) const noexcept {
    return borrowed_ == nullptr ? nullptr : borrowed_->find_extension(kind_key, alias);
}

void* worker_client_registry_view::capability_registry(const void* key) const noexcept {
    if (extensions_ != nullptr) {
        if (auto* const found = detail::find_slot_by_key(std::span<const detail::worker_capability_slot>(extensions_, extension_count_), key)) {
            return found;
        }
    }
    for (const auto* current = borrowed_; current != nullptr; current = current->parent()) {
        if (!current->host_extensions().empty()) {
            if (auto* const found = detail::find_slot_by_key(current->host_extensions(), key)) {
                return found;
            }
        }
    }
    return nullptr;
}

const ::ruvia::http_client* worker_client_registry_view::try_borrowed_http_client(std::string_view alias) const noexcept {
    return borrowed_ == nullptr ? nullptr : borrowed_->http_clients(alias);
}

http_executor worker_client_registry_view::http_client(capability_scope& capability_scope, const stop_token& stop_token_value) const {
    return http_client(default_capability_alias, capability_scope, stop_token_value);
}

http_executor worker_client_registry_view::http_client(std::string_view alias, capability_scope& capability_scope, const stop_token& stop_token_value) const {
    if (const auto* const borrowed = try_borrowed_http_client(alias)) {
        return borrowed->executor().bind_caller_scope(capability_scope, stop_token_value);
    }
    if (auto* const registry = static_cast<detail::http_client_registry*>(capability_registry(detail::http_client_capability_key()))) {
        return registry->get(alias, capability_scope, stop_token_value);
    }
    throw http_client_error(make_error_code(http_client_errc::not_configured), "http client is not configured");
}

void* const_worker_services::worker_state_instance(const void* type_key) const {
    auto* instance = worker_states_ == nullptr ? nullptr : worker_states_->instance(type_key);
    if (instance == nullptr && parent_worker_states_ != nullptr) {
        instance = parent_worker_states_->instance(type_key);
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
    return clients_.http_client(*operation_scope_, *stop_token_);
}

http_executor const_worker_services::http_client(std::string_view alias) const {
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

}  // namespace ruvia
