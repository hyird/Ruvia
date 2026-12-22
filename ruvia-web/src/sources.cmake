ruvia_sources(ruvia-web
    src/capability/http_client_installer.cpp
    src/capability/worker_capabilities.cpp
    src/capability/worker_capability_runtime.cpp

    src/context/context.cpp
    src/context/context_dispatch.cpp
    src/context/context_request_body.cpp
    src/context/context_response.cpp
    src/context/context_transport.cpp
    src/context/http_request_admission.cpp
    src/context/request_stream.cpp

    src/file/file_response.cpp
    src/file/response_file.cpp
    src/file/static_root.cpp
    src/file/static_root_publisher.cpp

    src/host/app.cpp
    src/host/app_plan.cpp
    src/host/app_run.cpp
    src/host/app_runtime_control.cpp
    src/host/test_app.cpp
    src/host/web_worker_runtime.cpp

    src/realtime/http_tunnel.cpp
    src/realtime/http_tunnel_session.cpp
    src/realtime/websocket.cpp
    src/realtime/websocket_runtime.cpp

    src/routing/app_routes.cpp
    src/routing/router.cpp

    src/security/crypto.cpp

    src/session/session.cpp
    NO_PCH
        src/capability/worker_capability_catalog.cpp

        src/context/context_request_lookups.cpp
        src/context/http_error.cpp
        src/context/response_coding_policy.cpp

        src/host/env.cpp

        src/json/json_codec.cpp
        src/json/json_document.cpp

        src/model/model_binding.cpp
        src/model/model_validation.cpp
        src/model/model_value.cpp

        src/realtime/streaming.cpp
        src/realtime/websocket_liveness_clock.cpp

        src/routing/controller.cpp
        src/routing/middleware.cpp
        src/routing/rate_limiting.cpp
        src/routing/route_plan.cpp
        src/routing/route_stream_dispatch.cpp
        src/routing/route_table.cpp

        src/security/jwt.cpp
        src/security/jwt_numeric_date.cpp
        src/security/security_middleware.cpp
)
