cmake_minimum_required(VERSION 3.28)
project(ruvia_package_consumer LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_DISABLE_PRECOMPILE_HEADERS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
if(NOT "core" IN_LIST enabled_components)
    # A full dependency installation must not mask dependencies outside HTTP.
    set(CMAKE_DISABLE_FIND_PACKAGE_asio TRUE)
    set(CMAKE_DISABLE_FIND_PACKAGE_mimalloc TRUE)
    set(CMAKE_DISABLE_FIND_PACKAGE_OpenSSL TRUE)
endif()
if(expected_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    find_package(ruvia "${expected_version}" EXACT CONFIG REQUIRED COMPONENTS ${enabled_components} NO_DEFAULT_PATH)
else()
    # A prerelease install is an explicit opt-in without a numeric request.
    find_package(ruvia CONFIG REQUIRED COMPONENTS ${enabled_components} NO_DEFAULT_PATH)
endif()
if(NOT ruvia_VERSION STREQUAL expected_version)
    message(FATAL_ERROR "Installed Ruvia reports '${ruvia_VERSION}', expected '${expected_version}'")
endif()

# Keep dependency headers as system headers, but check Ruvia's own headers.
foreach(component IN LISTS enabled_components)
    set_property(TARGET ruvia::${component} PROPERTY SYSTEM OFF)
endforeach()

enable_testing()

function(configure_consumer_target target component)
    target_link_libraries(${target} PRIVATE ruvia::${component})
    set_target_properties(${target} PROPERTIES
        INTERPROCEDURAL_OPTIMIZATION OFF
        INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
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
foreach(component IN LISTS enabled_components)
    set(manifest_file "${install_prefix}/installed-headers/${component}.txt")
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
            "#include <${header}>\n")
        list(APPEND generated_sources "${generated_source}")
    endforeach()
    if(NOT generated_sources)
        message(FATAL_ERROR "No standalone header sources generated for component '${component}'")
    endif()
    add_library(standalone_headers_${component} OBJECT ${generated_sources})
    configure_consumer_target(standalone_headers_${component} ${component})

    if(component STREQUAL "core")
        # Selecting the wrong installed allocator must fail at link time
        # without poisoning the default backend of the other consumers.
        target_link_libraries(ruvia::detail_core_allocator_mimalloc INTERFACE
            "$<$<BOOL:$<TARGET_PROPERTY:RUVIA_CORE_USE_SYSTEM_ALLOCATOR>>:ruvia_test_wrong_allocator_backend>")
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
endforeach()
