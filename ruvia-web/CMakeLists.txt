add_library(ruvia-web STATIC)
include(src/sources.cmake)
include(src/client/sources.cmake)
include(src/server/sources.cmake)
include(src/transport/sources.cmake)

ruvia_configure_library(ruvia-web web)
target_include_directories(ruvia-web PRIVATE
    "${PROJECT_SOURCE_DIR}/internal/common"
    "${PROJECT_SOURCE_DIR}/internal/core"
    "${PROJECT_SOURCE_DIR}/internal/http"
    "${PROJECT_SOURCE_DIR}/internal/web"
)

target_link_libraries(ruvia-web
    PUBLIC
        ruvia::core
        ruvia::http
    PRIVATE
        ${RUVIA_WEB_DEPENDENCIES}
)
target_compile_definitions(ruvia-web PRIVATE ${RUVIA_OPENSSL_DEFINITIONS})

ruvia_install_component(ruvia-web web)
include("${PROJECT_SOURCE_DIR}/cmake/ruvia_link_controllers.cmake")
install(FILES "${PROJECT_SOURCE_DIR}/cmake/ruvia_link_controllers.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/ruvia" COMPONENT web)

set(ruvia_web_headers
    include/ruvia/app.h
    include/ruvia/asio_ip_endpoint.h
    include/ruvia/client_tcp_transport.h
    include/ruvia/client_tls.h
    include/ruvia/client_transport_config.h
    include/ruvia/connection_info.h
    include/ruvia/connection_transport.h
    include/ruvia/context.h
    include/ruvia/context_dispatch.h
    include/ruvia/context_request.h
    include/ruvia/context_response.h
    include/ruvia/controller.h
    include/ruvia/crypto.h
    include/ruvia/dispatch_configuration.h
    include/ruvia/dns_resolver.h
    include/ruvia/duplex_byte_transport.h
    include/ruvia/env.h
    include/ruvia/http_client.h
    include/ruvia/http_client_types.h
    include/ruvia/http_error.h
    include/ruvia/http_server.h
    include/ruvia/http_tunnel.h
    include/ruvia/inbound_buffer.h
    include/ruvia/json_codec.h
    include/ruvia/json_value.h
    include/ruvia/jwt.h
    include/ruvia/jwt_model.h
    include/ruvia/listen_config.h
    include/ruvia/middleware.h
    include/ruvia/model_binding.h
    include/ruvia/model_containers.h
    include/ruvia/model_form.h
    include/ruvia/model_json.h
    include/ruvia/model_rules.h
    include/ruvia/model_scalars.h
    include/ruvia/model_schema.h
    include/ruvia/model_wire_dispatch.h
    include/ruvia/rate_limiting.h
    include/ruvia/request_exchange.h
    include/ruvia/request_state.h
    include/ruvia/request_stream.h
    include/ruvia/route_handler.h
    include/ruvia/route_registration.h
    include/ruvia/router.h
    include/ruvia/security_middleware.h
    include/ruvia/server_config.h
    include/ruvia/server_connection.h
    include/ruvia/server_observation.h
    include/ruvia/session.h
    include/ruvia/static_root.h
    include/ruvia/streaming.h
    include/ruvia/tcp_client.h
    include/ruvia/test_app.h
    include/ruvia/tls_certificate_store.h
    include/ruvia/tls_client_hello.h
    include/ruvia/tls_config.h
    include/ruvia/validation_issue.h
    include/ruvia/web_worker.h
    include/ruvia/websocket.h
    include/ruvia/websocket_runtime.h
    include/ruvia/worker_capability.h
    include/ruvia/worker_services.h
)
if(RUVIA_ENABLE_HTTP3)
    list(APPEND ruvia_web_headers
        include/ruvia/http3_quic_tls.h
        include/ruvia/quic_connection_id.h
    )
endif()
ruvia_install_public_headers(web ${ruvia_web_headers})

