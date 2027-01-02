// Consolidated HTTP server tour: routes/groups, middleware & policies, cookies,
// negotiation, subrequest dispatch, streaming uploads/downloads, SSE, and
// HTTP/2 + HTTP/3 features (Early Hints, priorities, advertisements, push).
// Run ruvia_example_http_server on 127.0.0.1:8080 (RUVIA_TLS_CERT/KEY enables HTTPS/H3 on 8444).
// /api/admin/status requires X-Admin-Token matching RUVIA_ADMIN_TOKEN.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "backend_config.h"
#include "credentials.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multipart.h"
#include "ruvia/middleware.h"
#include "ruvia/model_json.h"
#include "ruvia/routes.h"
#include "ruvia/security_middleware.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"

namespace ruvia::examples::http_server_example {
using namespace ruvia;

struct request_label final {
    std::string_view name_;
};

RUVIA_MODEL(user_response, RUVIA_OPTIONAL_FIELD(id, std::string), RUVIA_OPTIONAL_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(active, bool));

class request_trace_middleware final {
public:
    task<void> invoke(context& c, next& next_value) {
        c.response().overrides().header("X-Before", "set");
        const request_label label{c.request().header("X-Demo-Name").value_or("guest")};
        auto binding = c.state().bind(label);
        co_await next_value();
        if (c.response().committed()) {
            co_return;
        }
        if (c.exception()) {
            const auto* downstream = c.response().current();
            const std::array headers{http_header_view{"X-Caught-By-Middleware", "true"}};
            c.response().set(response::text("caught by middleware\n", {.status_ = downstream ? downstream->status() : http_status::internal_server_error, .headers_ = headers}));
            co_return;
        }
        c.response().edit().header("X-Example", "http-server");
    }
};

class admin_auth_middleware final {
public:
    task<void> invoke(context& c, next& next_value) {
        if (!token_.matches(c.request().unique_header("X-Admin-Token"))) {
            const std::array headers{http_header_view{"WWW-Authenticate", R"(AdminToken realm="http-server")"}};
            c.response().set(response::error({.status_ = http_status::unauthorized, .code_ = "unauthorized", .message_ = "missing admin token"}, {.headers_ = headers}));
            co_return;
        }
        co_await next_value();
    }

private:
    example::header_token token_{"RUVIA_ADMIN_TOKEN"};
};

task<http_response> app_error_handler(context&, http_error_view error) {
    co_return response::error(error);
}
task<http_response> api_not_found(context&) {
    co_return response::error({.status_ = http_status::not_found, .code_ = "api_not_found", .message_ = "no such API endpoint"});
}
task<http_response> api_error(context& c, http_error_view error) {
    c.response().overrides().header("X-Api-Error", "true");
    co_return response::error(error);
}

class http_server_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto api = r.group("/api", request_trace_middleware{});
        api.get("/hello", &http_server_controller::hello);
        api.get("/users/:id", &http_server_controller::user);
        api.get("/files/*", &http_server_controller::inputs);
        api.post("/echo", &http_server_controller::echo, body_limit{1024});
        api.get("/cookies", &http_server_controller::cookies);
        api.get("/redirect", &http_server_controller::redirect);
        api.get("/label", &http_server_controller::label);
        api.get("/dispatch", &http_server_controller::dispatch);
        api.get("/csrf", &http_server_controller::csrf);
        api.post("/csrf", &http_server_controller::csrf);
        api.all("/any", &http_server_controller::on_item);
        api.on({http_known_method::put, http_known_method::delete_}, "/items/:id", &http_server_controller::on_item);
        api.on({http_known_method::put, http_known_method::delete_}, "/legacy/:id", &http_server_controller::on_item);
        api.post("/upload/raw", &http_server_controller::upload_raw, body_limit{1024 * 1024});
        api.post("/upload/multipart", &http_server_controller::upload_multipart);
        api.get("/stream/chunks", &http_server_controller::stream_chunks);
        api.get("/stream/events", &http_server_controller::stream_events);
        api.get("/features/info", &http_server_controller::features_info);
        api.get("/features/asset", &http_server_controller::features_asset);
        auto admin = api.group("/admin", admin_auth_middleware{});
        admin.get("/status", &http_server_controller::admin_status);
    }

