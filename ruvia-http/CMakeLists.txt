add_library(ruvia-http STATIC)
include(src/sources.cmake)

ruvia_configure_library(ruvia-http http)
target_include_directories(ruvia-http PRIVATE
    "${PROJECT_SOURCE_DIR}/internal/common"
    "${PROJECT_SOURCE_DIR}/internal/http"
)

target_link_libraries(ruvia-http
    PUBLIC
        ${RUVIA_HTTP_PUBLIC_DEPENDENCIES}
    PRIVATE
        # Content/transfer codings. No
        # OpenSSL: the sans-I/O protocol library does no TLS (Web supplies it)
        # and the WebSocket accept key's SHA-1 is implemented in-tree.
        ${RUVIA_HTTP_DEPENDENCIES}
)
if(RUVIA_ENABLE_HTTP2)
    target_compile_definitions(ruvia-http PUBLIC RUVIA_ENABLE_HTTP2)
endif()
if(RUVIA_ENABLE_HTTP3)
    target_compile_definitions(ruvia-http PUBLIC RUVIA_ENABLE_HTTP3)
endif()

ruvia_install_component(ruvia-http http)

set(ruvia_http_headers
    include/ruvia/binary_text_encoding.h
    include/ruvia/borrowed_text.h
    include/ruvia/byte_view.h
    include/ruvia/checked_integer.h
    include/ruvia/decimal_text.h
    include/ruvia/decode_step.h
    include/ruvia/fixed_string.h
    include/ruvia/http1_chunked_body.h
    include/ruvia/http1_client_request.h
    include/ruvia/http1_client_response.h
    include/ruvia/http1_connection_plan.h
    include/ruvia/http1_message_body.h
    include/ruvia/http1_server_request.h
    include/ruvia/http1_server_response.h
    include/ruvia/http2_frame.h
    include/ruvia/http_alt_svc.h
    include/ruvia/http_authority.h
    include/ruvia/http_codec_memory.h
    include/ruvia/http_cache.h
    include/ruvia/http_capsule.h
    include/ruvia/http_client_ip.h
    include/ruvia/http_client_redirect.h
    include/ruvia/http_request_head_view.h
    include/ruvia/http_client_response_head.h
    include/ruvia/http_connect_udp.h
    include/ruvia/http_connection_advertisement.h
    include/ruvia/http_content_codec.h
    include/ruvia/http_content_coding.h
    include/ruvia/http_content_length.h
    include/ruvia/http_content_negotiation.h
    include/ruvia/http_cookie.h
    include/ruvia/http_cookie_jar.h
    include/ruvia/http_cors.h
    include/ruvia/http_date.h
    include/ruvia/http_field_section_budget.h
    include/ruvia/http_field_syntax.h
    include/ruvia/http_header.h
    include/ruvia/http_header_views.h
    include/ruvia/http_io_buffer.h
    include/ruvia/http_message.h
    include/ruvia/http_multipart.h
    include/ruvia/http_multiplexed_stream.h
    include/ruvia/http_observation.h
    include/ruvia/http_priority.h
    include/ruvia/http_protocol.h
    include/ruvia/http_proxy_forwarding.h
    include/ruvia/http_range.h
    include/ruvia/http_representation.h
    include/ruvia/http_request.h
    include/ruvia/http_request_body_failure.h
    include/ruvia/http_request_content_plan.h
    include/ruvia/http_request_expectation.h
    include/ruvia/http_response.h
    include/ruvia/http_response_body.h
    include/ruvia/http_response_head_error.h
    include/ruvia/http_response_headers.h
    include/ruvia/http_response_stream.h
    include/ruvia/http_server_sent_events.h
    include/ruvia/http_status.h
    include/ruvia/http_uri.h
    include/ruvia/http_target_origin.h
    include/ruvia/http_transfer_coding.h
    include/ruvia/ip_address.h
    include/ruvia/outbound_bytes.h
    include/ruvia/proxy_protocol.h
    include/ruvia/quic_varint.h
    include/ruvia/url_encoding.h
    include/ruvia/utf8.h
    include/ruvia/websocket_client_handshake.h
    include/ruvia/websocket_protocol.h
    include/ruvia/websocket_frame.h
    include/ruvia/websocket_handshake.h
    include/ruvia/websocket_handshake_common.h
)
if(RUVIA_ENABLE_HTTP2)
    list(APPEND ruvia_http_headers
        include/ruvia/http2_connection.h
        include/ruvia/http2_observation.h
        include/ruvia/http2_push.h
    )
endif()
if(RUVIA_ENABLE_HTTP3)
    list(APPEND ruvia_http_headers
        include/ruvia/http3_connection.h
        include/ruvia/http3_observation.h
        include/ruvia/http3_quic_connection.h
        include/ruvia/quic_types.h
    )
endif()
ruvia_install_public_headers(http ${ruvia_http_headers})

