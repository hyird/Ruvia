# Disable both Asio caches for every translation unit, including consumers.
ruvia_feature(CORE
    MANIFEST runtime
    PACKAGES "asio CONFIG" Threads
    PUBLIC_DEPENDENCIES asio::asio Threads::Threads
    PUBLIC_DEFINITIONS
        ASIO_STANDALONE
        ASIO_NO_DEPRECATED
        ASIO_DISABLE_SMALL_BLOCK_RECYCLING
        ASIO_DISABLE_AWAITABLE_FRAME_RECYCLING
    SOURCES
        src/allocator/allocator.cpp

        src/event_loop/asio_bridge.cpp
        src/event_loop/event_loop.cpp
        src/event_loop/event_loop_retirement.cpp
        src/event_loop/failure_report.cpp
        src/event_loop/process_signal.cpp

        src/resource/async_event.cpp
        src/resource/async_semaphore.cpp
        src/resource/pool_lease.cpp
        src/resource/worker_wait.cpp

        src/task/task.cpp
        src/task/worker_task.cpp

        src/worker/worker_call.cpp
        src/worker/worker_dispatcher.cpp
        src/worker/worker_dispatcher_lifecycle.cpp
        src/worker/worker_group.cpp
        src/worker/worker_pool.cpp
        src/worker/worker_ref.cpp
        src/worker/worker_runtime.cpp
        src/worker/worker_shutdown_registry.cpp
        src/worker/worker_timer.cpp
    NO_PCH
        src/blocking/blocking_offload.cpp
        src/blocking/blocking_pool.cpp

        src/cancellation/operation_abort.cpp
        src/cancellation/stop_token.cpp
        src/cancellation/worker_cancellation.cpp

        src/task/capability_scope.cpp
        src/task/scope_join.cpp
        src/task/task_group.cpp

        src/worker/worker_lanes.cpp
        src/worker/worker_signal.cpp
    PUBLIC_HEADERS
        include/ruvia/allocator.h
        include/ruvia/asio_bridge.h
        include/ruvia/asio_completion.h
        include/ruvia/async_event.h
        include/ruvia/async_semaphore.h
        include/ruvia/blocking_pool.h
        include/ruvia/blocking_pool_options.h
        include/ruvia/capability_scope.h
        include/ruvia/delivery_result.h
        include/ruvia/detail/cold_wait.h
        include/ruvia/detail/result_payload.h
        include/ruvia/detail/scope_join.h
        include/ruvia/detail/worker_call.h
        include/ruvia/detail/worker_io_timer.h
        include/ruvia/detail/worker_task.h
        include/ruvia/failure_report.h
        include/ruvia/function_ref.h
        include/ruvia/intrusive_list.h
        include/ruvia/lane_lease.h
        include/ruvia/lifetimebound.h
        include/ruvia/move_only_function.h
        include/ruvia/operation_abort.h
        include/ruvia/operation_options.h
        include/ruvia/pool_lease.h
        include/ruvia/process_signal.h
        include/ruvia/root_task.h
        include/ruvia/stop_token.h
        include/ruvia/suspend_race.h
        include/ruvia/task.h
        include/ruvia/task_combinators.h
        include/ruvia/task_group.h
        include/ruvia/timeout_duration.h
        include/ruvia/value_or_task.h
        include/ruvia/wait_result.h
        include/ruvia/worker_cancellation.h
        include/ruvia/worker_channel.h
        include/ruvia/worker_completion_node.h
        include/ruvia/worker_pool.h
        include/ruvia/worker_ref.h
        include/ruvia/worker_runtime.h
        include/ruvia/worker_signal.h
        include/ruvia/worker_timer.h
        include/ruvia/worker_wait.h
)

if(NOT RUVIA_CORE_USE_SYSTEM_ALLOCATOR)
    ruvia_feature(CORE
        MANIFEST mimalloc
        PACKAGES "mimalloc 3.5 CONFIG"
    )
endif()
