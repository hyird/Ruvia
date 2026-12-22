if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
    ruvia_sources(ruvia-db
        src/sql/cache/db_query_cache.cpp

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
    )
endif()
