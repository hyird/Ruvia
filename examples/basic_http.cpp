// Basic HTTP server: controller/group macros, middleware, path params,
// wildcard routes, query/header/cookie helpers, body reads, url_for links,
// text/JSON/redirect/error responses including HEAD and OPTIONS, and
// prefix-scoped not_found/on_error fallbacks layered under the app-wide one.
// Run ruvia_example_basic_http; curl http://127.0.0.1:8080/api/hello.
// Try /api/users/42, /api/files/a/b, and /api/inputs?name=Ada.
// The admin route stays closed unless RUVIA_ADMIN_TOKEN configures X-Admin-Token.
// Use Ctrl+C to stop servers built with process signal handlers installed.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <optional>
#include <string_view>
#include <system_error>
#include <variant>

#include "credentials.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/connection_info.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
#include "ruvia/model_json.h"
class request_id_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Example", "basic-http");
    }
};

class admin_auth_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        if (!token_.matches(c.request().unique_header("X-Admin-Token"))) {
            c.response_overrides().header("WWW-Authenticate", R"(AdminToken realm="basic-http")");
            c.respond(c.error_response({.status_ = ruvia::http_status::unauthorized, .code_ = "unauthorized", .message_ = "missing admin token"}));
            co_return;
        }
        co_await next_value();
    }

private:
    example::header_token token_{"RUVIA_ADMIN_TOKEN"};
};

RUVIA_MODEL(user_response, RUVIA_OPTIONAL_FIELD(id, ruvia::model_string), RUVIA_OPTIONAL_FIELD(name, ruvia::model_string), RUVIA_OPTIONAL_FIELD(active, bool));

ruvia::task<ruvia::http_response> example_error_handler(ruvia::context& c, ruvia::http_error_view error) {
    co_return c.error_response(error);
}

// Prefix-scoped fallbacks: the longest matching registered prefix wins, on
// whole path segments ("/api" scopes "/api/x" but never "/apix"); requests
// outside every prefix keep using the app-wide handlers above.
ruvia::task<ruvia::http_response> api_not_found(ruvia::context& c) {
    co_return c.error_response({.status_ = ruvia::http_status::not_found, .code_ = "api_not_found", .message_ = "no such API endpoint"});
}

ruvia::task<ruvia::http_response> api_error(ruvia::context& c, ruvia::http_error_view error) {
    c.response_overrides().header("X-Api-Error", "true");
    co_return c.error_response(error);
}

class basic_http_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/api", request_id_middleware)

    RUVIA_ROUTES_BEGIN(basic_http_controller)
    RUVIA_GET("/hello", hello);
    RUVIA_GET("/users/:id", user);
    RUVIA_GET("/files/*", wildcard);
    RUVIA_GET("/inputs", inputs);
    RUVIA_POST("/echo", echo);
    RUVIA_GET("/redirect", redirect);
    RUVIA_GET("/links/:id", links);
    RUVIA_GET("/fail", fail);
    RUVIA_HEAD("/health", health);
    RUVIA_OPTIONS("/health", options);
    RUVIA_GROUP_BEGIN("/admin", admin_auth_middleware)
    RUVIA_GET("/status", admin_status);
    RUVIA_GROUP_END
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> hello(ruvia::context& c) {
        // Strings and character buffers are copied into the response. Static
        // bytes opt into zero-copy explicitly; static_text only accepts
        // constants with static storage, so a frame-local buffer cannot dangle.
        co_return c.text(ruvia::static_text("hello from ruvia\n"));
    }

    ruvia::task<ruvia::http_response> user(ruvia::context& c) {
        user_response response;
        response.set<"id">(c.request().param("id").value_or("unknown")).set<"name">("example-user").set<"active">(true);
        co_return c.json(response);
    }

    ruvia::task<ruvia::http_response> wildcard(ruvia::context& c) {
        std::string body;
        body.append("wildcard=");
        body.append(c.request().param("*").value_or(""));
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> inputs(ruvia::context& c) {
        std::string body;
        body.append("remote=");
        body.append(c.connection().remote().address().to_string());
        body.append("\nuser-agent=");
        body.append(c.request().header("User-Agent").value_or(""));
        body.append("\npage=");
        const auto page_query = c.request().query<std::uint32_t>("page");
        if (!page_query.has_value()) {
            co_return c.error_response(page_query.error());
        }
        const std::uint32_t page = (std::max)(std::uint32_t{1}, page_query->value_or(1));
        ruvia::append_decimal(body, page);
        body.append("\nsession=");
        body.append(c.request().cookie("session").value_or(""));
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> echo(ruvia::context& c) {
        auto owned = co_await c.read_body();
        const std::array headers{ruvia::http_header_view{"X-Echo", "true"}};
        co_return c.text(std::move(owned), {.status_ = ruvia::http_status::created, .headers_ = headers});
    }

    ruvia::task<ruvia::http_response> redirect(ruvia::context& c) {
        co_return c.redirect({.location_ = "/api/hello"});
    }

    // url_for builds request paths from registered route patterns -- the
    // pattern is the route's identity, values are percent-encoded, and an
    // unregistered pattern throws at build time instead of emitting a dead
    // link. Works in handlers, middleware and fallback handlers alike.
    ruvia::task<ruvia::http_response> links(ruvia::context& c) {
        std::string body;
        body.append("user=");
        body.append(c.url_for("/api/users/:id", {c.request().param("id").value_or("0")}));
        body.append("\nfile=");
        body.append(c.url_for("/api/files/*", {"docs/guide.md"}));
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<void> fail(ruvia::context& c) {
        co_await c.respond_error({.status_ = ruvia::http_status::bad_request, .code_ = "example_error", .message_ = "the example handler reported an error"});
    }

    ruvia::task<ruvia::http_response> health(ruvia::context& c) {
        co_return c.text("ok\n");
    }

    ruvia::task<ruvia::http_response> options(ruvia::context& c) {
        const std::array headers{ruvia::http_header_view{"Allow", "GET, HEAD, OPTIONS"}};
        co_return c.text("", {.status_ = ruvia::http_status::no_content, .headers_ = headers});
    }

    ruvia::task<ruvia::http_response> admin_status(ruvia::context& c) {
        co_return c.text("admin ok\n");
    }
};

int main() {
    try {
        ruvia::app()
            .append_listener({.address_ = "127.0.0.1", .http_ = 8080})
            .set_workers({
                .worker_count_ = 2,
                .process_signal_handlers_ = ruvia::process_signal_handler_policy::install,
            })
            .set_server_config({
                .idle_timeout_ = std::chrono::seconds(75),
                .request_header_timeout_ = std::chrono::seconds(60),
                .request_body_timeout_ = std::chrono::seconds(60),
                .write_timeout_ = std::chrono::seconds(60),
                .max_connections_per_worker_ = 10000,
                .max_requests_per_connection_ = 1000,
            })
            .on_error(&example_error_handler)
            .on_error_at({.prefix_ = "/api", .handler_ = &api_error})
            .on_not_found_at({.prefix_ = "/api", .handler_ = &api_not_found})
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
