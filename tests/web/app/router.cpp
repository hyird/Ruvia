#include "ruvia/router.h"

#include <array>
#include <charconv>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_client.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_server.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/request_stream.h"
#include "ruvia/session.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#include "ruvia/redis_session.h"
#include "web/db/redis_session_peer.h"
#endif

namespace public_router_test {
using namespace std::chrono_literals;

struct limited_stream_body final {
    static constexpr std::size_t ruvia_request_body_limit_bytes = 4;
};

struct scoped_header final {
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        context.response_overrides().header("X-Router", "scoped");
        co_await next();
    }
};

struct unmatched_header final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        context.response_overrides().header("X-All-Routes", "present");
        co_await next();
    }
};

struct double_next final {
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) {
        co_await next();
        co_await next();
    }
};

struct lifetime final {
    unsigned live_{};
    unsigned destroyed_{};
    bool fail_{};
};

struct counted_middleware final {
    explicit counted_middleware(std::shared_ptr<lifetime> state) :
        state_(std::move(state)) {
        if (state_->fail_) {
            throw std::runtime_error("constructor failure");
        }
        ++state_->live_;
    }
    ~counted_middleware() {
        --state_->live_;
        ++state_->destroyed_;
    }
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) {
        co_await next();
    }
    std::shared_ptr<lifetime> state_;
};

ruvia::task<ruvia::http_response> parameter(ruvia::context& context) {
    co_return context.text(context.request().param("id").value_or("missing"));
}

struct upgrade_marker final {
    std::string& calls_;
    char tag_;

    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        calls_.push_back(tag_);
        context.response_overrides().header("X-Upgrade-Middleware", "ran");
        co_await next();
    }
};

struct visit_counter final {
    unsigned visits_{};
};

ruvia::task<void> echo_websocket(ruvia::upgraded_context& context, ruvia::websocket& socket) {
    const auto room = context.request().param("room").value_or("missing");
    while (auto message = co_await socket.read()) {
        std::string echoed(room);
        echoed.append(":");
        echoed.append(message->text());
        co_await socket.text(std::move(echoed));
    }
}

ruvia::task<void> echo_tunnel(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
    while (auto chunk = co_await tunnel.read()) {
        co_await tunnel.write(*chunk);
    }
    co_await tunnel.finish();
}

ruvia::task<void> echo_udp(ruvia::upgraded_context& context, ruvia::http_tunnel& tunnel) {
    EXPECT_EQ(context.request().param("host").value_or(""), "echo.test");
    auto channel = tunnel.udp();
    while (auto datagram = co_await channel.read()) {
        co_await channel.write(datagram->bytes());
    }
    co_await channel.finish();
}

ruvia::task<void> check(ruvia::http_client& client, std::string_view method, std::string_view path, ruvia::http_status_code status, std::string_view body) {
    auto response = co_await client.executor().request(method, path).send();
    EXPECT_TRUE(response.has_value());
    if (response) {
        EXPECT_EQ(response->status(), status);
        const auto content = co_await response->bytes();
        EXPECT_TRUE(content.has_value());
        if (content) {
            EXPECT_EQ(content->text(), body);
        }
    }
}

}  // namespace public_router_test

