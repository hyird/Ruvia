#include "routing/app_routes.h"

#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "ruvia/app.h"
#include "ruvia/rate_limiting.h"

namespace ruvia::detail {

prepared_routes prepare_routes(const app_configuration& config, std::size_t worker_count, route_preparation preparation) {
    // Non-routed runs must not seal discovery or instantiate user code.
    const bool enabled = preparation != route_preparation::disabled;
    const auto registrars = enabled ? seal_controller_registrars() : std::span<const controller_registrar>{};
    prepared_routes result;
    result.bindings_.reserve(worker_count);
    controller_store first(registrars);
    result.plan_ = enabled ? compile_route_plan(registrars, first, config) : std::make_unique<compiled_route_plan>();
    for (std::size_t index = 0; index < worker_count; ++index) {
        auto& binding = result.bindings_.emplace_back();
        binding.controllers_ = index == 0 ? std::move(first) : controller_store(registrars);
        binding.routes_ = std::make_unique<route_table>(*result.plan_, binding.controllers_);
        if (preparation == route_preparation::first_listener && !config.rate_limit() && binding.routes_->has_route_rate_limit()) {
            binding.limiter_ = std::make_unique<rate_limiter>(std::nullopt, route_rate_limit_presence::present, default_rate_limit_capacity_per_worker);
        }
    }
    return result;
}

}  // namespace ruvia::detail
