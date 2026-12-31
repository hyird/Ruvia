#pragma once

#include <string_view>
#include <system_error>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

// Standalone non-destructive asynchronous DNS resolution bound to a worker.
// Returns a sorted, deduplicated list of numeric IP addresses.
[[nodiscard]] task<tl::expected<std::vector<ip_address>, std::error_code>> resolve_dns(const worker_ref& worker, std::string_view host, operation_options options = {});

}  // namespace ruvia
