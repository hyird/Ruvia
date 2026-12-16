// Outbound HTTP client usage from a Ruvia controller.
// First run ruvia_example_http_features (localhost:8093), then this gateway
// (localhost:8099). POST /api/forward or GET /api/forward-stream.
// RUVIA_UPSTREAM_HOST/PORT override the fixed upstream; RUVIA_UPSTREAM_TLS=true
// enables HTTPS and RUVIA_TLS_CA selects a custom CA file. Verification stays on.
// One configured pool per worker is reused across requests. The handle borrows
// that pool and must not escape its worker; retained bytes have their own owner.

#include "ruvia/http_client.h"

#include <array>
#include <chrono>
#include <exception>
#include <iostream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
#include "ruvia/streaming.h"
namespace {

struct upstream_failure final {
    ruvia::http_status_code status_;
    std::string_view message_;
};

// Transport errors can name the upstream host, port, TLS details or OS text,
// so they stay in the server log and clients get a fixed message. Production
// code should enqueue the record to a bounded logger instead of blocking here.
upstream_failure report_upstream_failure(const ruvia::http_client_failure& failure) {
    std::cerr << "upstream request failed: " << failure.message() << '\n';
    if (failure.code() == std::make_error_code(std::errc::timed_out)) {
        return {.status_ = ruvia::http_status::gateway_timeout, .message_ = "upstream timeout"};
    }
    return {.status_ = ruvia::http_status::bad_gateway, .message_ = "upstream unavailable"};
}

}  // namespace

class gateway_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/api")

    RUVIA_ROUTES_BEGIN(gateway_controller)
    RUVIA_POST("/forward", forward);
    RUVIA_GET("/forward-stream", forward_stream);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> forward(ruvia::context& c) {
        const auto incoming_body = co_await c.read_body_bytes_view();
        auto client = c.http_client();

        std::array<ruvia::http_header_view, 2> headers{};
        std::size_t header_count = 0;
        headers[header_count++] = {
            "content-type",
            c.request().header("content-type").value_or("application/octet-stream"),
        };
        if (const auto authorization = c.request().header("authorization")) {
            headers[header_count++] = {"authorization", *authorization};
        }
        auto operation = client
                             .with_options({.timeout_ = std::chrono::seconds(5)})
                             .post("/features/upload")
                             .append_headers(std::span(headers).first(header_count))
                             .body(incoming_body)
                             .send();
        auto response = co_await std::move(operation);
        if (!response) {
            const auto failure = report_upstream_failure(response.error());
            co_return c.error_response({.status_ = failure.status_, .code_ = "upstream_error", .message_ = failure.message_});
        }
        // Do not pick one of several upstream Content-Type lines (RFC 9110 section 5.3).
        const auto content_type = response->unique_header("content-type");
        if (content_type.status_ == ruvia::unique_lookup_status::repeated) {
            co_return c.error_response({.status_ = ruvia::http_status::bad_gateway, .code_ = "upstream_error", .message_ = "upstream sent repeated Content-Type"});
        }
        // Forward one validated upstream Content-Type with the upstream status.
        std::array<ruvia::http_header_view, 1> forwarded{};
        std::size_t forwarded_count = 0;
        if (content_type.status_ == ruvia::unique_lookup_status::found) {
            forwarded[forwarded_count++] = {"content-type", content_type.value_};
        }
        // bytes() also reserves against this client pool's retained-result budget.
        auto body = co_await response->bytes();
        if (!body) {
            const auto failure = report_upstream_failure(body.error());
            co_return c.error_response({.status_ = failure.status_, .code_ = "upstream_error", .message_ = failure.message_});
        }
        co_return c.response_body(body->bytes(), {.status_ = response->status(), .headers_ = std::span(forwarded).first(forwarded_count)});
    }

    ruvia::task<void> forward_stream(ruvia::context& c) {
        auto client = c.http_client();
        std::array<ruvia::http_header_view, 1> headers{};
        std::size_t header_count = 0;
        if (const auto authorization = c.request().header("authorization")) {
            headers[header_count++] = {"authorization", *authorization};
        }
        // Only a failure before the stream starts can still become an error
        // response. Once pipe_to has sent the head, an upstream failure must
        // propagate so the server aborts the stream instead of ending a 200
        // whose body is silently truncated.
        auto response = co_await client.get("/features/download").append_headers(std::span(headers).first(header_count)).send();
        if (!response) {
            const auto failure = report_upstream_failure(response.error());
            if (co_await c.stream_text({.status_ = failure.status_}).commit() == ruvia::stream_commit_result::body) {
                co_await c.stream().write(failure.message_);
            }
            co_return;
        }
        const auto piped = co_await response->pipe_to(c);
        if (!piped) {
            const auto& error = piped.error();
            const auto failure = report_upstream_failure(error);
            if (!c.committed()) {
                if (co_await c.stream_text({.status_ = failure.status_}).commit() == ruvia::stream_commit_result::body) {
                    co_await c.stream().write(failure.message_);
                }
                co_return;
            }
            throw ruvia::http_client_error(error.code(), error.message(), error.status(), error.connection_info(), error.request_written(), error.redirect_hops());
        }
    }
};

int main() {
    try {
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());
        const bool tls = env.get<bool>("RUVIA_UPSTREAM_TLS").value_or(false);
        const std::string_view host = env.get("RUVIA_UPSTREAM_HOST").value_or("localhost");
        std::string base_url(tls ? "https://" : "http://");
        const bool ipv6 = host.find(':') != std::string_view::npos;
        if (ipv6) {
            base_url.push_back('[');
        }
        base_url.append(host);
        if (ipv6) {
            base_url.push_back(']');
        }
        base_url.push_back(':');
        ruvia::append_decimal(base_url, env.get<std::uint16_t>("RUVIA_UPSTREAM_PORT").value_or(tls ? 8444 : 8093));
        app.append_listener({.address_ = "0.0.0.0", .http_ = 8099})
            .set_workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .register_http_client({
                .base_url_ = base_url,
                .connection_limits_ = {.max_open_ = 16, .max_idle_http1_ = 8, .max_idle_multiplexed_ = 2},
                .tls_ = {.ca_file_ = env.path("RUVIA_TLS_CA")},
            })
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
