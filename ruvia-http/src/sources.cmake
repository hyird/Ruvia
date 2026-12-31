ruvia_feature(HTTP
    MANIFEST protocol
    PACKAGES "tl-expected CONFIG" ZLIB "unofficial-brotli CONFIG" "zstd CONFIG"
    PUBLIC_DEPENDENCIES tl::expected
    DEPENDENCIES ZLIB::ZLIB unofficial::brotli::brotlienc unofficial::brotli::brotlidec zstd::libzstd
    SOURCES
        $<$<PLATFORM_ID:Darwin,iOS,tvOS,watchOS,visionOS>:src/decimal_text_darwin.cpp>
        src/utf8.cpp

        src/coding/binary_text_encoding.cpp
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
        src/multiplexed/http_binary_stream.cpp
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
    AVX2_SOURCES
        src/websocket/websocket_mask_avx2.cpp
    PUBLIC_HEADERS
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
        include/ruvia/detail/civil_date.h
        include/ruvia/detail/fnv1a.h
        include/ruvia/detail/form_url_encoding.h
        include/ruvia/detail/http1_client_output.h
        include/ruvia/detail/http_content_decode.h
        include/ruvia/detail/http_multipart_ranges.h
        include/ruvia/detail/http_multiplexed_stream_access.h
        include/ruvia/detail/http_stream_submission.h
        include/ruvia/detail/http_uri_host.h
        include/ruvia/detail/http_validated_trailers_access.h
        include/ruvia/detail/indexed_stream_table.h
        include/ruvia/detail/request_cookie.h
        include/ruvia/detail/request_negotiation.h
        include/ruvia/detail/response_header_batch.h
        include/ruvia/detail/x86_features.h
)

ruvia_feature(HTTP FEATURE HTTP2 PUBLIC
    MANIFEST http2
    PACKAGES "nghttp2 MODULE"
    DEPENDENCIES nghttp2::nghttp2
    MODULES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/Findnghttp2.cmake"
    SOURCES
        src/http2/http2_connection.cpp
        src/http2/http2_control_and_flow.cpp
        src/http2/http2_fingerprint.cpp
        src/http2/http2_frame_dispatch.cpp
        src/http2/http2_inbound_message.cpp
        src/http2/http2_submit.cpp
    PUBLIC_HEADERS
        include/ruvia/http2_connection.h
        include/ruvia/http2_observation.h
        include/ruvia/http2_push.h
)

ruvia_feature(HTTP FEATURE HTTP3 PUBLIC
    MANIFEST http3
    PACKAGES "nghttp3 1.18 CONFIG" "ngtcp2core 1.26 MODULE"
    DEPENDENCIES
        "$<IF:$<TARGET_EXISTS:nghttp3::nghttp3>,nghttp3::nghttp3,nghttp3::nghttp3_static>"
        # Share Web's QUIC core archive when its crypto package is present.
        "$<IF:$<TARGET_EXISTS:ngtcp2::ngtcp2_static>,ngtcp2::ngtcp2_static,ngtcp2::core>"
    MODULES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/Findngtcp2core.cmake"
    SOURCES
        src/http3/http3_connection.cpp
        src/http3/http3_control_extension.cpp
        src/http3/http3_fingerprint.cpp
        src/http3/http3_inbound.cpp
        src/http3/http3_raw_header_inspector.cpp
        src/http3/http3_submit.cpp

        src/quic/http3_quic_connection.cpp
        src/quic/http3_quic_packet.cpp
        src/quic/http3_quic_path.cpp
    PUBLIC_HEADERS
        include/ruvia/http3_connection.h
        include/ruvia/http3_observation.h
        include/ruvia/http3_quic_connection.h
        include/ruvia/quic_types.h
        include/ruvia/detail/http3_quic_output_access.h
)
