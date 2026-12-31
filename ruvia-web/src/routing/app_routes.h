#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "routing/rate_limit.h"
#include "routing/route_table.h"

namespace ruvia::detail {

enum class route_preparation : std::uint8_t {
    disabled,
    startup,
    first_listener,
};

struct prepared_routes final {
    compiled_route_plan_ptr_type plan_;
    bool enabled_{false};
    bool needs_route_rate_limiter_{false};
    std::size_t rate_limit_capacity_{default_rate_limit_capacity_per_worker};
};

[[nodiscard]] prepared_routes prepare_routes(const route_collection& routes, const app_configuration& config, std::size_t worker_count, route_preparation preparation);

}  // namespace ruvia::detail
