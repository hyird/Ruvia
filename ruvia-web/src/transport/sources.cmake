ruvia_sources(ruvia-web
    src/transport/dns/client_happy_eyeballs.cpp
    src/transport/dns/dns_resolver.cpp

    src/transport/tcp/asio_ip_endpoint.cpp
    src/transport/tcp/client_tcp_transport.cpp
    src/transport/tcp/server_socket_stream.cpp
    src/transport/tcp/tcp_client.cpp

    src/transport/tls/client_tls.cpp
    src/transport/tls/tls.cpp
    src/transport/tls/tls_server.cpp
    NO_PCH
        src/transport/tls/tls_client_hello.cpp
)

if(RUVIA_ENABLE_HTTP3)
    ruvia_sources(ruvia-web
        src/transport/quic/http3_quic_tls.cpp
        NO_PCH
            src/transport/quic/quic_connection_id.cpp
    )
endif()

if(RUVIA_ENABLE_HTTP3 AND NOT WIN32)
    if(APPLE)
        # Select IPV6_RECVPKTINFO and IPV6_PKTINFO before Asio includes netinet/in.h in the PCH.
        target_compile_definitions(ruvia-web PRIVATE __APPLE_USE_RFC_3542)
    endif()
    ruvia_sources(ruvia-web
        src/transport/quic/http3_udp_socket.cpp
    )
endif()
