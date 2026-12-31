#pragma once

#include <cstdint>
#include <string>

#include "ruvia/db_entity.h"

namespace db_repository_test {

RUVIA_MODEL(
    entity_type,
    RUVIA_DB_TABLE("items"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(name, ruvia::model_string));

struct child;
struct parent;
RUVIA_MODEL(
    parent,
    RUVIA_DB_TABLE("parents"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_DB_ONE_TO_MANY(children, child, parent));
RUVIA_MODEL(
    child,
    RUVIA_DB_TABLE("children"),
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(parent_id, std::int64_t),
    RUVIA_DB_MANY_TO_ONE(parent, parent, RUVIA_DB_JOIN_COLUMN(parent_id, id)));

RUVIA_MODEL(
    item_summary,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(label, ruvia::model_string),
    RUVIA_REQUIRED_FIELD(rank, std::int64_t));

}  // namespace db_repository_test
