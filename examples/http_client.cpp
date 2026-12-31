// Outbound HTTP client: controller gateway (default) and standalone HTTP/1 or
// HTTP/2 client exercising streaming uploads, 100-continue, trailers, interim
// heads, push, advertisements, manual redirects, and retained result budgets.
// Run ruvia_example_http_server (localhost:8080 or TLS 8444) first, then:
//   ruvia_example_http_client          -> gateway on 127.0.0.1:8099 (/api/forward, /api/forward-stream, /api/duplex)
//   ruvia_example_http_client 1 | 2    -> standalone HTTP/1.1 or HTTP/2 exercise

#include "ruvia/http_client.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <tl/expected.hpp>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http_client_redirect.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/middleware.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_pool.h"

namespace ruvia::examples::http_client_example {
using namespace ruvia;

std::pair<http_status_code, std::string_view> report_upstream_failure(const http_client_failure& failure) {
    std::cerr << "upstream request failed: " << failure.message() << '\n';
    if (failure.code() == std::make_error_code(std::errc::timed_out)) {
        return {http_status::gateway_timeout, "upstream timeout"};
    }
    return {http_status::bad_gateway, "upstream unavailable"};
}

[[noreturn]] void throw_client_error(const http_client_failure& err) {
    throw http_client_error(err.code(), err.message(), err.status(), err.connection_info(), err.request_written(), err.redirect_hops());
}

template <typename t_type>
[[nodiscard]] t_type unwrap_client(tl::expected<t_type, http_client_failure> result) {
    if (!result) {
        throw_client_error(result.error());
    }
    return std::move(*result);
}

void check_client(tl::expected<void, http_client_failure> result) {
    if (!result) {
        throw_client_error(result.error());
    }
}

task<void> write_stream_error(stream_context& c, const http_client_failure& err) {
    const auto [status, msg] = report_upstream_failure(err);
    if (auto writer = co_await c.response().stream_text({.status_ = status}).commit()) {
        co_await writer->write(msg);
    }
}

class gateway_controller final {
public:
    task<http_response> forward(buffered_context& c) {
        const auto incoming = co_await c.body().read_bytes();
        std::array<http_header_view, 2> headers{{{"content-type", c.request().header("content-type").value_or("application/octet-stream")}}};
        std::size_t n = 1;
        if (const auto auth = c.request().header("authorization")) {
            headers[n++] = {"authorization", *auth};
        }
        auto resp = co_await c.http_client().with_options({.timeout_ = std::chrono::seconds(5)}).post("/api/upload/raw").append_headers(std::span(headers).first(n)).body(incoming).send();
        if (!resp) {
            const auto [status, msg] = report_upstream_failure(resp.error());
            co_return response::error({.status_ = status, .code_ = "upstream_error", .message_ = msg});
        }
        const auto ct = resp->unique_header("content-type");
        if (ct.status_ == unique_lookup_status::repeated) {
            co_return response::error({.status_ = http_status::bad_gateway, .code_ = "upstream_error", .message_ = "repeated Content-Type"});
        }
        std::array<http_header_view, 1> out_headers{};
        std::size_t out_n = 0;
        if (ct.status_ == unique_lookup_status::found) {
            out_headers[out_n++] = {"content-type", ct.value_};
        }
        auto body = co_await resp->bytes();
        if (!body) {
            const auto [status, msg] = report_upstream_failure(body.error());
            co_return response::error({.status_ = status, .code_ = "upstream_error", .message_ = msg});
        }
        co_return response::body(body->bytes(), {.status_ = resp->status(), .headers_ = std::span(out_headers).first(out_n)});
    }

    task<void> duplex(stream_context& c) {
        // Forward only the fields allowed for this origin. The upstream can
        // reply before the request body has been uploaded in full.
        const auto type = c.request().header("content-type").value_or("application/octet-stream");
        const auto result = co_await c.http_client().post("/api/upload/raw").set_header("content-type", type).proxy_to(c, {}, {.timeout_ = std::chrono::seconds(5)});
        if (!result) {
            if (c.response().committed()) {
                throw_client_error(result.error());
            }
            co_await write_stream_error(c, result.error());
        }
    }

