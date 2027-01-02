#include <chrono>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/http_client.h"
#include "ruvia/http_server.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/session.h"
#ifdef RUVIA_ENABLE_REDIS
#include "db/redis_session_peer.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_session.h"
#endif

#ifdef RUVIA_ENABLE_REDIS
namespace {

struct visit_counter final {
    unsigned visits_{};
};

ruvia::task<std::pair<std::string, std::string>> http_get(ruvia::http_client& client, std::string_view path, std::string_view cookie = {}) {
    auto req = client.executor().get(path);
    if (!cookie.empty()) {
        req.set_header("Cookie", cookie);
    }
    auto resp = ruvia::http_client_test::unwrap_client(co_await std::move(req).send());
    std::string sc(resp.header("Set-Cookie").value_or(""));
    sc = sc.substr(0, sc.find(';'));
    const auto body = ruvia::http_client_test::unwrap_client(co_await resp.bytes());
    co_return std::pair<std::string, std::string>(body.text(), std::move(sc));
}

ruvia::task<void> run_router_lending(asio::io_context& io, ruvia::worker_ref loop, ruvia::worker_ref worker, std::uint16_t redis_port) {
    using namespace std::chrono_literals;
    ruvia::test::tcp_port_reservation port(io);
    ruvia::redis_client redis(loop, {.host_ = "127.0.0.1", .port_ = redis_port, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = 2s, .command_timeout_ = 2s});
    const auto base_url = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
    ruvia::http_client client(loop, ruvia::http_client_config{.base_url_ = base_url, .versions_ = {.http2_ = false}});
    visit_counter visits;
    std::exception_ptr failure;
    try {
        co_await redis.connect();
        ruvia::router routes(worker);
        routes.install(ruvia::bind_client(redis)).install(ruvia::bind_client(client)).bind_worker_state(visits);
        EXPECT_THROW(routes.install(ruvia::bind_client(redis, "default")), std::invalid_argument);
        EXPECT_THROW(routes.install(ruvia::bind_client(client, "default")), std::invalid_argument);
        EXPECT_THROW(routes.bind_worker_state(visits), std::invalid_argument);
        routes.use(ruvia::session_middleware(ruvia::redis_session_store_resolver(), ruvia::session_config{.cookie_name_ = "sid"}));
        class set_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.add("GET", "/set", &set_controller::set);
                r.add("GET", "/read", &set_controller::read);
                r.add("GET", "/rotate", &set_controller::rotate);
                r.add("GET", "/plain", &set_controller::plain);
                r.add("GET", "/relay", &set_controller::relay);
            }

        private:
            ruvia::task<ruvia::http_response> set(ruvia::buffered_context& c) {
                ++c.worker_state<visit_counter>().visits_;
                ruvia::session(c).set_raw_payload("private");
                co_return ruvia::response::text("set");
            }

            ruvia::task<ruvia::http_response> read(ruvia::buffered_context& c) {
                ++c.worker_state<visit_counter>().visits_;
                const auto& v = ruvia::session(c);
                co_return ruvia::response::text(v.payload().empty() ? "empty" : v.payload());
            }

            ruvia::task<ruvia::http_response> rotate(ruvia::buffered_context& c) {
                ruvia::session(c).regenerate();
                co_return ruvia::response::text("rotate");
            }

            ruvia::task<ruvia::http_response> plain(ruvia::buffered_context&) {
                co_return ruvia::response::text("plain");
            }

            ruvia::task<ruvia::http_response> relay(ruvia::buffered_context& c) {
                auto up = ruvia::http_client_test::unwrap_client(co_await ruvia::http(c).get("/plain").send());
                const auto body = ruvia::http_client_test::unwrap_client(co_await up.bytes());
                const auto stored = co_await ruvia::redis(c).get("absent");
                co_return ruvia::response::text(std::string(body.text()) + (stored ? ":stored" : ":absent"));
            }
        };
        routes.controller<set_controller>();
        routes.freeze();
        EXPECT_THROW(routes.install(ruvia::bind_client(redis, "other")), std::logic_error);

        ruvia::http_server server(loop, {.request_stream_ = [&routes](ruvia::request_stream& s) {
            return routes.dispatch(s);
        }});
        server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
        std::exception_ptr err;
        try {
            co_await server.start();
            const auto [b1, c1] = co_await http_get(client, "/set");
            EXPECT_TRUE(b1 == "set" && c1.starts_with("sid=") && c1.size() == 52U);
            EXPECT_EQ((co_await http_get(client, "/read", c1)).first, "private");
            const auto [b2, c2] = co_await http_get(client, "/rotate", c1);
            EXPECT_TRUE(b2 == "rotate" && c2.starts_with("sid=") && c2 != c1);
            EXPECT_EQ((co_await http_get(client, "/read", c1)).first, "empty");
            EXPECT_EQ((co_await http_get(client, "/read", c2)).first, "private");
            EXPECT_EQ(visits.visits_, 4U);
            EXPECT_EQ((co_await http_get(client, "/relay")).first, "plain:absent");
        } catch (...) {
            err = std::current_exception();
        }
        co_await server.shutdown();
        if (err) {
            std::rethrow_exception(err);
        }
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    co_await redis.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace

TEST(Ruvia, public_router_lends_borrowed_clients_and_state_to_session_middleware) {
    ruvia::test::redis_session_store_peer peer;
    ruvia::test::run_on_loop([p = peer.port()](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
        return run_router_lending(io, loop, worker, p);
    });
}
#endif