TEST(Ruvia, public_router_dispatches_parameters_bodies_streams_methods_and_middleware) {
    using namespace public_router_test;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop = attachment.loop();
        ruvia::router routes(loop.worker());
        unsigned errors = 0;
        unsigned single_shot_calls = 0;
        unsigned connection_failures = 0;
        routes.use_at<scoped_header>({.prefix_ = "/api"});
        routes.use<unmatched_header>();
        routes.on_error([&](ruvia::context& context, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
            ++errors;
            co_return context.text("router error", {.status_ = error.status()});
        });
        routes.add("GET", "/api/:id", &parameter);
        // The path borrows the same inline buffer that moving the handler changes.
        struct literal_route final {
            std::array<char, sizeof("/api/literal")> path_ = std::to_array("/api/literal");

            literal_route() = default;
            literal_route(literal_route&& other) noexcept :
                path_(other.path_) {
                other.path_.front() = 'x';
            }

            ruvia::http_response operator()(ruvia::context& context) const {
                return context.text("literal");
            }
        };
        literal_route literal;
        routes.get(literal.path_.data(), std::move(literal));
        routes.add("GET", "/api/files/*", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text(context.request().param("*").value());
        });
        auto api_group = routes.group("api/");
        auto url_group = api_group.group("url/");
        url_group.get(":id", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text(context.url_for("/api/:id", {context.request().param("id").value()}));
        });
        routes.add<ruvia::body_limit<4>>("POST", "/api/body", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text(co_await context.read_body_text_view());
        });
        routes.add<limited_stream_body>("POST", "/api/bounded-upload", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            std::string content;
            while (auto chunk = co_await context.body_stream().read_text()) {
                content.append(*chunk);
            }
            co_return context.text(std::move(content));
        });
        routes.stream("GET", "/api/stream/:id", [](ruvia::context& context) -> ruvia::task<void> {
            if (co_await context.stream().commit() == ruvia::stream_commit_result::body) {
                co_await context.stream().write(context.request().param("id").value());
            }
        });
        routes.stream<ruvia::body_limit<4>>("POST", "/api/upload", [](ruvia::context& context) -> ruvia::task<void> {
            std::string content;
            while (auto chunk = co_await context.body_stream().read_text()) {
                content.append(*chunk);
            }
            if (co_await context.stream().commit() == ruvia::stream_commit_result::body) {
                co_await context.stream().write(std::move(content));
            }
        });
        routes.add("GET", "/api/fail", [](ruvia::context&) -> ruvia::task<ruvia::http_response> {
            throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "conflict");
            co_return ruvia::http_response{};
        });
        routes.stream("GET", "/api/stream-fail", [](ruvia::context&) -> ruvia::task<void> {
            throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "conflict");
            co_return;
        });
        routes.stream("GET", "/api/committed-fail", [](ruvia::context& context) -> ruvia::task<void> {
            if (co_await context.stream().commit() == ruvia::stream_commit_result::body) {
                co_await context.stream().write("partial");
                throw std::runtime_error("failure after commitment");
            }
        });
        routes.add<double_next>("GET", "/api/twice", [&](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            ++single_shot_calls;
            co_return context.text("once");
        });
        routes.add<ruvia::rate_limit<1, 60'000>>("GET", "/api/limited", &parameter);
        routes.add("PROPFIND", "/extension", &parameter);
        routes.add<limited_stream_body>("POST", "/outer-body", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text("left for the outer handler");
        });
        void (*empty_group)(ruvia::route_group<>&) = nullptr;
        EXPECT_THROW(routes.group("/empty", empty_group), std::invalid_argument);
        routes.freeze();
        EXPECT_THROW(routes.add("GET", "/late", &parameter), std::logic_error);
        EXPECT_THROW(api_group.use<scoped_header>(), std::logic_error);
        EXPECT_THROW(url_group.use(scoped_header{}), std::logic_error);
        EXPECT_THROW((void)api_group.group("/late"), std::logic_error);
        bool called = false;
        EXPECT_THROW(routes.group("/late", [&called](auto&) {
            called = true;
        }),
            std::logic_error);
        EXPECT_FALSE(called);

        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            co_await routes.dispatch(stream);
            if (stream.request().path() == "/outer-body") {
                std::string body;
                while (const auto chunk = co_await stream.body_stream().read_text()) {
                    body.append(*chunk);
                }
                EXPECT_EQ(body, "four");
            }
        }, .connection_failure_ = [&](const ruvia::connection_failure_record&) noexcept {
            ++connection_failures;
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            co_await check(client, "GET", "/api/hello%20world", ruvia::http_status::ok, "hello world");
            co_await check(client, "GET", "/api/%6citeral", ruvia::http_status::ok, "literal");
            co_await check(client, "GET", "/api/files/a/b", ruvia::http_status::ok, "a/b");
            co_await check(client, "GET", "/api/url/a%2Fb", ruvia::http_status::ok, "/api/a%2Fb");
            co_await check(client, "GET", "/api/stream/value", ruvia::http_status::ok, "value");
            co_await check(client, "HEAD", "/api/value", ruvia::http_status::ok, "");
            co_await check(client, "HEAD", "/api/stream/value", ruvia::http_status::ok, "");
            for (const auto method : {"OPTIONS", "PUT"}) {
                auto response = co_await client.executor().request(method, "/api/stream/value").send();
                EXPECT_TRUE(response.has_value());
                if (response) {
                    EXPECT_EQ(response->status(), std::string_view(method) == "OPTIONS" ? ruvia::http_status::no_content : ruvia::http_status::method_not_allowed);
                    const auto allow = response->header("Allow").value_or("");
                    EXPECT_NE(allow.find("GET"), std::string_view::npos);
                    EXPECT_NE(allow.find("HEAD"), std::string_view::npos);
                    EXPECT_EQ(response->header("X-All-Routes").value_or(""), "present");
                    EXPECT_FALSE(response->header("X-Router").has_value());
                    EXPECT_TRUE((co_await response->bytes()).has_value());
                }
            }
            for (const auto path : {"/api/body", "/api/upload", "/api/bounded-upload"}) {
                auto response = co_await client.executor().post(path).body("four").send();
                EXPECT_TRUE(response.has_value());
                if (response) {
                    EXPECT_EQ(response->status(), ruvia::http_status::ok);
                    EXPECT_EQ(response->header("X-Router").value_or(""), "scoped");
                    const auto content = co_await response->bytes();
                    EXPECT_TRUE(content.has_value());
                    if (content) {
                        EXPECT_EQ(content->text(), "four");
                    }
                }
                auto oversized = co_await client.executor().post(path).body("large").send();
                EXPECT_TRUE(oversized.has_value());
                if (oversized) {
                    EXPECT_EQ(oversized->status(), ruvia::http_status::content_too_large);
                    const auto rejected = co_await oversized->bytes();
                    EXPECT_TRUE(rejected.has_value());
                    if (rejected) {
                        EXPECT_EQ(rejected->text(), "router error");
                    }
                }
            }
            {
                auto response = co_await client.executor().post("/outer-body").body("four").send();
                EXPECT_TRUE(response.has_value());
                if (response) {
                    EXPECT_EQ(response->status(), ruvia::http_status::ok);
                    const auto content = co_await response->bytes();
                    EXPECT_TRUE(content.has_value());
                    if (content) {
                        EXPECT_EQ(content->text(), "left for the outer handler");
                    }
                }
            }
            co_await check(client, "GET", "/api/fail", ruvia::http_status::conflict, "router error");
            co_await check(client, "GET", "/api/stream-fail", ruvia::http_status::conflict, "router error");
            auto misuse = co_await client.executor().get("/api/twice").send();
            EXPECT_TRUE(misuse.has_value());
            if (misuse) {
                EXPECT_EQ(misuse->status(), ruvia::http_status::internal_server_error);
                const auto misuse_body = co_await misuse->bytes();
                EXPECT_TRUE(misuse_body.has_value());
                if (misuse_body) {
                    EXPECT_NE(misuse_body->text().find("next_called_multiple_times"), std::string_view::npos);
                }
            }
            EXPECT_EQ(single_shot_calls, 1);
            co_await check(client, "GET", "/api/limited", ruvia::http_status::ok, "missing");
            co_await check(client, "GET", "/api/limited", ruvia::http_status::too_many_requests, "router error");
            co_await check(client, "PROPFIND", "/extension", ruvia::http_status::ok, "missing");
            co_await check(client, "UNREGISTERED", "/extension", ruvia::http_status::not_implemented, "router error");
            auto absent = co_await client.executor().get("/apix/missing").send();
            EXPECT_TRUE(absent.has_value());
            if (absent) {
                EXPECT_EQ(absent->status(), ruvia::http_status::not_found);
                EXPECT_FALSE(absent->header("X-Router").has_value());
                EXPECT_TRUE((co_await absent->bytes()).has_value());
            }
            EXPECT_GE(errors, 7);
            bool truncated = false;
            auto committed_fail = co_await client.executor().get("/api/committed-fail").send();
            if (!committed_fail) {
                truncated = true;
            } else {
                const auto body = co_await committed_fail->bytes();
                truncated = !body.has_value();
            }
            EXPECT_TRUE(truncated);
            EXPECT_EQ(connection_failures, 1);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, public_router_freeze_rejects_ambiguity_and_rolls_back_middleware_lifetimes) {
    using namespace public_router_test;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto& worker = loop_for_worker.worker();
        for (const auto other : {"/items/:second", "/%69tems/:first"}) {
            ruvia::router conflict(worker);
            conflict.add("GET", "/items/:first", &parameter);
            conflict.add("GET", other, &parameter);
            EXPECT_THROW(conflict.freeze(), std::invalid_argument);
        }
        ruvia::router extension(worker);
        extension.add("PROPFIND", "/items/:id", &parameter);
        EXPECT_THROW(extension.freeze(), std::invalid_argument);
        auto first = std::make_shared<lifetime>();
        auto second = std::make_shared<lifetime>();
        second->fail_ = true;
        {
            ruvia::router routes(worker);
            struct freeze_on_copy final {
                ruvia::router& routes_;

                explicit freeze_on_copy(ruvia::router& owner) :
                    routes_(owner) {}
                freeze_on_copy(const freeze_on_copy& other) :
                    routes_(other.routes_) {
                    routes_.freeze();
                }

                ruvia::task<ruvia::http_response> operator()(ruvia::context& context) const {
                    return parameter(context);
                }
            };
            const freeze_on_copy handler(routes);
            EXPECT_THROW(routes.get("/items/:id", handler), std::logic_error);
            routes.use<counted_middleware>(first);
            routes.use<counted_middleware>(second);
            routes.add("GET", "/items/:id", &parameter);
            EXPECT_THROW(routes.freeze(), std::runtime_error);
            EXPECT_EQ(first->live_, 0);
            EXPECT_EQ(first->destroyed_, 1);
            EXPECT_EQ(second->live_, 0);
            second->fail_ = false;
            routes.freeze();
            EXPECT_EQ(first->live_, 1);
            EXPECT_EQ(second->live_, 1);
            EXPECT_THROW(routes.freeze(), std::logic_error);
        }
        EXPECT_EQ(first->live_, 0);
        EXPECT_EQ(first->destroyed_, 2);
        EXPECT_EQ(second->live_, 0);
        EXPECT_EQ(second->destroyed_, 1);
        attachment.request_stop();
        co_return;
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, public_router_retains_cold_dispatch_after_facade_destruction_and_joins_cancellation) {
    using namespace public_router_test;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket peer(io);
    peer.connect(acceptor.local_endpoint());
    auto accepted = acceptor.accept();
    const std::string request = "GET /wait HTTP/1.1\r\nHost: localhost\r\n\r\n";
    asio::write(peer, asio::buffer(request));
    auto state = std::make_shared<lifetime>();
    bool cancelled = false;
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto& worker = loop_for_worker.worker();
        ruvia::worker_signal entered(worker);
        auto routes = std::make_unique<ruvia::router>(worker);
        routes->use<counted_middleware>(state);
        routes->add("GET", "/wait", [&](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            entered.notify();
            cancelled = co_await ruvia::sleep_for(context.worker(), 1h, context.stop_token()) == ruvia::sleep_status::cancelled;
            co_return context.text("cancelled");
        });
        routes->freeze();
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            auto pending = routes->dispatch(stream);
            routes.reset();
            EXPECT_EQ(state->live_, 1);
            co_await std::move(pending);
        }});
        co_await server.add_connection_service({.address_ = "127.0.0.1", .http_ = acceptor.local_endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        co_await server.start();
        server.adopt({.address_ = "127.0.0.1", .port_ = acceptor.local_endpoint().port()}, accepted.release());
        co_await entered.wait();
        EXPECT_EQ(routes, nullptr);
        EXPECT_EQ(state->live_, 1);
        co_await server.shutdown();
        EXPECT_TRUE(cancelled);
        EXPECT_EQ(state->live_, 0);
        EXPECT_EQ(state->destroyed_, 1);
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, public_router_applies_host_representation_policies_and_its_rate_limit) {
    using namespace public_router_test;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto& worker = loop_for_worker.worker();
        {
            ruvia::router invalid(worker);
            EXPECT_THROW(invalid.set_rate_limit({.rule_ = {.max_requests_ = 0, .window_ = 1s}}), std::invalid_argument);
            EXPECT_THROW(invalid.set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = 1s}, .capacity_per_worker_ = 3}), std::invalid_argument);
        }
        static const std::string text_body(4096, 'r');
        ruvia::router routes(worker);
        routes.set_rate_limit({.rule_ = {.max_requests_ = 4, .window_ = 60s}, .capacity_per_worker_ = 64});
        routes.on_error([](ruvia::context& context, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
            co_return context.text("router error", {.status_ = error.status()});
        });
        routes.add("GET", "/text", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text(text_body);
        });
        routes.stream("GET", "/stream", [](ruvia::context& context) -> ruvia::task<void> {
            static const std::array headers{ruvia::http_header_view{"Content-Type", "text/plain"}};
            if (co_await context.stream({.headers_ = headers}).commit() == ruvia::stream_commit_result::body) {
                co_await context.stream().write(std::string_view(text_body));
            }
        });
        routes.freeze();
        EXPECT_THROW(routes.set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = 1s}}), std::logic_error);

        ruvia::http_server server(attachment.loop(),
            {.request_stream_ =
                    [&](ruvia::request_stream& stream) {
            return routes.dispatch(stream);
        }},
            {.compression_ = ruvia::compression_config{.min_bytes_ = 16}, .cors_ = ruvia::http_cors_policy_options{.allow_any_origin_ = true, .reflect_request_headers_ = true}});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            for (const auto path : {"/text", "/stream"}) {
                auto response = co_await client.executor().get(path).set_header("Origin", "https://site.test").set_header("Accept-Encoding", "gzip").configure({.decode_content_ = false}).send();
                EXPECT_TRUE(response.has_value()) << path;
                if (response) {
                    EXPECT_EQ(response->status(), ruvia::http_status::ok) << path;
                    EXPECT_EQ(response->header("Content-Encoding").value_or(""), "gzip") << path;
                    EXPECT_EQ(response->header("Access-Control-Allow-Origin").value_or(""), "*") << path;
                    const auto encoded = co_await response->bytes();
                    EXPECT_TRUE(encoded.has_value()) << path;
                    if (encoded) {
                        EXPECT_LT(encoded->size(), text_body.size()) << path;
                    }
                }
            }
            auto preflight = co_await client.executor().request("OPTIONS", "/text").set_header("Origin", "https://site.test").set_header("Access-Control-Request-Method", "GET").send();
            EXPECT_TRUE(preflight.has_value());
            if (preflight) {
                EXPECT_EQ(preflight->status(), ruvia::http_status::no_content);
                EXPECT_EQ(preflight->header("Access-Control-Allow-Origin").value_or(""), "*");
                EXPECT_TRUE((co_await preflight->bytes()).has_value());
            }
            co_await check(client, "GET", "/text", ruvia::http_status::ok, text_body);
            auto limited = co_await client.executor().get("/missing").send();
            EXPECT_TRUE(limited.has_value());
            if (limited) {
                EXPECT_EQ(limited->status(), ruvia::http_status::too_many_requests);
                EXPECT_TRUE(limited->header("Retry-After").has_value());
                const auto limited_body = co_await limited->bytes();
                EXPECT_TRUE(limited_body.has_value());
                if (limited_body) {
                    EXPECT_EQ(limited_body->text(), "router error");
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, public_router_routes_websocket_and_connect_upgrades_over_http1_and_http2) {
    using namespace public_router_test;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop = attachment.loop();
        std::string calls;
        unsigned errors = 0;
        ruvia::router routes(loop.worker());
        routes.on_error([&errors](ruvia::context& context, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
            ++errors;
            co_return context.text("router error", {.status_ = error.status()});
        });
        upgrade_marker marker{calls, 'W'};
        // Both trailing configurations are members of the handler being moved.
        struct room_route final {
            ruvia::websocket_route_config config_{.subprotocols_ = {"room.messaging.v2", "room.v1"}, .require_subprotocol_ = true};

            ruvia::task<void> operator()(ruvia::upgraded_context& context, ruvia::websocket& socket) const {
                return echo_websocket(context, socket);
            }
        };
        room_route room;
        const auto& protocols = room.config_;
        routes.websocket("/ws/:room", marker, std::move(room), protocols);
        marker.tag_ = 'T';
        struct plain_route final {
            ruvia::http_tunnel_route_config config_{};

            plain_route() = default;
            plain_route(plain_route&& other) noexcept :
                config_(other.config_) {
                other.config_.datagrams_ = true;
            }

            ruvia::task<void> operator()(ruvia::upgraded_context& context, ruvia::http_tunnel& tunnel) const {
                return echo_tunnel(context, tunnel);
            }
        };
        plain_route tunnel_handler;
        const auto& tunnel_options = tunnel_handler.config_;
        routes.connect("echo.test:443", marker, std::move(tunnel_handler), tunnel_options);
        routes.group("/.well-known", upgrade_marker{calls, 'G'}, [&calls](auto& group) {
            group.group("/masque", upgrade_marker{calls, 'M'}, [&calls](auto& nested) {
                nested.connect_protocol("connect-udp", "/udp/:host/:port/", upgrade_marker{calls, 'U'}, &echo_udp);
            });
        });
        routes.freeze();

        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) {
            return routes.dispatch(stream);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        std::exception_ptr failure;
        try {
            co_await server.start();
            for (const auto protocol : {
                     ruvia::http_client_versions{.http2_ = false},
#if defined(RUVIA_ENABLE_HTTP2)
                     ruvia::http_client_versions{.http1_ = false},
#endif
                 }) {
                const std::string label = protocol == ruvia::http_client_versions{.http2_ = false} ? "HTTP/1.1" : "h2c";
                ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = protocol});
                std::exception_ptr exchange_failure;
                try {
                    calls.clear();
                    {
                        auto session_result = co_await client.executor().websocket("/ws/lobby").subprotocol("room.v1").subprotocol("room.messaging.v2").connect();
                        EXPECT_TRUE(session_result.has_value()) << label;
                        if (session_result) {
                            auto& session = *session_result;
                            EXPECT_EQ(session.subprotocol(), "room.messaging.v2") << label;
                            co_await session.text("hello");
                            const auto message = co_await session.read();
                            EXPECT_TRUE(message.has_value()) << label;
                            if (message) {
                                EXPECT_EQ(message->text(), "lobby:hello") << label;
                            }
                            co_await session.close();
                            EXPECT_FALSE(co_await session.read()) << label;
                        }
                    }
                    {
                        auto opened = co_await client.executor().connect("echo.test:443").open();
                        EXPECT_TRUE(opened.has_value()) << label;
                        auto* tunnel = opened ? opened->tunnel() : nullptr;
                        EXPECT_TRUE(tunnel != nullptr) << label;
                        if (tunnel != nullptr) {
                            EXPECT_EQ(tunnel->status().value(), 200) << label;
                            co_await tunnel->stream().write(std::string_view("tunnel bytes"));
                            co_await tunnel->stream().finish();
                            std::string echoed;
                            while (auto chunk = co_await tunnel->stream().read_text()) {
                                echoed.append(*chunk);
                            }
                            EXPECT_EQ(echoed, "tunnel bytes") << label;
                        }
                    }
                    {
                        auto opened = co_await client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open();
                        EXPECT_TRUE(opened.has_value()) << label;
                        auto* tunnel = opened ? opened->tunnel() : nullptr;
                        EXPECT_TRUE(tunnel != nullptr) << label;
                        if (tunnel != nullptr) {
                            auto channel = tunnel->stream().udp();
                            co_await channel.write(std::string_view("datagram"));
                            const auto packet = co_await channel.read();
                            EXPECT_TRUE(packet.has_value()) << label;
                            if (packet) {
                                EXPECT_EQ(packet->text(), "datagram") << label;
                            }
                            co_await channel.finish();
                            EXPECT_FALSE((co_await channel.read()).has_value()) << label;
                        }
                    }
                    EXPECT_EQ(calls, "WTGMU") << label;
                    {
                        auto refused = co_await client.executor().connect("other.test:443").open();
                        EXPECT_TRUE(refused.has_value()) << label;
                        auto* response = refused ? refused->response() : nullptr;
                        EXPECT_TRUE(response != nullptr) << label;
                        if (response != nullptr) {
                            EXPECT_FALSE(response->status().is_successful()) << label;
                            EXPECT_TRUE((co_await response->bytes()).has_value()) << label;
                        }
                    }
                    const auto before = errors;
                    auto plain = co_await client.executor().get("/ws/lobby").send();
                    EXPECT_TRUE(plain.has_value()) << label;
                    if (plain) {
                        EXPECT_EQ(plain->status(), ruvia::http_status::bad_request) << label;
                        const auto plain_body = co_await plain->bytes();
                        EXPECT_TRUE(plain_body.has_value()) << label;
                        if (plain_body) {
                            EXPECT_EQ(plain_body->text(), "router error") << label;
                        }
                    }
                    EXPECT_EQ(errors, before + 1) << label;
                } catch (...) {
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) {
                    std::rethrow_exception(exchange_failure);
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, public_router_lends_borrowed_clients_and_state_to_session_middleware) {
    using namespace public_router_test;
    ruvia::test::redis_session_store_peer peer;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto& worker = loop_for_worker.worker();
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::redis_client redis(attachment.loop(), {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = 2s, .command_timeout_ = 2s});
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        visit_counter visits;
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            ruvia::router routes(worker);
            routes.install(ruvia::bind_redis("default", redis)).bind_http_client("default", client).bind_worker_state(visits);
            EXPECT_THROW(routes.install(ruvia::bind_redis("default", redis)), std::invalid_argument);
            EXPECT_THROW(routes.bind_http_client("default", client), std::invalid_argument);
            EXPECT_THROW(routes.bind_worker_state(visits), std::invalid_argument);
            routes.use<ruvia::redis_session_middleware>(ruvia::redis_session_config{.session_ = {.cookie_name_ = "sid"}});
            routes.add("GET", "/set", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
                ++context.worker_state<visit_counter>().visits_;
                ruvia::session(context).set_raw_payload("private");
                co_return context.text("set");
            });
            routes.add("GET", "/read", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
                ++context.worker_state<visit_counter>().visits_;
                const auto& value = ruvia::session(context);
                co_return context.text(value.payload().empty() ? "empty" : value.payload());
            });
            routes.add("GET", "/rotate", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
                ruvia::session(context).regenerate();
                co_return context.text("rotate");
            });
            routes.add("GET", "/plain", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
                co_return context.text("plain");
            });
            routes.add("GET", "/relay", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
                auto upstream = co_await context.http_client().get("/plain").send();
                if (!upstream) {
                    throw std::runtime_error(std::string(upstream.error().message()));
                }
                const auto content = co_await upstream->bytes();
                if (!content) {
                    throw std::runtime_error(std::string(content.error().message()));
                }
                const auto stored = co_await ruvia::redis(context).get("absent");
                co_return context.text(std::string(content->text()) + (stored ? ":stored" : ":absent"));
            });
            routes.freeze();
            EXPECT_THROW(routes.install(ruvia::bind_redis("other", redis)), std::logic_error);

            ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) {
                return routes.dispatch(stream);
            }});
            server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
            std::exception_ptr serving_failure;
            try {
                co_await server.start();
                const auto request = [&](std::string_view path, std::string_view cookie) -> ruvia::task<std::pair<std::string, std::string>> {
                    auto builder = client.executor().get(path);
                    if (!cookie.empty()) {
                        builder.set_header("Cookie", cookie);
                    }
                    auto response = co_await std::move(builder).send();
                    EXPECT_TRUE(response.has_value()) << path;
                    std::string set_cookie(response ? response->header("Set-Cookie").value_or("") : "");
                    set_cookie = set_cookie.substr(0, set_cookie.find(';'));
                    const auto content = response ? co_await response->bytes() : tl::unexpected(response.error());
                    EXPECT_TRUE(content.has_value()) << path;
                    co_return std::pair<std::string, std::string>(content ? content->text() : std::string_view{}, std::move(set_cookie));
                };
                const auto [created_body, created] = co_await request("/set", {});
                EXPECT_EQ(created_body, "set");
                EXPECT_TRUE(created.starts_with("sid="));
                EXPECT_EQ(created.size(), std::size_t{4 + 48});
                EXPECT_EQ((co_await request("/read", created)).first, "private");
                const auto [rotated_body, rotated] = co_await request("/rotate", created);
                EXPECT_EQ(rotated_body, "rotate");
                EXPECT_TRUE(rotated.starts_with("sid="));
                EXPECT_NE(rotated, created);
                EXPECT_EQ((co_await request("/read", created)).first, "empty");
                EXPECT_EQ((co_await request("/read", rotated)).first, "private");
                EXPECT_EQ(visits.visits_, 4U);
                EXPECT_EQ((co_await request("/relay", {})).first, "plain:absent");
            } catch (...) {
                serving_failure = std::current_exception();
            }
            co_await server.shutdown();
            if (serving_failure) {
                std::rethrow_exception(serving_failure);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await redis.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}
