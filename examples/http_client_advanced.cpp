// Standalone HTTP/1 and HTTP/2 client: streaming uploads, trailers, body readers,
// interim heads, redirects, push, advertisements, and retained result budgets.
// First run ruvia_example_http_features, then this executable with 1 or 2.
// RUVIA_CLIENT_TLS=true selects TLS on localhost:8444 instead of HTTP on port 8093.
// Set RUVIA_TLS_CA to trust the example server certificate.

#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <tl/expected.hpp>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_redirect.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/middleware.h"
#include "ruvia/worker_pool.h"
namespace ruvia::examples::http_client_advanced_example {

template <typename t_type>
[[nodiscard]] t_type unwrap_client(tl::expected<t_type, ruvia::http_client_failure> result) {
    if (!result) {
        const auto& err = result.error();
        throw ruvia::http_client_error(err.code(), err.message(), err.status(), err.connection_info(), err.request_written(), err.redirect_hops());
    }
    return std::move(*result);
}

inline void check_client(tl::expected<void, ruvia::http_client_failure> result) {
    if (!result) {
        const auto& err = result.error();
        throw ruvia::http_client_error(err.code(), err.message(), err.status(), err.connection_info(), err.request_written(), err.redirect_hops());
    }
}

ruvia::task<void> follow_redirect(const ruvia::http_executor& origin) {
    std::string target("/features/redirect");
    for (unsigned hop = 0; hop != 4; ++hop) {
        // Disable the fluent client's automatic redirects to inspect each hop.
        auto response = unwrap_client(co_await origin.get(target).redirects(0).send());
        if (!ruvia::is_http_redirect_status(response.status())) {
            const auto bytes_value = unwrap_client(co_await response.bytes());
            auto fields = std::move(response).take_headers();
            std::cout << "redirected bytes=" << bytes_value.size() << " fields=" << fields.size() << '\n';
            co_return;
        }
        // A repeated Location cannot be recovered interoperably (RFC 9110 section 10.2.2).
        const auto location = response.unique_header("location");
        if (location.status_ != ruvia::unique_lookup_status::found) {
            throw std::runtime_error("redirect needs exactly one Location");
        }
        auto destination = ruvia::resolve_http_client_redirect_target(origin.origin(), {.current_target_ = target, .location_ = location.value_});
        if (!destination || destination->cross_origin()) {
            // Origins are fixed at startup. Following another origin requires
            // a preconfigured client and stripping origin-specific credentials.
            throw std::runtime_error("this example only follows same-origin redirects");
        }
        target = std::move(*destination).take_target();
        // Drain the old response before reusing its HTTP/1 connection. Abandoning
        // a partially consumed HTTP/1 response closes that connection instead.
        while (unwrap_client(co_await response.body().read())) {
        }
    }
    throw std::runtime_error("redirect hop limit exceeded");
}

ruvia::task<ruvia::http_client_response_bytes> exercise(ruvia::event_loop_ref loop, ruvia::http_client_config config) {
    // Construction performs no I/O. A client owns one fixed origin and binds
    // to this loop; its first request lazily establishes the connection.
    ruvia::http_client client(loop, config, {.result_budget_ = {.max_retained_bytes_ = 1024 * 1024, .max_in_flight_bytes_ = 4 * 1024 * 1024}});
    std::optional<ruvia::http_client_response_bytes> retained;
    std::exception_ptr failure;
    try {
        auto origin = client.executor();
        auto bounded = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        {
            const std::array<ruvia::http_header_view, 1> headers{{
                {"content-type", "application/octet-stream"},
            }};
            // With no content_length, HTTP/1 uses chunked transfer coding;
            // HTTP/2 carries the same body and trailers in DATA and HEADERS.
            // A 100-continue expectation lets a peer reject the head first.
            std::cout << "upload\n";
            auto exchange_value = unwrap_client(co_await bounded.post("/features/upload").append_headers(headers).upload({.expectation_ = ruvia::http_client_request_expectation::continue_, .max_chunk_bytes_ = 1024}));
            check_client(co_await exchange_value.body().write("hello "));
            check_client(co_await exchange_value.body().write("world!"));
            const std::array<ruvia::http_header_view, 1> trailers{{{"X-Upload-Complete", "yes"}}};
            check_client(co_await exchange_value.body().finish(trailers));
            auto response = unwrap_client(co_await exchange_value.response());
            while (const auto text = unwrap_client(co_await response.body().read_text())) {
                // Each view expires at the next body operation. Do not retain
                // it or assume an entire UTF-8 character is in one chunk.
                std::cout << *text;
            }
        }
        {
            std::cout << "informational response and push\n";
            auto response = unwrap_client(co_await bounded.get("/features/info").send());
            std::cout << "interim heads=" << response.informational_responses().size() << '\n';
            if (response.protocol_version() == ruvia::http_protocol_version::http2) {
                check_client(response.reprioritize({.urgency_ = 1, .incremental_ = true}));
            }
            while (unwrap_client(co_await response.body().read())) {
            }
            while (auto push = origin.next_push()) {
                std::cout << "push=" << push->request().target_ << '\n';
                auto pushed = unwrap_client(co_await push->response());
                auto content = unwrap_client(co_await pushed.bytes(4096));
                std::cout << "pushed bytes=" << content.bytes().size() << '\n';
            }
            while (auto advertisement = origin.next_advertisement()) {
                std::cout << "advertisement: origins=" << (advertisement->origins() != nullptr) << " alt-svc=" << (advertisement->alternative_service() != nullptr) << '\n';
            }
        }
        co_await follow_redirect(origin);
        {
            auto response = unwrap_client(co_await bounded.get("/features/safe").send());
            while (unwrap_client(co_await response.body().read())) {
            }
        }
        {
            auto response = unwrap_client(co_await bounded.get("/features/download").send());
            // read(), read_text(), bytes(), json(), and pipe_to() consume ONE linear body
            // reader. bytes() collects only its unread remainder, with both
            // a per-call limit and a total retained-result budget.
            retained.emplace(unwrap_client(co_await response.bytes(4096)));
            if (response.trailer("X-Example-Complete") != "yes") {
                throw std::runtime_error("missing response trailer");
            }
        }
        std::cout << "completed requests=" << origin.stats().completed_requests_ << '\n';
    } catch (...) {
        failure = std::current_exception();
    }
    // Response metadata, pushes, advertisements, and borrowed chunks must be
    // destroyed on this loop. http_client_response_bytes is the owned exception:
    // it can survive the client and the loop and can cross threads.
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
    co_return std::move(*retained);
}

}  // namespace ruvia::examples::http_client_advanced_example

