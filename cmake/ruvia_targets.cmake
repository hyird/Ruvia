# Collect declarations before project() so vcpkg and the targets consume the
# same selection. Paths stay relative to the component, not the root project.
function(ruvia_feature component)
    set(fields SOURCES NO_PCH AVX2_SOURCES PUBLIC_HEADERS PUBLIC_DEFINITIONS PRIVATE_DEFINITIONS
        PACKAGES PUBLIC_DEPENDENCIES DEPENDENCIES MODULES)
    cmake_parse_arguments(PARSE_ARGV 1 group "PUBLIC" "FEATURE;MANIFEST" "${fields}")
    if(group_UNPARSED_ARGUMENTS OR group_KEYWORDS_MISSING_VALUES)
        message(FATAL_ERROR "Invalid ${component} feature: ${group_UNPARSED_ARGUMENTS} ${group_KEYWORDS_MISSING_VALUES}")
    endif()
    if(group_FEATURE AND NOT RUVIA_ENABLE_${group_FEATURE})
        return()
    endif()
    if(group_PUBLIC)
        list(APPEND group_PUBLIC_DEFINITIONS RUVIA_ENABLE_${group_FEATURE})
    endif()
    if(group_MANIFEST)
        list(APPEND _ruvia_vcpkg_features "${group_MANIFEST}")
        list(REMOVE_DUPLICATES _ruvia_vcpkg_features)
        set(_ruvia_vcpkg_features "${_ruvia_vcpkg_features}" PARENT_SCOPE)
    endif()
    foreach(field IN LISTS fields)
        if(DEFINED group_${field})
            set(key RUVIA_${component}_${field})
            list(APPEND ${key} ${group_${field}})
            if(NOT "${${key}}" STREQUAL "")
                list(REMOVE_DUPLICATES ${key})
            endif()
            set(${key} "${${key}}" PARENT_SCOPE)
        endif()
    endforeach()
endfunction()

# Keep warnings identical for libraries and their consumers in tests/examples.
function(ruvia_apply_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /bigobj /FS /MP)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        # Reject local/parameter shadowing without rejecting member names.
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(${target} PRIVATE -Wshadow=local)
            # GCC prints a psABI note when a function returns std::variant of
            # long double. The note is not a defect in that return and cannot
            # be silenced with a diagnostic pragma.
            target_compile_options(${target} PRIVATE -Wno-psabi)
        endif()
    endif()
endfunction()

