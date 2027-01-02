#pragma once

#include "model.h"
#include "ruvia/db_executor.h"
#include "ruvia/task.h"

namespace website::service {

[[nodiscard]] ruvia::task<create_output> create(ruvia::db_executor db, const create_input& input);

}  // namespace website::service
