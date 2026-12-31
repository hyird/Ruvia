#include "routing/app_routes.h"

#include <memory>

#include "ruvia/rate_limiting.h"

namespace ruvia::detail {

prepared_routes prepare_routes(const route_collection& routes, const app_configuration& config, std::size_t worker_count, route_preparation preparation) {
    const bool enabled = preparation != route_preparation::disabled;
    const bool multi_worker = worker_count > 1U;
    prepared_routes result;
    result.enabled_ = enabled;
    result.plan_ = enabled ? compile_route_plan(routes, config, multi_worker) : std::make_unique<compiled_route_plan>();
    result.needs_route_rate_limiter_ = preparation == route_preparation::first_listener && !config.rate_limit() && result.plan_->has_route_rate_limit();
    result.rate_limit_capacity_ = config.rate_limit() ? config.rate_limit()->capacity_per_worker_ : default_rate_limit_capacity_per_worker;
    return result;
}

}  // namespace ruvia::detail
