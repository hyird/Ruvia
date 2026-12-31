add_library(ruvia-web STATIC)

ruvia_configure_library(ruvia-web web)

if(RUVIA_ENABLE_MARIADB)
    include("${PROJECT_SOURCE_DIR}/cmake/ruvia_mariadb_link_group.cmake")
    ruvia_normalize_mariadb_links()
endif()

if(RUVIA_ENABLE_POSTGRESQL)
    # Archive paths are local to this build. ruviaConfig.cmake resolves the
    # equivalent group from the consumer's PostgreSQL installation.
    include("${PROJECT_SOURCE_DIR}/cmake/ruvia_postgresql_link_group.cmake")
    ruvia_postgresql_link_group(_ruvia_postgresql_link_group)
    if(_ruvia_postgresql_link_group)
        target_link_libraries(ruvia-web PRIVATE "$<BUILD_INTERFACE:${_ruvia_postgresql_link_group}>")
    endif()
endif()

ruvia_install_component(ruvia-web web)
include("${PROJECT_SOURCE_DIR}/cmake/ruvia_link_controllers.cmake")
