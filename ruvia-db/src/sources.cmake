ruvia_feature(DB
    PUBLIC_DEPENDENCIES ruvia::web
    NO_PCH
        src/entity/entity_storage.cpp
    PUBLIC_HEADERS
        include/ruvia/entity_interop.h
        include/ruvia/entity_storage.h
)

include("${CMAKE_CURRENT_LIST_DIR}/sql/sources.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/redis/sources.cmake")

ruvia_feature(DB FEATURE MARIADB PUBLIC
    MANIFEST mariadb
    PACKAGES "unofficial-libmariadb CONFIG"
    DEPENDENCIES unofficial::libmariadb
    SOURCES
        src/mariadb/mariadb_driver.cpp
        src/mariadb/mariadb_pipeline.cpp
        src/mariadb/mariadb_prepared.cpp
)

ruvia_feature(DB FEATURE POSTGRESQL PUBLIC
    MANIFEST postgresql
    PACKAGES PostgreSQL
    DEPENDENCIES PostgreSQL::PostgreSQL
    MODULES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ruvia_postgresql_link_group.cmake"
    SOURCES
        src/postgresql/db_pg_transaction.cpp
        src/postgresql/pg_listener.cpp
        src/postgresql/postgresql_driver.cpp
        src/postgresql/postgresql_pipeline.cpp
    NO_PCH
        src/postgresql/db_pg.cpp
        src/postgresql/db_schema_pg.cpp
        src/postgresql/postgresql_codec.cpp
    PUBLIC_HEADERS
        include/ruvia/db_pg_listener.h
        include/ruvia/db_pg_query.h
        include/ruvia/db_pg_repository.h
        include/ruvia/db_pg_schema.h
        include/ruvia/db_pg_types.h
)

if(RUVIA_ENABLE_DATABASE AND RUVIA_ENABLE_REDIS)
    ruvia_feature(DB
        SOURCES
            src/integration/redis_query_cache_store.cpp
    )
endif()
