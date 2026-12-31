ruvia_feature(WEB
    MANIFEST framework
    PACKAGES "OpenSSL 3.0 COMPONENTS SSL Crypto"
    PUBLIC_DEPENDENCIES ruvia::core ruvia::http
    DEPENDENCIES OpenSSL::SSL
    PRIVATE_DEFINITIONS ${RUVIA_OPENSSL_DEFINITIONS}
    MODULES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ruvia_link_controllers.cmake"
    AVX2_SOURCES
        src/json/json_scan_avx2.cpp
    SOURCES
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

        src/client/client_lifecycle.cpp

        src/context/context_request_lookups.cpp
        src/context/http_error.cpp
        src/context/response_coding_policy.cpp

        src/host/env.cpp
        src/host/log.cpp

        src/json/json_builder.cpp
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
    PUBLIC_HEADERS
        include/ruvia/app.h
        include/ruvia/asio_ip_endpoint.h
        include/ruvia/client_lifecycle.h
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
        include/ruvia/json_builder.h
        include/ruvia/json_codec.h
        include/ruvia/json_value.h
        include/ruvia/jwt.h
        include/ruvia/jwt_model.h
        include/ruvia/listen_config.h
        include/ruvia/log.h
        include/ruvia/middleware.h
        include/ruvia/model_binding.h
        include/ruvia/model_containers.h
        include/ruvia/model_form.h
        include/ruvia/model_json.h
        include/ruvia/model_rules.h
        include/ruvia/model_scalars.h
        include/ruvia/model_schema.h
        include/ruvia/detail/model_wire_dispatch.h
        include/ruvia/rate_limiting.h
        include/ruvia/request_exchange.h
        include/ruvia/request_state.h
        include/ruvia/request_stream.h
        include/ruvia/response_send.h
        include/ruvia/route_handler.h
        include/ruvia/detail/route_registration.h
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

include("${CMAKE_CURRENT_LIST_DIR}/client/sources.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/server/sources.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/transport/sources.cmake")

ruvia_feature(WEB FEATURE HTTP2
    SOURCES
        src/client/http2/http2_client_exchange.cpp
        src/client/http2/http2_client_push.cpp
        src/client/http2/http2_client_session.cpp

        src/server/http2/http2_session.cpp
        src/server/http2/http2_stream_io.cpp
)

ruvia_feature(WEB FEATURE HTTP3
    MANIFEST http3-openssl
    PACKAGES "ngtcp2 1.26 CONFIG"
    DEPENDENCIES "$<IF:$<TARGET_EXISTS:ngtcp2::ngtcp2_crypto_ossl>,ngtcp2::ngtcp2_crypto_ossl,ngtcp2::ngtcp2_crypto_ossl_static>"
    # Select IPV6_RECVPKTINFO and IPV6_PKTINFO before Asio includes netinet/in.h in the PCH.
    PRIVATE_DEFINITIONS $<$<PLATFORM_ID:Darwin,iOS,tvOS,watchOS,visionOS>:__APPLE_USE_RFC_3542>
    SOURCES
        src/client/http3/http3_client_connection.cpp
        src/client/http3/http3_client_endpoint_race.cpp
        src/client/http3/http3_client_session.cpp
        src/client/http3/http3_client_tls.cpp

        src/server/http3/http3_endpoint.cpp
        src/server/http3/http3_session.cpp
        src/server/http3/http3_stream_io.cpp
        src/server/http3/http3_worker_directory.cpp

        src/transport/quic/http3_quic_tls.cpp

        $<$<NOT:$<PLATFORM_ID:Windows>>:src/transport/quic/http3_udp_socket.cpp>
    NO_PCH
        src/client/pool/http_client_alt_svc.cpp

        src/transport/quic/quic_connection_id.cpp
    PUBLIC_HEADERS
        include/ruvia/http3_quic_tls.h
        include/ruvia/quic_connection_id.h
)

if(RUVIA_ENABLE_HTTP2 OR RUVIA_ENABLE_HTTP3)
    ruvia_feature(WEB
        SOURCES
            src/client/exchange/http_client_multiplexed.cpp

            src/server/multiplexed/multiplexed_session.cpp
    )
endif()

if(RUVIA_ENABLE_DATABASE OR RUVIA_ENABLE_REDIS)
    ruvia_feature(WEB
        NO_PCH
            src/data/slot_pool.cpp
            src/entity/entity_storage.cpp
        PUBLIC_HEADERS
            include/ruvia/entity_interop.h
            include/ruvia/entity_storage.h
    )
endif()

include("${CMAKE_CURRENT_LIST_DIR}/sql/sources.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/redis/sources.cmake")

ruvia_feature(WEB FEATURE MARIADB PUBLIC
    MANIFEST mariadb
    PACKAGES "unofficial-libmariadb CONFIG"
    DEPENDENCIES unofficial::libmariadb
    MODULES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ruvia_mariadb_link_group.cmake"
    SOURCES
        src/mariadb/mariadb_driver.cpp
        src/mariadb/mariadb_pipeline.cpp
        src/mariadb/mariadb_prepared.cpp
)

ruvia_feature(WEB FEATURE POSTGRESQL PUBLIC
    MANIFEST postgresql
    PACKAGES PostgreSQL
    DEPENDENCIES PostgreSQL::PostgreSQL
    MODULES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ruvia_postgresql_link_group.cmake"
    SOURCES
        src/postgresql/db_pg_transaction.cpp
        src/postgresql/pg_listener.cpp
        src/postgresql/postgresql_driver.cpp
        src/postgresql/postgresql_pipeline.cpp
    NO_PCH
        src/postgresql/db_pg.cpp
        src/postgresql/db_schema_pg.cpp
        src/postgresql/postgresql_codec.cpp
    PUBLIC_HEADERS
        include/ruvia/db_pg_listener.h
        include/ruvia/db_pg_query.h
        include/ruvia/db_pg_repository.h
        include/ruvia/db_pg_schema.h
        include/ruvia/db_pg_types.h
)

if(RUVIA_ENABLE_DATABASE AND RUVIA_ENABLE_REDIS)
    ruvia_feature(WEB
        SOURCES
            src/data/redis_query_cache_store.cpp
    )
endif()
