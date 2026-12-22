ruvia_sources(ruvia-db
    NO_PCH
        src/entity/entity_storage.cpp
)

if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
    ruvia_sources(ruvia-db
        src/integration/worker_capabilities_db.cpp
    )
endif()

if((RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL) AND RUVIA_ENABLE_REDIS)
    ruvia_sources(ruvia-db
        src/integration/redis_query_cache_store.cpp
    )
endif()

if(RUVIA_ENABLE_MARIADB)
    ruvia_sources(ruvia-db
        src/mariadb/mariadb_driver.cpp
        src/mariadb/mariadb_pipeline.cpp
        src/mariadb/mariadb_prepared.cpp
    )
endif()

if(RUVIA_ENABLE_POSTGRESQL)
    ruvia_sources(ruvia-db
        src/postgresql/db_pg_transaction.cpp
        src/postgresql/postgresql_driver.cpp
        src/postgresql/postgresql_pipeline.cpp
        NO_PCH
            src/postgresql/db_pg.cpp
            src/postgresql/db_schema_pg.cpp
            src/postgresql/postgresql_codec.cpp
    )
endif()

if(RUVIA_ENABLE_REDIS)
    ruvia_sources(ruvia-db
        src/integration/redis_session.cpp
        src/integration/worker_capabilities_redis.cpp
    )
endif()