#endif

// A buffered body read through the router is bounded per call on every
// protocol: a timeout or stop ends only that call, the bytes that arrived stay
// buffered, and the next call returns the whole body.
TEST(Ruvia, public_router_buffered_body_reads_honour_their_operation) {
    using namespace std::chrono_literals;
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        unsigned phase = 0;
        unsigned rejected = 0;
        unsigned prestopped = 0;
        unsigned interruptions = 0;
        std::size_t terminated_dispatches = 0;
        unsigned unexpected_route_calls = 0;
        const auto code_of = [](auto operation) -> ruvia::task<std::error_code> {
            try {
                (void)co_await std::move(operation);
            } catch (const std::system_error& error) {
                co_return error.code();
            }
            co_return std::error_code{};
        };
        const auto loop = attachment.loop();
        ruvia::router routes(loop.worker());
        routes.add("POST", "/buffered", [&](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            for (const auto attempt : {0, 1, 2}) {
                try {
                    if (attempt == 0) {
                        (void)context.read_body_text_view({.timeout_ = 0ms});
                    } else if (attempt == 1) {
                        (void)context.read_body_bytes_view({.timeout_ = -1ms});
                    } else {
                        (void)context.discard_body({.timeout_ = 0ms});
                    }
                } catch (const std::invalid_argument&) {
                    ++rejected;
                }
            }
            ruvia::stop_source stopped;
            stopped.request_stop();
            prestopped += (co_await code_of(context.read_body_text_view({.stop_token_ = stopped.token()}))) == std::errc::operation_canceled;
            interruptions += (co_await code_of(context.read_body_text_view({.timeout_ = 50ms}))) == std::errc::timed_out;
            phase = 1;
            ruvia::stop_source stop;
            ruvia::task_group stopper(context.worker());
            const auto stop_later = [&]() -> ruvia::task<void> {
                (void)co_await ruvia::sleep_for(context.worker(), 50ms);
                std::thread([&stop] {
                    stop.request_stop();
                }).join();
            };
            stopper.spawn(stop_later());
            interruptions += (co_await code_of(context.read_body_bytes_view({.stop_token_ = stop.token()}))) == std::errc::operation_canceled;
            co_await stopper.join();
            phase = 2;
            co_return context.text(co_await context.read_body_text_view());
        });
        routes.stream("POST", "/reset-before-route", [&](ruvia::context&) -> ruvia::task<void> {
            ++unexpected_route_calls;
            co_return;
        });
        routes.freeze();
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            auto pending = routes.dispatch(stream);
            if (stream.request().path() == "/reset-before-route") {
                stream.reset_stream();  // HTTP/1 aborts the connection; H2/H3 reset only the request.
                EXPECT_THROW(co_await std::move(pending), std::logic_error);
                ++terminated_dispatches;
                co_return;
            }
            co_await std::move(pending);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = plain.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config tls{.address_ = "127.0.0.1", .https_ = secure.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        tls.http3_ = udp.endpoint().port();
#endif
        server.append_listener(std::move(tls));
        struct target final {
            std::string base_url_;
            ruvia::http_client_versions versions_;
            std::string label_;
        };
        std::vector<target> targets{{"http://127.0.0.1:" + std::to_string(plain.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, "HTTP/1"}};
#if defined(RUVIA_ENABLE_HTTP2)
        targets.push_back({"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, "HTTP/2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
        targets.push_back({"https://127.0.0.1:" + std::to_string(udp.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, "HTTP/3"});
#endif
        std::exception_ptr failure;
        try {
            co_await server.start();
            for (const auto& entry : targets) {
                ruvia::http_client_config config{.base_url_ = entry.base_url_, .versions_ = entry.versions_};
                config.tls_.ca_file_ = identity.ca_file_;
                config.request_timeout_ = 10s;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr exchange_failure;
                try {
                    const auto await_phase = [&](unsigned expected) -> ruvia::task<void> {
                        for (unsigned count = 0; phase != expected && count != 5000; ++count) {
                            (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                        }
                        EXPECT_EQ(phase, expected) << entry.label_;
                    };
                    phase = 0;
                    auto exchange = co_await client.executor().post("/buffered").upload({});
                    EXPECT_TRUE(exchange.has_value()) << entry.label_;
                    if (exchange) {
                        EXPECT_TRUE((co_await exchange->body().write("abc")).has_value()) << entry.label_;
                        co_await await_phase(1);
                        EXPECT_TRUE((co_await exchange->body().write("def")).has_value()) << entry.label_;
                        co_await await_phase(2);
                        EXPECT_TRUE((co_await exchange->body().write("ghi")).has_value()) << entry.label_;
                        EXPECT_TRUE((co_await exchange->body().finish()).has_value()) << entry.label_;
                        auto response = co_await exchange->response();
                        EXPECT_TRUE(response.has_value()) << entry.label_;
                        if (response) {
                            EXPECT_EQ(response->status(), ruvia::http_status::ok) << entry.label_;
                            const auto content = co_await response->bytes();
                            EXPECT_TRUE(content.has_value()) << entry.label_;
                            if (content) {
                                EXPECT_EQ(content->text(), "abcdefghi") << entry.label_;
                            }
                        }
                    }
                    EXPECT_FALSE((co_await client.executor().post("/reset-before-route").send()).has_value()) << entry.label_;
                } catch (...) {
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) std::rethrow_exception(exchange_failure);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
        EXPECT_EQ(rejected, 3 * targets.size());
        EXPECT_EQ(prestopped, targets.size());
        EXPECT_EQ(interruptions, 2 * targets.size());
        EXPECT_EQ(terminated_dispatches, targets.size());
        EXPECT_EQ(unexpected_route_calls, 0);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, public_router_binds_http_clients_by_its_own_unique_aliases) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client first(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        ruvia::http_client second(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        const auto loop = attachment.loop();
        ruvia::router routes(loop.worker());
        routes.bind_http_client("one", first).bind_http_client("two", second).bind_http_client("default", first);
        EXPECT_THROW(routes.bind_http_client("one", second), std::invalid_argument);
        EXPECT_THROW(routes.bind_http_client("", first), std::invalid_argument);
        routes.add("GET", "/one", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text("one");
        });
        routes.add("GET", "/two", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text("two");
        });
        routes.add("GET", "/relay", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            auto one = co_await context.http_client("one").get("/one").send();
            if (!one) {
                throw std::runtime_error(std::string(one.error().message()));
            }
            const auto first_body = co_await one->bytes();
            if (!first_body) {
                throw std::runtime_error(std::string(first_body.error().message()));
            }
            auto two = co_await context.http_client("two").get("/two").send();
            if (!two) {
                throw std::runtime_error(std::string(two.error().message()));
            }
            const auto second_body = co_await two->bytes();
            if (!second_body) {
                throw std::runtime_error(std::string(second_body.error().message()));
            }
            co_return context.text(std::string(first_body->text()).append(":").append(second_body->text()));
        });
        routes.freeze();
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) {
            return routes.dispatch(stream);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port()});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto response = co_await first.executor().get("/relay").send();
            EXPECT_TRUE(response.has_value());
            if (response) {
                EXPECT_EQ(response->status(), ruvia::http_status::ok);
                const auto content = co_await response->bytes();
                EXPECT_TRUE(content.has_value());
                if (content) {
                    EXPECT_EQ(content->text(), "one:two");
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await first.shutdown();
        co_await second.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, public_router_defers_buffered_policy_until_wire_delivery) {
    using namespace public_router_test;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop = attachment.loop();
        ruvia::router routes(loop.worker());
        const auto select = [](ruvia::context& c) {
            c.response_overrides().header("X-Temporary-Policy", "earlier");
            return c.text("selected");
        };
        const auto buffered = [&](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
            co_return select(c);
        };
        routes.get("/plain", buffered);
        routes.add<scoped_header>("GET", "/middleware", buffered);
        routes.stream("GET", "/stream-buffered", [&](ruvia::context& c) -> ruvia::task<void> {
            c.respond(select(c));
            co_return;
        });
        routes.freeze();

        ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            co_await routes.dispatch(stream);
            stream.response_overrides().remove_header("X-Temporary-Policy");
            stream.response_overrides().header("X-Published-Policy", "later");
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port()});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            for (const auto path : {"/plain", "/middleware", "/stream-buffered"}) {
                SCOPED_TRACE(path);
                auto response = co_await client.executor().get(path).send();
                EXPECT_TRUE(response.has_value());
                if (response) {
                    EXPECT_EQ(response->status(), ruvia::http_status::ok);
                    EXPECT_FALSE(response->header("X-Temporary-Policy").has_value());
                    EXPECT_EQ(response->header("X-Published-Policy").value_or(""), "later");
                    const auto content = co_await response->bytes();
                    EXPECT_TRUE(content.has_value());
                    if (content) {
                        EXPECT_EQ(content->text(), "selected");
                    }
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, public_router_runs_on_error_and_retains_state_during_post_dispatch_406_recovery) {
    struct router_error_tag final {
        std::string label_{"router-owned"};
    };

    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    router_error_tag tag;

    const auto run = [&]() -> ruvia::task<void> {
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        const auto loop = attachment.loop();
        ruvia::http_client client(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}});
        ruvia::router routes(loop.worker());
        routes.bind_worker_state(tag).on_error([](ruvia::context& c, ruvia::http_error_view info) -> ruvia::task<ruvia::http_response> {
            const auto& owned = c.worker_state<router_error_tag>();
            co_return c.text("custom-406:" + owned.label_, {.status_ = info.status()});
        });
        routes.get("/plain", [](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
            co_return c.text("hello");
        });
        routes.freeze();

        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) {
            return routes.dispatch(stream);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port()});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto response = co_await client.executor().get("/plain").set_header("Accept-Encoding", "gzip;q=1, identity;q=0").send();
            EXPECT_TRUE(response.has_value());
            if (response) {
                EXPECT_EQ(response->status(), ruvia::http_status::not_acceptable);
                const auto content = co_await response->bytes();
                EXPECT_TRUE(content.has_value());
                if (content) {
                    EXPECT_EQ(content->text(), "custom-406:router-owned");
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

namespace standalone_router_test {

RUVIA_MODEL(
    patch_item_input,
    RUVIA_REQUIRED_FIELD(title, ruvia::model_string, RUVIA_MIN_CHARS(2, "title requires at least 2 codepoints"), RUVIA_MAX_BYTES(32, "title exceeds byte ceiling")),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<ruvia::model_string>));

class public_surface_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/public-api-surface")

    RUVIA_ROUTES_BEGIN(public_surface_controller)
    RUVIA_GET("/ping", ping);
    RUVIA_GET("/proxy", proxy);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> ping(ruvia::context& c) {
        co_return c.text(ruvia::static_text("standalone-pong"));
    }

    ruvia::task<ruvia::http_response> proxy(ruvia::context& c) {
        auto upstream = co_await c.http_client("upstream").get("/backend").send();
        if (!upstream) {
            throw std::runtime_error(std::string(upstream.error().message()));
        }
        const auto body = co_await upstream->bytes();
        if (!body) {
            throw std::runtime_error(std::string(body.error().message()));
        }
        co_return c.text(body->text());
    }
};

}  // namespace standalone_router_test

TEST(Ruvia, standalone_router_mounts_macro_controllers_and_test_app_exposes_worker_loop) {
    using namespace standalone_router_test;

    ruvia::worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 64});
    pool.start();
    const auto server_loop = pool.loop(0);

    std::unique_ptr<ruvia::router> standalone_router;
    std::unique_ptr<ruvia::http_server> standalone_server;
    asio::io_context reservation_io;
    ruvia::test::tcp_port_reservation port_lease(reservation_io);
    const std::uint16_t bound_port = port_lease.endpoint().port();

    auto boot = [&]() -> ruvia::task<void> {
        standalone_router = std::make_unique<ruvia::router>(server_loop.worker());
        standalone_router->controllers<public_surface_controller>();
        standalone_router->get("/backend", [](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
            co_return c.text("from-standalone-router");
        });
        standalone_router->get<ruvia::query_model<patch_item_input>>("/typed", [](ruvia::context& c, const patch_item_input& input) -> ruvia::task<ruvia::http_response> {
            co_return c.text(input.get<"title">().view());
        });
        standalone_router->freeze();

        standalone_server = std::make_unique<ruvia::http_server>(
            server_loop,
            ruvia::http_server_callbacks{
                .request_stream_ = [&](ruvia::request_stream& stream) {
            return standalone_router->dispatch(stream);
        },
            });
        standalone_server->append_listener({.address_ = "127.0.0.1", .http_ = bound_port, .dispatch_ = ruvia::listener_dispatch::request_stream});
        co_await standalone_server->start();
    };
    server_loop.submit(boot()).take_value().take_value();

    // Exercise test_app::loop(), test_app::worker(), and bind_http_client() calling the standalone router!
    {
        ruvia::test_app app;
        EXPECT_TRUE(app.loop().valid());
        EXPECT_TRUE(app.worker().valid());

        const std::string base_url = "http://127.0.0.1:" + std::to_string(bound_port);
        ruvia::http_client_config client_cfg;
        client_cfg.alias_ = "upstream";
        client_cfg.base_url_ = base_url;
        client_cfg.tls_.mode_ = ruvia::client_tls_mode::disabled;
        ruvia::http_client upstream_client(app.loop(), client_cfg);
        app.controllers<public_surface_controller>();
        app.bind_http_client("upstream", upstream_client);

        const auto ping_resp = app.dispatch(ruvia::test_request::get("/public-api-surface/ping"));
        EXPECT_EQ(ping_resp.status(), ruvia::http_status::ok);
        EXPECT_EQ(ping_resp.body(), "standalone-pong");

        const auto proxy_resp = app.dispatch(ruvia::test_request::get("/public-api-surface/proxy"));
        EXPECT_EQ(proxy_resp.status(), ruvia::http_status::ok);
        EXPECT_EQ(proxy_resp.body(), "from-standalone-router");

        // Also verify macro-mounted controller directly on standalone_router via upstream_client.
        const auto check_macro_on_router = [](ruvia::http_client& client) -> ruvia::task<std::string> {
            auto resp = co_await client.executor("upstream").get("/public-api-surface/ping").send();
            EXPECT_TRUE(resp.has_value());
            const auto body = resp ? co_await resp->bytes() : tl::unexpected(resp.error());
            EXPECT_TRUE(body.has_value());
            std::string text(body ? body->text() : std::string_view{});
            auto typed = co_await client.executor("upstream").get("/typed?title=received").send();
            EXPECT_TRUE(typed.has_value());
            if (typed) {
                EXPECT_EQ(typed->status(), ruvia::http_status::ok);
                const auto typed_body = co_await typed->bytes();
                EXPECT_TRUE(typed_body.has_value());
                if (typed_body) {
                    EXPECT_EQ(typed_body->text(), "received");
                }
            }
            co_await client.shutdown();
            co_return text;
        };
        auto submitted_task = app.loop().submit(check_macro_on_router(upstream_client)).take_value();
        while (!submitted_task.ready()) {
            (void)app.dispatch(ruvia::test_request::get("/public-api-surface/ping"));
        }
        EXPECT_EQ(std::move(submitted_task).take_value(), "standalone-pong");
    }

    const auto teardown = [](std::unique_ptr<ruvia::http_server>& server, std::unique_ptr<ruvia::router>& standalone) -> ruvia::task<void> {
        co_await server->shutdown();
        server.reset();
        standalone.reset();
    };
    server_loop.submit(teardown(standalone_server, standalone_router)).take_value().take_value();
    pool.join();
}

namespace error_503_handler_test {

class error_503_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/err503")
    RUVIA_ROUTES_BEGIN(error_503_controller)
    RUVIA_GET("/blocking", trigger);
    RUVIA_GET("/buffer", trigger);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> trigger(ruvia::context&) {
        throw std::runtime_error("trigger");
        co_return ruvia::http_response{};
    }
};

}  // namespace error_503_handler_test

TEST(Ruvia, router_on_error_maps_blocking_and_inbound_buffer_exceptions_to_503) {
    ruvia::test_app app;
    app.controllers<error_503_handler_test::error_503_controller>();
    app.on_error([](ruvia::context& context, ruvia::http_error_view) -> ruvia::task<ruvia::http_response> {
        if (context.request().path() == "/err503/blocking") {
            ruvia::stop_source stopped;
            stopped.request_stop();
            (co_await context.run_blocking([] {}, {.stop_token_ = stopped.token()})).take_value();
        }
        throw ruvia::inbound_buffer_limit_error();
        co_return ruvia::http_response{};
    });

    const auto blocking = app.dispatch(ruvia::test_request::get("/err503/blocking"));
    EXPECT_EQ(blocking.status(), ruvia::http_status::service_unavailable);
    EXPECT_NE(blocking.body().find("blocking_pool_unavailable"), std::string_view::npos);
    EXPECT_EQ(blocking.body().find("error_handler_failed"), std::string_view::npos);

    const auto buffer = app.dispatch(ruvia::test_request::get("/err503/buffer"));
    EXPECT_EQ(buffer.status(), ruvia::http_status::service_unavailable);
    EXPECT_NE(buffer.body().find("inbound_buffer_limit"), std::string_view::npos);
    EXPECT_EQ(buffer.body().find("error_handler_failed"), std::string_view::npos);
}

namespace public_router_test {

struct move_only_header_middleware final {
    explicit move_only_header_middleware(std::string value) :
        header_value_(std::make_unique<std::string>(std::move(value))) {}
    move_only_header_middleware(const move_only_header_middleware&) = delete;
    move_only_header_middleware& operator=(const move_only_header_middleware&) = delete;
    move_only_header_middleware(move_only_header_middleware&&) noexcept = default;
    move_only_header_middleware& operator=(move_only_header_middleware&&) noexcept = default;

    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next_step) {
        context.response_overrides().header("X-Move-Only", *header_value_);
        co_await next_step();
    }

    std::unique_ptr<std::string> header_value_;
};

struct copyable_header_middleware final {
    explicit copyable_header_middleware(std::string value) :
        header_value_(std::move(value)) {}

    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next_step) {
        context.response_overrides().header("X-Copyable", header_value_);
        co_await next_step();
    }

    std::string header_value_;
};

