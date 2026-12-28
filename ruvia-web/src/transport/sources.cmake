ruvia_feature(WEB
    SOURCES
        src/transport/dns/client_happy_eyeballs.cpp
        src/transport/dns/dns_resolver.cpp

        src/transport/tcp/asio_ip_endpoint.cpp
        src/transport/tcp/client_tcp_transport.cpp
        src/transport/tcp/server_socket_stream.cpp
        src/transport/tcp/tcp_client.cpp

        src/transport/tls/client_tls.cpp
        src/transport/tls/posix_tls_stream.cpp
        src/transport/tls/tls.cpp
        src/transport/tls/tls_server.cpp
    NO_PCH
        src/transport/tls/tls_client_hello.cpp
)
