cmake_minimum_required(VERSION 3.28)

if(CMAKE_HOST_APPLE AND POLICY CMP0156)
    cmake_policy(SET CMP0156 NEW)
endif()
if(POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)
endif()

option(RUVIA_BUILD_CORE "Build ruvia-core" ON)
option(RUVIA_BUILD_HTTP "Build ruvia-http" ON)
option(RUVIA_BUILD_WEB "Build ruvia-web" ON)
option(RUVIA_BUILD_DB "Build ruvia-db" OFF)
option(RUVIA_BUILD_EXAMPLES "Build examples" OFF)
option(RUVIA_BUILD_TESTS "Build tests" OFF)
option(RUVIA_ENABLE_HTTP2 "Enable HTTP/2" ON)
option(RUVIA_ENABLE_HTTP3 "Enable HTTP/3" ON)
option(RUVIA_ENABLE_MARIADB "Enable MariaDB" OFF)
option(RUVIA_ENABLE_POSTGRESQL "Enable PostgreSQL" OFF)
option(RUVIA_ENABLE_REDIS "Enable Redis" OFF)

if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL OR RUVIA_ENABLE_REDIS)
    set(RUVIA_BUILD_DB ON)
endif()
if(NOT RUVIA_BUILD_HTTP)
    set(RUVIA_ENABLE_HTTP2 OFF)
    set(RUVIA_ENABLE_HTTP3 OFF)
endif()
if(NOT RUVIA_BUILD_DB)
    set(RUVIA_ENABLE_MARIADB OFF)
    set(RUVIA_ENABLE_POSTGRESQL OFF)
    set(RUVIA_ENABLE_REDIS OFF)
endif()

if(RUVIA_BUILD_WEB AND (NOT RUVIA_BUILD_CORE OR NOT RUVIA_BUILD_HTTP))
    message(FATAL_ERROR "RUVIA_BUILD_WEB requires core and HTTP")
endif()
if(RUVIA_BUILD_DB AND NOT RUVIA_BUILD_WEB)
    message(FATAL_ERROR "RUVIA_BUILD_DB requires Web")
endif()
if(RUVIA_BUILD_DB AND NOT (RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL OR RUVIA_ENABLE_REDIS))
    message(FATAL_ERROR "RUVIA_BUILD_DB requires at least one of RUVIA_ENABLE_MARIADB, RUVIA_ENABLE_POSTGRESQL, or RUVIA_ENABLE_REDIS")
endif()
if(RUVIA_BUILD_EXAMPLES AND NOT RUVIA_BUILD_WEB)
    message(FATAL_ERROR "RUVIA_BUILD_EXAMPLES requires Web")
endif()

# A top-level build installs exactly the manifest features of the enabled
# components. Embedding projects own their toolchain and dependency manifest.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    list(APPEND VCPKG_OVERLAY_TRIPLETS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/triplets")
    list(REMOVE_DUPLICATES VCPKG_OVERLAY_TRIPLETS)
    if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND NOT "$ENV{VCPKG_ROOT}" STREQUAL "")
        file(TO_CMAKE_PATH "$ENV{VCPKG_ROOT}" _ruvia_vcpkg_root)
        set(CMAKE_TOOLCHAIN_FILE "${_ruvia_vcpkg_root}/scripts/buildsystems/vcpkg.cmake"
            CACHE FILEPATH "Toolchain file selected from VCPKG_ROOT")
        if(NOT EXISTS "${CMAKE_TOOLCHAIN_FILE}")
            message(FATAL_ERROR "VCPKG_ROOT does not contain scripts/buildsystems/vcpkg.cmake: $ENV{VCPKG_ROOT}")
        endif()
    endif()
    # MSVC builds use the static runtime, so dependencies use the matching triplet.
    if(CMAKE_HOST_WIN32 AND NOT DEFINED VCPKG_TARGET_TRIPLET)
        set(VCPKG_TARGET_TRIPLET x64-windows-static CACHE STRING "vcpkg target triplet")
    endif()
    set(_ruvia_options RUVIA_BUILD_CORE RUVIA_BUILD_HTTP RUVIA_BUILD_WEB RUVIA_BUILD_TESTS
        RUVIA_ENABLE_MARIADB RUVIA_ENABLE_POSTGRESQL RUVIA_ENABLE_REDIS)
    set(_ruvia_features runtime protocol framework tests mariadb postgresql redis)
    set(_ruvia_vcpkg_features)
    foreach(_ruvia_option _ruvia_feature IN ZIP_LISTS _ruvia_options _ruvia_features)
        if(${_ruvia_option})
            list(APPEND _ruvia_vcpkg_features ${_ruvia_feature})
        endif()
    endforeach()
    if(RUVIA_BUILD_HTTP AND RUVIA_ENABLE_HTTP2)
        list(APPEND _ruvia_vcpkg_features http2)
    endif()
    if(RUVIA_BUILD_HTTP AND RUVIA_ENABLE_HTTP3)
        list(APPEND _ruvia_vcpkg_features http3)
        if(RUVIA_BUILD_WEB)
            list(APPEND _ruvia_vcpkg_features http3-openssl)
        endif()
    endif()
    set(VCPKG_MANIFEST_FEATURES "${_ruvia_vcpkg_features}" CACHE STRING "" FORCE)
    set(VCPKG_MANIFEST_NO_DEFAULT_FEATURES ON CACHE BOOL "" FORCE)
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg.json")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg.json" _ruvia_manifest)
string(JSON _ruvia_version GET "${_ruvia_manifest}" version-semver)
string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" _ruvia_project_version "${_ruvia_version}")

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CMAKE_MSVC_RUNTIME_LIBRARY
        "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