struct conditional_throw_copyable_middleware final {
    explicit conditional_throw_copyable_middleware(std::shared_ptr<bool> fail_flag) :
        fail_flag_(std::move(fail_flag)) {}

    conditional_throw_copyable_middleware(const conditional_throw_copyable_middleware& other) :
        fail_flag_(other.fail_flag_) {
        if (*fail_flag_) {
            throw std::runtime_error("copyable middleware failed during freeze");
        }
    }
    conditional_throw_copyable_middleware& operator=(const conditional_throw_copyable_middleware&) = default;
    conditional_throw_copyable_middleware(conditional_throw_copyable_middleware&&) noexcept = default;
    conditional_throw_copyable_middleware& operator=(conditional_throw_copyable_middleware&&) noexcept = default;

    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next_step) {
        co_await next_step();
    }

    std::shared_ptr<bool> fail_flag_;
};

template <typename mw_type>
concept can_app_use_value = requires(ruvia::application& app, mw_type&& mw) { app.use(std::move(mw)); };
template <typename mw_type>
concept can_app_use_at_value = requires(ruvia::application& app, mw_type&& mw) { app.use_at({.prefix_ = "/api"}, std::move(mw)); };
template <typename mw_type>
concept can_router_use_value = requires(ruvia::router& r, mw_type&& mw) { r.use(std::move(mw)); };
template <typename mw_type>
concept can_router_use_at_value = requires(ruvia::router& r, mw_type&& mw) { r.use_at({.prefix_ = "/api"}, std::move(mw)); };
template <typename mw_type>
concept can_router_get_value = requires(ruvia::router& r, mw_type&& mw) { r.get("/api", std::move(mw), &parameter); };
template <typename mw_type>
concept can_group_use_value = requires(ruvia::route_group<>& g, mw_type&& mw) { g.use(std::move(mw)); };
template <typename mw_type>
concept can_group_get_value = requires(ruvia::route_group<>& g, mw_type&& mw) { g.get("/items", std::move(mw), &parameter); };
template <typename mw_type>
concept can_router_group_value = requires(ruvia::router& r, mw_type&& mw) { r.group("/api", std::move(mw)); };
template <typename mw_type>
concept can_router_group_cb_value = requires(ruvia::router& r, mw_type&& mw) { r.group("/api", std::move(mw), [](ruvia::route_group<>&) {}); };
template <typename mw_type>
concept can_sub_group_value = requires(ruvia::route_group<>& g, mw_type&& mw) { g.group("/v1", std::move(mw)); };
template <typename mw_type>
concept can_sub_group_cb_value = requires(ruvia::route_group<>& g, mw_type&& mw) { g.group("/v1", std::move(mw), [](ruvia::route_group<>&) {}); };

