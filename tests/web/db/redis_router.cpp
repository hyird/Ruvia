#include <chrono>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <asio/io_context.hpp>
#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/http_client.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/session.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#include "ruvia/redis_session.h"
#include "web/db/redis_session_peer.h"
#endif

#ifdef RUVIA_ENABLE_REDIS
namespace {

struct visit_counter final {
    unsigned visits_{};
};

}  // namespace

TEST(Ruvia, public_router_lends_borrowed_clients_and_state_to_session_middleware) {
    using namespace std::chrono_literals;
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
