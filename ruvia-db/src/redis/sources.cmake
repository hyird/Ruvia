if(RUVIA_ENABLE_REDIS)
    ruvia_sources(ruvia-db
        src/redis/command/redis_executor.cpp
        src/redis/command/redis_transaction.cpp

        src/redis/connection/redis_client.cpp
        src/redis/connection/redis_connection.cpp
        src/redis/connection/redis_pool.cpp
        src/redis/connection/redis_subscription.cpp
        NO_PCH
            src/redis/command/redis_codec.cpp

            src/redis/orm/redis_orm.cpp
    )
endif()
