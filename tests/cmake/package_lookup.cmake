cmake_minimum_required(VERSION 3.28)

set(prefix "${build_dir}/tests/package-lookup/${config}")
set(package_dir "${prefix}/${libdir}/cmake/ruvia")
if(NOT DEFINED includedir OR includedir STREQUAL "")
    set(includedir "include")
endif()
# Install the exact dependency closure in each prefix. A single include/ruvia
# directory shared by unrelated components would hide forbidden includes.
function(install_package directory)
    file(REMOVE_RECURSE "${directory}/${includedir}" "${directory}/${libdir}")
    foreach(component IN ITEMS Development ${ARGN})
        execute_process(
            COMMAND "${CMAKE_COMMAND}" --install "${build_dir}" --config "${config}"
                --prefix "${directory}" --component ${component}
            OUTPUT_QUIET
            COMMAND_ERROR_IS_FATAL ANY
        )
    endforeach()
endfunction()
set(library_components)
foreach(component IN ITEMS core http web db)
    if(build_${component})
        list(APPEND library_components ${component})
    endif()
endforeach()
install_package("${prefix}" ${library_components})
set(seen_headers)
foreach(component IN LISTS library_components)
    # CMake records actual installs per component, including overlapping files.
    file(STRINGS "${build_dir}/install_manifest_${component}.txt" installed_files REGEX "\\.h$")
    set(component_headers)
    foreach(path IN LISTS installed_files)
        cmake_path(RELATIVE_PATH path BASE_DIRECTORY "${prefix}/${includedir}" OUTPUT_VARIABLE header)
        if(NOT header MATCHES "^ruvia/[^/]+\\.h$" OR header IN_LIST seen_headers)
            message(FATAL_ERROR "Invalid or duplicate installed ${component} header: ${header}")
        endif()
        list(APPEND seen_headers "${header}")
        list(APPEND component_headers "${header}")
    endforeach()
    if(NOT component_headers)
        message(FATAL_ERROR "Installed component '${component}' did not install any public headers")
    endif()
    list(JOIN component_headers "\n" component_headers_content)
    file(WRITE "${prefix}/installed-headers/${component}.txt" "${component_headers_content}\n")
endforeach()

file(READ "${CMAKE_CURRENT_LIST_DIR}/../../vcpkg.json" manifest)
string(JSON expected_version GET "${manifest}" version-semver)
string(REGEX MATCH "^([0-9]+\\.[0-9]+)\\.([0-9]+)" stable_version "${expected_version}")
set(stable_major_minor "${CMAKE_MATCH_1}")
math(EXPR next_patch "${CMAKE_MATCH_2} + 1")

function(expect_package_version_rejection requested_version)
    # An optional unknown component makes the config load without looking up
    # dependencies, so a dependency failure cannot masquerade as rejection.
    find_package(ruvia "${requested_version}" ${ARGN} CONFIG QUIET OPTIONAL_COMPONENTS unknown
        PATHS "${package_dir}" NO_DEFAULT_PATH)
    if(ruvia_FOUND OR NOT ruvia_CONSIDERED_CONFIGS OR NOT expected_version IN_LIST ruvia_CONSIDERED_VERSIONS)
        message(FATAL_ERROR
            "Expected the installed ${expected_version} to be considered and rejected for '${requested_version} ${ARGN}'")
    endif()
endfunction()

if(expected_version STREQUAL stable_version)
    # A minimum version request, not EXACT: this catches AnyNewerVersion
    # accidentally making 2.x satisfy consumers that requested the 1.x API.
    expect_package_version_rejection("1.3.0")
    # Same-major compatibility must not accept a version newer than the install.
    expect_package_version_rejection("${stable_major_minor}.${next_patch}")
else()
    expect_package_version_rejection("${stable_version}")
    expect_package_version_rejection("${stable_version}" EXACT)
endif()

# A consumer's stale result cannot satisfy an unknown required component.
set(ruvia_unknown_FOUND TRUE)
find_package(ruvia CONFIG QUIET COMPONENTS unknown
    PATHS "${package_dir}" NO_DEFAULT_PATH)
if(ruvia_FOUND OR ruvia_unknown_FOUND)
    message(FATAL_ERROR "Ruvia accepted an unknown required component")
endif()

# Consumer variables named after components must not alter dependency lookup.
set(http protocol)
set(web frontend)
set(db backend)
if(build_core)
    set(missing_component core)
    set(missing_dependency asio)
else()
    set(missing_component http)
    set(missing_dependency tl-expected)
endif()
set(CMAKE_DISABLE_FIND_PACKAGE_${missing_dependency} TRUE)
foreach(module_path IN ITEMS "unset" "set")
    if(module_path STREQUAL "unset")
        unset(CMAKE_MODULE_PATH)
    else()
        set(CMAKE_MODULE_PATH "${prefix}/consumer-modules;${prefix}/other-modules")
    endif()
    set(expected_module_path "${CMAKE_MODULE_PATH}")

    find_package(ruvia CONFIG QUIET COMPONENTS ${missing_component}
        PATHS "${package_dir}" NO_DEFAULT_PATH)
    if(ruvia_FOUND OR NOT ruvia_NOT_FOUND_MESSAGE MATCHES "${missing_dependency}")
        message(FATAL_ERROR "Missing ${missing_dependency} dependency of ${missing_component} was not reported: ${ruvia_NOT_FOUND_MESSAGE}")
    endif()
    if(module_path STREQUAL "unset")
        if(DEFINED CMAKE_MODULE_PATH)
            message(FATAL_ERROR "Ruvia set the consumer's previously unset CMAKE_MODULE_PATH")
        endif()
    elseif(NOT DEFINED CMAKE_MODULE_PATH OR NOT CMAKE_MODULE_PATH STREQUAL expected_module_path)
        message(FATAL_ERROR "Ruvia changed the consumer's CMAKE_MODULE_PATH: ${CMAKE_MODULE_PATH}")
    endif()