static_assert(!can_app_use_value<move_only_header_middleware>);
static_assert(!can_app_use_at_value<move_only_header_middleware>);
static_assert(!can_router_use_value<move_only_header_middleware>);
static_assert(!can_router_use_at_value<move_only_header_middleware>);
static_assert(!can_router_get_value<move_only_header_middleware>);
static_assert(!can_group_use_value<move_only_header_middleware>);
static_assert(!can_group_get_value<move_only_header_middleware>);
static_assert(!can_router_group_value<move_only_header_middleware>);
static_assert(!can_router_group_cb_value<move_only_header_middleware>);
static_assert(!can_sub_group_value<move_only_header_middleware>);
static_assert(!can_sub_group_cb_value<move_only_header_middleware>);
static_assert(can_app_use_value<conditional_throw_copyable_middleware>);
static_assert(can_router_use_value<conditional_throw_copyable_middleware>);
static_assert(can_router_get_value<conditional_throw_copyable_middleware>);
static_assert(can_group_use_value<conditional_throw_copyable_middleware>);
static_assert(can_group_get_value<conditional_throw_copyable_middleware>);

}  // namespace public_router_test

TEST(Ruvia, router_rejects_move_only_group_or_app_middleware_and_rolls_back_route_freeze) {
    using namespace public_router_test;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);

    const auto run = [&]() -> ruvia::task<void> {
        const auto loop = attachment.loop();
        ruvia::router routes(loop.worker());
        auto fail_worker_state = std::make_shared<bool>(true);
        auto fail_second_middleware = std::make_shared<bool>(true);

        routes.use_worker_state<int>([fail_worker_state]() {
            if (*fail_worker_state) {
                throw std::runtime_error("worker state failed during freeze");
            }
            return 7;
        });
        routes.get("/copyable", copyable_header_middleware("preserved"), [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text("ok");
        });
        routes.get("/second", conditional_throw_copyable_middleware(fail_second_middleware), [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text("second");
        });

        routes.websocket("/retry", &echo_websocket, {.subprotocols_ = {"retry.v1"}, .require_subprotocol_ = true});

        // 1. First freeze fails in worker_states_; route middleware slots must stay intact.
        EXPECT_THROW(routes.freeze(), std::runtime_error);
        *fail_worker_state = false;

        // 2. Second freeze materializes /copyable's middleware, then fails on /second's middleware;
        //    rollback must destroy materialized instances while preserving the staged descriptors.
        EXPECT_THROW(routes.freeze(), std::runtime_error);
        *fail_second_middleware = false;

        // 3. Third freeze must succeed and serve the copyable route middleware cleanly.
        routes.freeze();

        ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& stream) {
            return routes.dispatch(stream);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto response = co_await client.executor().get("/copyable").send();
            EXPECT_TRUE(response.has_value());
            if (response) {
                EXPECT_EQ(response->status(), ruvia::http_status::ok);
                EXPECT_EQ(response->header("X-Copyable").value_or(""), "preserved");
                const auto body = co_await response->bytes();
                EXPECT_TRUE(body.has_value());
                if (body) {
                    EXPECT_EQ(body->text(), "ok");
                }
            }
            auto session = co_await client.executor().websocket("/retry").subprotocol("retry.v1").connect();
            EXPECT_TRUE(session.has_value());
            if (session) {
                EXPECT_EQ(session->subprotocol(), "retry.v1");
                co_await session->close();
                EXPECT_FALSE(co_await session->read());
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

namespace route_group_contract_test {

RUVIA_MODEL(
    group_order_input,
    RUVIA_REQUIRED_FIELD(sku, ruvia::model_string, RUVIA_MIN_CHARS(2, "sku requires at least 2 characters")),
    RUVIA_REQUIRED_FIELD(quantity, std::int32_t));

RUVIA_MODEL(
    group_other_model,
    RUVIA_REQUIRED_FIELD(tag, ruvia::model_string));

ruvia::task<ruvia::http_response> handle_order(ruvia::context& c, const group_order_input& input) {
    co_return c.text(std::string(input.get<"sku">().view()) + ":" + std::to_string(input.get<"quantity">()));
}

ruvia::task<ruvia::http_response> handle_wrong_model(ruvia::context& c, const group_other_model& input) {
    co_return c.text(input.get<"tag">().view());
}

ruvia::task<ruvia::http_response> handle_combined(ruvia::context& c, const group_order_input& order, const group_other_model& query) {
    co_return c.text(std::string(order.get<"sku">().view()) + ":" + std::to_string(order.get<"quantity">()) + ":" + std::string(query.get<"tag">().view()));
}

ruvia::task<ruvia::http_response> handle_swapped(ruvia::context& c, const group_other_model&, const group_order_input&) {
    co_return c.text("swapped");
}

using order_route_group = ruvia::route_group<group_order_input>;
static_assert(std::same_as<decltype(std::declval<ruvia::router&>().group<ruvia::json_body<group_order_input>>("/v1")), order_route_group>);

template <typename group_type, typename handler_type>
concept can_group_post = requires(group_type&& g, handler_type&& fn) {
    std::forward<group_type>(g).post("/orders", std::forward<handler_type>(fn));
};

template <typename group_type, typename modifier_type, typename handler_type>
concept can_group_post_with_modifier = requires(group_type&& g, handler_type&& fn) {
    std::forward<group_type>(g).template post<modifier_type>("/orders", std::forward<handler_type>(fn));
};

template <typename group_type, typename handler_type>
concept can_group_get = requires(group_type&& g, handler_type&& fn) {
    std::forward<group_type>(g).get("/a", std::forward<handler_type>(fn));
};

template <typename group_type, typename handler_type>
concept can_group_websocket = requires(group_type&& g, handler_type&& fn) {
    std::forward<group_type>(g).websocket("/ws", std::forward<handler_type>(fn));
};

template <typename group_type, typename mw_type, typename handler_type>
concept can_group_variadic_websocket = requires(group_type&& g, mw_type&& mw, handler_type&& fn) {
    std::forward<group_type>(g).websocket("/ws", std::forward<mw_type>(mw), std::forward<handler_type>(fn));
};

template <typename group_type, typename handler_type>
concept can_group_connect = requires(group_type&& g, handler_type&& fn) {
    std::forward<group_type>(g).connect("echo.test:443", std::forward<handler_type>(fn));
};

template <typename group_type, typename mw_type, typename handler_type>
concept can_group_variadic_connect = requires(group_type&& g, mw_type&& mw, handler_type&& fn) {
    std::forward<group_type>(g).connect("echo.test:443", std::forward<mw_type>(mw), std::forward<handler_type>(fn));
};

template <typename group_type>
concept can_group_subgroup_handle = requires(group_type&& g) {
    std::forward<group_type>(g).group("/sub");
};

template <typename group_type, typename cb_type>
concept can_group_subgroup_cb = requires(group_type&& g, cb_type&& cb) {
    std::forward<group_type>(g).group("/sub", std::forward<cb_type>(cb));
};

template <typename router_type, typename modifier_type, typename cb_type>
concept can_router_typed_group_cb = requires(router_type&& r, cb_type&& cb) {
    std::forward<router_type>(r).template group<modifier_type>("/v1", std::forward<cb_type>(cb));
};

template <typename router_type, typename mw_type, typename handler_type>
concept can_router_variadic_websocket = requires(router_type&& r, mw_type&& mw, handler_type&& fn) {
    std::forward<router_type>(r).websocket("/ws", std::forward<mw_type>(mw), std::forward<handler_type>(fn));
};

template <typename router_type, typename mw_type, typename handler_type>
concept can_router_variadic_connect = requires(router_type&& r, mw_type&& mw, handler_type&& fn) {
    std::forward<router_type>(r).connect("echo.test:443", std::forward<mw_type>(mw), std::forward<handler_type>(fn));
};

template <typename router_type, typename mw_type, typename handler_type>
concept can_router_variadic_connect_protocol = requires(router_type&& r, mw_type&& mw, handler_type&& fn) {
    std::forward<router_type>(r).connect_protocol("connect-udp", "/udp", std::forward<mw_type>(mw), std::forward<handler_type>(fn));
};

// Group-level model signature checking on named route_group<GroupModels...> and callback-form router.group<...>:
static_assert(can_group_post<order_route_group&, decltype(&handle_order)>);
static_assert(can_group_post<order_route_group&, decltype(&public_router_test::parameter)>);
static_assert(!can_group_post<order_route_group&, decltype(&handle_wrong_model)>);
static_assert(can_group_post_with_modifier<order_route_group&, ruvia::query_model<group_other_model>, decltype(&handle_combined)>);
static_assert(!can_group_post_with_modifier<order_route_group&, ruvia::query_model<group_other_model>, decltype(&handle_swapped)>);

using valid_order_group_cb = void (*)(order_route_group&);
using wrong_order_group_cb = void (*)(ruvia::route_group<group_other_model>&);
using plain_group_cb = void (*)(ruvia::route_group<>&);
static_assert(can_router_typed_group_cb<ruvia::router&, ruvia::json_body<group_order_input>, valid_order_group_cb>);
static_assert(!can_router_typed_group_cb<ruvia::router&, ruvia::json_body<group_order_input>, wrong_order_group_cb>);
static_assert(!can_router_typed_group_cb<ruvia::router, ruvia::json_body<group_order_input>, valid_order_group_cb>);

// Rvalue route_group chaining methods (get/post/websocket/connect/group) are deleted:
static_assert(can_group_get<ruvia::route_group<>&, decltype(&public_router_test::parameter)>);
static_assert(can_group_post<ruvia::route_group<>&, decltype(&public_router_test::parameter)>);
static_assert(can_group_websocket<ruvia::route_group<>&, decltype(&public_router_test::echo_websocket)>);
static_assert(can_group_variadic_websocket<ruvia::route_group<>&, public_router_test::scoped_header, decltype(&public_router_test::echo_websocket)>);
static_assert(can_group_connect<ruvia::route_group<>&, decltype(&public_router_test::echo_tunnel)>);
static_assert(can_group_variadic_connect<ruvia::route_group<>&, public_router_test::scoped_header, decltype(&public_router_test::echo_tunnel)>);
static_assert(can_group_subgroup_handle<ruvia::route_group<>&>);
static_assert(can_group_subgroup_cb<ruvia::route_group<>&, plain_group_cb>);

static_assert(!can_group_get<ruvia::route_group<>, decltype(&public_router_test::parameter)>);
static_assert(!can_group_post<ruvia::route_group<>, decltype(&public_router_test::parameter)>);
static_assert(!can_group_websocket<ruvia::route_group<>, decltype(&public_router_test::echo_websocket)>);
static_assert(!can_group_variadic_websocket<ruvia::route_group<>, public_router_test::scoped_header, decltype(&public_router_test::echo_websocket)>);
static_assert(!can_group_connect<ruvia::route_group<>, decltype(&public_router_test::echo_tunnel)>);
static_assert(!can_group_variadic_connect<ruvia::route_group<>, public_router_test::scoped_header, decltype(&public_router_test::echo_tunnel)>);
static_assert(!can_group_subgroup_handle<ruvia::route_group<>>);
static_assert(!can_group_subgroup_cb<ruvia::route_group<>, plain_group_cb>);

// Rvalue router variadic websocket / connect / connect_protocol are deleted (while lvalue router accepts them):
static_assert(can_router_variadic_websocket<ruvia::router&, public_router_test::scoped_header, decltype(&public_router_test::echo_websocket)>);
static_assert(can_router_variadic_connect<ruvia::router&, public_router_test::scoped_header, decltype(&public_router_test::echo_tunnel)>);
static_assert(can_router_variadic_connect_protocol<ruvia::router&, public_router_test::scoped_header, decltype(&public_router_test::echo_udp)>);

static_assert(!can_router_variadic_websocket<ruvia::router, public_router_test::scoped_header, decltype(&public_router_test::echo_websocket)>);
static_assert(!can_router_variadic_connect<ruvia::router, public_router_test::scoped_header, decltype(&public_router_test::echo_tunnel)>);
static_assert(!can_router_variadic_connect_protocol<ruvia::router, public_router_test::scoped_header, decltype(&public_router_test::echo_udp)>);

}  // namespace route_group_contract_test

TEST(Ruvia, route_group_binds_group_level_models_for_callback_and_named_groups) {
    using namespace route_group_contract_test;
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);

    const auto run = [&]() -> ruvia::task<void> {
        const auto loop = attachment.loop();
        ruvia::router routes(loop.worker());

        routes.group<ruvia::json_body<group_order_input>>("/v1", [](auto& g) {
            static_assert(std::same_as<decltype(g), ruvia::route_group<group_order_input>&>);
            g.post("/orders", &handle_order);
            g.template post<ruvia::query_model<group_other_model>>("/combined", &handle_combined);
        });

        auto v2 = routes.group<ruvia::json_body<group_order_input>>("/v2");
        v2.post("/orders", [](ruvia::context& c, const group_order_input& input) -> ruvia::task<ruvia::http_response> {
            co_return c.text("v2:" + std::string(input.get<"sku">().view()) + ":" + std::to_string(input.get<"quantity">()));
        });

        routes.freeze();

        ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& stream) {
            return routes.dispatch(stream);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();

            auto v1_ok = co_await client.executor()
                             .post("/v1/orders")
                             .set_header("Content-Type", "application/json")
                             .body(R"({"sku":"bk-9","quantity":3})")
                             .send();
            EXPECT_TRUE(v1_ok.has_value());
            if (v1_ok) {
                EXPECT_EQ(v1_ok->status(), ruvia::http_status::ok);
                const auto v1_body = co_await v1_ok->bytes();
                EXPECT_TRUE(v1_body.has_value());
                if (v1_body) {
                    EXPECT_EQ(v1_body->text(), "bk-9:3");
                }
            }

            auto combined_ok = co_await client.executor()
                                   .post("/v1/combined?tag=rush")
                                   .set_header("Content-Type", "application/json")
                                   .body(R"({"sku":"bk-9","quantity":5})")
                                   .send();
            EXPECT_TRUE(combined_ok.has_value());
            if (combined_ok) {
                EXPECT_EQ(combined_ok->status(), ruvia::http_status::ok);
                const auto combined_body = co_await combined_ok->bytes();
                EXPECT_TRUE(combined_body.has_value());
                if (combined_body) {
                    EXPECT_EQ(combined_body->text(), "bk-9:5:rush");
                }
            }

            auto v2_ok = co_await client.executor()
                             .post("/v2/orders")
                             .set_header("Content-Type", "application/json")
                             .body(R"({"sku":"item-42","quantity":7})")
                             .send();
            EXPECT_TRUE(v2_ok.has_value());
            if (v2_ok) {
                EXPECT_EQ(v2_ok->status(), ruvia::http_status::ok);
                const auto v2_body = co_await v2_ok->bytes();
                EXPECT_TRUE(v2_body.has_value());
                if (v2_body) {
                    EXPECT_EQ(v2_body->text(), "v2:item-42:7");
                }
            }

            auto invalid_payload = co_await client.executor()
                                       .post("/v1/orders")
                                       .set_header("Content-Type", "application/json")
                                       .body(R"({"sku":"x","quantity":1})")
                                       .send();
            EXPECT_TRUE(invalid_payload.has_value());
            if (invalid_payload) {
                EXPECT_EQ(invalid_payload->status(), ruvia::http_status::bad_request);
                const auto invalid_body = co_await invalid_payload->bytes();
                EXPECT_TRUE(invalid_body.has_value());
                if (invalid_body) {
                    EXPECT_NE(invalid_body->text().find("validation_failed"), std::string_view::npos);
                }
            }

            auto bad_media = co_await client.executor()
                                 .post("/v2/orders")
                                 .set_header("Content-Type", "text/plain")
                                 .body(R"({"sku":"item-42","quantity":7})")
                                 .send();
            EXPECT_TRUE(bad_media.has_value());
            if (bad_media) {
                EXPECT_EQ(bad_media->status(), ruvia::http_status::unsupported_media_type);
                EXPECT_TRUE((co_await bad_media->bytes()).has_value());
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, router_rejects_invalid_connect_protocol_and_charges_interrupted_body_reads) {
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io);
    const auto loop = attachment.loop();
    ruvia::test::tcp_port_reservation port(io);

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::router routes(loop.worker());
        const auto noop_tunnel = [](ruvia::upgraded_context&, ruvia::http_tunnel&) -> ruvia::task<void> {
            co_return;
        };
        {
            ruvia::router plain(loop.worker());
            const ruvia::http_tunnel_route_config datagrams{.datagrams_ = true};
            plain.connect("echo.test:443", public_router_test::scoped_header{}, noop_tunnel, datagrams);
            EXPECT_THROW(plain.freeze(), std::invalid_argument);
        }
        EXPECT_THROW(routes.connect_protocol("", "/tunnel", noop_tunnel), std::invalid_argument);
        EXPECT_THROW(routes.connect_protocol("websocket", "/ws", noop_tunnel), std::invalid_argument);
        EXPECT_THROW(routes.connect_protocol("WebSocket", "/ws2", noop_tunnel), std::invalid_argument);
        auto grp = routes.group("/g");
        EXPECT_THROW(grp.connect_protocol("", "/tunnel", noop_tunnel), std::invalid_argument);
        EXPECT_THROW(grp.connect_protocol("WebSocket", "/ws", noop_tunnel), std::invalid_argument);

        routes.post<ruvia::body_limit<100>>("/capped", [](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            bool timed_out = false;
            try {
                (void)co_await ctx.read_body_text_view({.timeout_ = std::chrono::milliseconds(20)});
            } catch (const std::system_error& err) {
                timed_out = (err.code() == std::errc::timed_out);
            }
            EXPECT_TRUE(timed_out);
            // Subsequent streaming read must enforce remaining quota (100 - 60 = 40 < 80 -> 413).
            while (const auto chunk = co_await ctx.body_stream().read_text()) {
                (void)chunk;
            }
            co_return ctx.text("unreachable");
        });
        routes.freeze();

        ruvia::http_server server(
            loop,
            {.request_stream_ = [&routes](ruvia::request_stream& stream) -> ruvia::task<void> {
            co_await routes.dispatch(stream);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        std::exception_ptr failure;
        try {
            co_await server.start();
            asio::ip::tcp::socket client_sock(io);
            auto connected = co_await ruvia::async_asio([&](auto handler) {
                client_sock.async_connect(port.endpoint(), std::move(handler));
            });
            EXPECT_TRUE(connected.ok());

            const std::string head_and_first_chunk =
                "POST /capped HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                "3c\r\n" +
                std::string(60, 'a') + "\r\n";
            auto wrote1 = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(client_sock, asio::buffer(head_and_first_chunk), std::move(handler));
            });
            EXPECT_TRUE(wrote1.ok());

            (void)co_await ruvia::sleep_for(loop.worker(), std::chrono::milliseconds(40));

            const std::string second_chunk = "50\r\n" + std::string(80, 'b') + "\r\n0\r\n\r\n";
            (void)co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(client_sock, asio::buffer(second_chunk), std::move(handler));
            });

            std::string raw_resp;
            std::array<char, 512> buf{};
            for (;;) {
                auto rd = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client_sock.async_read_some(asio::buffer(buf), std::move(handler));
                });
                if (!rd.ok() || rd.value() == 0) {
                    break;
                }
                raw_resp.append(buf.data(), rd.value());
            }
            EXPECT_TRUE(raw_resp.starts_with("HTTP/1.1 413 ")) << raw_resp;
            std::error_code ec;
            client_sock.close(ec);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, frozen_router_rejects_connect_protocol_with_logic_error_before_protocol_validation) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::router routes(loop.worker());
        auto group = routes.group("/v1");
        routes.freeze();
        const auto handler = [](ruvia::upgraded_context&, ruvia::http_tunnel&) -> ruvia::task<void> {
            co_return;
        };
        EXPECT_THROW(routes.connect_protocol("", "/ws", handler), std::logic_error);
        EXPECT_THROW(group.connect_protocol("", "/ws", handler), std::logic_error);
        attachment.request_stop();
        co_return;
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, router_rejections_and_ignored_upgrade_match_application_semantics) {
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io);
    const auto loop = attachment.loop();
    ruvia::test::tcp_port_reservation port(io);
    ruvia::test::tcp_port_reservation limited_port(io);

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::worker_signal h2_body_sent(loop.worker());
        bool h2_body_ready = false;

        ruvia::router routes(loop.worker());
        routes.use<public_router_test::unmatched_header>();
        routes.on_error([](ruvia::context& ctx, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
            auto response = ctx.text("router-error:" + std::string(error.code_.empty() ? "none" : error.code_), {.status_ = error.status_});
            response.header("X-Custom-Error", "router");
            co_return response;
        });
        routes.get("/hello", [](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            co_return ctx.text("ok");
        });
        routes.post<ruvia::body_limit<8>>("/small", [](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            (void)co_await ctx.read_body_text_view();
            co_return ctx.text("unreachable");
        });
        routes.post("/ignore-oversized", [&](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            while (!h2_body_ready) {
                co_await h2_body_sent.wait();
            }
            co_return ctx.text("ignored");
        });
        routes.get("/bad-final", [](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            // 426 without Upgrade fails HTTP/1 final-response commit validation.
            co_return ctx.text("missing-upgrade", {.status_ = ruvia::http_status::upgrade_required});
        });
        routes.websocket("/ws", [](ruvia::upgraded_context&, ruvia::websocket&) -> ruvia::task<void> {
            co_return;
        });
        routes.freeze();

        ruvia::router limited_routes(loop.worker());
        limited_routes.use<public_router_test::unmatched_header>();
        limited_routes.set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = std::chrono::seconds(60)}, .capacity_per_worker_ = 64});
        limited_routes.on_error([](ruvia::context& ctx, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
            auto response = ctx.text("router-rate:" + std::string(error.code_), {.status_ = error.status_});
            response.header("X-Custom-Error", "router");
            co_return response;
        });
        limited_routes.get("/ping", [](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            co_return ctx.text("pong");
        });
        limited_routes.freeze();

        ruvia::server_config cfg{};
        cfg.compression_ = ruvia::compression_config{.min_bytes_ = 1};
        cfg.max_stream_body_bytes_ = 32;

        ruvia::http_server server(
            loop,
            {.request_stream_ = [&routes](ruvia::request_stream& stream) {
            return routes.dispatch(stream);
        }},
            cfg);
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});

        ruvia::http_server limited_server(
            loop,
            {.request_stream_ = [&limited_routes](ruvia::request_stream& stream) {
            return limited_routes.dispatch(stream);
        }},
            cfg);
        limited_server.append_listener({.address_ = "127.0.0.1", .http_ = limited_port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});

        const auto exchange_raw = [&](const asio::ip::tcp::endpoint& ep, std::string_view wire) -> ruvia::task<std::string> {
            asio::ip::tcp::socket sock(io);
            const auto connected = co_await ruvia::async_asio([&](auto handler) {
                sock.async_connect(ep, std::move(handler));
            });
            EXPECT_TRUE(connected.ok());
            const auto wrote = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(sock, asio::buffer(wire), std::move(handler));
            });
            EXPECT_TRUE(wrote.ok());
            std::string reply;
            std::array<char, 1024> buf{};
            for (;;) {
                const auto rd = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    sock.async_read_some(asio::buffer(buf), std::move(handler));
                });
                if (!rd.ok() || rd.value() == 0) {
                    break;
                }
                reply.append(buf.data(), rd.value());
            }
            std::error_code ec;
            sock.close(ec);
            co_return reply;
        };

        std::exception_ptr failure;
        try {
            co_await server.start();
            co_await limited_server.start();

            // 1. Router 413 declared body limit (exceeds router body_limit<8>, within host max_stream_body_bytes_=32):
            // runs unmatched middleware + on_error, stays unencoded (not 406).
            for (const std::string_view ae : {std::string_view("identity;q=0"), std::string_view("gzip, identity;q=0")}) {
                const std::string req = "POST /small HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: " + std::string(ae) + "\r\nContent-Length: 20\r\nConnection: close\r\n\r\n";
                const auto resp = co_await exchange_raw(port.endpoint(), req);
                EXPECT_TRUE(resp.starts_with("HTTP/1.1 413 ")) << ae << ": " << resp;
                EXPECT_EQ(resp.find("Content-Encoding:"), std::string::npos) << resp;
                EXPECT_NE(resp.find("X-All-Routes: present\r\n"), std::string::npos) << resp;
                EXPECT_NE(resp.find("X-Custom-Error: router\r\n"), std::string::npos) << resp;
            }

            // 2. Router 429 rate limit: runs unmatched middleware + on_error, stays unencoded (not 406).
            {
                const auto first = co_await exchange_raw(limited_port.endpoint(), "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
                EXPECT_TRUE(first.starts_with("HTTP/1.1 200 ")) << first;
                for (const std::string_view ae : {std::string_view("identity;q=0"), std::string_view("gzip, identity;q=0")}) {
                    const std::string req = "GET /ping HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: " + std::string(ae) + "\r\nConnection: close\r\n\r\n";
                    const auto resp = co_await exchange_raw(limited_port.endpoint(), req);
                    EXPECT_TRUE(resp.starts_with("HTTP/1.1 429 ")) << ae << ": " << resp;
                    EXPECT_EQ(resp.find("Content-Encoding:"), std::string::npos) << resp;
                    EXPECT_NE(resp.find("X-All-Routes: present\r\n"), std::string::npos) << resp;
                    EXPECT_NE(resp.find("X-Custom-Error: router\r\n"), std::string::npos) << resp;
                }
            }

            // 3. Router WebSocket plain GET (400) & unsupported version (400 + Sec-WebSocket-Version: 13).
            for (const std::string_view ae : {std::string_view("identity;q=0"), std::string_view("gzip, identity;q=0")}) {
                const std::string plain_ws = "GET /ws HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: " + std::string(ae) + "\r\nConnection: close\r\n\r\n";
                const auto resp = co_await exchange_raw(port.endpoint(), plain_ws);
                EXPECT_TRUE(resp.starts_with("HTTP/1.1 400 ")) << ae << ": " << resp;
                EXPECT_EQ(resp.find("Content-Encoding:"), std::string::npos) << resp;
                EXPECT_NE(resp.find("X-All-Routes: present\r\n"), std::string::npos) << resp;
                EXPECT_NE(resp.find("X-Custom-Error: router\r\n"), std::string::npos) << resp;

                const std::string bad_ver =
                    "GET /ws HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: " + std::string(ae) +
                    "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 12\r\n\r\n";
                const auto ver_resp = co_await exchange_raw(port.endpoint(), bad_ver);
                EXPECT_TRUE(ver_resp.starts_with("HTTP/1.1 400 ")) << ae << ": " << ver_resp;
                EXPECT_EQ(ver_resp.find("Content-Encoding:"), std::string::npos) << ver_resp;
                EXPECT_NE(ver_resp.find("Sec-WebSocket-Version: 13\r\n"), std::string::npos) << ver_resp;
                EXPECT_NE(ver_resp.find("X-All-Routes: present\r\n"), std::string::npos) << ver_resp;
                EXPECT_NE(ver_resp.find("X-Custom-Error: router\r\n"), std::string::npos) << ver_resp;
            }

            // 4. Router HTTP/1 rejected_final_response runs router::on_error (not empty host routes), unencoded.
            {
                const auto resp = co_await exchange_raw(port.endpoint(), "GET /bad-final HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: identity;q=0\r\nConnection: close\r\n\r\n");
                EXPECT_TRUE(resp.starts_with("HTTP/1.1 500 ")) << resp;
                EXPECT_EQ(resp.find("Content-Encoding:"), std::string::npos) << resp;
                EXPECT_NE(resp.find("X-Custom-Error: router\r\n"), std::string::npos) << resp;
            }

            // 5. HTTP/1 ignored Upgrade: preserves keep-alive for subsequent requests on the same socket.
            {
                asio::ip::tcp::socket sock(io);
                const auto connected = co_await ruvia::async_asio([&](auto handler) {
                    sock.async_connect(port.endpoint(), std::move(handler));
                });
                EXPECT_TRUE(connected.ok());
                constexpr std::string_view first_req =
                    "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: custom/1\r\n\r\n";
                const auto w1 = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    asio::async_write(sock, asio::buffer(first_req), std::move(handler));
                });
                EXPECT_TRUE(w1.ok());
                std::string first_resp;
                std::array<char, 512> buf{};
                while (first_resp.find("\r\n\r\nok") == std::string::npos) {
                    const auto rd = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                        sock.async_read_some(asio::buffer(buf), std::move(handler));
                    });
                    EXPECT_TRUE(rd.ok() && rd.value() > 0);
                    if (!rd.ok() || rd.value() == 0) {
                        break;
                    }
                    first_resp.append(buf.data(), rd.value());
                }
                EXPECT_TRUE(first_resp.starts_with("HTTP/1.1 200 ")) << first_resp;
                EXPECT_EQ(first_resp.find("Connection: close"), std::string::npos) << first_resp;

                constexpr std::string_view second_req =
                    "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
                const auto w2 = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    asio::async_write(sock, asio::buffer(second_req), std::move(handler));
                });
                EXPECT_TRUE(w2.ok());
                std::string second_resp;
                for (;;) {
                    const auto rd = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                        sock.async_read_some(asio::buffer(buf), std::move(handler));
                    });
                    if (!rd.ok() || rd.value() == 0) {
                        break;
                    }
                    second_resp.append(buf.data(), rd.value());
                }
                EXPECT_TRUE(second_resp.starts_with("HTTP/1.1 200 ")) << second_resp;
                EXPECT_TRUE(second_resp.ends_with("\r\n\r\nok")) << second_resp;
                std::error_code ec;
                sock.close(ec);
            }

