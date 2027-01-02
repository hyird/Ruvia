#include "teardown_failure.h"

#include <exception>
#include <string_view>
#include <utility>

#include "ruvia/failure_report.h"

namespace ruvia::detail {

void record_teardown_failure(std::exception_ptr& first, std::exception_ptr failure, std::string_view context) noexcept {
    if (!first) {
        first = std::move(failure);
    } else if (!equivalent_failures(first, failure)) {
        report_unhandled_failure(context, std::move(failure));
    }
}

}  // namespace ruvia::detail
