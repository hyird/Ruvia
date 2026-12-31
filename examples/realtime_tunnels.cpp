// WebSocket (server & client) and HTTP/1 + HTTP/2 CONNECT / CONNECT-UDP tunnels.
// Default (server on 127.0.0.1:8084; optional TLS on 8445 via RUVIA_TLS_CERT/KEY):
//   ws://127.0.0.1:8084/ws/echo, /ws/chat (Sec-WebSocket-Protocol: chat.v1), /ws/ticker
//   CONNECT echo.example:443 (byte echo) and CONNECT-UDP /udp/:host/:port (RFC 9298)
// Client mode: ruvia_example_realtime_tunnels --client [1|2]
//   Connects to ws://localhost:8084/ws/echo (or wss://localhost:8445 with RUVIA_CLIENT_TLS=true).

#include <chrono>
#include <exception>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/http_client.h"
#include "ruvia/middleware.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"

namespace ruvia::examples::realtime_tunnels_example {

class realtime_controller final {
public:
    ruvia::task<ruvia::http_response> health(ruvia::buffered_context&) {
        co_return ruvia::response::text("ready\n");
    }

    ruvia::task<void> ws_echo(ruvia::upgraded_context&, ruvia::websocket& ws) {
        while (auto message = co_await ws.read()) {
            if (!*message) {
                break;
            }
            if (!(co_await ws.send_borrowed(**message))) {
                co_return;
            }
        }
    }

    ruvia::task<void> ws_chat(ruvia::upgraded_context&, ruvia::websocket& ws) {
        if (!(co_await ws.text("welcome"))) {
            co_return;
        }
        while (auto message = co_await ws.read()) {
            if (!*message) {
                break;
            }
            if ((*message)->is_text()) {
                if (!(co_await ws.send_borrowed(**message))) {
                    co_return;
                }
            }
        }
        (void)co_await ws.close({.code_ = ruvia::websocket_close_status::normal_closure, .reason_ = "bye"});
    }

    ruvia::task<void> ws_ticker(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        ruvia::task_group readers(c.worker());
        readers.spawn(drain_ws(ws));
        std::exception_ptr failure;
        try {
            for (int tick = 0; tick < 5; ++tick) {
                if (!(co_await ws.text("tick"))) {
                    break;
                }
                (void)co_await ruvia::sleep_for(c.worker(), std::chrono::seconds(1));
            }
            (void)co_await ws.close({.code_ = ruvia::websocket_close_code(4001), .reason_ = "subscription ended"});
        } catch (...) {
            failure = std::current_exception();
            ws.abort();
        }
        co_await readers.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
    }

    ruvia::task<void> tunnel_bytes(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
        while (auto chunk = co_await tunnel.read()) {
            if (!*chunk) {
                break;
            }
            if (!(co_await tunnel.write(**chunk))) {
                co_return;
            }
        }
        (void)co_await tunnel.finish();
    }

