set(ruvia_http_sources
    src/http1_chunked_body.cpp
    src/http1_client_request.cpp
    src/http1_client_response.cpp
    src/http1_message_body.cpp
    src/http1_server_request.cpp
    src/http1_server_response.cpp
    src/http_alt_svc.cpp
    src/http_authority.cpp
    src/http_brotli_codec.cpp
    src/http_binary_request_head.cpp
    src/http_c_library_memory.cpp
    src/http_cache.cpp
    src/http_capsule.cpp
    src/http_client_ip.cpp
    src/http_client_redirect.cpp
    src/http_connect_udp.cpp
    src/http_connection_advertisement.cpp
    src/http_content_codec.cpp
    src/http_content_decoder.cpp
    src/http_content_coding.cpp
    src/http_content_negotiation.cpp
    src/http_cookie.cpp
    src/http_cookie_jar.cpp
    src/http_cors.cpp
    src/http_date.cpp
    src/http_field_validation.cpp
    src/http_header.cpp
    src/http_io_buffer.cpp
    src/http_message.cpp
    src/http_multipart.cpp
    src/http_multiplexed_stream.cpp
    src/http_priority.cpp
    src/http_protocol.cpp
    src/http_proxy_forwarding.cpp
    src/http_range.cpp
    src/http_representation.cpp
    src/http_request.cpp
    src/http_request_target.cpp
    src/http_response.cpp
    src/http_response_head_buffer.cpp
    src/http_response_headers.cpp
    src/http_response_headers_stage.cpp
    src/http_response_stream.cpp
    src/http_server_sent_events.cpp
    src/http_structured_field.cpp
    src/http_target_origin.cpp
    src/http_transfer_coding.cpp
    src/http_uri_syntax.cpp
    src/http_zlib_codec.cpp
    src/http_zstd_codec.cpp
    src/ip_address.cpp
    src/proxy_protocol.cpp
    src/url_encoding.cpp
    src/websocket_client_handshake.cpp
    src/websocket_protocol.cpp
    src/websocket_deflate.cpp
    src/websocket_frame.cpp
    src/websocket_handshake.cpp
)
if(RUVIA_ENABLE_HTTP2)
    list(APPEND ruvia_http_sources
        src/http2_connection.cpp
        src/http2_connection_facade.cpp
        src/http2_fingerprint.cpp
        src/http2_hpack.cpp
        src/http2_inbound_message.cpp
        src/http2_submit.cpp
    )
endif()
if(RUVIA_ENABLE_HTTP3)
    list(APPEND ruvia_http_sources
        src/http3_connection.cpp
        src/http3_control_extension.cpp
        src/http3_fingerprint.cpp
        src/http3_inbound.cpp
        src/http3_quic_connection.cpp
        src/http3_raw_header_inspector.cpp
        src/http3_submit.cpp
    )
endif()
add_library(ruvia-http STATIC ${ruvia_http_sources})

ruvia_configure_library(ruvia-http http)
target_include_directories(ruvia-http PRIVATE "${PROJECT_SOURCE_DIR}/internal")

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
    include/ruvia/http_response_headers.h
    include/ruvia/http_response_stream.h
    include/ruvia/http_server_sent_events.h
    include/ruvia/http_status.h
    include/ruvia/http_structured_field.h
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
)
if(RUVIA_ENABLE_HTTP2)
    list(APPEND ruvia_http_headers
        include/ruvia/http2_connection.h
        include/ruvia/http2_hpack.h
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

