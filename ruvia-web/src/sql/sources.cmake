ruvia_feature(WEB FEATURE DATABASE PUBLIC
    SOURCES
        src/data/worker_capabilities_db.cpp

        src/sql/cache/db_query_cache.cpp
        src/sql/cache/memory_query_cache_store.cpp

        src/sql/execution/db_client.cpp
        src/sql/execution/db_command_set.cpp
        src/sql/execution/db_executor.cpp
        src/sql/execution/db_pipeline.cpp
        src/sql/execution/db_pool.cpp
        src/sql/execution/db_slot_socket.cpp
        src/sql/execution/db_statement_runner.cpp
        src/sql/execution/db_stream_result.cpp

        src/sql/query/db_query_plan.cpp

        src/sql/schema/db_migration.cpp

        src/sql/transaction/db_connection.cpp
        src/sql/transaction/db_transaction.cpp
        src/sql/transaction/db_transaction_state.cpp
    NO_PCH
        src/sql/cache/db_query_cache_codec.cpp
        src/sql/cache/db_sql_tag_scanner.cpp

        src/sql/execution/db_result.cpp

        src/sql/orm/db_relations.cpp
        src/sql/orm/db_repository.cpp

        src/sql/query/db_expr.cpp
        src/sql/query/db_query.cpp
        src/sql/query/db_query_compiler.cpp
        src/sql/query/db_query_graph.cpp
        src/sql/query/db_query_writer.cpp
        src/sql/query/db_sql_dialect.cpp

        src/sql/schema/db_schema.cpp
    PUBLIC_HEADERS
        include/ruvia/db_client.h
        include/ruvia/db_command_set.h
        include/ruvia/db_config.h
        include/ruvia/db_connection.h
        include/ruvia/db_entity.h
        include/ruvia/db_entity_codec.h
        include/ruvia/db_executor.h
        include/ruvia/db_expr.h
        include/ruvia/db_installer.h
        include/ruvia/db_migration.h
        include/ruvia/db_pipeline.h
        include/ruvia/db_query.h
        include/ruvia/db_query_cache_store.h
        include/ruvia/db_query_result_cache.h
        include/ruvia/db_relations.h
        include/ruvia/db_repository.h
        include/ruvia/db_result.h
        include/ruvia/db_schema.h
        include/ruvia/detail/db_sql_literal.h
        include/ruvia/detail/db_statement_runner.h
        include/ruvia/db_stream_result.h
        include/ruvia/db_transaction.h
)