#if defined(RUVIA_ENABLE_HTTP2)
            // 6. HTTP/2 post-dispatch body failure uses effective router::on_error + unmatched middleware.
            {
                const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
                ruvia::http_client h2_client(loop, {.base_url_ = origin, .versions_ = ruvia::http_client_versions{.http1_ = false}});
                std::exception_ptr h2_failure;
                try {
                    auto upload = (co_await h2_client.executor().post("/ignore-oversized").set_header("Accept-Encoding", "identity;q=0").upload({})).value();
                    const std::string oversized(64, 'x');
                    (void)co_await upload.body().write(oversized);
                    (void)co_await upload.body().finish();
                    (void)co_await ruvia::sleep_for(loop.worker(), std::chrono::milliseconds(20));
                    h2_body_ready = true;
                    h2_body_sent.notify();
                    auto response = (co_await upload.response()).value();
                    EXPECT_EQ(response.status(), ruvia::http_status::content_too_large);
                    EXPECT_EQ(response.header("X-All-Routes"), std::optional<std::string_view>{"present"});
                    EXPECT_EQ(response.header("X-Custom-Error"), std::optional<std::string_view>{"router"});
                    EXPECT_FALSE(response.header("Content-Encoding").has_value());
                    (void)co_await response.bytes();
                } catch (...) {
                    h2_body_ready = true;
                    h2_body_sent.notify();
                    h2_failure = std::current_exception();
                }
                co_await h2_client.shutdown();
                if (h2_failure) {
                    std::rethrow_exception(h2_failure);
                }
            }