private:
    http_response hello(buffered_context&) {
        return response::text(static_text("hello from ruvia\n"));
    }

    http_response user(buffered_context& c) {
        user_response resp;
        resp.set<"id">(c.request().param("id").value_or("unknown")).set<"name">("example-user").set<"active">(true);
        return response::json(resp);
    }

    http_response inputs(buffered_context& c) {
        const auto& req = c.request();
        const auto page = req.query<std::uint32_t>("page");
        if (!page) {
            return response::error(page.error());
        }
        std::string body("remote=");
        body.append(c.transport().connection().remote().address().to_string()).append("\nwildcard=").append(req.param("*").value_or("")).append("\nlink=").append(c.url_for("/api/users/:id", {"42"})).append("\npage=");
        append_decimal(body, (std::max)(std::uint32_t{1}, page->value_or(1)));
        body.append("\njson=").append(req.negotiate(context_request::negotiable_field::media_type, {"application/json"}) ? "true\n" : "false\n");
        return response::text(std::move(body));
    }

    task<http_response> echo(buffered_context& c) {
        const std::array headers{http_header_view{"X-Echo", "true"}};
        co_return response::text(co_await c.body().read_string(), {.status_ = http_status::created, .headers_ = headers});
    }

    http_response cookies(buffered_context& c) {
        const auto secret = example::signing_key();
        const std::array outgoing{
            set_cookie_options{.name_ = "session", .value_ = "example", .attributes_ = {.same_site_ = cookie_same_site::lax, .max_age_ = std::chrono::seconds(3600), .http_only_ = cookie_attribute_policy::emit}},
            set_cookie_options{.name_ = "signed", .value_ = "verified", .secret_ = secret},
        };
        return response::text(c.request().signed_cookie({.name_ = "signed", .secret_ = secret}).value_or("missing"), {.cookies_ = outgoing});
    }

    http_response redirect(buffered_context&) {
        return response::redirect({.location_ = "/api/hello", .status_ = http_status::see_other});
    }
    http_response csrf(buffered_context&) {
        return response::text("CSRF check passed\n");
    }
    http_response admin_status(buffered_context&) {
        return response::text("admin ok\n");
    }
    http_response features_asset(buffered_context&) {
        const std::array headers{http_header_view{"content-type", "text/css"}};
        return response::body(static_text("body { color: #234; }\n"), {.headers_ = headers});
    }

    http_response label(buffered_context& c) {
        std::string text(c.state().get<request_label>().name_);
        text.append(c.is_subrequest() ? " (subrequest)\n" : " (network request)\n");
        return response::text(std::move(text));
    }

    task<http_response> dispatch(buffered_context& c) {
        const std::array<http_header_view, 1> headers{{{"X-Demo-Name", c.state().get<request_label>().name_}}};
        auto resp = co_await c.dispatch({.method_ = "GET", .target_ = "/api/label", .headers_ = headers});
        co_return response::text(std::move(resp).take_body(), {.status_ = resp.status()});
    }

    http_response on_item(buffered_context& c) {
        std::string body(c.request().method());
        body.append(" id=").append(c.request().param("id").value_or("")).push_back('\n');
        return response::text(std::move(body));
    }

    task<http_response> upload_raw(buffered_context& c) {
        std::size_t bytes = 0;
        auto& reader = c.body().stream();
        while (const auto chunk = co_await reader.read({.timeout_ = std::chrono::seconds(30)})) {
            bytes += chunk->size();
        }
        std::string body("uploaded=");
        append_decimal(body, bytes);
        body.append(" trailers=");
        append_decimal(body, c.body().trailers().size());
        body.push_back('\n');
        co_return response::text(std::move(body));
    }

    task<http_response> upload_multipart(buffered_context& c) {
        std::size_t parts = 0;
        std::size_t bytes = 0;
        auto reader = c.body().multipart_stream();
        while (const auto part = co_await reader.read()) {
            if (part->phase() == multipart_chunk_phase::first || part->phase() == multipart_chunk_phase::complete) {
                ++parts;
            }
            bytes += part->body().size();
        }
        std::string body("multipart parts=");
        append_decimal(body, parts);
        body.append(" bytes=");
        append_decimal(body, bytes);
        body.push_back('\n');
        co_return response::text(std::move(body));
    }

    task<void> stream_chunks(stream_context& c) {
        const std::array headers{http_header_view{"Trailer", "X-Example-Complete"}};
        auto stream = co_await c.response().stream_text({.headers_ = headers}).commit();
        if (!stream) {
            co_return;
        }
        co_await stream->write("part 1\n");
        if (co_await stream->sleep(std::chrono::milliseconds(20)) != sleep_status::elapsed || stream->aborted()) {
            co_return;
        }
        co_await stream->writeln("part 2");
        response_headers trailers;
        trailers.append("X-Example-Complete", "yes");
        co_await std::move(*stream).finish(trailers);
    }

    task<void> stream_events(stream_context& c) {
        auto events = co_await c.response().stream_sse().commit();
        if (!events) {
            co_return;
        }
        co_await events->write({.data_ = "connected", .event_ = "open", .id_ = "1"});
        if (co_await sleep_for(c.worker(), std::chrono::milliseconds(20), c.stop_token()) == sleep_status::elapsed && !events->aborted()) {
            co_await events->write({.data_ = "heartbeat", .event_ = "tick", .id_ = "2", .retry_ = std::chrono::milliseconds{3000}});
        }
    }

    task<http_response> features_info(buffered_context& c) {
        const auto conn = c.transport().connection();
        const std::array<http_header_view, 1> hints{{{"link", "</api/features/asset>; rel=preload; as=style"}}};
        co_await c.transport().inform(http_interim_response_head(http_status::early_hints, hints));
        const auto proto = c.request().protocol_version();
        if ((proto == http_protocol_version::http2 || proto == http_protocol_version::http3) && conn.tls()) {
            const std::array<std::string_view, 1> origins{"https://localhost:8444"};
            (void)c.transport().advertise_origins(origins);
            if (proto == http_protocol_version::http2) {
                (void)c.transport().advertise_alternative_service("h2=\":8444\"; ma=60");
            }
        }
        std::array<http_header_view, 1> push_hdr{};
        std::size_t n = 0;
        if (proto == http_protocol_version::http2) {
            const auto host = c.request().host();
            const bool pushed = c.transport().push({.scheme_ = conn.tls() ? "https" : "http", .authority_ = !host.empty() ? host : (conn.tls() ? "localhost:8444" : "localhost:8080"), .target_ = "/api/features/asset"});
            push_hdr[n++] = {"X-Push-Accepted", pushed ? "yes" : "no"};
        }
        co_return response::text("interim, priorities, advertisements, and push\n", {.headers_ = std::span(push_hdr).first(n), .priority_ = http_priority_fields{.urgency_ = 2, .incremental_ = true}});
    }
};

}  // namespace ruvia::examples::http_server_example

