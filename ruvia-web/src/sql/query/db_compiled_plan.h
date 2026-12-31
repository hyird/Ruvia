#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ruvia/db_config.h"
#include "ruvia/db_query.h"

namespace ruvia::detail {

enum class db_statement_effect : std::uint8_t {
    pure_read,
    dml_write,
    ddl,
    transaction_control,
};

struct db_compiled_plan final {
    db_statement statement_;
    std::vector<std::string> read_tables_{};
    std::vector<std::string> write_tables_{};
    db_statement_effect effect_{db_statement_effect::pure_read};
    bool has_opaque_sql_{false};
    bool locks_rows_{false};
};

[[nodiscard]] db_compiled_plan compile_db_query_plan(
    const db_query& query,
    db_driver driver,
    db_parameter_mode mode = db_parameter_mode::bound);

}  // namespace ruvia::detail
