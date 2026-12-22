#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "ruvia/db_executor.h"

namespace mariadb_statement_test {

[[nodiscard]] inline std::vector<std::optional<std::string>> values(const ruvia::db_rows& rows) {
    std::vector<std::optional<std::string>> result{};
    for (std::size_t row = 0; row < rows.size(); ++row) {
        for (std::size_t field = 0; field < rows[row].size(); ++field) {
            result.push_back(rows[row][field].as<std::string>());
        }
    }
    return result;
}

}  // namespace mariadb_statement_test
