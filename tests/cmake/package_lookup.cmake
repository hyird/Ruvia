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
