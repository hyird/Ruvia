// HTTP/1, HTTP/2 and HTTP/3 server features through the Web API.
// Run ruvia_example_http_features, then query it with any HTTP/1.1, HTTP/2 or HTTP/3 client.
// Plain HTTP listens on 127.0.0.1:8093 and accepts HTTP/2 prior knowledge.
// Set RUVIA_TLS_CERT and RUVIA_TLS_KEY to enable HTTPS and HTTP/3 on port 8444;
// the certificate must cover localhost.

#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
#include "ruvia/streaming.h"
namespace ruvia::examples::http_features_example {

class feature_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/features")
    RUVIA_ROUTES_BEGIN(feature_controller)
    RUVIA_GET("/info", info);
    RUVIA_GET("/asset", asset);
    RUVIA_GET("/safe", safe);
    RUVIA_GET("/redirect", redirect);
    RUVIA_GET("/download", download);
    RUVIA_POST("/upload", upload, ruvia::stream_body, ruvia::body_limit<1024 * 1024>);
    RUVIA_GET_WS("/ws", websocket);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> info(ruvia::context& c) {
        const auto connection = c.connection();
        const std::array<ruvia::http_header_view, 1> hints{{
            {"link", "</features/asset>; rel=preload; as=style"},
        }};
        // An interim head is separate from the final response. The Web API
        // copies its input, but the operation must still finish in this request.
        co_await c.inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints, hints));
        const auto protocol = c.request().protocol_version();
        if ((protocol == ruvia::http_protocol_version::http2 || protocol == ruvia::http_protocol_version::http3) && connection.tls()) {
            // Advertisements never change the client's trusted origin.
            const std::array<std::string_view, 1> origins{"https://localhost:8444"};
            c.advertise_origins(origins);
            if (protocol == ruvia::http_protocol_version::http2) {
                c.advertise_alternative_service("h2=\":8444\"; ma=60");
            }
        }
        std::array<ruvia::http_header_view, 1> push_header{};
        std::size_t push_header_count = 0;
        if (protocol == ruvia::http_protocol_version::http2) {
            // Peer settings or capacity can decline push; the asset remains
            // available through an ordinary request.
            const bool pushed = c.push({
                .scheme_ = connection.tls() ? "https" : "http",
                .authority_ = c.request().header("host").value_or(connection.tls() ? "localhost:8444" : "localhost:8093"),
                .target_ = "/features/asset",
            });
            push_header[push_header_count++] = {"X-Push-Accepted", pushed ? "yes" : "no"};
        }
        co_return c.text("interim responses, priorities, advertisements, and push\n",
            {.headers_ = std::span(push_header).first(push_header_count), .priority_ = ruvia::http_priority_fields{.urgency_ = 2, .incremental_ = true}});
    }

    ruvia::task<ruvia::http_response> asset(ruvia::context& c) {
        const std::array headers{ruvia::http_header_view{"content-type", "text/css"}};
        co_return c.body(ruvia::static_text("body { color: #234; }\n"), {.headers_ = headers});
    }

    ruvia::task<ruvia::http_response> safe(ruvia::context& c) {
        co_return c.text("read-only resource\n");
    }

    ruvia::task<ruvia::http_response> redirect(ruvia::context& c) {
        co_return c.redirect({.location_ = "/features/safe", .status_ = ruvia::http_status::see_other});
    }

    ruvia::task<void> download(ruvia::context& c) {
        const std::array headers{ruvia::http_header_view{"Trailer", "X-Example-Complete"}};
        auto& output = c.stream_text({.headers_ = headers});
        if (co_await output.commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        co_await output.write("first\n");
        // Await each write for bounded backpressure. No subsequent header or
        // cookie mutation is allowed once the first write publishes the head.
        co_await output.write("second\n");
        const std::array<ruvia::http_header_view, 1> trailers{{{"X-Example-Complete", "yes"}}};
        co_await output.finish(trailers);
    }

    ruvia::task<ruvia::http_response> upload(ruvia::context& c) {
        std::size_t bytes_value = 0;
        auto& body = c.request_body();
        while (const auto chunk = co_await body.read()) {
            bytes_value += chunk->size();
        }
        // Request trailers are available only after the request body reaches EOF.
        std::string result_value;
        result_value.append("uploaded=").append(std::to_string(bytes_value));
        result_value.append(" trailers=").append(std::to_string(c.trailers().size()));
        result_value.push_back('\n');
        co_return c.text(std::move(result_value));
    }

    ruvia::task<void> websocket(ruvia::context& c) {
        auto& socket = c.websocket();
        while (auto message = co_await socket.read()) {
            // Borrow the payload for the echo; send() holds the read lane until
            // the frame is written, so the next read cannot replace it early.
            co_await socket.send(std::move(*message));
        }
    }
};

}  // namespace ruvia::examples::http_features_example

int main() {
    try {
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env_value(&app.env());
        ruvia::listen_config listener_value{.address_ = "127.0.0.1", .http_ = 8093};
        const auto certificate = env_value.get("RUVIA_TLS_CERT");
        const auto key = env_value.get("RUVIA_TLS_KEY");
        if (certificate.has_value() != key.has_value()) {
            throw std::invalid_argument("set both RUVIA_TLS_CERT and RUVIA_TLS_KEY");
        }
        if (certificate && key) {
            listener_value.https_ = 8444;
#if defined(RUVIA_ENABLE_HTTP3)
            listener_value.http3_ = 8444;
#endif
            listener_value.tls_.identities_ = ruvia::tls_fixed_identities{
                .primary_ = {
                    .certificate_chain_file_ = std::filesystem::path(*certificate),
                    .private_key_file_ = std::filesystem::path(*key),
                },
            };
        }
        app.workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install}).server({.compression_ = ruvia::compression_config{.min_bytes_ = 16}}).listen(std::move(listener_value)).run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
