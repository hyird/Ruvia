# Each executable is independent. Enable optional backends at configure time.
function(ruvia_add_example name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE ruvia::web)
    ruvia_configure_development_target(${name})
endfunction()

function(ruvia_add_db_example name)
    ruvia_add_example(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE ruvia::db)
endfunction()

ruvia_add_example(ruvia_example_http_server http_server.cpp)
ruvia_add_example(ruvia_example_runtime_ops runtime_ops.cpp)
ruvia_add_example(ruvia_example_models models.cpp)
ruvia_add_example(ruvia_example_http_client http_client.cpp)
ruvia_add_example(ruvia_example_realtime_tunnels realtime_tunnels.cpp)
ruvia_add_example(ruvia_example_auth_jwt auth_jwt.cpp)
ruvia_add_example(ruvia_example_files_static files_static.cpp)
target_compile_definitions(ruvia_example_files_static PRIVATE
    RUVIA_EXAMPLES_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
ruvia_add_example(ruvia_example_testing testing.cpp)
ruvia_add_example(ruvia_example_workers_blocking workers_blocking.cpp)

if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
    ruvia_add_db_example(ruvia_example_sql_core sql_core.cpp)
endif()

if(RUVIA_ENABLE_POSTGRESQL)
    ruvia_add_db_example(ruvia_example_sql_orm sql_orm.cpp)
endif()

if(RUVIA_ENABLE_REDIS)
    ruvia_add_db_example(ruvia_example_redis_core redis_core.cpp)
    ruvia_add_db_example(ruvia_example_redis_orm redis_orm.cpp)
endif()
