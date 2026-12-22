ruvia_sources(ruvia-web
    src/server/http_server.cpp
    src/server/http_server_group.cpp
    src/server/http_server_worker.cpp
    src/server/server_options.cpp

    src/server/connection/connection_scanner.cpp
    src/server/connection/server_connection.cpp
    src/server/connection/worker_connections.cpp

    src/server/http1/http1_body_reader.cpp
    src/server/http1/http1_response_writer.cpp
    src/server/http1/http1_server_session.cpp

    src/server/listener/server_listener.cpp
    src/server/listener/windows_acceptor.cpp
    NO_PCH
        src/server/listener/native_listener_socket.cpp
)

if(RUVIA_ENABLE_HTTP2)
    ruvia_sources(ruvia-web
        src/server/http2/http2_session.cpp
        src/server/http2/http2_stream_io.cpp
    )
endif()

if(RUVIA_ENABLE_HTTP3)
    ruvia_sources(ruvia-web
        src/server/http3/http3_endpoint.cpp
        src/server/http3/http3_session.cpp
        src/server/http3/http3_stream_io.cpp
        src/server/http3/http3_worker_directory.cpp
    )
endif()

if(RUVIA_ENABLE_HTTP2 OR RUVIA_ENABLE_HTTP3)
    ruvia_sources(ruvia-web
        src/server/multiplexed/multiplexed_session.cpp
    )
endif()
