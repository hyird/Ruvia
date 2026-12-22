#pragma once

#include <cstdint>
#include <string_view>

#include <gtest/gtest.h>

#include "ruvia/db_executor.h"

namespace pipeline_test {

inline constexpr std::string_view plan_query = "SELECT generic_plans + custom_plans AS executions FROM pg_prepared_statements WHERE statement = $1";

[[nodiscard]] inline std::int64_t plan_executions(const ruvia::db_rows& rows) {
    EXPECT_EQ(rows.size(), 1U);
    return rows.empty() ? 0 : rows.front().at("executions").as<std::int64_t>().value_or(0);
}

}  // namespace pipeline_test
