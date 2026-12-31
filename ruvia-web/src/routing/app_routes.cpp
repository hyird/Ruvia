#include "routing/app_routes.h"

#include <optional>

#include "capability/worker_capabilities.h"
#include "ruvia/rate_limiting.h"
#include "server/server_options.h"

namespace ruvia::detail {

prepared_routes::prepared_routes(const compiled_route_plan& plan, const http_server_options& options) :
    table_(plan) {
    // A global rule already provisioned this worker's counter table.
    if (plan.has_route_rate_limit() && !options.rate_limit_) {
        limiter_.emplace(std::nullopt, route_rate_limit_presence::present, default_rate_limit_capacity_per_worker);
    }
}

void prepared_routes::publish(route_table& destination, worker_capabilities& capabilities) noexcept {
    if (limiter_) {
        capabilities.adopt_route_rate_limiter(*limiter_);
    }
    destination.swap(table_);
}

}  // namespace ruvia::detail
