#pragma once

#include <optional>

#include "routing/rate_limit.h"
#include "routing/route_table.h"

namespace ruvia::detail {

struct http_server_options;
class worker_capabilities;

// The fallible part of binding a plan on one worker. A listener transaction
// can discard this whole candidate without touching the live dispatch path.
class prepared_routes final {
public:
    prepared_routes(const compiled_route_plan& plan, const http_server_options& options);
    void publish(route_table& destination, worker_capabilities& capabilities) noexcept;

private:
    route_table table_;
    std::optional<rate_limiter> limiter_;
};

}  // namespace ruvia::detail
