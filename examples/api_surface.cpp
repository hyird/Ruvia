// A server exercising the HTTP context surface: route metadata and decoded
// paths, Accept checks, buffered multipart, explicit body discard, response
// cookies, manual http_response body ownership and PUT/PATCH streaming.
// Run ruvia_example_api_surface on port 8088; GET /surface/request?tag=demo.
// Use curl -i to inspect response slots, cookies, redirects and middleware.
// POST -F file=@file.bin to /surface/multipart for buffered upload parsing.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/streaming.h"

RUVIA_MODEL(surface_json_message, RUVIA_OPTIONAL_FIELD(message, ruvia::string));

ruvia::task<ruvia::http_response> surface_not_found(ruvia::context& c) {
    const std::array headers{ruvia::http_header_view{"X-Surface-Not-Found", "true"}};
    co_return c.text("surface not found\n", {.status_ = ruvia::http_status::not_found, .headers_ = headers});
}

class surface_context_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        if (c.committed()) {
            co_return;
        }
        if (c.exception()) {
            const auto* downstream_response = c.response();
            const bool had_downstream_error_response = downstream_response != nullptr;
            const bool downstream_was_internal_error = downstream_response != nullptr && downstream_response->status() == ruvia::http_status::internal_server_error;
            // The framework already mapped the failure to its status (400 for
            // malformed JSON, 415 for an unsupported content coding, a handler's
            // http_error); keep it. Without a mapped response it is a server fault.
            // 替换只带本次 options；仅显式 policy 字段跨替换传播。
            const std::array headers{
                ruvia::http_header_view{"X-Surface-Error", "true"},
                ruvia::http_header_view{"X-Surface-Error-Response", had_downstream_error_response ? "true" : "false"},
                ruvia::http_header_view{"X-Surface-Error-Status", downstream_was_internal_error ? "internal-server-error" : "other"},
            };
            c.respond(c.text("caught by middleware\n", {.status_ = downstream_response != nullptr ? downstream_response->status() : ruvia::http_status::internal_server_error, .headers_ = headers}));
            co_return;
        }
        c.edit_response().header("X-Surface-Finalized", c.response() != nullptr ? "true" : "false");
        c.edit_response().header("X-Surface-Middleware", "after-next", {.mode_ = ruvia::http_response_header_mode::append});
    }
};

class surface_return_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) {
        c.respond(c.text("returned by middleware\n", {.status_ = ruvia::http_status::accepted}));
        co_return;
    }
};

class surface_pre_direct_response_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        c.policy().header("X-Surface-Pre-Direct", "true");
        co_await next_value();
    }
};

class surface_res_slot_only_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) {
        const std::array headers{ruvia::http_header_view{"X-Surface-Res-Slot-Only", "true"}};
        c.respond(c.body({.headers_ = headers}));
        co_return;
    }
};

