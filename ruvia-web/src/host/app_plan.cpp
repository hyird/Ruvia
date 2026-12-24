#include <cstddef>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

#include "capability/worker_capabilities.h"
#include "file/static_root_index.h"
#include "file/static_root_publisher.h"
#include "host/app_state.h"
#include "host/web_worker_runtime.h"
#include "routing/app_routes.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "server/listener/server_listener.h"
#include "server/server_options.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "server/http3/http3_endpoint.h"
#endif
#if defined(_WIN32)
#include "server/listener/windows_acceptor.h"
#endif

namespace ruvia::detail {
namespace {

struct application_plan final {
    std::unique_ptr<static_root_publisher> document_root_;
    bool routes_enabled_;
    validated_http_server_configuration server_;
    worker_capability_definitions capabilities_;
    prepared_routes routes_;
};

[[nodiscard]] application_plan prepare_plan(application& owner, application_config& config) {
    std::unique_ptr<static_root_publisher> publisher;
    // Socket handles and secret material are consumed once, even on failure.
    // Loading publishes only a complete batch of persistent definitions.
    config.listeners_.load_staged(std::exchange(config.staged_listeners_, {}));
    const bool routed = config.listeners_.uses_routes();
    auto prepared_options = config.options_;
    prepared_options.env_ = &config.env_;
    prepared_options.rate_limit_ = config.configuration_.rate_limit();
    prepared_options.failure_ = worker_failure_sink{
        .target_ = &owner,
        .invoke_ = [](void* target, const std::exception_ptr&) noexcept {
        static_cast<application*>(target)->request_stop();
    },
    };

    if (config.document_root_config_.has_value()) {
        const auto& document_root = *config.document_root_config_;
        // Periodic refresh reads the filesystem on the blocking pool.
        if (document_root.refresh_interval_.has_value() && !config.blocking_pool_.has_value()) {
            throw std::invalid_argument("document root refresh cannot run while the blocking pool is disabled");
        }
        // Precompressed variants are negotiated by the compression policy,
        // so without it the refresher never builds them.
        const auto precompression = prepared_options.server_.compression_.has_value() ? document_root.precompression_ : static_root_precompression_options{};
        publisher = std::make_unique<static_root_publisher>(document_root.root_, document_root.static_options_, document_root.refresh_interval_, precompression, document_root.resident_, config.options_.worker_count_);
        prepared_options.document_root_ = http_server_options::document_root_state::refreshing(*publisher);
    }

    return {
        .document_root_ = std::move(publisher),
        .routes_enabled_ = routed,
        .server_ = validate_http_server_configuration(config.listeners_, std::move(prepared_options)),
        .capabilities_ = {
            .plan_ = config.capability_extensions_.compile(),
            .worker_states_ = config.configuration_.worker_states(),
        },
        .routes_ = prepare_routes(config.configuration_, config.options_.worker_count_, routed ? route_preparation::startup : route_preparation::disabled),
    };
}

}  // namespace

std::unique_ptr<app_runtime_graph> prepare_application_runtime(application& owner, application_config& config) {
    // Unpublished until every binding and every worker is ready. On unwind,
    // destroy unadopted bindings before the plan their tables still borrow.
    auto runtime = std::make_unique<app_runtime_graph>();
    auto plan = prepare_plan(owner, config);
    runtime->routes_enabled_ = plan.routes_enabled_;
    runtime->document_root_ = std::move(plan.document_root_);
    if (config.blocking_pool_) {
        runtime->blocking_pool_ = std::make_unique<blocking_pool>(*config.blocking_pool_);
    }
    const auto& validated_configuration = plan.server_;
    const auto worker_count = plan.routes_.bindings_.size();
    runtime->tls_key_origin_ = validated_configuration.tls_key_origin();
    runtime->route_plan_ = std::move(plan.routes_.plan_);
#if defined(RUVIA_ENABLE_HTTP3)
    if (config.listeners_.http3_slot_count() > 0) {
        runtime->http3_directory_ = std::make_unique<http3_worker_directory>(worker_count);
    }
#endif
#if defined(_WIN32)
    runtime->acceptor_ = std::make_unique<windows_acceptor>(validated_configuration.listeners(), worker_count,
#if defined(RUVIA_ENABLE_HTTP3)
        runtime->http3_directory_.get(),
#endif
        validated_configuration.options().failure_);
#endif
    runtime->workers_.reserve(worker_count);
    for (std::size_t i = 0; i < worker_count; ++i) {
        auto& binding = plan.routes_.bindings_[i];
        const auto& capabilities = plan.capabilities_;
        auto& routes_value = binding.routes_;
#if defined(RUVIA_ENABLE_HTTP3)
        auto worker_value = std::make_unique<web_worker_runtime>(validated_configuration, *routes_value, capabilities, runtime->blocking_pool_.get(), i,
            http3_worker_placement{
                .directory_ = runtime->http3_directory_.get(),
                .worker_index_ = i,
#if defined(_WIN32)
                .acceptor_ = runtime->acceptor_.get(),
#endif
            });
        if (runtime->http3_directory_ != nullptr) {
            runtime->http3_directory_->bind_worker(i, worker_value->runtime().worker());
        }
#else
        auto worker_value = std::make_unique<web_worker_runtime>(validated_configuration, *routes_value, capabilities, runtime->blocking_pool_.get(), i);
#endif
#if defined(_WIN32)
        runtime->acceptor_->bind_worker(i, worker_value->connections().acceptor_target());
#endif
        runtime->workers_.emplace_back(std::move(binding.controllers_), std::move(routes_value), std::move(worker_value));
    }

    for (auto& slot : runtime->workers_) {
        runtime->group_.add(slot.runtime_->runtime());
    }
    return runtime;
}

}  // namespace ruvia::detail
