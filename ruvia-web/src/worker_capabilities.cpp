#include "worker_capabilities.h"

#include <algorithm>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#include "context_services.h"
#include "http_client_pool.h"
#include "route_table.h"
#include "ruvia/context.h"
#include "ruvia/env.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_client.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/web_worker.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "worker_state.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] void* lookup_extension_slot(void* lookup_context, const void* key) noexcept {
    const auto* const slots = static_cast<const std::vector<worker_capability_slot>*>(lookup_context);
    for (const auto& slot : *slots) {
        if (slot.key_ == key) {
            return slot.registry_.raw();
        }
    }
    return nullptr;
}

[[nodiscard]] std::vector<worker_capability_slot> build_capability_extensions(asio::io_context& io_context, const worker_ref& worker_value, std::span<const worker_capability_extension> definitions) {
    if (definitions.empty()) {
        return {};
    }
    std::vector<const worker_capability_extension*> ordered;
    ordered.reserve(definitions.size());
    for (const auto& def : definitions) {
        if (def.key_ != nullptr && def.create_ != nullptr && def.app_config_ != nullptr) {
            ordered.push_back(&def);
        }
    }
    std::ranges::stable_sort(ordered, [](const worker_capability_extension* left, const worker_capability_extension* right) noexcept {
        return left->start_order_ < right->start_order_;
    });

    std::vector<worker_capability_slot> slots;
    slots.reserve(ordered.size());
    try {
        for (const auto* def : ordered) {
            void* const instance = def->create_(io_context, worker_value, def->app_config_.get(), &lookup_extension_slot, &slots);
            if (instance != nullptr) {
                slots.push_back(worker_capability_slot{
                    .key_ = def->key_,
                    .registry_ = erased_capability_registry(instance, &def->ops_),
                });
            }
        }
    } catch (...) {
        while (!slots.empty()) {
            slots.pop_back();
        }
        throw;
    }
    return slots;
}

[[nodiscard]] const worker_ref& require_worker_capabilities_worker(const worker_ref& worker_value) {
    if (!worker_value.valid()) {
        throw std::invalid_argument("worker capabilities require a valid worker");
    }
    return worker_value;
}

[[nodiscard]] worker_capability_options require_worker_capability_options(worker_capability_options options) {
    if (options.connection_failure_ == nullptr) {
        throw std::invalid_argument("worker capabilities require a connection failure outlet");
    }
    return options;
}

}  // namespace

worker_capabilities::worker_capabilities(asio::io_context& io_context, const worker_ref& worker_value, worker_capability_definitions definitions, worker_capability_options options) :
    worker_(require_worker_capabilities_worker(worker_value)),
    extensions_(build_capability_extensions(io_context, worker_, definitions.extensions_)),
    http_client_services_(make_http_client_worker_services(options.http_client_worker_)),
    http_clients_(io_context, worker_, definitions.http_clients_, http_client_services_),
    worker_states_(definitions.worker_states_),
    rate_limiter_(options.default_rate_limit_, options.route_rate_limits_, options.rate_limit_capacity_),
    options_(require_worker_capability_options(std::move(options))),
    worker_services_{
        .worker_ = worker_,
        .clients_ = client_registries(),
        .rate_limiter_ = &rate_limiter_,
        .env_ = options_.env_,
        .max_decoded_body_bytes_ = options_.max_decoded_body_bytes_,
        .request_target_policy_ = options_.request_target_policy_,
        .states_ = &worker_states_,
        .precompressed_static_files_ = options_.precompressed_static_files_,
        .file_io_timeout_ = options_.file_io_timeout_,
        .connection_failure_ = options_.connection_failure_,
        .trusted_proxies_ = options_.trusted_proxies_,
    } {
}

worker_capabilities::~worker_capabilities() {
    while (!extensions_.empty()) {
        extensions_.pop_back();
    }
}

task<void> worker_capabilities::start() {
    worker_states_.initialize();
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
    co_return;
}

void worker_capabilities::close_now() noexcept {
    http_clients_.close_now();
    for (auto it = extensions_.rbegin(); it != extensions_.rend(); ++it) {
        it->registry_.close_now();
    }
}