class api_surface_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/surface", surface_context_middleware)

    RUVIA_ROUTES_BEGIN(api_surface_controller)
    RUVIA_GET("/request", request_info);
    RUVIA_GET("/context", context_info);
    RUVIA_GET("/raw", raw_body);
    RUVIA_GET("/res", response_slot);
    RUVIA_GET("/res-slot-only", res_slot_only, surface_res_slot_only_middleware);
    RUVIA_GET("/html", html_body);
    RUVIA_GET("/json-response", json_response);
    RUVIA_GET("/null-body", null_body);
    RUVIA_GET("/binary-body", binary_body);
    RUVIA_GET("/redirect-unicode", redirect_unicode);
    RUVIA_GET("/error", app_error);
    RUVIA_GET("/throw", throw_error);
    RUVIA_GET("/stream-throw", stream_throw);
    RUVIA_GET("/missing", missing);
    RUVIA_GET("/middleware-return", middleware_return_handler, surface_return_middleware);
    RUVIA_GET("/pre-direct-res", pre_direct_response, surface_pre_direct_response_middleware);
    RUVIA_GET("/res-direct-buffered", direct_buffered_response);
    RUVIA_GET("/res-assigned-prepared", assigned_prepared_response);
    RUVIA_POST("/multipart", buffered_multipart);
    RUVIA_POST("/bytes", bytes_body);
    RUVIA_POST("/json-object", json_message, ruvia::json_body<surface_json_message>);
    RUVIA_POST("/json-raw", json_message, ruvia::json_body<surface_json_message>);
    RUVIA_POST("/discard", discard);
    RUVIA_PUT("/items/:id", replace_item);
    RUVIA_PATCH("/items/:id", patch_item);
    RUVIA_DELETE("/items/:id", delete_item);
    RUVIA_GET("/cookies", cookies);
    RUVIA_GET("/signed-cookies", signed_cookies);
    RUVIA_ALL("/any", any_method);
    RUVIA_ON((::ruvia::http_known_method::put, ::ruvia::http_known_method::delete_), ("/on-item/:id", "/on-legacy/:id"), on_item);
    RUVIA_GET("/manual/body", manual_body);
    RUVIA_PUT("/upload/:id", stream_put, ruvia::stream_body);
    RUVIA_PATCH("/upload/:id", stream_patch, ruvia::stream_body);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> request_info(ruvia::context& c) {
        const auto& request = c.request();
        std::string body;
        body.append("method=");
        body.append(request.method());
        body.append("\npath=");
        body.append(request.path());
        body.append("\nroute-path=");
        body.append(request.route_path());
        body.append("\nshortcut-header-host=");
        body.append(c.request().header("Host").value_or(""));
        // Singular getters return the first of repeated field lines; unique_header() reports repeats.
        body.append("\nshortcut-header-x-dupe=");
        body.append(c.request().header("X-Dupe").value_or(""));
        body.append("\nrequest-header-x-dupe=");
        body.append(request.header("X-Dupe").value_or(""));
        body.append("\nrequest-header-missing=");
        body.append(request.header("X-Missing").has_value() ? "present" : "missing");
        body.append("\nrequest-query-tag=");
        body.append(c.request().query("tag").value_or(""));
        body.append("\nrequest-cookie-surface=");
        if (auto surface_cookie = c.request().cookie("surface")) {
            body.append(*surface_cookie);
        }
        body.append("\nparam-id=");
        body.append(c.request().param("id").value_or(""));
        body.append("\ntag-values=");
        const auto tags = request.queries("tag");
        ruvia::append_decimal(body, tags.size());
        body.append("\ntag-first=");
        if (!tags.empty()) {
            body.append(tags.front());
        }
        body.append("\ntag-missing=");
        body.append(request.queries("missing").empty() ? "missing" : "present");
        body.append("\naccepts-json=");
        const auto accepts_json = request.negotiate(ruvia::context_request::negotiable_field::media_type, {"application/json"});
        body.append(accepts_json.has_value() ? "true" : "false");
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> context_info(ruvia::context& c) {
        std::string body;
        // Session capability requires session_middleware; see sessions.cpp for
        // its Redis setup. This standalone example only installs application services.
        body.append("env-vars=");
        ruvia::append_decimal(body, c.env().size());
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> raw_body(ruvia::context& c) {
        // 同名首行替换已有字段，其后同名行追加。
        const std::array headers{
            ruvia::http_header_view{"X-Raw", "first"},
            ruvia::http_header_view{"X-Raw", "second"},
            ruvia::http_header_view{"X-Raw-Init", "true"},
        };
        co_return c.body("raw body\n", {.status_ = ruvia::http_status::accepted, .headers_ = headers});
    }

    ruvia::task<ruvia::http_response> response_slot(ruvia::context& c) {
        c.policy().header("X-Response-Prepared", "true");
        ruvia::http_response response;
        response.status(ruvia::http_status::non_authoritative_information);
        response.header("X-Response-Remove", "drop");
        response.body("response slot\n");
        response.header("X-Response-Slot", "true", {.mode_ = ruvia::http_response_header_mode::append});
        response.remove_header("X-Response-Remove");
        co_return response;
    }

    ruvia::task<ruvia::http_response> res_slot_only(ruvia::context& c) {
        co_return c.text("handler should not run\n");
    }

    ruvia::task<ruvia::http_response> html_body(ruvia::context& c) {
        co_return c.html("<strong>html body</strong>\n");
    }

    ruvia::task<ruvia::http_response> json_response(ruvia::context& c) {
        surface_json_message response;
        response.set<"message">("json response");
        co_return c.json(response);
    }

    ruvia::task<ruvia::http_response> null_body(ruvia::context& c) {
        const std::array headers{ruvia::http_header_view{"X-Null-Body", "true"}};
        co_return c.body({.status_ = ruvia::http_status::accepted, .headers_ = headers});
    }

    ruvia::task<ruvia::http_response> binary_body(ruvia::context& c) {
        static constexpr std::array<std::byte, 3> bytes_value{std::byte{0x00}, std::byte{0x41}, std::byte{0xff}};
        const std::array headers{ruvia::http_header_view{"X-Binary-Body", "true"}};
        co_return c.body(std::span<const std::byte>(bytes_value), {.headers_ = headers});
    }

    ruvia::task<ruvia::http_response> redirect_unicode(ruvia::context& c) {
        co_return c.redirect({.location_ = "/目标?x=值", .status_ = ruvia::http_status::see_other});
    }

    ruvia::task<ruvia::http_response> app_error(ruvia::context& c) {
        c.policy().header("X-Error-Prepared", "true");
        co_return c.error({.status_ = ruvia::http_status::bad_request, .code_ = "example_error", .message_ = "the example request was rejected"});
    }

    ruvia::task<ruvia::http_response> throw_error(ruvia::context&) {
        throw std::runtime_error("surface route failed");
    }

    ruvia::task<void> stream_throw(ruvia::context&) {
        throw std::runtime_error("surface stream failed");
    }

    ruvia::task<ruvia::http_response> missing(ruvia::context& c) {
        c.policy().header("X-Not-Found-Prepared", "true");
        co_return co_await c.invoke_not_found();
    }

    ruvia::task<ruvia::http_response> middleware_return_handler(ruvia::context& c) {
        co_return c.text("handler should not run\n");
    }

    ruvia::task<ruvia::http_response> pre_direct_response(ruvia::context& c) {
        co_return c.text("pre direct response\n");
    }

    ruvia::task<ruvia::http_response> direct_buffered_response(ruvia::context& c) {
        const std::array headers{ruvia::http_header_view{"X-Direct-Buffered", "true"}};
        co_return c.body("direct buffered response\n", {.headers_ = headers});
    }

    ruvia::task<ruvia::http_response> assigned_prepared_response(ruvia::context& c) {
        c.policy().header("X-Surface-Prepared-Assigned", "true");
        ruvia::http_response response;
        response.header("Content-Type", "text/plain; charset=UTF-8");
        response.body("assigned prepared response\n");
        co_return response;
    }

    ruvia::task<ruvia::http_response> buffered_multipart(ruvia::context& c) {
        auto parts = co_await c.request().multipart();
        std::string body;
        body.append("parts=");
        ruvia::append_decimal(body, parts.size());
        for (const auto& part : parts) {
            body.append("\nname=");
            body.append(part.name());
            body.append(";filename=");
            body.append(part.filename());
            body.append(";content-type=");
            body.append(part.content_type());
            body.append(";bytes=");
            ruvia::append_decimal(body, part.body().size());
        }
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> bytes_body(ruvia::context& c) {
        const auto bytes_value = co_await c.request().body_bytes();
        std::string body;
        body.append("bytes bytes=");
        ruvia::append_decimal(body, bytes_value.size());
        body.append("\ncontent-type=");
        body.append(c.request().header("Content-Type").value_or(std::string_view{}));
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> json_message(ruvia::context& c, const surface_json_message& json) {
        const auto raw = co_await c.request().body_text();
        std::string body;
        body.append("json-value bytes=");
        ruvia::append_decimal(body, raw.size());
        if (const auto& message = json.get<"message">()) {
            body.append("\nmessage=");
            body.append(message->view());
        }
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> discard(ruvia::context& c) {
        co_await c.request().discard_body();
        co_return c.text("", {.status_ = ruvia::http_status::no_content});
    }

    ruvia::task<ruvia::http_response> replace_item(ruvia::context& c) {
        const auto body = co_await c.request().body_text();
        std::string output;
        output.append("replace id=");
        output.append(c.request().param("id").value_or(""));
        output.append(" bytes=");
        ruvia::append_decimal(output, body.size());
        output.push_back('\n');
        co_return c.text(std::move(output));
    }

    ruvia::task<ruvia::http_response> patch_item(ruvia::context& c) {
        const auto body = co_await c.request().body_text();
        std::string output;
        output.append("patch id=");
        output.append(c.request().param("id").value_or(""));
        output.append(" bytes=");
        ruvia::append_decimal(output, body.size());
        output.push_back('\n');
        co_return c.text(std::move(output));
    }

    ruvia::task<ruvia::http_response> delete_item(ruvia::context& c) {
        std::string output;
        output.append("deleted id=");
        output.append(c.request().param("id").value_or(""));
        output.push_back('\n');
        co_return c.text(std::move(output));
    }

    ruvia::task<ruvia::http_response> cookies(ruvia::context& c) {
        const auto deleted = c.request().cookie("legacy-session");
        const std::array cookies_value{
            ruvia::set_cookie_options{
                .name_ = "session",
                .value_ = "example",
                .attributes_ = ruvia::cookie_options{
                    .same_site_ = ruvia::cookie_same_site::lax,
                    .max_age_ = std::chrono::seconds(3600),
                    .http_only_ = ruvia::cookie_attribute_policy::emit,
                },
            },
            ruvia::set_cookie_options{.name_ = "theme", .value_ = "light"},
            ruvia::set_cookie_options{
                .name_ = "chip",
                .value_ = "value",
                .attributes_ = ruvia::cookie_options{
                    .same_site_ = ruvia::cookie_same_site::none,
                    .priority_ = ruvia::cookie_priority::high,
                    .expires_ = std::chrono::system_clock::now() + std::chrono::hours(1),
                    .prefix_ = ruvia::cookie_prefix::host,
                    .http_only_ = ruvia::cookie_attribute_policy::emit,
                    .secure_ = ruvia::cookie_attribute_policy::emit,
                    .partitioned_ = ruvia::cookie_attribute_policy::emit,
                },
            },
            // Max-Age=0 删除 Cookie。
            ruvia::set_cookie_options{.name_ = "legacy-session", .attributes_ = ruvia::cookie_options{.max_age_ = std::chrono::seconds{0}}},
        };
        std::string body;
        body.append("cookies set\nlegacy-session=");
        body.append(deleted.value_or(""));
        body.push_back('\n');
        co_return c.text(std::move(body), {.cookies_ = cookies_value});
    }

    ruvia::task<ruvia::http_response> any_method(ruvia::context& c) {
        std::string body;
        body.append("all method=");
        body.append(c.request().method());
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> on_item(ruvia::context& c) {
        std::string body;
        body.append("on method=");
        body.append(c.request().method());
        body.append(" id=");
        body.append(c.request().param("id").value_or(""));
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> signed_cookies(ruvia::context& c) {
        static constexpr std::string_view secret = "surface-signing-secret";
        const std::array cookies_value{ruvia::set_cookie_options{.name_ = "signed-session", .value_ = "signed-value", .secret_ = secret}};
        const auto verified = c.request().signed_cookie({.name_ = "signed-session", .secret_ = secret});
        const auto absent = c.request().signed_cookie({.name_ = "absent", .secret_ = secret});
        std::string body;
        body.append("signed=");
        body.append(verified.value_or("missing"));
        body.append("\nabsent=");
        body.append(absent.has_value() ? "present" : "missing");
        body.push_back('\n');
        co_return c.text(std::move(body), {.cookies_ = cookies_value});
    }

    ruvia::task<ruvia::http_response> manual_body(ruvia::context& c) {
        ruvia::http_response response;
        response.status(ruvia::http_status::accepted);
        response.header("Content-Type", "text/plain; charset=UTF-8");
        response.header("X-Manual-Body", "owned");
        response.body("copied body\n");
        co_return response;
    }

    ruvia::task<ruvia::http_response> stream_put(ruvia::context& c) {
        co_return co_await count_streaming_body(c, "put");
    }

    ruvia::task<ruvia::http_response> stream_patch(ruvia::context& c) {
        co_return co_await count_streaming_body(c, "patch");
    }

    static ruvia::task<ruvia::http_response> count_streaming_body(ruvia::context& c, std::string_view verb) {
        std::uint64_t bytes_value = 0;
        auto& reader_value = c.request_body();
        while (auto chunk = co_await reader_value.read()) {
            bytes_value += chunk->size();
        }

        std::string body;
        body.append(verb);
        body.append(" stream id=");
        body.append(c.request().param("id").value_or(""));
        body.append(" bytes=");
        ruvia::append_decimal(body, bytes_value);
        body.push_back('\n');
        co_return c.text(std::move(body));
    }
};

int main() {
    try {
        ruvia::app().listen({.address_ = "0.0.0.0", .http_ = 8088}).workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install}).on_not_found(&surface_not_found).run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
