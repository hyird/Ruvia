add_library(ruvia_test_main OBJECT test_main.cpp)
target_compile_features(ruvia_test_main PRIVATE cxx_std_20)
target_link_libraries(ruvia_test_main PRIVATE GTest::gtest)
ruvia_configure_development_target(ruvia_test_main)
if(MSVC)
    target_compile_options(ruvia_test_main PRIVATE /utf-8 /Zc:preprocessor /permissive-)
endif()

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
    target_include_directories(ruvia_test_support_web
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}
        PRIVATE
            ${PROJECT_SOURCE_DIR}/ruvia-web/src)
    target_compile_definitions(ruvia_test_support_web PRIVATE
        ${RUVIA_OPENSSL_DEFINITIONS}
        RUVIA_TEST_TEMP_ROOT="${PROJECT_BINARY_DIR}/test-tmp")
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
        RUVIA_TEST_TEMP_ROOT="${PROJECT_BINARY_DIR}/test-tmp")
    ruvia_configure_development_target(ruvia_test_pch_web)
    target_precompile_headers(ruvia_test_pch_web PRIVATE support/test_pch_web.h)
endif()

if(RUVIA_ENABLE_DATABASE OR RUVIA_ENABLE_REDIS)
    set(_ruvia_test_support_db_sources
        support/backend_harness_common.cpp
        support/db_mock_peer.cpp
    )
    if(RUVIA_ENABLE_DATABASE)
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
            ruvia::web
            ruvia_test_support_web
            GTest::gtest
        PRIVATE
            ${RUVIA_WEB_DEPENDENCIES}
            ${RUVIA_HTTP_DEPENDENCIES}
    )
    target_include_directories(ruvia_test_support_db PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(ruvia_test_support_db PRIVATE
        ${RUVIA_OPENSSL_DEFINITIONS}
        RUVIA_TEST_TEMP_ROOT="${PROJECT_BINARY_DIR}/test-tmp")
    ruvia_configure_development_target(ruvia_test_support_db)

    add_library(ruvia_test_pch_db STATIC support/test_pch_anchor.cpp)
    target_link_libraries(ruvia_test_pch_db PRIVATE
        ruvia::web
        ruvia_test_support_db
        GTest::gtest
        ${RUVIA_WEB_DEPENDENCIES}
        ${RUVIA_HTTP_DEPENDENCIES})
    target_include_directories(ruvia_test_pch_db PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(ruvia_test_pch_db PRIVATE
        ${RUVIA_OPENSSL_DEFINITIONS}
        RUVIA_TEST_TEMP_ROOT="${PROJECT_BINARY_DIR}/test-tmp")
    ruvia_configure_development_target(ruvia_test_pch_db)
    target_precompile_headers(ruvia_test_pch_db PRIVATE support/test_pch_db.h)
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
        RUVIA_TEST_TEMP_ROOT="${PROJECT_BINARY_DIR}/test-tmp")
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
    ruvia_add_test(${name} ruvia::web TIMEOUT ${timeout} SOURCES ${ARGN})
    target_link_libraries(${name} PRIVATE ruvia_test_support_db ${RUVIA_WEB_DEPENDENCIES} ${RUVIA_HTTP_DEPENDENCIES})
    target_compile_definitions(${name} PRIVATE ${RUVIA_OPENSSL_DEFINITIONS})
    target_precompile_headers(${name} REUSE_FROM ruvia_test_pch_db)
endfunction()

if((RUVIA_BUILD_CORE OR RUVIA_BUILD_HTTP) AND
        NOT IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}" AND NOT IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    set(_ruvia_package_features)
    foreach(feature IN ITEMS HTTP2 HTTP3 MARIADB POSTGRESQL REDIS)
        if(RUVIA_ENABLE_${feature})
            list(APPEND _ruvia_package_features "${feature}")
        endif()
    endforeach()
    list(JOIN _ruvia_package_features "," _ruvia_package_features)
    add_test(NAME ruvia_package_lookup
        COMMAND "${CMAKE_COMMAND}"
            "-Dbuild_dir=${PROJECT_BINARY_DIR}"
            "-Dconfig=$<CONFIG>"
            "-Dlibdir=${CMAKE_INSTALL_LIBDIR}"
            "-Dincludedir=${CMAKE_INSTALL_INCLUDEDIR}"
            "-Dlibrary_components=${_ruvia_components}"
            "-Dpackage_features=${_ruvia_package_features}"
            "-Dcore_use_system_allocator=${RUVIA_CORE_USE_SYSTEM_ALLOCATOR}"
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
        core/runtime_worker.cpp
        core/runtime_worker_lifecycle.cpp
        core/scoped_operation.cpp
        core/stop_token.cpp
        core/task_group.cpp
        core/worker_queue.cpp
        core/worker_channel_and_combinators.cpp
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
        target_link_options(ruvia_core_scoped_spawn_allocation_tests PRIVATE
            "LINKER:--wrap=_Znwm,--wrap=aligned_alloc,--wrap=_ZdlPv,--wrap=_ZdlPvm"
            "LINKER:--wrap=_ZdlPvSt11align_val_t,--wrap=_ZdlPvmSt11align_val_t")
    endif()
endif()

if(RUVIA_BUILD_HTTP)
    set(_ruvia_http_unit_sources
        http/byte_range.cpp
        http/cache.cpp
        http/capsule_and_sse.cpp
        http/chunked_body.cpp
        http/client_ip.cpp
        http/client_request.cpp
        http/client_response.cpp
        http/conditional_request.cpp
        http/content_coding.cpp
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
        http/websocket_protocol.cpp
    )
    if(RUVIA_ENABLE_HTTP2)
        list(APPEND _ruvia_http_unit_sources
            http/http2_connect_drain.cpp
            http/http2_connection.cpp
            http/http2_connection_lifecycle.cpp
            http/http2_flow_control.cpp
            http/http2_push.cpp
            http/http2_window_and_data.cpp
        )
    endif()
    if(RUVIA_ENABLE_HTTP3)
        list(APPEND _ruvia_http_unit_sources
            http/http3_fixture.cpp
            http/http3_requests_and_connect.cpp
            http/http3_responses_and_validation.cpp
            http/http3_transport_and_qpack.cpp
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

    foreach(case IN ITEMS missing_declaration wrong_return wrong_parameter copied_validator unknown_field invalid_rule)
        set(target ruvia_model_validation_${case})
        add_library(${target} OBJECT EXCLUDE_FROM_ALL web/model_validation_negative.cpp)
        target_link_libraries(${target} PRIVATE ruvia::web)
        string(TOUPPER "${case}" case_define)
        target_compile_definitions(${target} PRIVATE RUVIA_TEST_${case_define})
        ruvia_configure_development_target(${target})
        add_test(NAME ${target}_fails
            COMMAND "${CMAKE_COMMAND}" --build "${PROJECT_BINARY_DIR}" --config $<CONFIG> --target ${target})
        set_tests_properties(${target}_fails PROPERTIES WILL_FAIL TRUE TIMEOUT 60 RUN_SERIAL TRUE)
    endforeach()

    # Process-singleton application fixtures run in separate test executables;
    # their sources are excluded from ruvia_web_unit_tests.
    ruvia_add_web_test(ruvia_app_startup 30 web/app/startup.cpp)
    # Explicit routes reference the controller in an ordinary static archive.
    add_library(ruvia_test_connection_controller STATIC web/app/archived_connection_controller.cpp)
    target_link_libraries(ruvia_test_connection_controller PRIVATE ruvia::web)
    ruvia_configure_development_target(ruvia_test_connection_controller)
    target_link_libraries(ruvia_app_startup PRIVATE ruvia_test_connection_controller)
    if(RUVIA_ENABLE_REDIS)
        ruvia_add_db_test(ruvia_app_lifecycle 60 web/app/lifecycle.cpp)
    else()
        ruvia_add_web_test(ruvia_app_lifecycle 60 web/app/lifecycle.cpp)
    endif()
    # Owns an application whose listeners it adopts, duplicates, adds and
    # removes while running, across several runs.
    ruvia_add_web_test(ruvia_app_listener_sockets 120 web/app/listener_sockets.cpp)
    # Owns an application whose request-stream listeners hand every request to
    # request_stream_ beside an ordinary routes listener with middleware.
    ruvia_add_web_test(ruvia_app_request_stream 120 web/app/request_stream.cpp)
    ruvia_add_web_test(ruvia_app_listener_transactions 120 web/app/listener_transactions.cpp)
    ruvia_add_web_test(ruvia_route_dispatch_isolation 60 web/app/route_dispatch_isolation.cpp)
    # Zero-app() standalone http_server + router + transport suites consolidated
    # into one binary to minimize full-stack test link cost without relaxing
    # process-singleton application isolation.
    set(_ruvia_standalone_server_sources
        web/app/accept_ownership.cpp
        web/app/connection_lifecycle.cpp
        web/app/http_server.cpp
        web/app/http_server_group.cpp
        web/app/misdirected_request.cpp
        web/app/request_stream_pipe.cpp
        web/app/router.cpp
        web/app/server_connection.cpp
        web/app/server_observation.cpp
        web/app/tls_identities.cpp
        web/app/tls_paths.cpp
        web/app/websocket_server.cpp
        web/client/operation_interruption.cpp
        web/http/document_root.cpp
        web/http/document_root_refresh.cpp
        web/http/file_response_failure.cpp
        web/http/server_admission.cpp
        web/http/udp_tunnel.cpp
        web/http1/connection_close.cpp
        web/http1/inbound_memory.cpp
        web/http1/interim_phase_timeout.cpp
        web/http1/known_length_budget.cpp
        web/http1/peer_reset.cpp
        web/http1/response_compression.cpp
        web/http1/response_overrides.cpp
        web/http1/stream_disconnect.cpp
        web/http1/streaming_bounds.cpp
        web/http1/websocket.cpp)
    if(RUVIA_ENABLE_HTTP2)
        list(APPEND _ruvia_standalone_server_sources
            web/http2/client_tunnel.cpp
            web/http2/connect.cpp
            web/http2/file_flow_control.cpp
            web/http2/goaway.cpp
            web/http2/request_limit.cpp
            web/http2/streaming.cpp)
    endif()
    ruvia_add_web_test(ruvia_standalone_server_tests 480
        ${_ruvia_standalone_server_sources})
    target_include_directories(ruvia_standalone_server_tests PRIVATE ${PROJECT_SOURCE_DIR}/ruvia-web/src)
    # Owns a TLS application whose cleartext listener only redirects to HTTPS
    # and routes pre-dispatch 406 rejections through application::on_error.
    ruvia_add_web_test(ruvia_auto_https_redirect_tests 30
        web/http1/auto_https_redirect.cpp)
    # Owns application stop/restart with a leased document-root generation.
    ruvia_add_web_test(ruvia_document_root_shutdown_tests 30
        web/http/document_root_shutdown.cpp)
    # Owns named fixed origins and redirect policies on the process application.
    ruvia_add_web_test(ruvia_http_client_api_tests 60
        web/client/client_ref_and_response.cpp)
    if(RUVIA_ENABLE_HTTP3)
        # Combines standalone QUIC/stream-limit drivers with the sole HTTP/3
        # process-singleton application serving suite.
        ruvia_add_web_test(ruvia_http3_tests 180
            web/http/http3_quic.cpp
            web/app/http3_serving.cpp
            web/app/http3_stream_limits.cpp)
        target_include_directories(ruvia_http3_tests PRIVATE ${PROJECT_SOURCE_DIR}/ruvia-web/src)
    endif()

    # Feature files join the unit suite only when their feature is built.
    # Keep the validation callback definition out of the caller's translation unit.
    set_source_files_properties(web/model_validation_rules.cpp ${PROJECT_SOURCE_DIR}/examples/website/validation.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
    set(_ruvia_web_unit_sources
        web/app/config_validation.cpp
        web/app/route_conflict.cpp
        web/app/server_options_validation.cpp
        web/app/testing_facade.cpp
        web/client/client_tls.cpp
        web/client/connection_pool.cpp
        web/client/dynamic_origins.cpp
        web/client/origin_routing.cpp
        web/client/request_controls.cpp
        web/client/response_body.cpp
        web/client/response_body_lifecycle.cpp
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
        web/new_web_capabilities.cpp
        web/http1/pipelining.cpp
        web/json_value.cpp
        web/model.cpp
        web/model_json.cpp
        web/model_validation.cpp
        web/model_validation_rules.cpp
        web/model_values.cpp
    )
    if(RUVIA_ENABLE_HTTP2)
        list(APPEND _ruvia_web_unit_sources
            web/client/http2_client_session.cpp
            web/http2/websocket_client.cpp
        )
    endif()

    ruvia_add_web_test(ruvia_web_unit_tests 360 ${_ruvia_web_unit_sources})
    target_include_directories(ruvia_web_unit_tests PRIVATE ${PROJECT_SOURCE_DIR}/ruvia-web/src)
endif()

if(RUVIA_ENABLE_DATABASE OR RUVIA_ENABLE_REDIS)
    if(RUVIA_ENABLE_DATABASE)
        set(_ruvia_db_sql_sources
            db/cache_invalidation_live.cpp
            db/cache_invalidation_offline.cpp
            db/entity.cpp
            db/new_sql_capabilities.cpp
            db/pool.cpp
            db/pool_migrator_and_tls.cpp
            db/query_compiler.cpp
            db/query_live.cpp
            db/repository.cpp
            db/repository_builders.cpp
            db/schema.cpp
            db/website.cpp
            ${PROJECT_SOURCE_DIR}/examples/website/controller.cpp
            ${PROJECT_SOURCE_DIR}/examples/website/service.cpp
            ${PROJECT_SOURCE_DIR}/examples/website/validation.cpp
        )
        if(RUVIA_ENABLE_MARIADB)
            list(APPEND _ruvia_db_sql_sources
                db/mariadb_pipeline.cpp
                db/mariadb_statements.cpp
                db/mariadb_statements_live.cpp
            )
        endif()
        if(RUVIA_ENABLE_POSTGRESQL)
            list(APPEND _ruvia_db_sql_sources
                db/pipeline.cpp
                db/pipeline_live_types.cpp
                db/query_pg_compiler.cpp
            )
        endif()
        ruvia_add_db_test(ruvia_db_sql_tests 360 ${_ruvia_db_sql_sources})
        target_include_directories(ruvia_db_sql_tests PRIVATE ${PROJECT_SOURCE_DIR}/ruvia-web/src ${PROJECT_SOURCE_DIR}/examples)
    endif()
    if(RUVIA_ENABLE_REDIS)
        ruvia_add_db_test(ruvia_redis_tests 240
            db/new_redis_capabilities.cpp
            db/redis_client_runtime.cpp
            db/redis_commands_live.cpp
            db/redis_pool_and_lifecycle.cpp
            db/redis_protocol_and_batches.cpp
            db/redis_repository.cpp
            db/redis_router.cpp
            db/redis_session.cpp
            db/redis_subscription.cpp
        )
    endif()
endif()
