add_library(ruvia-db STATIC)

ruvia_configure_library(ruvia-db db)
target_include_directories(ruvia-db PRIVATE
    "${PROJECT_SOURCE_DIR}/internal/common"
    "${PROJECT_SOURCE_DIR}/internal/core"
    "${PROJECT_SOURCE_DIR}/internal/web"
)

if(RUVIA_ENABLE_MARIADB AND APPLE AND PROJECT_IS_TOP_LEVEL AND VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
    # vcpkg repeats static archives by path. Reuse HTTP/Web's targets so
    # Apple ld sees each archive once.
    get_target_property(_ruvia_maria_links unofficial::libmariadb INTERFACE_LINK_LIBRARIES)
    if(_ruvia_maria_links)
        foreach(_ruvia_dir IN ITEMS lib debug/lib)
            set(_ruvia_libdir "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/${_ruvia_dir}")
            string(REPLACE "${_ruvia_libdir}/libz.a" "ZLIB::ZLIB" _ruvia_maria_links "${_ruvia_maria_links}")
            string(REPLACE "${_ruvia_libdir}/libssl.a" "OpenSSL::SSL" _ruvia_maria_links "${_ruvia_maria_links}")
            string(REPLACE "${_ruvia_libdir}/libcrypto.a" "OpenSSL::Crypto" _ruvia_maria_links "${_ruvia_maria_links}")
        endforeach()
        set_property(TARGET unofficial::libmariadb PROPERTY INTERFACE_LINK_LIBRARIES "${_ruvia_maria_links}")
    endif()
endif()

if(RUVIA_ENABLE_POSTGRESQL)
    # Archive paths are local to this build. ruviaConfig.cmake resolves the
    # equivalent group from the consumer's PostgreSQL installation.
    include("${PROJECT_SOURCE_DIR}/cmake/ruvia_postgresql_link_group.cmake")
    ruvia_postgresql_link_group(_ruvia_postgresql_link_group)
    if(_ruvia_postgresql_link_group)
        target_link_libraries(ruvia-db PRIVATE "$<BUILD_INTERFACE:${_ruvia_postgresql_link_group}>")
    endif()
endif()

ruvia_install_component(ruvia-db db)
