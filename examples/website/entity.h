#pragma once

#include <string>

#include "ruvia/db_entity.h"

namespace website {

RUVIA_MODEL(site,
    RUVIA_DB_TABLE("websites"),
    RUVIA_REQUIRED_FIELD(name, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(port, int),
    RUVIA_OPTIONAL_FIELD(description, std::string, RUVIA_NULLABLE));

}  // namespace website
