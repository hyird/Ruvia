#pragma once

#include <memory>
#include <utility>

#include "ruvia/operation_interrupt.h"
#include "ruvia/server_observation.h"

namespace ruvia::detail {

using ::ruvia::claim_operation_lane;
using ::ruvia::operation_interrupt;
using ::ruvia::operation_interrupt_cause;
using ::ruvia::operation_interrupt_source;
using ::ruvia::operation_lane_lease;
using ::ruvia::operation_steps;
using ::ruvia::request_io_metrics;
using ::ruvia::scoped_request_io_timer;

template <typename start_type>
[[nodiscard]] decltype(auto) start_request_linked(const operation_options& options, const stop_token& request_stop, start_type&& start) {
    return ::ruvia::start_linked_operation(options, request_stop, std::forward<start_type>(start));
}

[[nodiscard]] inline operation_options request_bound_options(const operation_options& options, const stop_token& request_stop) {
    return ::ruvia::bound_operation_options(options, request_stop);
}

[[nodiscard]] inline std::unique_ptr<const linked_operation_options> make_request_link(const operation_options& options, const stop_token& request_stop) {
    return ::ruvia::make_operation_link(options, request_stop);
}

}  // namespace ruvia::detail