function(ruvia_configure_development_target target)
    ruvia_apply_warnings(${target})
    if(MSVC)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS WIN32_LEAN_AND_MEAN NOMINMAX)
        set_target_properties(${target} PROPERTIES
            INTERPROCEDURAL_OPTIMIZATION OFF
            INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
        if(CMAKE_INTERPROCEDURAL_OPTIMIZATION OR CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE)
            target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:/LTCG>")
        endif()
    endif()
endfunction()

function(ruvia_configure_native_library target visibility)
    target_compile_features(${target} ${visibility} cxx_std_20)
    ruvia_apply_warnings(${target})
    if(MSVC)
        target_compile_definitions(${target} ${visibility} _WIN32_WINNT=0x0A00)
        target_compile_options(${target} ${visibility} /utf-8 /Zc:preprocessor /permissive-)
    endif()
endfunction()

function(ruvia_configure_library target component)
    string(TOUPPER "${component}" name)
    target_sources(${target} PRIVATE ${RUVIA_${name}_SOURCES} ${RUVIA_${name}_NO_PCH})
    if(RUVIA_${name}_AVX2_SOURCES AND CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang|MSVC)$")
        # Test the actual compiler target, including all slices of universal builds.
        include(CheckCXXSourceCompiles)
        check_cxx_source_compiles("
            #if (!defined(__x86_64__) && !defined(_M_X64)) || defined(_M_ARM64EC)
            #error Not an x86-64 target
            #endif
            int main() { return 0; }" RUVIA_TARGET_X86_64)
        if(RUVIA_TARGET_X86_64)
            # Keep both the PCH and cross-TU inlining on the baseline ISA.
            add_library(${target}-avx2 OBJECT ${RUVIA_${name}_AVX2_SOURCES})
            ruvia_configure_native_library(${target}-avx2 PRIVATE)
            set_target_properties(${target}-avx2 PROPERTIES
                INTERPROCEDURAL_OPTIMIZATION OFF
                INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
            target_compile_options(${target}-avx2 PRIVATE "$<IF:$<BOOL:${MSVC}>,/arch:AVX2,-mavx2>")
            target_sources(${target} PRIVATE $<TARGET_OBJECTS:${target}-avx2>)
            target_compile_definitions(${target} PRIVATE RUVIA_AVX2_DISPATCH)
        endif()
    endif()
    if(RUVIA_${name}_NO_PCH)
        set_source_files_properties(${RUVIA_${name}_NO_PCH} PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
    endif()
    target_compile_definitions(${target}
        PUBLIC ${RUVIA_${name}_PUBLIC_DEFINITIONS}
        PRIVATE ${RUVIA_${name}_PRIVATE_DEFINITIONS})
    target_link_libraries(${target}
        PUBLIC ${RUVIA_${name}_PUBLIC_DEPENDENCIES}
        PRIVATE ${RUVIA_${name}_DEPENDENCIES})
    add_library(ruvia::${component} ALIAS ${target})
    set_target_properties(${target} PROPERTIES EXPORT_NAME ${component})
    ruvia_configure_native_library(${target} PUBLIC)
    target_precompile_headers(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/pch.h")
    target_include_directories(${target}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
endfunction()

function(ruvia_install_component target component)
    string(TOUPPER "${component}" name)
    if(RUVIA_${name}_MODULES)
        install(FILES ${RUVIA_${name}_MODULES}
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ruvia COMPONENT ${component})
    endif()
    ruvia_install_public_headers(${component} ${RUVIA_${name}_PUBLIC_HEADERS})
    install(
        TARGETS ${target} ${ARGN}
        EXPORT ruvia_${component}_targets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT ${component}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT ${component} NAMELINK_COMPONENT ${component}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT ${component}
    )
    install(
        EXPORT ruvia_${component}_targets
        FILE ruvia-${component}-targets.cmake
        NAMESPACE ruvia::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ruvia
        COMPONENT ${component}
    )
endfunction()

function(ruvia_assert_component_header_path component relative_path)
    set(_ruvia_expected_header_root "include/ruvia")
    if(NOT relative_path MATCHES "^${_ruvia_expected_header_root}/(detail/)?[^/]+\\.h$")
        message(FATAL_ERROR
            "${component} cannot install a header outside ${_ruvia_expected_header_root}: ${relative_path}")
    endif()

    set(_ruvia_header_root "${CMAKE_CURRENT_SOURCE_DIR}/${_ruvia_expected_header_root}")
    set(_ruvia_header_path "${CMAKE_CURRENT_SOURCE_DIR}/${relative_path}")
    cmake_path(NORMAL_PATH _ruvia_header_root OUTPUT_VARIABLE _ruvia_header_root_normalized)
    cmake_path(IS_PREFIX _ruvia_header_root_normalized
        "${_ruvia_header_path}" NORMALIZE _ruvia_header_is_owned)
    if(NOT _ruvia_header_is_owned)
        message(FATAL_ERROR
            "${component} header path escapes its target directory: ${relative_path}")
    endif()
endfunction()

# Install the explicit public header list for a component. Source-only
# implementation headers stay build-private.
function(ruvia_install_public_headers component)
    foreach(_ruvia_header IN LISTS ARGN)
        ruvia_assert_component_header_path(${component} "${_ruvia_header}")
        cmake_path(GET _ruvia_header PARENT_PATH _ruvia_header_dir)
        cmake_path(RELATIVE_PATH _ruvia_header_dir BASE_DIRECTORY "include" OUTPUT_VARIABLE _ruvia_install_subdir)
        install(
            FILES "${CMAKE_CURRENT_SOURCE_DIR}/${_ruvia_header}"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/${_ruvia_install_subdir}"
            COMPONENT ${component}
        )
    endforeach()
endfunction()