#endif
        } catch (...) {
            failure = std::current_exception();
        }
        co_await limited_server.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, router_buffered_body_limit_includes_prior_stream_reads) {
    asio::io_context io;
    ruvia::event_loop_attachment attachment(io);
    const auto loop = attachment.loop();
    ruvia::test::tcp_port_reservation port(io);

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::worker_signal chunk_read(loop.worker());
        bool first_chunk_consumed = false;
        bool second_chunk_consumed = false;

        ruvia::router routes(loop.worker());
        routes.post("/stream-then-buffer", [&chunk_read, &first_chunk_consumed](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            const auto first = co_await ctx.body_stream().read_text();
            std::string prefix(first.value_or(std::string_view{}));
            first_chunk_consumed = true;
            chunk_read.notify();
            const auto rest = co_await ctx.read_body_text_view();
            co_return ctx.text(prefix + "|" + std::string(rest));
        });
        routes.post("/stream-over-then-buffer", [&chunk_read, &first_chunk_consumed, &second_chunk_consumed](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            const auto first = co_await ctx.body_stream().read_text();
            (void)first;
            first_chunk_consumed = true;
            chunk_read.notify();
            const auto second = co_await ctx.body_stream().read_text();
            (void)second;
            second_chunk_consumed = true;
            chunk_read.notify();
            const auto rest = co_await ctx.read_body_text_view();
            co_return ctx.text(std::string(rest));
        });
        routes.freeze();

        ruvia::server_config cfg{};
        cfg.max_buffered_body_bytes_ = 16;
        cfg.max_stream_body_bytes_ = 64;

        ruvia::http_server server(
            loop,
            {.request_stream_ = [&routes](ruvia::request_stream& stream) {
            return routes.dispatch(stream);
        }},
            cfg);
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});

        const auto send_chunked = [&](std::string_view path, std::string_view first_chunk, std::string_view second_chunk, bool wait_second) -> ruvia::task<std::string> {
            first_chunk_consumed = false;
            second_chunk_consumed = false;
            asio::ip::tcp::socket sock(io);
            const auto connected = co_await ruvia::async_asio([&sock, ep = port.endpoint()](auto handler) {
                sock.async_connect(ep, std::move(handler));
            });
            EXPECT_TRUE(connected.ok());
            const auto format_chunk = [](std::string_view chunk) {
                std::array<char, 16> hex{};
                const auto [end, ec] = std::to_chars(hex.data(), hex.data() + hex.size(), chunk.size(), 16);
                EXPECT_EQ(ec, std::errc{});
                std::string wire(hex.data(), end);
                wire.append("\r\n");
                wire.append(chunk);
                wire.append("\r\n");
                return wire;
            };
            const std::string head_and_first =
                "POST " + std::string(path) +
                " HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n" +
                format_chunk(first_chunk);
            const auto wrote_first = co_await ruvia::async_asio<std::size_t>([&sock, &head_and_first](auto handler) {
                asio::async_write(sock, asio::buffer(head_and_first), std::move(handler));
            });
            EXPECT_TRUE(wrote_first.ok());
            while (!first_chunk_consumed) {
                co_await chunk_read.wait();
            }
            const std::string second_wire = format_chunk(second_chunk) + (wait_second ? "" : "0\r\n\r\n");
            const auto wrote_second = co_await ruvia::async_asio<std::size_t>([&sock, &second_wire](auto handler) {
                asio::async_write(sock, asio::buffer(second_wire), std::move(handler));
            });
            EXPECT_TRUE(wrote_second.ok());
            if (wait_second) {
                while (!second_chunk_consumed) {
                    co_await chunk_read.wait();
                }
                const std::string final_wire = "0\r\n\r\n";
                const auto wrote_final = co_await ruvia::async_asio<std::size_t>([&sock, &final_wire](auto handler) {
                    asio::async_write(sock, asio::buffer(final_wire), std::move(handler));
                });
                EXPECT_TRUE(wrote_final.ok());
            }
            std::string reply;
            std::array<char, 1024> buf{};
            for (;;) {
                const auto rd = co_await ruvia::async_asio<std::size_t>([&sock, &buf](auto handler) {
                    sock.async_read_some(asio::buffer(buf), std::move(handler));
                });
                if (!rd.ok() || rd.value() == 0) {
                    break;
                }
                reply.append(buf.data(), rd.value());
            }
            std::error_code ec;
            sock.close(ec);
            co_return reply;
        };

        std::exception_ptr failure;
        try {
            co_await server.start();

            // 10 + 6 == 16 (within max_buffered_body_bytes_): succeeds.
            const auto exact = co_await send_chunked("/stream-then-buffer", "0123456789", "abcdef", false);
            EXPECT_TRUE(exact.starts_with("HTTP/1.1 200 ")) << exact;
            EXPECT_TRUE(exact.ends_with("\r\n\r\n0123456789|abcdef")) << exact;

            // 10 + 7 == 17 > 16: buffered follow-up must account for prior streamed bytes.
            const auto exceeded = co_await send_chunked("/stream-then-buffer", "0123456789", "abcdefg", false);
            EXPECT_TRUE(exceeded.starts_with("HTTP/1.1 413 ")) << exceeded;

            // 10 + 10 == 20 > 16 already streamed before buffered follow-up: rejected with 413.
            const auto already_over = co_await send_chunked("/stream-over-then-buffer", "0123456789", "abcdefghij", true);
            EXPECT_TRUE(already_over.starts_with("HTTP/1.1 413 ")) << already_over;
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}
