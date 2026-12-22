ruvia_sources(ruvia-core
    src/cancellation/worker_stop_chain.cpp

    src/event_loop/asio_bridge.cpp
    src/event_loop/event_loop.cpp
    src/event_loop/failure_report.cpp

    src/resource/pool_lease.cpp

    src/task/task.cpp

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

        src/resource/client_lifecycle.cpp
        src/resource/slot_pool.cpp

        src/task/capability_scope.cpp
        src/task/task_group.cpp

        src/worker/worker_lanes.cpp
        src/worker/worker_signal.cpp
)