endforeach()

if(build_core AND build_http)
    unset(ruvia_NOT_FOUND_MESSAGE)
    set(CMAKE_DISABLE_FIND_PACKAGE_tl-expected TRUE)
    find_package(ruvia CONFIG QUIET COMPONENTS http
        PATHS "${package_dir}" NO_DEFAULT_PATH)
    if(ruvia_FOUND OR NOT ruvia_NOT_FOUND_MESSAGE MATCHES "tl-expected")
        message(FATAL_ERROR "Missing tl-expected dependency of http was not reported: ${ruvia_NOT_FOUND_MESSAGE}")
    endif()
    unset(CMAKE_DISABLE_FIND_PACKAGE_tl-expected)
endif()
foreach(component IN ITEMS web db)
    if(component IN_LIST library_components)
        unset(ruvia_NOT_FOUND_MESSAGE)
        find_package(ruvia CONFIG QUIET COMPONENTS ${component}
            PATHS "${package_dir}" NO_DEFAULT_PATH)
        if(ruvia_FOUND OR NOT ruvia_NOT_FOUND_MESSAGE MATCHES "asio")
            message(FATAL_ERROR "Missing transitive asio dependency of ${component} was not reported: ${ruvia_NOT_FOUND_MESSAGE}")
        endif()
    endif()
endforeach()

set(CMAKE_FIND_REQUIRED TRUE)
find_package(ruvia CONFIG REQUIRED OPTIONAL_COMPONENTS ${missing_component}
    PATHS "${package_dir}" NO_DEFAULT_PATH)
if(NOT ruvia_FOUND OR ruvia_${missing_component}_FOUND OR ruvia_NOT_FOUND_MESSAGE)
    message(FATAL_ERROR "The missing dependency of optional ${missing_component} should not fail the package lookup")
endif()

# Configure an actual, no-PCH consumer of the installed export using the
# producer's ABI/toolchain and existing dependency installation.
set(cache_options CMAKE_TOOLCHAIN_FILE CMAKE_CXX_COMPILER CMAKE_CXX_COMPILER_LAUNCHER
    CMAKE_MAKE_PROGRAM CMAKE_PREFIX_PATH
    CMAKE_CONFIGURATION_TYPES CMAKE_CXX_FLAGS CMAKE_EXE_LINKER_FLAGS
    VCPKG_CHAINLOAD_TOOLCHAIN_FILE VCPKG_INSTALLED_DIR VCPKG_TARGET_TRIPLET RUVIA_MUSL_ROOT
    asio_DIR mimalloc_DIR)
set(ipo_options CMAKE_INTERPROCEDURAL_OPTIMIZATION)
if(NOT config STREQUAL "")
    string(TOUPPER "${config}" config_suffix)
    list(APPEND cache_options CMAKE_CXX_FLAGS_${config_suffix} CMAKE_EXE_LINKER_FLAGS_${config_suffix})
    list(APPEND ipo_options CMAKE_INTERPROCEDURAL_OPTIMIZATION_${config_suffix})
endif()
load_cache("${build_dir}" READ_WITH_PREFIX producer_
    CMAKE_GENERATOR CMAKE_GENERATOR_PLATFORM CMAKE_GENERATOR_TOOLSET CMAKE_GENERATOR_INSTANCE
    ${cache_options} ${ipo_options})
# Only the configuration under test is installed into this prefix.
if(DEFINED producer_CMAKE_CONFIGURATION_TYPES)
    set(producer_CMAKE_CONFIGURATION_TYPES "${config}")
endif()
set(producer_ipo "${producer_CMAKE_INTERPROCEDURAL_OPTIMIZATION}")
if(NOT config STREQUAL "" AND NOT "${producer_CMAKE_INTERPROCEDURAL_OPTIMIZATION_${config_suffix}}" STREQUAL "")
    set(producer_ipo "${producer_CMAKE_INTERPROCEDURAL_OPTIMIZATION_${config_suffix}}")
endif()
set(configure_args --fresh -S "${CMAKE_CURRENT_LIST_DIR}/package_consumer"
    -G "${producer_CMAKE_GENERATOR}" "-DCMAKE_BUILD_TYPE=${config}"
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=${msvc_runtime_library}"
    "-Dheader_manifests=${prefix}/installed-headers"
    "-Dpackage_features=${package_features}"
    "-Dexpected_version=${expected_version}"
    "-Dproducer_ipo=${producer_ipo}"
    -DVCPKG_MANIFEST_MODE=OFF)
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
set(core_components core)
set(http_components http)
set(web_components core http web)
set(db_components ${web_components} db)
foreach(component IN LISTS library_components)
    set(install_prefix "${prefix}")
    if(NOT "${${component}_components}" STREQUAL "${library_components}")
        set(install_prefix "${prefix}/isolated/${component}")
        install_package("${install_prefix}" ${${component}_components})
    endif()
    set(consumer_build "${prefix}/consumer-${component}")
    execute_process(COMMAND "${CMAKE_COMMAND}" ${configure_args} -B "${consumer_build}"
        "-Druvia_DIR=${install_prefix}/${libdir}/cmake/ruvia"
        "-Drequested_component=${component}"
        "-Denabled_components=${${component}_components}"
        COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${consumer_build}" --config "${config}"
        COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${consumer_build}" -C "${config}"
        --no-tests=error --output-on-failure COMMAND_ERROR_IS_FATAL ANY)
endforeach()
