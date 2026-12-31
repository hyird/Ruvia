cmake_minimum_required(VERSION 3.28)
project(ruvia_package_consumer LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Expectations come from the producer's options, never from the export being
# tested. A standalone consumer sees just its own transitive dependencies.
string(REPLACE "," ";" features "${package_features}")
if(NOT "http" IN_LIST enabled_components)
    list(REMOVE_ITEM features HTTP2 HTTP3)
endif()
if(NOT "web" IN_LIST enabled_components)
    list(REMOVE_ITEM features MARIADB POSTGRESQL REDIS)
endif()
if("MARIADB" IN_LIST features OR "POSTGRESQL" IN_LIST features)
    list(APPEND features DATABASE)
endif()
if("DATABASE" IN_LIST features OR "REDIS" IN_LIST features)
    list(APPEND features DATA_ENTITY)
endif()
if("web" IN_LIST enabled_components AND "HTTP3" IN_LIST features)
    list(APPEND features QUIC_TLS)
endif()

# Disable package discovery even when a developer has all dependencies installed.
# Probe header visibility with the compiler's actual search paths, not filenames
# in the source tree. A private forward declaration is not a usable public type.
set(visible ${enabled_components} ${features})
if("core" IN_LIST enabled_components AND NOT core_use_system_allocator)
    list(APPEND visible MIMALLOC)
endif()
set(header_checks)
set(type_checks "template<class T> concept ruvia_complete_type = requires { sizeof(T); };\n")
macro(expect_boundary name)
    cmake_parse_arguments(probe "" "" "PACKAGES;TARGETS;HEADERS;TYPES" ${ARGN})
    if("${name}" IN_LIST visible)
        set(wrong "!")
    else()
        set(wrong "")
        foreach(package IN LISTS probe_PACKAGES)
            set(CMAKE_DISABLE_FIND_PACKAGE_${package} TRUE)
        endforeach()
        list(APPEND forbidden_targets ${probe_TARGETS})
        foreach(type IN LISTS probe_TYPES)
            string(APPEND type_checks "namespace ruvia { class ${type}; }\n"
                "static_assert(!ruvia_complete_type<ruvia::${type}>);\n")
        endforeach()
    endif()
    foreach(header IN LISTS probe_HEADERS)
        string(APPEND header_checks "#if ${wrong}__has_include(<ruvia/${header}.h>)\n"
            "#error Unexpected visibility of ruvia/${header}.h\n#endif\n")
    endforeach()
endmacro()

expect_boundary(core PACKAGES asio TARGETS asio::asio
    HEADERS task worker_pool TYPES worker_pool)
expect_boundary(MIMALLOC PACKAGES mimalloc TARGETS mimalloc mimalloc-static)
expect_boundary(http PACKAGES tl-expected ZLIB unofficial-brotli zstd
    TARGETS tl::expected ZLIB::ZLIB unofficial::brotli::brotlienc unofficial::brotli::brotlidec zstd::libzstd
    HEADERS http_request http_response TYPES http_response)
expect_boundary(web PACKAGES OpenSSL TARGETS OpenSSL::SSL OpenSSL::Crypto
    HEADERS context test_app TYPES test_app)
expect_boundary(DATA_ENTITY HEADERS data_common)
expect_boundary(HTTP2 PACKAGES nghttp2 TARGETS nghttp2::nghttp2
    HEADERS http2_connection http2_observation http2_push TYPES http2_connection)
expect_boundary(HTTP3 PACKAGES nghttp3 TARGETS nghttp3::nghttp3 nghttp3::nghttp3_static
    HEADERS http3_connection http3_observation quic_types TYPES http3_connection)
expect_boundary(QUIC_TLS PACKAGES ngtcp2 TARGETS ngtcp2::ngtcp2 ngtcp2::ngtcp2_static ngtcp2::ngtcp2_crypto_ossl ngtcp2::ngtcp2_crypto_ossl_static)
expect_boundary(DATABASE HEADERS db_client db_executor db_query db_repository TYPES db_client db_query)
expect_boundary(MARIADB PACKAGES unofficial-libmariadb TARGETS unofficial::libmariadb)
expect_boundary(POSTGRESQL PACKAGES PostgreSQL TARGETS PostgreSQL::PostgreSQL
    HEADERS db_pg_listener db_pg_query db_pg_types db_pg_schema db_pg_repository TYPES pg_query)
expect_boundary(REDIS PACKAGES hiredis TARGETS hiredis::hiredis
    HEADERS redis_config redis_entity redis_executor redis_repository redis_session redis_subscription redis_value TYPES redis_client)

if(expected_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    find_package(ruvia "${expected_version}" EXACT CONFIG REQUIRED COMPONENTS ${requested_component} NO_DEFAULT_PATH)
else()
    # A prerelease install is an explicit opt-in without a numeric request.
    find_package(ruvia CONFIG REQUIRED COMPONENTS ${requested_component} NO_DEFAULT_PATH)
endif()
if(NOT ruvia_VERSION STREQUAL expected_version)
    message(FATAL_ERROR "Installed Ruvia reports '${ruvia_VERSION}', expected '${expected_version}'")
endif()
if(NOT DEFINED RUVIA_CORE_USE_SYSTEM_ALLOCATOR)
    message(FATAL_ERROR "Installed Ruvia did not export RUVIA_CORE_USE_SYSTEM_ALLOCATOR")
endif()
if((RUVIA_CORE_USE_SYSTEM_ALLOCATOR AND NOT core_use_system_allocator) OR
        (NOT RUVIA_CORE_USE_SYSTEM_ALLOCATOR AND core_use_system_allocator))
    message(FATAL_ERROR
        "Installed Ruvia reports RUVIA_CORE_USE_SYSTEM_ALLOCATOR='${RUVIA_CORE_USE_SYSTEM_ALLOCATOR}', expected '${core_use_system_allocator}'")
endif()

foreach(component IN ITEMS core http web)
    if(component IN_LIST enabled_components)
        if(NOT ruvia_${component}_FOUND OR NOT TARGET ruvia::${component})
            message(FATAL_ERROR "Missing transitive component ${component} for ${requested_component}")
        endif()
        # Keep dependency headers as system headers, but check Ruvia's own headers.
        set_property(TARGET ruvia::${component} PROPERTY SYSTEM OFF)
    elseif(ruvia_${component}_FOUND OR TARGET ruvia::${component} OR component IN_LIST ruvia_AVAILABLE_COMPONENTS)
        message(FATAL_ERROR "Unexpected ${component} in isolated ${requested_component} package")
    endif()
endforeach()
foreach(dependency IN LISTS forbidden_targets)
    if(TARGET ${dependency})
        message(FATAL_ERROR "${requested_component} imported an unrelated dependency: ${dependency}")
    endif()
endforeach()
foreach(feature IN ITEMS HTTP2 HTTP3 DATABASE MARIADB POSTGRESQL REDIS)
    if(feature IN_LIST features)
        set(wrong ifndef)
    else()
        set(wrong ifdef)
    endif()
    string(APPEND header_checks "#${wrong} RUVIA_ENABLE_${feature}\n#error Unexpected RUVIA_ENABLE_${feature} state\n#endif\n")
endforeach()

enable_testing()

function(configure_consumer_target target component)
    target_link_libraries(${target} PRIVATE ruvia::${component})
    set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION OFF)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /WX /bigobj /FS /MP)
        if(producer_ipo)
            # The consumer objects are native, but the installed libraries
            # can contain /GL objects. Avoid an implicit second linker pass.
            target_link_options(${target} PRIVATE /LTCG)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(${target} PRIVATE -Wshadow=local -Wno-psabi)
        endif()
    endif()
