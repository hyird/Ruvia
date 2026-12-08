cmake_minimum_required(VERSION 3.28)

set(prefix "${build_dir}/tests/package-lookup/${config}")
set(components Development core)
if(build_http)
    list(APPEND components http)
endif()
if(build_web)
    list(APPEND components web)
endif()
if(build_db)
    list(APPEND components db)
endif()
foreach(component IN LISTS components)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" --install "${build_dir}" --config "${config}"
            --prefix "${prefix}" --component ${component}
        OUTPUT_QUIET
        COMMAND_ERROR_IS_FATAL ANY
    )
endforeach()

# A consumer's stale result cannot satisfy an unknown required component.
set(ruvia_unknown_FOUND TRUE)
find_package(ruvia CONFIG QUIET COMPONENTS unknown
    PATHS "${prefix}/${libdir}/cmake/ruvia" NO_DEFAULT_PATH)
if(ruvia_FOUND OR ruvia_unknown_FOUND)
    message(FATAL_ERROR "Ruvia accepted an unknown required component")
endif()

set(CMAKE_DISABLE_FIND_PACKAGE_asio TRUE)
foreach(module_path IN ITEMS "unset" "set")
    if(module_path STREQUAL "unset")
        unset(CMAKE_MODULE_PATH)
    else()
        set(CMAKE_MODULE_PATH "${prefix}/consumer-modules;${prefix}/other-modules")
    endif()
    set(expected_module_path "${CMAKE_MODULE_PATH}")

    find_package(ruvia CONFIG QUIET COMPONENTS core
        PATHS "${prefix}/${libdir}/cmake/ruvia" NO_DEFAULT_PATH)
    if(ruvia_FOUND OR NOT ruvia_NOT_FOUND_MESSAGE MATCHES "asio")
        message(FATAL_ERROR "Missing asio was not reported: ${ruvia_NOT_FOUND_MESSAGE}")
    endif()
    if(module_path STREQUAL "unset")
        if(DEFINED CMAKE_MODULE_PATH)
            message(FATAL_ERROR "Ruvia set the consumer's previously unset CMAKE_MODULE_PATH")
        endif()
    elseif(NOT DEFINED CMAKE_MODULE_PATH OR NOT CMAKE_MODULE_PATH STREQUAL expected_module_path)
        message(FATAL_ERROR "Ruvia changed the consumer's CMAKE_MODULE_PATH: ${CMAKE_MODULE_PATH}")
    endif()
endforeach()

# Consumer variables named after components must not alter dependency lookup.
set(http protocol)
set(web frontend)
set(db backend)
if("http" IN_LIST components)
    unset(ruvia_NOT_FOUND_MESSAGE)
    unset(CMAKE_DISABLE_FIND_PACKAGE_asio)
    set(CMAKE_DISABLE_FIND_PACKAGE_tl-expected TRUE)
    find_package(ruvia CONFIG QUIET COMPONENTS http
        PATHS "${prefix}/${libdir}/cmake/ruvia" NO_DEFAULT_PATH)
    if(ruvia_FOUND OR NOT ruvia_NOT_FOUND_MESSAGE MATCHES "tl-expected")
        message(FATAL_ERROR "Missing tl-expected dependency of http was not reported: ${ruvia_NOT_FOUND_MESSAGE}")
    endif()
    unset(CMAKE_DISABLE_FIND_PACKAGE_tl-expected)
    set(CMAKE_DISABLE_FIND_PACKAGE_asio TRUE)
endif()
foreach(component IN ITEMS web db)
    if(component IN_LIST components)
        unset(ruvia_NOT_FOUND_MESSAGE)
        find_package(ruvia CONFIG QUIET COMPONENTS ${component}
            PATHS "${prefix}/${libdir}/cmake/ruvia" NO_DEFAULT_PATH)
        if(ruvia_FOUND OR NOT ruvia_NOT_FOUND_MESSAGE MATCHES "asio")
            message(FATAL_ERROR "Missing transitive asio dependency of ${component} was not reported: ${ruvia_NOT_FOUND_MESSAGE}")
        endif()
    endif()
endforeach()

set(CMAKE_FIND_REQUIRED TRUE)
find_package(ruvia CONFIG REQUIRED OPTIONAL_COMPONENTS core
    PATHS "${prefix}/${libdir}/cmake/ruvia" NO_DEFAULT_PATH)
if(NOT ruvia_FOUND OR ruvia_core_FOUND OR ruvia_NOT_FOUND_MESSAGE)
    message(FATAL_ERROR "The missing dependency of optional core should not fail the package lookup")
endif()

# Configure an actual, no-PCH consumer of the installed export using the
# producer's ABI/toolchain and existing dependency installation.
set(cache_options CMAKE_TOOLCHAIN_FILE CMAKE_CXX_COMPILER CMAKE_MAKE_PROGRAM CMAKE_PREFIX_PATH
    CMAKE_CONFIGURATION_TYPES CMAKE_CXX_FLAGS CMAKE_EXE_LINKER_FLAGS
    VCPKG_CHAINLOAD_TOOLCHAIN_FILE VCPKG_INSTALLED_DIR VCPKG_TARGET_TRIPLET RUVIA_MUSL_ROOT
    asio_DIR mimalloc_DIR)
if(NOT config STREQUAL "")
    string(TOUPPER "${config}" config_suffix)
    list(APPEND cache_options CMAKE_CXX_FLAGS_${config_suffix} CMAKE_EXE_LINKER_FLAGS_${config_suffix})
endif()
load_cache("${build_dir}" READ_WITH_PREFIX producer_
    CMAKE_GENERATOR CMAKE_GENERATOR_PLATFORM CMAKE_GENERATOR_TOOLSET CMAKE_GENERATOR_INSTANCE
    ${cache_options})
# Only the configuration under test is installed into this prefix.
if(DEFINED producer_CMAKE_CONFIGURATION_TYPES)
    set(producer_CMAKE_CONFIGURATION_TYPES "${config}")
endif()
set(consumer_build "${prefix}/allocator-consumer")
set(configure_args --fresh -S "${CMAKE_CURRENT_LIST_DIR}/allocator_consumer" -B "${consumer_build}"
    -G "${producer_CMAKE_GENERATOR}" "-DCMAKE_BUILD_TYPE=${config}"
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=${msvc_runtime_library}"
    "-Druvia_DIR=${prefix}/${libdir}/cmake/ruvia" -DVCPKG_MANIFEST_MODE=OFF)
if(producer_CMAKE_GENERATOR_PLATFORM)
    list(APPEND configure_args -A "${producer_CMAKE_GENERATOR_PLATFORM}")
endif()
if(producer_CMAKE_GENERATOR_TOOLSET)
    list(APPEND configure_args -T "${producer_CMAKE_GENERATOR_TOOLSET}")
endif()
if(producer_CMAKE_GENERATOR_INSTANCE)
    list(APPEND configure_args "-DCMAKE_GENERATOR_INSTANCE=${producer_CMAKE_GENERATOR_INSTANCE}")
endif()
foreach(option IN LISTS cache_options)
    if(DEFINED producer_${option})
        string(REPLACE ";" "\\;" option_value "${producer_${option}}")
        list(APPEND configure_args "-D${option}=${option_value}")
    endif()
endforeach()
execute_process(COMMAND "${CMAKE_COMMAND}" ${configure_args} COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${consumer_build}" --config "${config}"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${consumer_build}" -C "${config}"
    --no-tests=error --output-on-failure COMMAND_ERROR_IS_FATAL ANY)
