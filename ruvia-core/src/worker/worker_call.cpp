#include "ruvia/detail/worker_call.h"

#include <system_error>

#include "ruvia/delivery_result.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

void require_active_call(const wait_bounds& bounds) {
    if (const auto ended = bounds.ended()) {
        throw_call_interrupted(*ended);
    }
    if (!bounds.worker().accepting()) {
        throw_call_interrupted(wait_status::worker_stopping);
    }
}

void throw_call_interrupted(wait_status status) {
    const auto code = status == wait_status::timed_out ? std::errc::timed_out : std::errc::operation_canceled;
    throw std::system_error(std::make_error_code(code), "worker call interrupted");
}

void throw_call_rejected(post_status status) {
    const auto code = status == post_status::queue_full ? std::errc::resource_unavailable_try_again : std::errc::operation_canceled;
    throw std::system_error(std::make_error_code(code), "target worker rejected call");
}

}  // namespace ruvia::detail
