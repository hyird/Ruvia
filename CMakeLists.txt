cmake_minimum_required(VERSION 3.28)

if(CMAKE_HOST_APPLE AND POLICY CMP0156)
    cmake_policy(SET CMP0156 NEW)
endif()
if(POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)
endif()

option(RUVIA_BUILD_CORE "Build ruvia-core" ON)
option(RUVIA_CORE_USE_SYSTEM_ALLOCATOR "Use the sanitizer-compatible system allocator instead of mimalloc for ruvia-core" OFF)
option(RUVIA_BUILD_HTTP "Build ruvia-http" ON)
option(RUVIA_BUILD_WEB "Build ruvia-web" ON)
option(RUVIA_BUILD_EXAMPLES "Build examples" OFF)
option(RUVIA_BUILD_TESTS "Build tests" OFF)
option(RUVIA_ENABLE_HTTP2 "Enable HTTP/2" ON)
option(RUVIA_ENABLE_HTTP3 "Enable HTTP/3" ON)
option(RUVIA_ENABLE_MARIADB "Enable MariaDB feature on ruvia-web" OFF)
option(RUVIA_ENABLE_POSTGRESQL "Enable PostgreSQL feature on ruvia-web" OFF)
option(RUVIA_ENABLE_REDIS "Enable Redis feature on ruvia-web" OFF)

set(RUVIA_ENABLE_DATABASE OFF)
if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
    set(RUVIA_ENABLE_DATABASE ON)
endif()
# HTTP/2 and HTTP/3 default ON; disable them when HTTP is omitted so core-only
# builds only need -DRUVIA_BUILD_HTTP=OFF -DRUVIA_BUILD_WEB=OFF.
if(NOT RUVIA_BUILD_HTTP)
    set(RUVIA_ENABLE_HTTP2 OFF)
    set(RUVIA_ENABLE_HTTP3 OFF)
endif()

if(RUVIA_BUILD_WEB AND (NOT RUVIA_BUILD_CORE OR NOT RUVIA_BUILD_HTTP))
    message(FATAL_ERROR "RUVIA_BUILD_WEB requires core and HTTP")
endif()
if((RUVIA_ENABLE_DATABASE OR RUVIA_ENABLE_REDIS) AND NOT RUVIA_BUILD_WEB)
    message(FATAL_ERROR "SQL and Redis features require RUVIA_BUILD_WEB")
endif()
if(RUVIA_BUILD_EXAMPLES AND NOT RUVIA_BUILD_WEB)
    message(FATAL_ERROR "RUVIA_BUILD_EXAMPLES requires Web")
endif()

include(cmake/ruvia_targets.cmake)
set(RUVIA_OPENSSL_DEFINITIONS OPENSSL_API_COMPAT=30000 OPENSSL_NO_DEPRECATED)
set(_ruvia_vcpkg_features)
set(_ruvia_components)
foreach(_ruvia_component IN ITEMS core http web)
    string(TOUPPER ${_ruvia_component} _ruvia_name)
    if(RUVIA_BUILD_${_ruvia_name})
        list(APPEND _ruvia_components ${_ruvia_component})
    endif()
endforeach()
foreach(_ruvia_component IN LISTS _ruvia_components)
    include(ruvia-${_ruvia_component}/src/sources.cmake)
endforeach()
if(RUVIA_BUILD_TESTS)
    list(APPEND _ruvia_vcpkg_features tests)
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
        option(RUVIA_USE_SPLIT_DWARF "Use -gsplit-dwarf for faster Debug builds on Linux" ON)
        if(RUVIA_USE_SPLIT_DWARF AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            add_compile_options($<$<CONFIG:Debug>:-gsplit-dwarf>)
        endif()
        option(RUVIA_STATIC_CXX_RUNTIME "Statically link libgcc and libstdc++ on GCC Linux builds" OFF)
        if(RUVIA_STATIC_CXX_RUNTIME AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            add_link_options(-static-libgcc -static-libstdc++)
        endif()
    endif()
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Replay the exact package requests in each component's installed export.
foreach(_ruvia_component IN LISTS _ruvia_components)
    string(TOUPPER ${_ruvia_component} _ruvia_name)
    foreach(_ruvia_request IN LISTS RUVIA_${_ruvia_name}_PACKAGES)
        string(REPLACE " " ";" _ruvia_arguments "${_ruvia_request}")
        find_package(${_ruvia_arguments} REQUIRED)
        string(APPEND RUVIA_${_ruvia_name}_FIND_DEPENDENCIES
            "        find_dependency(${_ruvia_request})\n")
    endforeach()
    add_subdirectory(ruvia-${_ruvia_component})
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