project(ruvia VERSION ${_ruvia_project_version} LANGUAGES C CXX)

if(WIN32 AND NOT MSVC)
    message(FATAL_ERROR "Ruvia Windows builds require MSVC")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    include(cmake/release.cmake)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_link_options(-static-libgcc -static-libstdc++)
    endif()
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(cmake/ruvia_targets.cmake)

# Third-party packages. Each ruvia_find_package call both finds the package for
# this build and records the identical find_dependency call that
# ruviaConfig.cmake replays for installed consumers, so the two cannot drift.
macro(ruvia_find_package component package)
    find_package(${package} ${ARGN} REQUIRED)
    string(JOIN " " _ruvia_find_arguments ${package} ${ARGN})
    string(APPEND RUVIA_${component}_FIND_DEPENDENCIES
        "        find_dependency(${_ruvia_find_arguments})\n")
endmacro()

if(RUVIA_BUILD_CORE)
    ruvia_find_package(CORE asio CONFIG)
    ruvia_find_package(CORE mimalloc 3.5 CONFIG)
    ruvia_find_package(CORE Threads)
    set(RUVIA_CORE_DEPENDENCIES asio::asio Threads::Threads)
endif()
if(RUVIA_BUILD_HTTP)
    ruvia_find_package(HTTP tl-expected CONFIG)
    ruvia_find_package(HTTP ZLIB)
    ruvia_find_package(HTTP unofficial-brotli CONFIG)
    ruvia_find_package(HTTP zstd CONFIG)
    set(RUVIA_HTTP_PUBLIC_DEPENDENCIES tl::expected)
    set(RUVIA_HTTP_DEPENDENCIES ZLIB::ZLIB unofficial::brotli::brotlienc
        unofficial::brotli::brotlidec zstd::libzstd)
    if(RUVIA_ENABLE_HTTP2)
        ruvia_find_package(HTTP nghttp2 MODULE)
        list(APPEND RUVIA_HTTP_DEPENDENCIES nghttp2::nghttp2)
    endif()
    if(RUVIA_ENABLE_HTTP3)
        ruvia_find_package(HTTP nghttp3 1.18 CONFIG)
        ruvia_find_package(HTTP ngtcp2core 1.26 MODULE)
        if(TARGET nghttp3::nghttp3)
            set(_ruvia_nghttp3_target nghttp3::nghttp3)
        elseif(TARGET nghttp3::nghttp3_static)
            set(_ruvia_nghttp3_target nghttp3::nghttp3_static)
        else()
            message(FATAL_ERROR "nghttp3 did not provide a linkable library target")
        endif()
        # The Web crypto target also links the static QUIC core. Use the
        # same target when available so Apple ld sees each archive once.
        list(APPEND RUVIA_HTTP_DEPENDENCIES ${_ruvia_nghttp3_target}
            "$<IF:$<TARGET_EXISTS:ngtcp2::ngtcp2_static>,ngtcp2::ngtcp2_static,ngtcp2::core>")
    endif()
endif()
if(RUVIA_BUILD_WEB)
    ruvia_find_package(WEB OpenSSL 3.0 COMPONENTS SSL Crypto)
    set(RUVIA_WEB_DEPENDENCIES OpenSSL::SSL)
    if(RUVIA_ENABLE_HTTP3)
        ruvia_find_package(WEB ngtcp2 1.26 CONFIG)
        if(TARGET ngtcp2::ngtcp2_crypto_ossl)
            list(APPEND RUVIA_WEB_DEPENDENCIES ngtcp2::ngtcp2_crypto_ossl)
        elseif(TARGET ngtcp2::ngtcp2_crypto_ossl_static)
            list(APPEND RUVIA_WEB_DEPENDENCIES ngtcp2::ngtcp2_crypto_ossl_static)
        else()
            message(FATAL_ERROR "ngtcp2[openssl] did not provide the OpenSSL QUIC crypto target")
        endif()
    endif()
    set(RUVIA_OPENSSL_DEFINITIONS OPENSSL_API_COMPAT=30000 OPENSSL_NO_DEPRECATED)