int main(int argc, char** argv) {
    using ruvia::examples::http_client_advanced_example::exercise;
    try {
        std::cout << std::unitbuf;
        const std::string_view protocol = argc > 1 ? argv[1] : "1";
        if (protocol != "1" && protocol != "2") {
            throw std::invalid_argument("usage: ruvia_example_http_client_advanced [1|2]");
        }
        const example::environment env;
        const bool tls = env.get<bool>("RUVIA_CLIENT_TLS").value_or(false);
        ruvia::http_client_config config{
            .base_url_ = tls ? "https://localhost:8444" : "http://localhost:8093",
            .versions_ = protocol == "2" ? ruvia::http_client_versions{.http1_ = false} : ruvia::http_client_versions{.http2_ = false},
            .advertisements_ = {.receive_origins_ = tls, .receive_alternative_services_ = tls},
            .push_ = {.enabled_ = true},
            .tls_ = {.ca_file_ = env.path("RUVIA_TLS_CA")},
            .received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send,
        };
        ruvia::worker_pool loops({.loop_count_ = 1});
        loops.start();
        auto done = loops.loop(0).submit(exercise(loops.loop(0), std::move(config))).take_value();
        auto body = std::move(done).take_value();
        loops.request_stop();
        loops.join();
        const auto bytes_value = body.bytes();
        std::cout.write(reinterpret_cast<const char*>(bytes_value.data()), static_cast<std::streamsize>(bytes_value.size()));
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
