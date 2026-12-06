set(ruvia_core_sources
    src/blocking_pool.cpp
    src/event_loop.cpp
    src/failure_report.cpp
    src/operation_scope.cpp
    src/pool_lease.cpp
    src/stop_token.cpp
    src/task.cpp
    src/task_scope.cpp
    src/worker_dispatcher.cpp
    src/worker_group.cpp
    src/worker_runtime.cpp
    src/worker_timer.cpp
)
add_library(ruvia-core STATIC ${ruvia_core_sources})

ruvia_configure_library(ruvia-core core)

target_include_directories(ruvia-core PRIVATE
    "${PROJECT_SOURCE_DIR}/internal"
)

target_link_libraries(ruvia-core
    PUBLIC
        ${RUVIA_CORE_DEPENDENCIES}
)
if(WIN32)
    target_link_libraries(ruvia-core PRIVATE $<IF:$<TARGET_EXISTS:mimalloc-static>,mimalloc-static,mimalloc>)
    target_link_libraries(ruvia-core PUBLIC ws2_32 mswsock PRIVATE Advapi32 Bcrypt)
else()
    if(NOT TARGET mimalloc-static)
        message(FATAL_ERROR "Ruvia non-Windows core requires a static mimalloc build with override enabled")
    endif()
    get_target_property(_ruvia_mimalloc_type mimalloc-static TYPE)
    if(NOT _ruvia_mimalloc_type STREQUAL "STATIC_LIBRARY")
        message(FATAL_ERROR "Ruvia non-Windows core requires a real mimalloc-static STATIC_LIBRARY")
    endif()
    # Sanitizers interpose malloc themselves; whole-archive mimalloc would override them, so link it as an ordinary archive.
    set(_ruvia_sanitizer_flags "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_DEBUG} ${CMAKE_CXX_FLAGS_RELEASE} ${CMAKE_CXX_FLAGS_RELWITHDEBINFO} ${CMAKE_CXX_FLAGS_MINSIZEREL} ${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_SHARED_LINKER_FLAGS}")
    if(_ruvia_sanitizer_flags MATCHES "-fsanitize=([^ ]*address|[^ ]*thread|[^ ]*memory|[^ ]*hwaddress)")
        target_link_libraries(ruvia-core PRIVATE mimalloc-static)
    else()
        target_link_libraries(ruvia-core PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,mimalloc-static>")
    endif()
endif()
# Allocation reuse belongs to mimalloc alone: Asio's per-thread handler and
# awaitable-frame caches would be a second cache layer over it. PUBLIC because
# every translation unit that includes Asio must agree.
target_compile_definitions(ruvia-core PUBLIC
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
    ASIO_DISABLE_SMALL_BLOCK_RECYCLING
    ASIO_DISABLE_AWAITABLE_FRAME_RECYCLING)

ruvia_install_component(ruvia-core core)

ruvia_install_public_headers(core
    include/ruvia/asio_bridge.h
    include/ruvia/blocking_pool.h
    include/ruvia/blocking_pool_options.h
    include/ruvia/channel.h
    include/ruvia/client_lifecycle.h
    include/ruvia/delivery_result.h
    include/ruvia/event_loop.h
    include/ruvia/failure_report.h
    include/ruvia/function_ref.h
    include/ruvia/lifetimebound.h
    include/ruvia/move_only_function.h
    include/ruvia/one_shot.h
    include/ruvia/operation_interrupt.h
    include/ruvia/operation_options.h
    include/ruvia/operation_scope.h
    include/ruvia/pool_lease.h
    include/ruvia/slot_pool.h
    include/ruvia/stop_token.h
    include/ruvia/suspend_race.h
    include/ruvia/task.h
    include/ruvia/task_scope.h
    include/ruvia/timeout_duration.h
    include/ruvia/wait_result.h
    include/ruvia/worker_cancellation.h
    include/ruvia/worker_ref.h
    include/ruvia/worker_runtime.h
    include/ruvia/worker_signal.h
    include/ruvia/worker_timer.h
    include/ruvia/worker_wait.h
)
