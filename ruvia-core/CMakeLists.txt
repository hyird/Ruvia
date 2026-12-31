add_library(ruvia-core STATIC)

ruvia_configure_library(ruvia-core core)

# A prebuilt Core must not have references to mi_*: mimalloc's static archive
# can define these and the allocator overrides in the same object file.
# Only the final link chooses which backend resolves Core's allocator calls.
set(_ruvia_allocator_targets ruvia-core-allocator-system)
add_library(ruvia-core-allocator-system STATIC src/task/task_allocator.cpp)
target_include_directories(ruvia-core-allocator-system PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_library(ruvia::detail_core_allocator_system ALIAS ruvia-core-allocator-system)
set_target_properties(ruvia-core-allocator-system PROPERTIES EXPORT_NAME detail_core_allocator_system)
ruvia_configure_native_library(ruvia-core-allocator-system PRIVATE)
target_compile_definitions(ruvia-core-allocator-system PRIVATE RUVIA_CORE_SYSTEM_ALLOCATOR)

if(RUVIA_CORE_USE_SYSTEM_ALLOCATOR)
    target_link_libraries(ruvia-core PRIVATE ruvia::detail_core_allocator_system)
    if(WIN32)
        target_link_libraries(ruvia-core PUBLIC ws2_32 mswsock)
    endif()
else()
    list(APPEND _ruvia_allocator_targets ruvia-core-allocator-mimalloc)
    add_library(ruvia-core-allocator-mimalloc STATIC src/task/task_allocator.cpp)
    target_include_directories(ruvia-core-allocator-mimalloc PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_library(ruvia::detail_core_allocator_mimalloc ALIAS ruvia-core-allocator-mimalloc)
    set_target_properties(ruvia-core-allocator-mimalloc PROPERTIES EXPORT_NAME detail_core_allocator_mimalloc)
    ruvia_configure_native_library(ruvia-core-allocator-mimalloc PRIVATE)

    # This property belongs to the executable/shared library performing the link,
    # not to an intermediate static library. CMake cannot infer it from all the
    # consumer's compiler and linker options.
    set(_ruvia_system_allocator "$<TARGET_PROPERTY:RUVIA_CORE_USE_SYSTEM_ALLOCATOR>")
    set(_ruvia_use_system_allocator
        "$<IF:$<STREQUAL:${_ruvia_system_allocator},>,0,$<BOOL:${_ruvia_system_allocator}>>")
    if(WIN32)
        set(_ruvia_mimalloc_backend "$<LINK_LIBRARY:WHOLE_ARCHIVE,ruvia::detail_core_allocator_mimalloc>")
    else()
        set(_ruvia_mimalloc_backend "ruvia::detail_core_allocator_mimalloc")
    endif()
    target_link_libraries(ruvia-core PRIVATE
        "$<${_ruvia_use_system_allocator}:ruvia::detail_core_allocator_system>"
        "$<$<NOT:${_ruvia_use_system_allocator}>:${_ruvia_mimalloc_backend}>"
    )
    if(WIN32)
        target_link_libraries(ruvia-core-allocator-mimalloc PRIVATE "$<IF:$<TARGET_EXISTS:mimalloc-static>,mimalloc-static,mimalloc>" Advapi32 Bcrypt)
        target_link_libraries(ruvia-core PUBLIC ws2_32 mswsock)
    else()
        if(NOT TARGET mimalloc-static)
            message(FATAL_ERROR "Ruvia non-Windows core requires a static mimalloc build with override enabled")
        endif()
        get_target_property(_ruvia_mimalloc_type mimalloc-static TYPE)
        if(NOT _ruvia_mimalloc_type STREQUAL "STATIC_LIBRARY")
            message(FATAL_ERROR "Ruvia non-Windows core requires a real mimalloc-static STATIC_LIBRARY")
        endif()
        if(APPLE)
            # Mach-O runs initializers in link order. Place the allocator before
            # application objects so it outlives their atexit handlers (OpenSSL).
            target_link_libraries(ruvia-core-allocator-mimalloc PRIVATE "$<COMPILE_ONLY:mimalloc-static>")
            target_link_options(ruvia-core-allocator-mimalloc INTERFACE "LINKER:-force_load,$<TARGET_FILE:mimalloc-static>")
            set_property(TARGET ruvia-core-allocator-mimalloc APPEND PROPERTY INTERFACE_LINK_DEPENDS "$<TARGET_FILE:mimalloc-static>")
        else()
            target_link_libraries(ruvia-core-allocator-mimalloc PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,mimalloc-static>")
        endif()
    endif()
endif()
ruvia_install_component(ruvia-core core ${_ruvia_allocator_targets})