    task<void> forward_stream(stream_context& c) {
        auto resp = co_await c.http_client().get("/api/stream/chunks").send();
        if (!resp) {
            co_await write_stream_error(c, resp.error());
            co_return;
        }
        if (const auto piped = co_await resp->pipe_to(c); !piped) {
            if (!c.response().committed()) {
                co_await write_stream_error(c, piped.error());
                co_return;
            }
            throw_client_error(piped.error());
        }
    }
};

void gateway_routes(routes& r) {
    auto api = r.group("/api");
    api.post("/forward", &gateway_controller::forward);
    api.get("/forward-stream", &gateway_controller::forward_stream);
    api.post("/duplex", &gateway_controller::duplex);
}

task<void> follow_redirect(const http_executor& origin) {
    std::string target("/api/redirect");
    for (unsigned hop = 0; hop != 4; ++hop) {
        auto resp = unwrap_client(co_await origin.get(target).redirects(0).send());
        if (!is_http_redirect_status(resp.status())) {
            const auto bytes = unwrap_client(co_await resp.bytes());
            std::cout << "redirected bytes=" << bytes.size() << " fields=" << std::move(resp).take_headers().size() << '\n';
            co_return;
        }
        const auto loc = resp.unique_header("location");
        if (loc.status_ != unique_lookup_status::found) {
            throw std::runtime_error("redirect needs exactly one Location");
        }
        auto dest = resolve_http_client_redirect_target(origin.origin(), {.current_target_ = target, .location_ = loc.value_});
        if (!dest || dest->cross_origin()) {
            throw std::runtime_error("same-origin redirect required");
        }
        target = std::move(*dest).take_target();
        while (unwrap_client(co_await resp.body().read())) {
        }
    }
    throw std::runtime_error("redirect hop limit exceeded");
}

task<http_client_response_bytes> exercise_standalone(worker_ref worker, http_client_config config) {
    http_client client(worker, config, {.result_budget_ = {.max_retained_bytes_ = 1024 * 1024, .max_in_flight_bytes_ = 4 * 1024 * 1024}});
    std::optional<http_client_response_bytes> retained;
    std::exception_ptr failure;
    try {
        auto origin = client.executor();
        auto bounded = origin.with_options({.timeout_ = std::chrono::seconds(5)});
        {
            const std::array<http_header_view, 1> headers{{{"content-type", "application/octet-stream"}}};
            auto ex = unwrap_client(co_await bounded.post("/api/upload/raw").append_headers(headers).upload({.expectation_ = http_client_request_expectation::continue_, .max_chunk_bytes_ = 1024}));
            check_client(co_await ex.body().write("hello "));
            check_client(co_await ex.body().write("world!"));
            const std::array<http_header_view, 1> trailers{{{"X-Upload-Complete", "yes"}}};
            check_client(co_await ex.body().finish(trailers));
            auto resp = unwrap_client(co_await ex.response());
            while (const auto text = unwrap_client(co_await resp.body().read_text())) {
                std::cout << *text;
            }
        }
        {
            auto resp = unwrap_client(co_await bounded.get("/api/features/info").send());
            std::cout << "interim heads=" << resp.informational_responses().size() << '\n';
            if (resp.protocol_version() == http_protocol_version::http2) {
                check_client(resp.reprioritize({.urgency_ = 1, .incremental_ = true}));
            }
            while (unwrap_client(co_await resp.body().read())) {
            }
#if defined(RUVIA_ENABLE_HTTP2)
            while (auto push = origin.next_push()) {
                auto pushed = unwrap_client(co_await push->response());
                const auto content = unwrap_client(co_await pushed.bytes(4096));
                std::cout << "push=" << push->request().target_ << " bytes=" << content.bytes().size() << '\n';
            }
#endif
            while (auto adv = origin.next_advertisement()) {
                std::cout << "adv origins=" << (adv->origins() != nullptr) << " alt-svc=" << (adv->alternative_service() != nullptr) << '\n';
            }
        }
        co_await follow_redirect(origin);
        {
            auto resp = unwrap_client(co_await bounded.get("/api/stream/chunks").send());
            retained.emplace(unwrap_client(co_await resp.bytes(4096)));
            if (resp.trailer("X-Example-Complete") != "yes") {
                throw std::runtime_error("missing response trailer");
            }
        }
        std::cout << "completed=" << origin.stats().completed_requests_ << '\n';
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
    co_return std::move(*retained);
}

std::string upstream_base_url(const example::environment& env, bool tls) {
    const std::string_view host = env.get("RUVIA_UPSTREAM_HOST").value_or("localhost");
    std::string url(tls ? "https://" : "http://");
    const bool ipv6 = host.find(':') != std::string_view::npos;
    if (ipv6) {
        url.push_back('[');
    }
    url.append(host);
    if (ipv6) {
        url.push_back(']');
    }
    url.push_back(':');
    append_decimal(url, env.get<std::uint16_t>("RUVIA_UPSTREAM_PORT").value_or(tls ? 8444 : 8080));
    return url;
}

}  // namespace ruvia::examples::http_client_example

int main(int argc, char** argv) {
    using namespace ruvia::examples::http_client_example;
    try {
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());
        const bool tls = env.get<bool>("RUVIA_UPSTREAM_TLS").value_or(false);
        const std::string base_url = upstream_base_url(env, tls);
        if (argc == 1) {
            ruvia::http_client_config upstream{.base_url_ = base_url, .connection_limits_ = {.max_open_ = 16, .max_idle_http1_ = 8, .max_idle_multiplexed_ = 2}};
            if (auto ca = env.path("RUVIA_TLS_CA")) {
                upstream.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = std::move(*ca)};
            }
            app.routes(gateway_routes)
                .append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8099}})
                .set_workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
                .install(ruvia::use_http_client(std::move(upstream)))
                .run();
            return 0;
        }
        const std::string_view proto(argv[1]);
        if (argc != 2 || (proto != "1" && proto != "2")) {
            throw std::invalid_argument("usage: ruvia_example_http_client [1|2]");
        }
        ruvia::http_client_config config{
            .base_url_ = base_url,
            .versions_ = proto == "2" ? ruvia::http_client_versions{.http1_ = false} : ruvia::http_client_versions{.http2_ = false},
            .advertisements_ = {.receive_origins_ = tls, .receive_alternative_services_ = tls},
            .push_ = {.enabled_ = true},
            .received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send,
        };
        if (auto ca = env.path("RUVIA_TLS_CA")) {
            config.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = std::move(*ca)};
        }
        ruvia::worker_pool workers({.worker_count_ = 1});
        workers.start();
        auto body = std::move(workers.worker(0).submit(exercise_standalone(workers.worker(0), std::move(config))).take_value()).take_value();
        workers.request_stop();
        workers.join();
        const auto text = body.text();
        std::cout.write(text.data(), static_cast<std::streamsize>(text.size()));
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
