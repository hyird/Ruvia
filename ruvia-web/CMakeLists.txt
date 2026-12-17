set(ruvia_web_sources
    src/app.cpp
    src/app_run.cpp
    src/app_runtime_control.cpp
    src/asio_ip_endpoint.cpp
    src/client_happy_eyeballs.cpp
    src/client_tcp_transport.cpp
    src/client_tls.cpp
    src/connection_scanner.cpp
    src/context.cpp
    src/context_dispatch.cpp
    src/context_request_body.cpp
    src/context_request_lookups.cpp
    src/controller.cpp
    src/crypto.cpp
    src/dns_resolver.cpp
    src/static_root_publisher.cpp
    src/env.cpp
    src/file_response.cpp
    src/http1_body_reader.cpp
    src/http1_client_exchange.cpp
    src/http1_response_writer.cpp
    src/http1_server_session.cpp
    src/http_client.cpp
    src/http_client_advertisement.cpp
    src/http_client_connection.cpp
    src/http_client_context_pipe.cpp
    src/http_client_deadlines.cpp
    src/http_client_dns.cpp
    src/http_client_pool.cpp
    src/http_client_request.cpp
    src/http_client_response.cpp
    src/http_client_response_state.cpp
    src/http_client_upload_tunnel.cpp
    src/http_client_websocket.cpp
    src/http_error.cpp
    src/http_request_admission.cpp
    src/http_server.cpp
    src/http_server_group.cpp
    src/http_server_worker.cpp
    src/http_tunnel.cpp
    src/http_tunnel_session.cpp
    src/json_codec.cpp
    src/json_document.cpp
    src/jwt.cpp
    src/jwt_numeric_date.cpp
    src/middleware.cpp
    src/model_binding.cpp
    src/model_validation.cpp
    src/model_value.cpp
    src/native_listener_socket.cpp
    src/rate_limiting.cpp
    src/request_stream.cpp
    src/response_coding_policy.cpp
    src/response_file.cpp
    src/route_plan.cpp
    src/route_stream_dispatch.cpp
    src/route_table.cpp
    src/router.cpp
    src/security_middleware.cpp
    src/server_connection.cpp
    src/server_listener.cpp
    src/server_options.cpp
    src/server_socket_stream.cpp
    src/session.cpp
    src/static_root.cpp
    src/streaming.cpp
    src/tcp_client.cpp
    src/test_app.cpp
    src/tls.cpp
    src/tls_client_hello.cpp
    src/tls_server.cpp
    src/web_worker_runtime.cpp
    src/websocket.cpp
    src/websocket_liveness_clock.cpp
    src/websocket_runtime.cpp
    src/windows_acceptor.cpp
    src/worker_capabilities.cpp
    src/worker_connections.cpp
)
if(RUVIA_ENABLE_HTTP2)
    list(APPEND ruvia_web_sources
        src/http2_client_exchange.cpp
        src/http2_client_push.cpp
        src/http2_client_session.cpp
        src/http2_session.cpp
        src/http2_stream_io.cpp
    )
endif()
if(RUVIA_ENABLE_HTTP3)
    list(APPEND ruvia_web_sources
        src/http3_client_connection.cpp
        src/http3_client_endpoint_race.cpp
        src/http3_client_session.cpp
        src/http3_client_tls.cpp
        src/http3_endpoint.cpp
        src/http3_quic_tls.cpp
        src/http3_session.cpp
        src/http3_stream_io.cpp
        src/http3_worker_directory.cpp
        src/http_client_alt_svc.cpp
        src/quic_connection_id.cpp
    )
    if(NOT WIN32)
        list(APPEND ruvia_web_sources
            src/http3_udp_socket.cpp
        )
    endif()
endif()
if(RUVIA_ENABLE_HTTP2 OR RUVIA_ENABLE_HTTP3)
    list(APPEND ruvia_web_sources
        src/http_client_multiplexed.cpp
        src/multiplexed_session.cpp
    )
endif()

add_library(ruvia-web STATIC ${ruvia_web_sources})

ruvia_configure_library(ruvia-web web)
target_include_directories(ruvia-web PRIVATE
    "${PROJECT_SOURCE_DIR}/internal/common"
    "${PROJECT_SOURCE_DIR}/internal/core"
    "${PROJECT_SOURCE_DIR}/internal/http"
    "${PROJECT_SOURCE_DIR}/internal/web"
)

# Keep pure non-I/O data/routing/model translation units isolated from the
# Asio/OpenSSL precompiled header so they cannot silently depend on network
# or cryptography headers.
set_source_files_properties(
    src/context_request_lookups.cpp
    src/controller.cpp
    src/env.cpp
    src/http_client_deadlines.cpp
    src/http_client_response_state.cpp
    src/http_error.cpp
    src/json_codec.cpp
    src/json_document.cpp
    src/jwt.cpp
    src/jwt_numeric_date.cpp
    src/middleware.cpp
    src/model_binding.cpp
    src/model_validation.cpp
    src/model_value.cpp
    src/native_listener_socket.cpp
    src/rate_limiting.cpp
    src/response_coding_policy.cpp
    src/route_plan.cpp
    src/route_stream_dispatch.cpp
    src/route_table.cpp
    src/security_middleware.cpp
    src/streaming.cpp
    src/tls_client_hello.cpp
    src/websocket_liveness_clock.cpp
    PROPERTIES SKIP_PRECOMPILE_HEADERS ON
)
if(RUVIA_ENABLE_HTTP3)
    set_source_files_properties(
        src/http_client_alt_svc.cpp
        src/quic_connection_id.cpp
        PROPERTIES SKIP_PRECOMPILE_HEADERS ON
    )
endif()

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
    include/ruvia/request_stream.h
    include/ruvia/router.h
    include/ruvia/security_middleware.h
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

