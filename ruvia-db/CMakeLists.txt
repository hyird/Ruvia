set(ruvia_db_sources
    src/entity_storage.cpp
)
# Keep the shared database sources whenever either driver is enabled; only the
# driver-specific translation units and disabled features are omitted.
if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
    list(APPEND ruvia_db_sources
        src/db_client.cpp
        src/db_executor.cpp
        src/db_expr.cpp
        src/db_migration.cpp
        src/db_pool.cpp
        src/db_query.cpp
        src/db_query_cache.cpp
        src/db_query_cache_codec.cpp
        src/db_query_compiler.cpp
        src/db_query_graph.cpp
        src/db_query_writer.cpp
        src/db_relations.cpp
        src/db_repository.cpp
        src/db_result.cpp
        src/db_schema.cpp
        src/db_slot_socket.cpp
        src/db_sql_dialect.cpp
        src/db_sql_tag_scanner.cpp
        src/db_transaction.cpp
        src/worker_capabilities_db.cpp
    )
endif()
if((RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL) AND RUVIA_ENABLE_REDIS)
    list(APPEND ruvia_db_sources
        src/redis_query_cache_store.cpp
    )
endif()
if(RUVIA_ENABLE_MARIADB)
    list(APPEND ruvia_db_sources
        src/mariadb_driver.cpp
        src/mariadb_pipeline.cpp
        src/mariadb_prepared.cpp
    )
endif()
if(RUVIA_ENABLE_POSTGRESQL)
    list(APPEND ruvia_db_sources
        src/db_pg.cpp
        src/db_schema_pg.cpp
        src/postgresql_codec.cpp
        src/postgresql_driver.cpp
        src/postgresql_pipeline.cpp
    )
endif()
if(RUVIA_ENABLE_REDIS)
    list(APPEND ruvia_db_sources
        src/redis_client.cpp
        src/redis_codec.cpp
        src/redis_connection.cpp
        src/redis_executor.cpp
        src/redis_orm.cpp
        src/redis_pool.cpp
        src/redis_session.cpp
        src/redis_subscription.cpp
        src/redis_transaction.cpp
        src/worker_capabilities_redis.cpp
    )
endif()

add_library(ruvia-db STATIC ${ruvia_db_sources})

ruvia_configure_library(ruvia-db db)
target_include_directories(ruvia-db PRIVATE
    "${PROJECT_SOURCE_DIR}/internal/common"
    "${PROJECT_SOURCE_DIR}/internal/core"
    "${PROJECT_SOURCE_DIR}/internal/web"
)

# Keep pure non-I/O data/codec/SQL translation units isolated from the
# Asio precompiled header so they stay self-contained and build cleanly
# without pulling in network headers.
set(_ruvia_db_no_pch_sources
    src/entity_storage.cpp
)
if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
    list(APPEND _ruvia_db_no_pch_sources
        src/db_expr.cpp
        src/db_query.cpp
        src/db_query_cache_codec.cpp
        src/db_query_compiler.cpp
        src/db_query_graph.cpp
        src/db_query_writer.cpp
        src/db_relations.cpp
        src/db_repository.cpp
        src/db_result.cpp
        src/db_schema.cpp
        src/db_sql_dialect.cpp
        src/db_sql_tag_scanner.cpp
    )
endif()
if(RUVIA_ENABLE_POSTGRESQL)
    list(APPEND _ruvia_db_no_pch_sources
        src/db_pg.cpp
        src/db_schema_pg.cpp
        src/postgresql_codec.cpp
    )
endif()
if(RUVIA_ENABLE_REDIS)
    list(APPEND _ruvia_db_no_pch_sources
        src/redis_codec.cpp
        src/redis_orm.cpp
    )
endif()
set_source_files_properties(${_ruvia_db_no_pch_sources} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

target_link_libraries(ruvia-db
    PUBLIC
        ruvia::web
    PRIVATE
        ${RUVIA_DB_DEPENDENCIES}
)
if(RUVIA_ENABLE_REDIS)
    target_link_libraries(ruvia-db PRIVATE OpenSSL::Crypto OpenSSL::SSL)
    target_compile_definitions(ruvia-db PRIVATE ${RUVIA_OPENSSL_DEFINITIONS})
endif()

foreach(_ruvia_feature IN ITEMS MARIADB POSTGRESQL REDIS)
    if(RUVIA_ENABLE_${_ruvia_feature})
        target_compile_definitions(ruvia-db PUBLIC RUVIA_ENABLE_${_ruvia_feature})
    endif()
endforeach()

if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
    target_compile_definitions(ruvia-db PUBLIC RUVIA_ENABLE_DATABASE)
endif()

ruvia_install_component(ruvia-db db)

set(ruvia_db_headers
    include/ruvia/entity_interop.h
    include/ruvia/entity_storage.h
)
if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
    list(APPEND ruvia_db_headers
        include/ruvia/db_config.h
        include/ruvia/db_entity.h
        include/ruvia/db_entity_codec.h
        include/ruvia/db_executor.h
        include/ruvia/db_expr.h
        include/ruvia/db_migration.h
        include/ruvia/db_query.h
        include/ruvia/db_query_cache_store.h
        include/ruvia/db_relations.h
        include/ruvia/db_repository.h
        include/ruvia/db_result.h
        include/ruvia/db_schema.h
        include/ruvia/db_sql_literal.h
    )
endif()
if(RUVIA_ENABLE_POSTGRESQL)
    list(APPEND ruvia_db_headers
        include/ruvia/db_pg_query.h
        include/ruvia/db_pg_repository.h
        include/ruvia/db_pg_schema.h
        include/ruvia/db_pg_types.h
    )
endif()
if(RUVIA_ENABLE_REDIS)
    list(APPEND ruvia_db_headers
        include/ruvia/redis_config.h
        include/ruvia/redis_entity.h
        include/ruvia/redis_executor.h
        include/ruvia/redis_repository.h
        include/ruvia/redis_session.h
        include/ruvia/redis_subscription.h
        include/ruvia/redis_value.h
    )
endif()
ruvia_install_public_headers(db ${ruvia_db_headers})
