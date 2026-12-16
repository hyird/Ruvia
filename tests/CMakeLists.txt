add_library(ruvia_test_main OBJECT test_main.cpp)
target_compile_features(ruvia_test_main PRIVATE cxx_std_20)
target_link_libraries(ruvia_test_main PRIVATE GTest::gtest)
ruvia_configure_development_target(ruvia_test_main)

if(RUVIA_BUILD_HTTP)
    add_library(ruvia_test_support_http STATIC
        support/content_decoding_fixture.cpp
    )
    target_link_libraries(ruvia_test_support_http
        PUBLIC
            ruvia::http
        PRIVATE
            ${RUVIA_HTTP_DEPENDENCIES}
    )
    target_include_directories(ruvia_test_support_http PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    ruvia_configure_development_target(ruvia_test_support_http)
endif()

if(RUVIA_BUILD_WEB)
    set(_ruvia_test_support_web_sources
        support/http_server_fixture.cpp
    )
    if(RUVIA_ENABLE_HTTP3)
        list(APPEND _ruvia_test_support_web_sources
            support/http3_test_client.cpp
        )
    endif()
    add_library(ruvia_test_support_web STATIC ${_ruvia_test_support_web_sources})
    target_link_libraries(ruvia_test_support_web
        PUBLIC
            ruvia::web
            ruvia_test_support_http
        PRIVATE
            ${RUVIA_WEB_DEPENDENCIES}
            ${RUVIA_HTTP_DEPENDENCIES}
    )
    target_include_directories(ruvia_test_support_web PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(ruvia_test_support_web PRIVATE
        ${RUVIA_OPENSSL_DEFINITIONS}
        RUVIA_TEST_TEMP_ROOT="${PROJECT_SOURCE_DIR}/build/test-tmp")
    ruvia_configure_development_target(ruvia_test_support_web)

    add_library(ruvia_test_pch_web STATIC support/test_pch_anchor.cpp)
    target_link_libraries(ruvia_test_pch_web PRIVATE
        ruvia::web
        ruvia_test_support_web
        GTest::gtest
        ${RUVIA_WEB_DEPENDENCIES}
        ${RUVIA_HTTP_DEPENDENCIES})
    target_include_directories(ruvia_test_pch_web PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(ruvia_test_pch_web PRIVATE
        ${RUVIA_OPENSSL_DEFINITIONS}
        RUVIA_TEST_TEMP_ROOT="${PROJECT_SOURCE_DIR}/build/test-tmp")
    ruvia_configure_development_target(ruvia_test_pch_web)
    target_precompile_headers(ruvia_test_pch_web PRIVATE support/test_pch.h)
endif()

if(RUVIA_BUILD_DB)
    set(_ruvia_test_support_db_sources
        support/backend_harness_common.cpp
        support/db_mock_peer.cpp
    )
    if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
        list(APPEND _ruvia_test_support_db_sources
            support/db_pipeline_harness.cpp
        )
    endif()
    if(RUVIA_ENABLE_REDIS)
        list(APPEND _ruvia_test_support_db_sources
            support/redis_session_peer.cpp
        )
    endif()
    add_library(ruvia_test_support_db STATIC ${_ruvia_test_support_db_sources})
    target_link_libraries(ruvia_test_support_db
        PUBLIC
            ruvia::db
            ruvia_test_support_web
            GTest::gtest
        PRIVATE
            ${RUVIA_DB_DEPENDENCIES}
            ${RUVIA_WEB_DEPENDENCIES}
            ${RUVIA_HTTP_DEPENDENCIES}
    )
    target_include_directories(ruvia_test_support_db PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(ruvia_test_support_db PRIVATE
        ${RUVIA_OPENSSL_DEFINITIONS}
        RUVIA_TEST_TEMP_ROOT="${PROJECT_SOURCE_DIR}/build/test-tmp")
    ruvia_configure_development_target(ruvia_test_support_db)

    add_library(ruvia_test_pch_db STATIC support/test_pch_anchor.cpp)
    target_link_libraries(ruvia_test_pch_db PRIVATE
        ruvia::db
        ruvia_test_support_db
        GTest::gtest
        ${RUVIA_DB_DEPENDENCIES}
        ${RUVIA_WEB_DEPENDENCIES}
        ${RUVIA_HTTP_DEPENDENCIES})
    target_include_directories(ruvia_test_pch_db PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(ruvia_test_pch_db PRIVATE
        ${RUVIA_OPENSSL_DEFINITIONS}
        RUVIA_TEST_TEMP_ROOT="${PROJECT_SOURCE_DIR}/build/test-tmp")
    ruvia_configure_development_target(ruvia_test_pch_db)
    target_precompile_headers(ruvia_test_pch_db PRIVATE support/test_pch.h)
endif()

function(ruvia_add_test name lib)
    cmake_parse_arguments(test "" "TIMEOUT" "SOURCES" ${ARGN})
    if(NOT test_SOURCES)
        message(FATAL_ERROR "test executable ${name} requires SOURCES")
    endif()
    add_executable(${name} ${test_SOURCES} $<TARGET_OBJECTS:ruvia_test_main>)
    target_link_libraries(${name} PRIVATE ${lib} GTest::gtest)
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(${name} PRIVATE
        RUVIA_TEST_TEMP_ROOT="${PROJECT_SOURCE_DIR}/build/test-tmp")
    ruvia_configure_development_target(${name})
    add_test(NAME ${name} COMMAND ${name})
    if(DEFINED test_TIMEOUT)
        set_tests_properties(${name} PROPERTIES TIMEOUT ${test_TIMEOUT})
    endif()
endfunction()

# Web functional fixtures exercise native TLS/coding/backend behavior. Declare
# those dependencies here instead of exposing implementation headers and compile
# options through the installed Web target.
function(ruvia_add_web_test name timeout)
    ruvia_add_test(${name} ruvia::web TIMEOUT ${timeout} SOURCES ${ARGN})
    target_link_libraries(${name} PRIVATE ruvia_test_support_web ${RUVIA_WEB_DEPENDENCIES} ${RUVIA_HTTP_DEPENDENCIES})
    target_compile_definitions(${name} PRIVATE ${RUVIA_OPENSSL_DEFINITIONS})
    target_precompile_headers(${name} REUSE_FROM ruvia_test_pch_web)
endfunction()

function(ruvia_add_db_test name timeout)
    ruvia_add_test(${name} ruvia::db TIMEOUT ${timeout} SOURCES ${ARGN})
    target_link_libraries(${name} PRIVATE ruvia_test_support_db ${RUVIA_DB_DEPENDENCIES} ${RUVIA_WEB_DEPENDENCIES} ${RUVIA_HTTP_DEPENDENCIES})
    target_compile_definitions(${name} PRIVATE ${RUVIA_OPENSSL_DEFINITIONS})
    target_precompile_headers(${name} REUSE_FROM ruvia_test_pch_db)
endfunction()

if((RUVIA_BUILD_CORE OR RUVIA_BUILD_HTTP) AND
        NOT IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}" AND NOT IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    add_test(NAME ruvia_package_lookup
        COMMAND "${CMAKE_COMMAND}"
            "-Dbuild_dir=${PROJECT_BINARY_DIR}"
            "-Dconfig=$<CONFIG>"
            "-Dlibdir=${CMAKE_INSTALL_LIBDIR}"
            "-Dincludedir=${CMAKE_INSTALL_INCLUDEDIR}"
            "-Dbuild_core=${RUVIA_BUILD_CORE}"
            "-Dbuild_http=${RUVIA_BUILD_HTTP}"
            "-Dbuild_web=${RUVIA_BUILD_WEB}"
            "-Dbuild_db=${RUVIA_BUILD_DB}"
            "-Dmsvc_runtime_library=${CMAKE_MSVC_RUNTIME_LIBRARY}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/package_lookup.cmake")
    if(MSVC)
        # Includes a clean build of every public header and links consumers
        # against the installed libraries, including their LTCG objects in CI.
        set_tests_properties(ruvia_package_lookup PROPERTIES TIMEOUT 900)
    else()
        set_tests_properties(ruvia_package_lookup PROPERTIES TIMEOUT 240)
    endif()
endif()

if(RUVIA_BUILD_CORE)
    add_executable(ruvia_core_system_allocator_test core/system_allocator.cpp)
    target_link_libraries(ruvia_core_system_allocator_test PRIVATE ruvia::core)
    set_property(TARGET ruvia_core_system_allocator_test PROPERTY RUVIA_CORE_USE_SYSTEM_ALLOCATOR ON)
    ruvia_configure_development_target(ruvia_core_system_allocator_test)
    add_test(NAME ruvia_core_system_allocator_test COMMAND ruvia_core_system_allocator_test)
    set_tests_properties(ruvia_core_system_allocator_test PROPERTIES TIMEOUT 5)

    set(_ruvia_core_unit_sources
        core/blocking_pool.cpp
        core/channel.cpp
        core/runtime_worker.cpp
        core/scoped_operation.cpp
        core/stop_token.cpp
        core/task_group.cpp
        core/worker_queue.cpp
        core/worker_runtime.cpp
        core/worker_timer.cpp
        core/worker_wait.cpp
    )
    ruvia_add_test(ruvia_core_unit_tests ruvia::core TIMEOUT 180 SOURCES
        ${_ruvia_core_unit_sources})
    target_precompile_headers(ruvia_core_unit_tests PRIVATE support/test_pch.h)
    # 作用域任务的所有权转移必须在关闭可选拷贝消除时同样有效。仅对 Clang 启用：
    # GCC 16 在该选项下把协程返回对象按位拷贝到返回槽后再析构原对象，冷帧随之被提前销毁。
    set_property(SOURCE core/scoped_operation.cpp APPEND PROPERTY COMPILE_OPTIONS
        "$<$<CXX_COMPILER_ID:Clang,AppleClang>:-fno-elide-constructors>")
    set_source_files_properties(core/scoped_operation.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        ruvia_add_test(ruvia_core_scoped_spawn_allocation_tests ruvia::core TIMEOUT 30 SOURCES
            core/scoped_spawn_allocation.cpp)
        target_link_options(ruvia_core_scoped_spawn_allocation_tests PRIVATE "LINKER:--wrap=_Znwm,--wrap=aligned_alloc")
    endif()
endif()

if(RUVIA_BUILD_HTTP)
    set(_ruvia_http_unit_sources
        http/byte_range.cpp
        http/cache.cpp
        http/chunked_body.cpp
        http/client_ip.cpp
        http/client_request.cpp
        http/client_response.cpp
        http/conditional_request.cpp
        http/content_coding.cpp
        http/content_negotiation.cpp
        http/cookie.cpp
        http/cors.cpp
        http/framing_primitives.cpp
        http/header_adapter.cpp
        http/http1_parser.cpp
        http/io_buffer.cpp
        http/ip_address.cpp
        http/multipart.cpp
        http/port_number.cpp
        http/priority.cpp
        http/proxy_forwarding.cpp
        http/proxy_protocol.cpp
        http/request.cpp
        http/response.cpp
        http/response_head.cpp
        http/transfer_coding.cpp
        http/websocket_handshake.cpp
    )
    if(RUVIA_ENABLE_HTTP2)
        list(APPEND _ruvia_http_unit_sources
            http/http2_connect_drain.cpp
            http/http2_connection.cpp
            http/http2_flow_control.cpp
            http/http2_push.cpp
        )
    endif()
    if(RUVIA_ENABLE_HTTP3)
        list(APPEND _ruvia_http_unit_sources
            http/http3_connection.cpp
        )
    endif()

    ruvia_add_test(ruvia_http_unit_tests ruvia::http TIMEOUT 180 SOURCES
        ${_ruvia_http_unit_sources})
    target_link_libraries(ruvia_http_unit_tests PRIVATE ruvia_test_support_http ${RUVIA_HTTP_DEPENDENCIES})
    target_precompile_headers(ruvia_http_unit_tests PRIVATE support/test_pch.h)
    ruvia_add_test(ruvia_allocation_failure_tests ruvia::http TIMEOUT 30 SOURCES
        http/allocation_failure.cpp)
    target_link_libraries(ruvia_allocation_failure_tests PRIVATE ruvia_test_support_http ${RUVIA_HTTP_DEPENDENCIES})
endif()

if(RUVIA_BUILD_WEB)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        ruvia_add_web_test(ruvia_model_insert_allocation_tests 30 web/model_insert_allocation.cpp)
        target_link_options(ruvia_model_insert_allocation_tests PRIVATE "LINKER:--wrap=_Znwm")
    endif()

    add_library(ruvia_web_controller_model_signature_test OBJECT web/http/controller_model_signature.cpp)
    target_link_libraries(ruvia_web_controller_model_signature_test PRIVATE ruvia::web)
    ruvia_configure_development_target(ruvia_web_controller_model_signature_test)

    add_library(ruvia_web_controller_model_signature_mismatch_test OBJECT EXCLUDE_FROM_ALL web/http/controller_model_signature.cpp)
    target_link_libraries(ruvia_web_controller_model_signature_mismatch_test PRIVATE ruvia::web)
    target_compile_definitions(ruvia_web_controller_model_signature_mismatch_test PRIVATE RUVIA_TEST_MISMATCHED_MODEL)
    ruvia_configure_development_target(ruvia_web_controller_model_signature_mismatch_test)

    add_test(NAME ruvia_controller_model_signature_mismatch_fails
        COMMAND "${CMAKE_COMMAND}" --build "${PROJECT_BINARY_DIR}" --config $<CONFIG> --target ruvia_web_controller_model_signature_mismatch_test)
    set_tests_properties(ruvia_controller_model_signature_mismatch_fails PROPERTIES WILL_FAIL TRUE TIMEOUT 60)

    # Process-singleton application fixtures run in separate test executables;
    # their sources are excluded from ruvia_web_unit_tests.
    ruvia_add_web_test(ruvia_app_startup 30 web/app/startup.cpp)
    # /connection has no symbol reference from the executable; its route
    # must reach the startup tests through static controller registration.
    add_library(ruvia_test_connection_controller STATIC web/app/archived_connection_controller.cpp)
    target_link_libraries(ruvia_test_connection_controller PRIVATE ruvia::web)
    ruvia_configure_development_target(ruvia_test_connection_controller)
    ruvia_link_controllers(ruvia_app_startup ruvia_test_connection_controller)
    if(RUVIA_ENABLE_REDIS)
        ruvia_add_db_test(ruvia_app_lifecycle 60 web/app/lifecycle.cpp)
        # Owns a Redis-backed session application and an isolated stateful peer.
        ruvia_add_db_test(ruvia_session_tests 30 web/db/redis_session.cpp)
    else()
        ruvia_add_web_test(ruvia_app_lifecycle 60 web/app/lifecycle.cpp)
    endif()
    ruvia_add_web_test(ruvia_app_accept_ownership 60 web/app/accept_ownership.cpp)
    if(RUVIA_ENABLE_HTTP2)
        ruvia_add_web_test(ruvia_app_http2_goaway 30 web/http2/goaway.cpp)
        ruvia_add_web_test(ruvia_app_http2_request_limit 30 web/http2/request_limit.cpp)
        ruvia_add_web_test(ruvia_app_http2_frame_observation 60 web/app/http2_frame_observation.cpp)
    endif()
    ruvia_add_web_test(ruvia_app_tls_paths 30 web/app/tls_paths.cpp)
    # Trusts the loopback peer in its second run.
    ruvia_add_web_test(ruvia_app_misdirected_request 30 web/app/misdirected_request.cpp)
    # Owns an application with ClientHello and HTTP/2 input observers.
    ruvia_add_web_test(ruvia_app_server_observation 60 web/app/server_observation.cpp)
    # Owns an application whose HTTPS identities it selects and replaces at
    # runtime, on a wildcard address too.
    ruvia_add_web_test(ruvia_app_tls_identities 60 web/app/tls_identities.cpp)
    # Owns applications whose listeners hand connections to their connection_ callback,
    # with short idle timeouts and a connection-failure hook.
    ruvia_add_web_test(ruvia_app_server_connection 60 web/app/server_connection.cpp)
    # Owns an application whose listeners it adopts, duplicates, adds and
    # removes while running, across several runs.
    ruvia_add_web_test(ruvia_app_listener_sockets 120 web/app/listener_sockets.cpp)
    # Owns an application whose request-stream listeners hand every request to
    # request_stream_ beside an ordinary routes listener with middleware.
    ruvia_add_web_test(ruvia_app_request_stream 120 web/app/request_stream.cpp)
    ruvia_add_web_test(ruvia_http_server 60 web/app/http_server.cpp)
    if(RUVIA_ENABLE_REDIS)
        ruvia_add_db_test(ruvia_router 60 web/app/router.cpp)
    else()
        ruvia_add_web_test(ruvia_router 60 web/app/router.cpp)
    endif()
    ruvia_add_web_test(ruvia_http_server_group 180 web/app/http_server_group.cpp)
    ruvia_add_web_test(ruvia_connection_lifecycle 180 web/app/connection_lifecycle.cpp)
    ruvia_add_web_test(ruvia_websocket_standalone_server 180 web/app/websocket_server.cpp)
    ruvia_add_web_test(ruvia_app_listener_transactions 120 web/app/listener_transactions.cpp)
    ruvia_add_web_test(ruvia_route_dispatch_isolation 60 web/app/route_dispatch_isolation.cpp)
    # Invalid controllers still self-register for application, which would
    # poison every application started in a shared binary.
    ruvia_add_web_test(ruvia_route_conflict 30 web/app/route_conflict.cpp)
    set(_ruvia_tcp_client_test_sources
        web/http1/websocket.cpp
        web/http/udp_tunnel.cpp)
    if(RUVIA_ENABLE_HTTP2)
        list(APPEND _ruvia_tcp_client_test_sources
            web/http2/client_tunnel.cpp
            web/http2/connect.cpp
            web/http2/file_flow_control.cpp
            web/http2/streaming.cpp)
    endif()
    ruvia_add_web_test(ruvia_tcp_client_tests 60
        ${_ruvia_tcp_client_test_sources})
    # Owns an application with an app-wide rate limit, so it cannot share the
    # process-wide application of the other server suites.
    ruvia_add_web_test(ruvia_server_admission_tests 60
        web/http/server_admission.cpp)
    # Owns an application with an app-wide CORS policy and access-log hook, so
    # it cannot share the process-wide application of the other server suites.
    ruvia_add_web_test(ruvia_response_policy_tests 60
        web/http1/response_overrides.cpp)
    # Owns an application with an app-wide compression policy, which would
    # otherwise encode the bodies other server suites compare.
    ruvia_add_web_test(ruvia_response_compression_tests 60
        web/http1/response_compression.cpp)
    # Owns an application with small inbound budgets.
    ruvia_add_web_test(ruvia_inbound_memory_tests 60
        web/http1/inbound_memory.cpp)
    # Needs a larger fixed inbound budget than the shared inbound-memory fixture.
    ruvia_add_web_test(ruvia_http1_known_length_budget 30 web/http1/known_length_budget.cpp)
    # Owns an application with short tunnel and WebSocket deadlines and small
    # inbound budgets.
    ruvia_add_web_test(ruvia_streaming_bounds_tests 60
        web/http1/streaming_bounds.cpp)
    # Owns a TLS application with a short write timeout, which must not time
    # the handler cases of the other server suites.
    ruvia_add_web_test(ruvia_interim_phase_timeout_tests 30
        web/http1/interim_phase_timeout.cpp)
    # Owns a TLS application whose cleartext listener only redirects to HTTPS.
    ruvia_add_web_test(ruvia_auto_https_redirect_tests 30
        web/http1/auto_https_redirect.cpp)
    # Owns an application with an application-wide error handler that must
    # observe no peer reset.
    ruvia_add_web_test(ruvia_peer_reset_tests 60
        web/http1/peer_reset.cpp)
    ruvia_add_web_test(ruvia_stream_disconnect_tests 120
        web/http1/stream_disconnect.cpp)
    # Owns an application with a short idle timeout and a TLS listener.
    ruvia_add_web_test(ruvia_connection_close_tests 30
        web/http1/connection_close.cpp)
    # Owns an application with a document root shadowing a guarded route.
    ruvia_add_web_test(ruvia_document_root_tests 60
        web/http/document_root.cpp)
    # Owns a multi-worker application whose document root changes under it.
    ruvia_add_web_test(ruvia_document_root_refresh_tests 60
        web/http/document_root_refresh.cpp)
    # Owns application stop/restart with a leased document-root generation.
    ruvia_add_web_test(ruvia_document_root_shutdown_tests 30
        web/http/document_root_shutdown.cpp)
    # Owns an application with a short write timeout, a one-thread blocking
    # pool and a connection-failure hook, then runs it without a pool.
    ruvia_add_web_test(ruvia_file_response_failure_tests 30
        web/http/file_response_failure.cpp)
    # Owns named fixed origins and redirect policies on the process application.
    ruvia_add_web_test(ruvia_http_client_api_tests 60
        web/client/client_ref_and_response.cpp)
    # Owns the process application whose routes stall each client operation.
    ruvia_add_web_test(ruvia_http_client_operation_tests 60
        web/client/operation_interruption.cpp)
    if(RUVIA_ENABLE_HTTP3)
        # Exercises QUIC TLS together with real application listeners.
        ruvia_add_web_test(ruvia_http3_quic_tests 60 web/http/http3_quic.cpp)
        # Owns a four-worker application serving HTTP/3 beside its HTTPS
        # listener, stopped gracefully at its end.
        ruvia_add_web_test(ruvia_app_http3 60 web/app/http3_serving.cpp)
        # Owns a one-worker application re-run per case with small inbound
        # budgets, windows and short stream and idle deadlines.
        ruvia_add_web_test(ruvia_app_http3_stream_limits 60 web/app/http3_stream_limits.cpp)
    endif()

    # Feature files join the unit suite only when their feature is built.
    set(_ruvia_web_unit_sources
        web/app/config_validation.cpp
        web/app/server_options_validation.cpp
        web/app/testing_facade.cpp
        web/client/client_tls.cpp
        web/client/connection_pool.cpp
        web/client/dynamic_origins.cpp
        web/client/origin_routing.cpp
        web/client/request_controls.cpp
        web/client/response_body.cpp
        web/client/websocket.cpp
        web/http/context_request_lookups.cpp
        web/http/crypto.cpp
        web/http/jwt.cpp
        web/http/model_binding.cpp
        web/http/response_stream.cpp
        web/http/security_headers.cpp
        web/http/session.cpp
        web/http/static_file_serving.cpp
        web/http/tls_client_hello.cpp
        web/http/websocket_runtime.cpp
        web/http1/pipelining.cpp
        web/json_value.cpp
        web/model.cpp
        web/model_json.cpp
        web/model_values.cpp
    )
    if(RUVIA_ENABLE_HTTP2)
        list(APPEND _ruvia_web_unit_sources
            web/client/http2_client_session.cpp
            web/http2/websocket_client.cpp
        )
    endif()

    ruvia_add_web_test(ruvia_web_unit_tests 360 ${_ruvia_web_unit_sources})
endif()

if(RUVIA_BUILD_DB)
    set(_ruvia_db_unit_sources)
    if(RUVIA_ENABLE_REDIS)
        list(APPEND _ruvia_db_unit_sources
            web/db/redis_client.cpp
            web/db/redis_repository.cpp
        )
    endif()
    if(RUVIA_ENABLE_MARIADB OR RUVIA_ENABLE_POSTGRESQL)
        list(APPEND _ruvia_db_unit_sources
            web/db/cache_invalidation.cpp
            web/db/entity.cpp
            web/db/pool.cpp
            web/db/query.cpp
            web/db/repository.cpp
            web/db/schema.cpp
        )
    endif()
    if(RUVIA_ENABLE_MARIADB)
        list(APPEND _ruvia_db_unit_sources
            web/db/mariadb_pipeline.cpp
            web/db/mariadb_statements.cpp
        )
    endif()
    if(RUVIA_ENABLE_POSTGRESQL)
        list(APPEND _ruvia_db_unit_sources
            web/db/pipeline.cpp
        )
    endif()

    ruvia_add_db_test(ruvia_db_unit_tests 360 ${_ruvia_db_unit_sources})
endif()
