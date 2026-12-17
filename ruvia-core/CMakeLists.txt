option(RUVIA_CORE_USE_SYSTEM_ALLOCATOR "Default Core executables and shared libraries to the sanitizer-compatible system allocator" OFF)

set(ruvia_core_sources
    src/asio_bridge.cpp
    src/blocking_offload.cpp
    src/blocking_pool.cpp
    src/capability_scope.cpp
    src/channel.cpp
    src/client_lifecycle.cpp
    src/event_loop.cpp
    src/failure_report.cpp
    src/one_shot.cpp
    src/operation_abort.cpp
    src/pool_lease.cpp
    src/slot_pool.cpp
    src/stop_token.cpp
    src/task.cpp
    src/task_group.cpp
    src/worker_cancellation.cpp
    src/worker_dispatcher.cpp
    src/worker_dispatcher_lifecycle.cpp
    src/worker_group.cpp
    src/worker_lanes.cpp
    src/worker_pool.cpp
    src/worker_ref.cpp
    src/worker_runtime.cpp
    src/worker_shutdown_registry.cpp
    src/worker_signal.cpp
    src/worker_stop_chain.cpp
    src/worker_timer.cpp
)
add_library(ruvia-core STATIC ${ruvia_core_sources})

ruvia_configure_library(ruvia-core core)

set_source_files_properties(
    src/blocking_offload.cpp
    src/blocking_pool.cpp
    src/capability_scope.cpp
    src/channel.cpp
    src/client_lifecycle.cpp
    src/one_shot.cpp
    src/operation_abort.cpp
    src/slot_pool.cpp
    src/stop_token.cpp
    src/task_group.cpp
    src/worker_cancellation.cpp
    src/worker_lanes.cpp
    src/worker_signal.cpp
    PROPERTIES SKIP_PRECOMPILE_HEADERS ON
)

target_include_directories(ruvia-core PRIVATE
    "${PROJECT_SOURCE_DIR}/internal/common"
    "${PROJECT_SOURCE_DIR}/internal/core"
)

target_link_libraries(ruvia-core
    PUBLIC
        ${RUVIA_CORE_DEPENDENCIES}
)

# A prebuilt Core must not have references to mi_*: mimalloc's static archive
# can define these and the allocator overrides in the same object file.
# Only the final link chooses which backend resolves Core's allocator calls.
foreach(_ruvia_allocator IN ITEMS system mimalloc)
    set(_ruvia_allocator_target "ruvia-core-allocator-${_ruvia_allocator}")
    set(_ruvia_allocator_export "detail_core_allocator_${_ruvia_allocator}")
    add_library(${_ruvia_allocator_target} STATIC src/task_allocator.cpp)
    add_library(ruvia::${_ruvia_allocator_export} ALIAS ${_ruvia_allocator_target})
    set_target_properties(${_ruvia_allocator_target} PROPERTIES EXPORT_NAME ${_ruvia_allocator_export})
    ruvia_configure_native_library(${_ruvia_allocator_target} PRIVATE)
endforeach()
target_compile_definitions(ruvia-core-allocator-system PRIVATE RUVIA_CORE_SYSTEM_ALLOCATOR)

# This property belongs to the executable/shared library performing the link,
# not to an intermediate static library. CMake cannot infer it from all the
# consumer's compiler and linker options.
set(_ruvia_system_allocator "$<TARGET_PROPERTY:RUVIA_CORE_USE_SYSTEM_ALLOCATOR>")
set(_ruvia_use_system_allocator
    "$<IF:$<STREQUAL:${_ruvia_system_allocator},>,$<BOOL:${RUVIA_CORE_USE_SYSTEM_ALLOCATOR}>,$<BOOL:${_ruvia_system_allocator}>>")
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
    target_link_libraries(ruvia-core-allocator-mimalloc PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,mimalloc-static>")
endif()
# Allocation reuse belongs to mimalloc alone: Asio's per-thread handler and
# awaitable-frame caches would be a second cache layer over it. PUBLIC because
# every translation unit that includes Asio must agree.
target_compile_definitions(ruvia-core PUBLIC
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
    ASIO_DISABLE_SMALL_BLOCK_RECYCLING
    ASIO_DISABLE_AWAITABLE_FRAME_RECYCLING)

ruvia_install_component(ruvia-core core ruvia-core-allocator-system ruvia-core-allocator-mimalloc)

ruvia_install_public_headers(core
    include/ruvia/asio_bridge.h
    include/ruvia/asio_completion.h
    include/ruvia/blocking_pool.h
    include/ruvia/blocking_pool_options.h
    include/ruvia/capability_scope.h
    include/ruvia/channel.h
    include/ruvia/client_lifecycle.h
    include/ruvia/delivery_result.h
    include/ruvia/event_loop_ref.h
    include/ruvia/failure_report.h
    include/ruvia/function_ref.h
    include/ruvia/lane_lease.h
    include/ruvia/lifetimebound.h
    include/ruvia/move_only_function.h
    include/ruvia/one_shot.h
    include/ruvia/operation_abort.h
    include/ruvia/operation_options.h
    include/ruvia/pool_lease.h
    include/ruvia/slot_pool.h
    include/ruvia/stop_token.h
    include/ruvia/suspend_race.h
    include/ruvia/task.h
    include/ruvia/task_group.h
    include/ruvia/timeout_duration.h
    include/ruvia/wait_result.h
    include/ruvia/worker_cancellation.h
    include/ruvia/worker_completion_node.h
    include/ruvia/worker_pool.h
    include/ruvia/worker_ref.h
    include/ruvia/worker_runtime.h
    include/ruvia/worker_signal.h
    include/ruvia/worker_timer.h
    include/ruvia/worker_wait.h
)