task<void> worker_capabilities::stop() {
    close_now();
    if (std::exchange(stopped_, true)) {
        co_return;
    }
    std::exception_ptr failure;
    try {
        co_await http_clients_.join();
    } catch (...) {
        failure = std::current_exception();
    }
    for (auto it = extensions_.rbegin(); it != extensions_.rend(); ++it) {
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
    worker_states_.shutdown();
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

context_services worker_capabilities::make_context_services(const stop_token& stop_token_value) {
    return context_services(worker_services_, stop_token_value);
}

worker_client_registry_view worker_capabilities::client_registries() noexcept {
    return worker_client_registry_view(http_clients_, extensions_.data(), extensions_.size());
}

const worker_state_registry& worker_capabilities::worker_states() const noexcept {
    return worker_states_;
}

namespace {

void require_borrowed_client_worker(const worker_ref& router_worker, const worker_ref& client_worker) {
    if (client_worker.id() != router_worker.id()) {
        throw std::invalid_argument("a router borrows only clients bound to its own worker");
    }
}

template <typename entry_type, typename client_type>
void bind_borrowed_alias(std::vector<entry_type>& entries, std::string_view alias, const client_type& client) {
    validate_capability_alias(alias, "borrowed client alias must not be empty");
    for (const auto& entry : entries) {
        if (std::string_view(entry.alias_) == alias) {
            throw std::invalid_argument("borrowed client alias is already bound");
        }
    }
    entries.push_back(entry_type{std::string(alias), &client});
}

template <typename entry_type>
[[nodiscard]] auto find_borrowed_alias(const std::vector<entry_type>& entries, std::string_view alias) noexcept -> decltype(entries.front().client_) {
    for (const auto& entry : entries) {
        if (std::string_view(entry.alias_) == alias) {
            return entry.client_;
        }
    }
    return nullptr;
}

}  // namespace

borrowed_clients::borrowed_clients() = default;
bool borrowed_clients::empty() const noexcept {
    return http_clients_.empty() && extensions_.empty();
}

void borrowed_clients::bind_http_client(const worker_ref& worker, std::string_view alias, const http_client& client) {
    require_borrowed_client_worker(worker, client.worker());
    bind_borrowed_alias(http_clients_, alias, client);
}

const http_client* borrowed_clients::http_clients(std::string_view alias) const noexcept {
    return find_borrowed_alias(http_clients_, alias);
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
    for (const auto& entry : extensions_) {
        if (entry.kind_key_ == kind_key && std::string_view(entry.alias_) == alias) {
            return entry.client_;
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
    if (extensions_ == nullptr) {
        return nullptr;
    }
    for (std::size_t i = 0; i < extension_count_; ++i) {
        if (extensions_[i].key_ == key) {
            return extensions_[i].registry_.raw();
        }
    }
    return nullptr;
}

http_client_ref worker_client_registry_view::http_client(operation_scope& operation_scope, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        return http_client(default_capability_alias, operation_scope, stop_token_value);
    }
    if (!attached()) {
        throw http_client_error(make_error_code(http_client_errc::not_configured), "http client is not configured");
    }
    return http_clients_->get(operation_scope, stop_token_value);
}

http_client_ref worker_client_registry_view::http_client(std::string_view alias, operation_scope& operation_scope, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        return borrowed_http_clients(alias).ref().bind_caller_scope(operation_scope, stop_token_value);
    }
    if (!attached()) {
        throw http_client_error(make_error_code(http_client_errc::not_configured), "http client is not configured");
    }
    return http_clients_->get(alias, operation_scope, stop_token_value);
}

const http_client& worker_client_registry_view::borrowed_http_clients(std::string_view alias) const {
    const auto* clients = borrowed_->http_clients(alias);
    if (clients == nullptr) {
        throw http_client_error(make_error_code(http_client_errc::not_configured), "http client is not configured");
    }
    return *clients;
}

void* worker_services::worker_state_instance(const void* type_key) const {
    auto* instance = worker_states_ == nullptr ? nullptr : worker_states_->instance(type_key);
    if (instance == nullptr) {
        throw std::logic_error("worker state type is not registered: call application::use_worker_state<state_type>() or router::bind_worker_state()");
    }
    return instance;
}

const ruvia::env& worker_services::env() const noexcept {
    static const ruvia::env empty;
    return env_ != nullptr ? *env_ : empty;
}

http_client_ref worker_services::http_client() const {
    return clients_.http_client(*operation_scope_, *stop_token_);
}

http_client_ref worker_services::http_client(std::string_view alias) const {
    return clients_.http_client(alias, *operation_scope_, *stop_token_);
}

template <typename host_type>
http_client_ref worker_services_access<host_type>::http_client() const& {
    return services().http_client();
}

template <typename host_type>
http_client_ref worker_services_access<host_type>::http_client(std::string_view alias) const& {
    return services().http_client(alias);
}

template http_client_ref worker_services_access<context>::http_client() const&;
template http_client_ref worker_services_access<context>::http_client(std::string_view) const&;
template http_client_ref worker_services_access<request_stream>::http_client() const&;
template http_client_ref worker_services_access<request_stream>::http_client(std::string_view) const&;
template http_client_ref worker_services_access<web_worker_context>::http_client() const&;
template http_client_ref worker_services_access<web_worker_context>::http_client(std::string_view) const&;

}  // namespace ruvia
