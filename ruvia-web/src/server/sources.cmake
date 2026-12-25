ruvia_feature(WEB
    SOURCES
        src/server/http_server.cpp
        src/server/http_server_group.cpp
        src/server/http_server_worker.cpp
        src/server/server_options.cpp

        src/server/connection/connection_scanner.cpp
        src/server/connection/server_connection.cpp
        src/server/connection/worker_connections.cpp

        src/server/http1/http1_body_reader.cpp
        src/server/http1/http1_request_dispatch.cpp
        src/server/http1/http1_response_writer.cpp
        src/server/http1/http1_server_session.cpp

        src/server/listener/server_listener.cpp
        src/server/listener/windows_acceptor.cpp
    NO_PCH
        src/server/listener/native_listener_socket.cpp
)
