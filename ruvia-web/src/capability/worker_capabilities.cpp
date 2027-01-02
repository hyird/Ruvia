#include "capability/worker_capabilities.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/error.hpp>
#include <asio/execution_context.hpp>

#include "capability/worker_state.h"
#include "context/context_services.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/data_common.h"
#include "ruvia/env.h"
#include "ruvia/http_client_types.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/web_worker.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "server/server_options.h"

namespace ruvia::detail {

bool is_worker_shutdown_error(const std::error_code& error) noexcept {
#if defined(RUVIA_ENABLE_DATABASE) || defined(RUVIA_ENABLE_REDIS)
    if (error == make_error_code(backend_error_code::closing)) {
        return true;
    }
#endif
    return error == std::errc::operation_canceled || error == asio::error::operation_aborted || error == make_error_code(http_client_errc::closing);
}

class worker_retained_io_service final : public asio::execution_context::service {
public:
    static inline asio::execution_context::id id{};

    explicit worker_retained_io_service(asio::execution_context& owner) noexcept :
        asio::execution_context::service(owner) {}

    void shutdown() override {
        publishers_ = 0;
        worker_id_ = 0;
        token_ = {};
    }

    // All hosts on this worker lease the same dispatcher. Retiring one
    // must not revoke the token needed by another host's pending cleanup.
    void publish(const worker_ref& worker, retained_io_token token) noexcept {
        ++publishers_;
        worker_id_ = worker.id();
        token_ = token;
    }

    void unpublish() noexcept {
        if (--publishers_ == 0) {
            worker_id_ = 0;
            token_ = {};
        }
    }

    [[nodiscard]] retained_io_token token(const worker_ref& worker) const noexcept {
        if (worker.id() != worker_id_) {
            return {};
        }
        return token_;
    }

private:
    std::size_t publishers_{0};
    worker_id worker_id_{0};
    retained_io_token token_{};
};

retained_io_token active_retained_io_token(asio::execution_context& context, const worker_ref& worker) noexcept {
    if (!worker.valid() || !worker.is_current() || !asio::has_service<worker_retained_io_service>(context)) {
        return {};
    }
    return asio::use_service<worker_retained_io_service>(context).token(worker);
}

worker_capabilities::worker_capabilities(worker_ref worker, const http_server_options& options) :
    worker_(std::move(worker)),
    options_(options),
    worker_services_{
        .worker_ = worker_,
        .clients_ = worker_client_registry_view::detached(),
        .env_ = options.env_,
        .max_decoded_body_bytes_ = options.server_.max_buffered_body_bytes_,
        .request_target_policy_ = options.server_.request_target_policy_,
        .precompressed_static_files_ = options.server_.compression_.has_value(),
        .file_io_timeout_ = options.server_.write_timeout_,
        .handler_timeout_ = options.server_.handler_timeout_,
        .connection_failure_ = &options.connection_failure_,
    } {}

worker_capabilities::~worker_capabilities() {
    release_retained_io();
    if (runtime_ || worker_states_) {
        std::terminate();
    }
}

task<void> worker_capabilities::start(worker_capability_definitions definitions) {
    if (phase_ != phase::cold) {
        throw std::logic_error("worker capabilities must start once before shutdown");
    }
    try {
        // A factory can synchronously stop its host. Only allow close_now()
        // to interrupt the runtime once construction has finished.
        runtime_.emplace(worker_, std::move(definitions.plan_));
        if (phase_ == phase::closing) {
            throw std::logic_error("worker stopped during capability construction");
        }
        worker_services_.trusted_proxies_ = options_.trusted_proxies_.empty() ? nullptr : &options_.trusted_proxies_;
        worker_services_.states_ = &worker_states_.emplace(definitions.worker_states_);
        if (phase_ == phase::closing) {
            throw std::logic_error("worker stopped during state construction");
        }
        phase_ = phase::interruptible;
        co_await runtime_->start();
        worker_services_.clients_ = runtime_->client_registries();
    } catch (...) {
        reset();
        throw;
    }
}

void worker_capabilities::activate_retained_io() {
    if (!runtime_->has_live_peer_dependencies() || retained_io_) {
        return;
    }
    auto& service = asio::use_service<worker_retained_io_service>(asio_context(worker_));
    retained_io_lease lease(worker_);
    if (!lease) {
        return;
    }
    auto& active = retained_io_.emplace(std::move(lease));
    retained_io_service_ = &service;
    service.publish(worker_, active.token());
}

void worker_capabilities::release_retained_io() noexcept {
    if (!retained_io_) {
        return;
    }
    if (worker_.valid() && retained_io_service_ != nullptr) {
        retained_io_service_->unpublish();
    }
    retained_io_service_ = nullptr;
    auto retired = std::exchange(retained_io_, std::nullopt);
    retired.reset();
}

void worker_capabilities::close_now() noexcept {
    if (std::exchange(phase_, phase::closing) == phase::interruptible) {
        runtime_->close_now();
    }
}

void worker_capabilities::reset() noexcept {
    phase_ = phase::closing;
    worker_services_.clients_ = worker_client_registry_view::detached();
    worker_services_.states_ = nullptr;
    worker_states_.reset();
    runtime_.reset();
}

void worker_capabilities::retire_immediately() noexcept {
    if (runtime_) {
        runtime_->retire_immediately();
    }
    release_retained_io();
    reset();
}

task<void> worker_capabilities::stop() {
    if (!runtime_) {
        co_return;
    }
    try {
        co_await runtime_->stop();
    } catch (...) {
        reset();
        throw;
    }
    reset();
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
    bind(worker, binding.key_, binding.worker_, binding.alias_.view(), binding.client_);
}

void borrowed_clients::bind(const worker_ref& worker, const void* key, worker_id client_worker, std::string_view alias, const void* client) {
    if (worker.id() != client_worker) {
        throw std::invalid_argument("borrowed client must belong to the host worker");
    }
    validate_capability_alias(alias, "borrowed client alias must not be empty");
    const auto pos = lower_bound(key, alias);
    if (pos != bindings_.end() && pos->key_ == key && pos->alias_ == alias) {
        throw std::invalid_argument("borrowed client alias is already bound");
    }
    bindings_.insert(pos, binding_type{key, std::string(alias), client});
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

void* const_worker_services::worker_state_instance(const void* type_key) const {
    auto* instance = router_states_ == nullptr ? nullptr : router_states_->instance(type_key);
    if (instance == nullptr && worker_states_ != nullptr) {
        instance = worker_states_->instance(type_key);
    }
    if (instance == nullptr) {
        throw std::logic_error("worker state type is not registered: call host::use_worker_state<state_type>() or router::bind_worker_state()");
    }
    return instance;
}

const ruvia::env& const_worker_services::env() const noexcept {
    if (env_) {
        return *env_;
    }
    static const ruvia::env empty(std::nullopt);
    return empty;
}

}  // namespace ruvia
