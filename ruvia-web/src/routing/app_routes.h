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

struct worker_route_binding final {
    controller_store controllers_;
    std::unique_ptr<route_table> routes_;
    // Only needed when adding the first routed listener to a live worker
    // that had no rate-limit table at startup.
    std::unique_ptr<rate_limiter> limiter_;
};

struct prepared_routes final {
    compiled_route_plan_ptr_type plan_;
    std::vector<worker_route_binding> bindings_;
};

[[nodiscard]] prepared_routes prepare_routes(const app_configuration& config, std::size_t worker_count, route_preparation preparation);

}  // namespace ruvia::detail
