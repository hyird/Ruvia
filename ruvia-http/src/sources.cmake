ruvia_sources(ruvia-http
    src/coding/http_brotli_codec.cpp
    src/coding/http_content_codec.cpp
    src/coding/http_content_coding.cpp
    src/coding/http_content_decoder.cpp
    src/coding/http_transfer_coding.cpp
    src/coding/http_zlib_codec.cpp
    src/coding/http_zstd_codec.cpp

    src/fields/http_alt_svc.cpp
    src/fields/http_cache.cpp
    src/fields/http_cache_validation.cpp
    src/fields/http_connection_advertisement.cpp
    src/fields/http_content_negotiation.cpp
    src/fields/http_cookie.cpp
    src/fields/http_cookie_jar.cpp
    src/fields/http_cors.cpp
    src/fields/http_date.cpp
    src/fields/http_encoding_negotiation.cpp
    src/fields/http_field_validation.cpp
    src/fields/http_header.cpp
    src/fields/http_priority.cpp
    src/fields/http_range.cpp
    src/fields/http_representation.cpp
    src/fields/http_sf_parser.cpp

    src/http1/http1_chunked_body.cpp
    src/http1/http1_client_request.cpp
    src/http1/http1_client_response.cpp
    src/http1/http1_message_body.cpp
    src/http1/http1_server_request.cpp
    src/http1/http1_server_response.cpp

    src/message/http_capsule.cpp
    src/message/http_connect_udp.cpp
    src/message/http_io_buffer.cpp
    src/message/http_message.cpp
    src/message/http_protocol.cpp
    src/message/http_request.cpp
    src/message/http_response.cpp
    src/message/http_response_head_buffer.cpp
    src/message/http_response_headers.cpp
    src/message/http_response_stream.cpp
    src/message/http_server_sent_events.cpp

    src/multipart/http_multipart.cpp
    src/multipart/http_multipart_syntax.cpp

    src/multiplexed/http_binary_request_head.cpp
    src/multiplexed/http_c_library_memory.cpp
    src/multiplexed/http_multiplexed_stream.cpp

    src/uri/http_authority.cpp
    src/uri/http_client_ip.cpp
    src/uri/http_client_redirect.cpp
    src/uri/http_proxy_forwarding.cpp
    src/uri/http_request_target.cpp
    src/uri/http_target_origin.cpp
    src/uri/http_uri_syntax.cpp
    src/uri/ip_address.cpp
    src/uri/proxy_protocol.cpp
    src/uri/url_encoding.cpp

    src/websocket/websocket_client_handshake.cpp
    src/websocket/websocket_deflate.cpp
    src/websocket/websocket_frame.cpp
    src/websocket/websocket_handshake.cpp
    src/websocket/websocket_protocol.cpp
)

if(APPLE)
    ruvia_sources(ruvia-http src/decimal_text_darwin.cpp)
endif()

if(RUVIA_ENABLE_HTTP2)
    ruvia_sources(ruvia-http
        src/http2/http2_connection.cpp
        src/http2/http2_control_and_flow.cpp
        src/http2/http2_fingerprint.cpp
        src/http2/http2_frame_dispatch.cpp
        src/http2/http2_inbound_message.cpp
        src/http2/http2_submit.cpp
    )
endif()

if(RUVIA_ENABLE_HTTP3)
    ruvia_sources(ruvia-http
        src/http3/http3_connection.cpp
        src/http3/http3_control_extension.cpp
        src/http3/http3_fingerprint.cpp
        src/http3/http3_inbound.cpp
        src/http3/http3_raw_header_inspector.cpp
        src/http3/http3_submit.cpp

        src/quic/http3_quic_connection.cpp
        src/quic/http3_quic_packet.cpp
        src/quic/http3_quic_path.cpp
    )
endif()
