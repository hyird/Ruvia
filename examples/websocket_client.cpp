// Owning WebSocket session from the fluent HTTP client over HTTP/1 or HTTP/2.
// First run ruvia_example_http_features, then this executable with 1 or 2.
// Connects to localhost:8093; RUVIA_CLIENT_TLS=true selects TLS on port 8444.
// Set RUVIA_TLS_CA to trust the local CA. Expected output: text=hello,
// binary bytes=3, then a clean close.

#include <chrono>
#include <exception>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/http_client.h"
#include "ruvia/middleware.h"
#include "ruvia/worker_pool.h"
namespace ruvia::examples::websocket_client_example {

ruvia::task<void> exchange(ruvia::event_loop_ref loop, ruvia::http_client_config config) {
    ruvia::http_client client(loop, config);
    std::exception_ptr failure;
    try {
        auto peer_result = co_await client.executor().websocket("/features/ws").connect();
        if (!peer_result) {
            const auto& err = peer_result.error();
            throw ruvia::http_client_error(err.code(), err.message(), err.status(), err.connection_info(), err.request_written(), err.redirect_hops());
        }
        auto& peer = *peer_result;
        // The owning session and each received payload stay on this owner loop.
        co_await peer.text("hello", {}, {.timeout_ = std::chrono::seconds(5)});
        auto text = co_await peer.read({.timeout_ = std::chrono::seconds(5)});
        if (!text || !text->is_text() || text->text() != "hello") {
            throw std::runtime_error("unexpected text echo");
        }
        std::cout << "text=" << text->text() << '\n';
        co_await peer.binary(std::as_bytes(std::span(std::string_view("\0\1\2", 3))));
        auto binary = co_await peer.read();
        if (!binary || !binary->is_binary() || binary->text() != std::string_view("\0\1\2", 3)) {
            throw std::runtime_error("unexpected binary echo");
        }
        std::cout << "binary bytes=" << binary->bytes().size() << '\n';
        // Control frames are handled by the client driver. close() claims only
        // the write lane: a read still pending here would end with nullopt.
        co_await peer.ping("alive");
        co_await peer.close({.code_ = ruvia::websocket_close_status::normal_closure, .reason_ = "example complete"});
    } catch (...) {
        failure = std::current_exception();
    }
    // Cancellation/abort only requests shutdown. Always await teardown on
    // both success and failure before destroying the client or retiring its loop.
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace ruvia::examples::websocket_client_example

int main(int argc, char** argv) {
    using ruvia::examples::websocket_client_example::exchange;
    try {
        const std::string_view protocol = argc > 1 ? argv[1] : "1";
        if (protocol != "1" && protocol != "2") {
            throw std::invalid_argument("usage: ruvia_example_websocket_client [1|2]");
        }
        const example::environment env;
        const bool tls = env.get<bool>("RUVIA_CLIENT_TLS").value_or(false);
        ruvia::http_client_config config{
            .base_url_ = tls ? "https://localhost:8444" : "http://localhost:8093",
            .read_timeout_ = std::chrono::seconds(5),
            .request_timeout_ = std::chrono::seconds(5),
            .versions_ = protocol == "2" ? ruvia::http_client_versions{.http1_ = false} : ruvia::http_client_versions{.http2_ = false},
            .tls_ = {.ca_file_ = env.path("RUVIA_TLS_CA")},
        };
        ruvia::worker_pool loops({.loop_count_ = 1});
        loops.start();
        auto done = loops.loop(0).submit(exchange(loops.loop(0), std::move(config))).take_value();
        std::move(done).take_value();
        loops.request_stop();
        loops.join();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