int main() {
    using namespace ruvia::examples::http_server_example;
    try {
        (void)example::signing_key();
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());
        const auto port = env.get<std::uint16_t>("RUVIA_PORT").value_or(8080);
        ruvia::listen_config listener{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port}};
        if (auto identity = env.identity("RUVIA_TLS_CERT", "RUVIA_TLS_KEY")) {
            ruvia::https_service https{.port_ = env.get<std::uint16_t>("RUVIA_HTTPS_PORT").value_or(8444), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = std::move(*identity)}}}};
#if defined(RUVIA_ENABLE_HTTP3)
            https.transport_ = ruvia::http3_service{.port_ = https.port_};
#endif
            listener.service_ = ruvia::mixed_http_service{.http_port_ = port, .https_ = std::move(https)};
        }
        app.controller<http_server_controller>()
            .append_listener(std::move(listener))
            .set_workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .set_server_config({.max_buffered_body_bytes_ = 16 * 1024 * 1024, .max_stream_body_bytes_ = std::nullopt, .compression_ = ruvia::compression_config{.min_bytes_ = 16}})
            .use_at<ruvia::csrf_middleware>({.prefix_ = "/api/csrf"}, ruvia::csrf_config{.secret_ = std::string(example::signing_key())})
            .on_error(&app_error_handler)
            .on_error_at({.prefix_ = "/api", .handler_ = &api_error})
            .on_not_found_at({.prefix_ = "/api", .handler_ = &api_not_found})
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
