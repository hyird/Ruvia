ruvia_feature(WEB
    SOURCES
        src/client/exchange/http_client.cpp
        src/client/exchange/http_client_execution.cpp
        src/client/exchange/http_client_request.cpp
        src/client/exchange/http_client_upload_tunnel.cpp
        src/client/exchange/http_client_websocket.cpp

        src/client/http1/http1_client_exchange.cpp

        src/client/pool/http_client_advertisement.cpp
        src/client/pool/http_client_config_storage.cpp
        src/client/pool/http_client_connection.cpp
        src/client/pool/http_client_dns.cpp
        src/client/pool/http_client_pool.cpp

        src/client/response/http_client_context_pipe.cpp
        src/client/response/http_client_response.cpp
    NO_PCH
        src/client/exchange/http_client_deadlines.cpp

        src/client/response/http_client_response_state.cpp
)