    ruvia::task<void> tunnel_udp(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
        auto stream = tunnel.udp();
        while (auto packet = co_await stream.read()) {
            if (!*packet) {
                break;
            }
            if (!(co_await stream.write((*packet)->bytes()))) {
                co_return;
            }
        }
        (void)co_await stream.finish();
    }

private:
    static ruvia::task<void> drain_ws(ruvia::websocket& ws) {
        for (;;) {
            const auto msg = co_await ws.read({.timeout_ = std::chrono::seconds(30)});
            if (!msg) {
                if (msg.error() != std::errc::timed_out) {
                    co_return;
                }
                continue;
            }
            if (!*msg) {
                co_return;
            }
        }
    }
};

void realtime_routes(ruvia::routes& r) {
    auto chat_options = ruvia::websocket_route_config{
        .subprotocols_ = {"chat.v1"},
        .require_subprotocol_ = true,
        .lifecycle_ = {
            .heartbeat_ = {.ping_interval_ = std::chrono::seconds(30), .pong_timeout_ = std::chrono::seconds(10)},
            .close_handshake_timeout_ = std::chrono::seconds(5),
        },
    };
    const ruvia::http_tunnel_route_config tunnel_options{.peer_transport_fin_timeout_ = std::chrono::seconds(2), .datagrams_ = true};
    r.get("/health", &realtime_controller::health);
    r.websocket("/ws/echo", &realtime_controller::ws_echo);
    r.websocket("/ws/chat", &realtime_controller::ws_chat, std::move(chat_options));
    r.websocket("/ws/ticker", &realtime_controller::ws_ticker);
    r.connect("echo.example:443", &realtime_controller::tunnel_bytes);
    r.connect_protocol("connect-udp", "/udp/:host/:port", &realtime_controller::tunnel_udp, tunnel_options);
}

ruvia::task<void> run_ws_client(ruvia::worker_ref worker, ruvia::http_client_config config) {
    ruvia::http_client client(worker, config);
    std::exception_ptr failure;
    try {
        auto peer_result = co_await client.executor().websocket("/ws/echo").connect();
        if (!peer_result) {
            const auto& err = peer_result.error();
            throw std::system_error(err.code(), std::string(err.message()));
        }
        auto& peer = *peer_result;
        if (const auto res = co_await peer.text("hello", {}, {.timeout_ = std::chrono::seconds(5)}); !res) {
            throw std::system_error(res.error(), "websocket text write failed");
        }
        auto text = co_await peer.read({.timeout_ = std::chrono::seconds(5)});
        if (!text || !*text || !(*text)->is_text() || (*text)->text() != "hello") {
            throw std::runtime_error("unexpected text echo");
        }
        std::cout << "text=" << (*text)->text() << '\n';
        if (const auto res = co_await peer.binary(std::as_bytes(std::span(std::string_view("\0\1\2", 3)))); !res) {
            throw std::system_error(res.error(), "websocket binary write failed");
        }
        auto binary = co_await peer.read();
        if (!binary || !*binary || !(*binary)->is_binary() || (*binary)->text() != std::string_view("\0\1\2", 3)) {
            throw std::runtime_error("unexpected binary echo");
        }
        std::cout << "binary bytes=" << (*binary)->bytes().size() << '\n';
        if (const auto res = co_await peer.ping("alive"); !res) {
            throw std::system_error(res.error(), "websocket ping failed");
        }
        if (const auto res = co_await peer.close({.code_ = ruvia::websocket_close_status::normal_closure, .reason_ = "example complete"}); !res) {
            throw std::system_error(res.error(), "websocket close failed");
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace ruvia::examples::realtime_tunnels_example

int main(int argc, char** argv) {
    using namespace ruvia::examples::realtime_tunnels_example;
    try {
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());

        if (argc >= 2 && std::string_view(argv[1]) == "--client") {
            const std::string_view protocol = argc > 2 ? argv[2] : "1";
            if (argc > 3 || (protocol != "1" && protocol != "2")) {
                throw std::invalid_argument("usage: ruvia_example_realtime_tunnels [--client [1|2]]");
            }
            const bool tls = env.get<bool>("RUVIA_CLIENT_TLS").value_or(false);
            ruvia::http_client_config config{.base_url_ = tls ? "https://localhost:8445" : "http://localhost:8084", .read_timeout_ = std::chrono::seconds(5), .request_timeout_ = std::chrono::seconds(5), .versions_ = protocol == "2" ? ruvia::http_client_versions{.http1_ = false} : ruvia::http_client_versions{.http2_ = false}};
            if (auto ca = env.path("RUVIA_TLS_CA")) {
                config.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = std::move(*ca)};
            }
            ruvia::worker_pool workers({.worker_count_ = 1});
            workers.start();
            std::move(workers.worker(0).submit(run_ws_client(workers.worker(0), std::move(config))).take_value()).take_value();
            workers.request_stop();
            workers.join();
            return 0;
        }
        if (argc != 1) {
            throw std::invalid_argument("usage: ruvia_example_realtime_tunnels [--client [1|2]]");
        }

        ruvia::listen_config listener{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8084}};
        if (auto identity = env.identity("RUVIA_TLS_CERT", "RUVIA_TLS_KEY")) {
            listener.service_ = ruvia::mixed_http_service{.http_port_ = 8084, .https_ = {.port_ = 8445, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = std::move(*identity)}}}}};
        }
        app.routes(realtime_routes)
            .set_workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .set_server_config({.max_websocket_message_bytes_ = 16 * 1024 * 1024})
            .append_listener(std::move(listener))
            .set_callbacks({.connection_failure_ = [](const ruvia::connection_failure_record& record) noexcept {
            try {
                std::cerr << "connection failed: " << ruvia::exception_text(record.exception()) << '\n';
            } catch (...) {
                std::cerr << "connection failed\n";
            }
        }}).run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
