ruvia_feature(WEB FEATURE REDIS PUBLIC
    MANIFEST redis
    PACKAGES "hiredis CONFIG"
    DEPENDENCIES hiredis::hiredis OpenSSL::Crypto OpenSSL::SSL
    PRIVATE_DEFINITIONS ${RUVIA_OPENSSL_DEFINITIONS}
    SOURCES
        src/data/redis_session.cpp
        src/data/worker_capabilities_redis.cpp

        src/redis/command/redis_executor.cpp
        src/redis/command/redis_transaction.cpp

        src/redis/connection/redis_client.cpp
        src/redis/connection/redis_connection.cpp
        src/redis/connection/redis_pool.cpp
        src/redis/connection/redis_subscription.cpp
    NO_PCH
        src/redis/command/redis_codec.cpp

        src/redis/orm/redis_orm.cpp
    PUBLIC_HEADERS
        include/ruvia/redis_client.h
        include/ruvia/redis_config.h
        include/ruvia/redis_entity.h
        include/ruvia/redis_executor.h
        include/ruvia/redis_installer.h
        include/ruvia/redis_pipeline.h
        include/ruvia/redis_repository.h
        include/ruvia/redis_session.h
        include/ruvia/redis_subscription.h
        include/ruvia/redis_value.h
)
