#pragma once

#include <cstdint>
#include <string>

#include "ruvia/db_entity.h"

namespace db_repository_test {

RUVIA_DB_ENTITY(
    entity_type,
    "items",
    ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>,
    ruvia::db_column<"name", std::string>);

struct child;
struct parent;
RUVIA_DB_ENTITY(
    parent,
    "parents",
    ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>,
    ruvia::db_one_to_many<"children", child, "parent">);
RUVIA_DB_ENTITY(
    child,
    "children",
    ruvia::db_column<"id", std::int64_t, ruvia::db_column_options{.primary_key_ = true}>,
    ruvia::db_column<"parent_id", std::int64_t>,
    ruvia::db_many_to_one<"parent", parent, ruvia::db_join_column<"parent_id", "id">>);

RUVIA_DB_PROJECTION(
    item_summary,
    RUVIA_DB_COLUMN(id, std::int64_t),
    RUVIA_DB_COLUMN(label, std::string),
    RUVIA_DB_COLUMN(rank, std::int64_t));

}  // namespace db_repository_test