endif()
if(RUVIA_BUILD_DB)
    set(RUVIA_DB_DEPENDENCIES)
    if(RUVIA_ENABLE_MARIADB)
        ruvia_find_package(DB unofficial-libmariadb CONFIG)
        if(APPLE AND PROJECT_IS_TOP_LEVEL AND VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
            # vcpkg's static MariaDB target repeats the same archives as
            # absolute paths. Reuse the targets already resolved for HTTP/Web.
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
        list(APPEND RUVIA_DB_DEPENDENCIES unofficial::libmariadb)
    endif()
    if(RUVIA_ENABLE_POSTGRESQL)
        ruvia_find_package(DB PostgreSQL)
        list(APPEND RUVIA_DB_DEPENDENCIES PostgreSQL::PostgreSQL)
        include(cmake/ruvia_postgresql_link_group.cmake)
        ruvia_postgresql_link_group(_ruvia_postgresql_link_group)
        if(_ruvia_postgresql_link_group)
            # The group names this build's archives, so it stays out of the
            # export; ruviaConfig.cmake rebuilds it from the consumer's own
            # PostgreSQL with the same installed function.
            list(APPEND RUVIA_DB_DEPENDENCIES
                "$<BUILD_INTERFACE:${_ruvia_postgresql_link_group}>")
        endif()
        install(
            FILES cmake/ruvia_postgresql_link_group.cmake
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ruvia
            COMPONENT db
        )
    endif()
    if(RUVIA_ENABLE_REDIS)
        ruvia_find_package(DB hiredis CONFIG)
        list(APPEND RUVIA_DB_DEPENDENCIES hiredis::hiredis)
    endif()
endif()

foreach(_ruvia_component IN ITEMS core http web db)
    string(TOUPPER ${_ruvia_component} _ruvia_component_upper)
    if(RUVIA_BUILD_${_ruvia_component_upper})
        add_subdirectory(ruvia-${_ruvia_component})
    endif()
endforeach()

if(RUVIA_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()
if(RUVIA_BUILD_TESTS)
    find_package(GTest CONFIG REQUIRED)
    enable_testing()
    add_subdirectory(tests)
endif()
configure_package_config_file(
    cmake/ruviaConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/ruviaConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ruvia
)
if(PROJECT_VERSION_MAJOR EQUAL 0)
    set(_ruvia_version_compatibility SameMinorVersion)
else()
    set(_ruvia_version_compatibility SameMajorVersion)
endif()
set(_ruvia_package_version_file "${CMAKE_CURRENT_BINARY_DIR}/ruviaConfigVersion.cmake")
write_basic_package_version_file(
    "${_ruvia_package_version_file}"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY ${_ruvia_version_compatibility}
)
if(NOT _ruvia_version STREQUAL PROJECT_VERSION)
    # CMake find_package() only accepts numeric version requests. Require
    # explicit, unversioned opt-in rather than satisfying a stable request.
    file(READ "${_ruvia_package_version_file}" _ruvia_version_checks)
    file(WRITE "${_ruvia_package_version_file}"
        "if(PACKAGE_FIND_VERSION)\n"
        "    set(PACKAGE_VERSION \"${_ruvia_version}\")\n"
        "    set(PACKAGE_VERSION_COMPATIBLE FALSE)\n"
        "    set(PACKAGE_VERSION_EXACT FALSE)\n"
        "    return()\n"
        "endif()\n"
        "${_ruvia_version_checks}")
endif()
install(
    FILES
        ${CMAKE_CURRENT_BINARY_DIR}/ruviaConfig.cmake
        "${_ruvia_package_version_file}"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ruvia
    COMPONENT Development
)
set(_ruvia_http_find_modules)
if(RUVIA_ENABLE_HTTP2)
    list(APPEND _ruvia_http_find_modules cmake/Findnghttp2.cmake)
endif()
if(RUVIA_ENABLE_HTTP3)
    list(APPEND _ruvia_http_find_modules cmake/Findngtcp2core.cmake)
endif()
if(_ruvia_http_find_modules)
    install(
        FILES ${_ruvia_http_find_modules}
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ruvia
        COMPONENT http
    )
endif()
