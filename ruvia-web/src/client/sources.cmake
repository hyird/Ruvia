ruvia_sources(ruvia-web
    src/client/exchange/http_client.cpp
    src/client/exchange/http_client_request.cpp
    src/client/exchange/http_client_upload_tunnel.cpp
    src/client/exchange/http_client_websocket.cpp

    src/client/http1/http1_client_exchange.cpp

    src/client/pool/http_client_advertisement.cpp
    src/client/pool/http_client_connection.cpp
    src/client/pool/http_client_dns.cpp
    src/client/pool/http_client_pool.cpp

    src/client/response/http_client_context_pipe.cpp
    src/client/response/http_client_response.cpp
    NO_PCH
        src/client/exchange/http_client_deadlines.cpp

        src/client/response/http_client_response_state.cpp
)

if(RUVIA_ENABLE_HTTP2)
    ruvia_sources(ruvia-web
        src/client/http2/http2_client_exchange.cpp
        src/client/http2/http2_client_push.cpp
        src/client/http2/http2_client_session.cpp
    )
endif()

if(RUVIA_ENABLE_HTTP3)
    ruvia_sources(ruvia-web
        src/client/http3/http3_client_connection.cpp
        src/client/http3/http3_client_endpoint_race.cpp
        src/client/http3/http3_client_session.cpp
        src/client/http3/http3_client_tls.cpp
        NO_PCH
            src/client/pool/http_client_alt_svc.cpp
    )
endif()

if(RUVIA_ENABLE_HTTP2 OR RUVIA_ENABLE_HTTP3)
    ruvia_sources(ruvia-web
        src/client/exchange/http_client_multiplexed.cpp
    )
endif()