endfunction()

# Compile every actually installed public header as a standalone, no-PCH C++20
# translation unit linked strictly against its owning component target (testing
# include self-containment, unidirectional layering, warning cleanliness, and
# Windows <windows.h> min/max macro resilience without NOMINMAX).
set(component "${requested_component}")
set(manifest_file "${header_manifests}/${component}.txt")
if(NOT EXISTS "${manifest_file}")
    message(FATAL_ERROR "Missing installed header manifest for component '${component}': ${manifest_file}")
endif()
file(STRINGS "${manifest_file}" component_headers)
set(generated_sources)
foreach(header IN LISTS component_headers)
    if(header STREQUAL "")
        continue()
    endif()
    cmake_path(GET header STEM header_stem)
    set(generated_source "${CMAKE_CURRENT_BINARY_DIR}/generated/${component}/${header_stem}.cpp")
    file(WRITE "${generated_source}"
        "#ifdef _WIN32\n"
        "#ifndef WIN32_LEAN_AND_MEAN\n"
        "#define WIN32_LEAN_AND_MEAN\n"
        "#endif\n"
        "#include <winsock2.h>\n"
        "#include <windows.h>\n"
        "#endif\n"
        "#include <${header}>\n"
        "${type_checks}")
    list(APPEND generated_sources "${generated_source}")
endforeach()
if(NOT generated_sources)
    message(FATAL_ERROR "No standalone header sources generated for component '${component}'")
endif()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/visibility.cpp" "${header_checks}")
add_library(standalone_headers_${component} OBJECT ${generated_sources} "${CMAKE_CURRENT_BINARY_DIR}/generated/visibility.cpp")
configure_consumer_target(standalone_headers_${component} ${component})

if(component STREQUAL "core")
    # Selecting the wrong installed allocator must fail at link time
    # without poisoning the default backend of the other consumers.
    if(NOT RUVIA_CORE_USE_SYSTEM_ALLOCATOR)
        target_link_libraries(ruvia::detail_core_allocator_mimalloc INTERFACE
            "$<$<BOOL:$<TARGET_PROPERTY:RUVIA_CORE_USE_SYSTEM_ALLOCATOR>>:ruvia_test_wrong_allocator_backend>")
    endif()
    set(consumer allocator_consumer)
    add_executable(${consumer} ../../core/system_allocator.cpp)
    set_property(TARGET ${consumer} PROPERTY RUVIA_CORE_USE_SYSTEM_ALLOCATOR ON)
else()
    set(consumer ${component}_consumer)
    add_executable(${consumer} ${component}.cpp)
endif()
configure_consumer_target(${consumer} ${component})
add_test(NAME ${consumer} COMMAND ${consumer})
set_tests_properties(${consumer} PROPERTIES TIMEOUT 5)
