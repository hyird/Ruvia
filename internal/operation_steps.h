#pragma once

#include <utility>

#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_options.h"

namespace ruvia::detail {

// The next step of `steps`; throws the operation's timeout, naming
// `operation_name`, once its deadline has passed.
[[nodiscard]] inline operation_options next_step_or_timeout(const operation_steps& steps, const char* operation_name) {
    auto step = steps.try_next();
    if (!step.has_value()) {
        operation_interrupt::throw_cause(operation_interrupt_cause::timed_out, operation_name);
    }
    return *std::move(step);
}

}  // namespace ruvia::detail
