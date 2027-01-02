#include <semaphore>
#include <utility>

#include "request_stream_fixture.h"
#include "ruvia/request_stream.h"
#include "ruvia/routes.h"
#include "ruvia/server_connection.h"
#include "ruvia/streaming.h"

namespace route_dispatch_isolation_test {
using namespace std::chrono_literals;
using namespace request_stream_test;

worker_pool_fixture& controls() {
    static worker_pool_fixture rt(1, 1);
    return rt;
}

std::atomic<int> controller_constructions{0};
std::atomic<int> middleware_constructions{0};
std::binary_semaphore started{0};

class conflicting_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/conflict/:id", &conflicting_controller::first);
        r.get("/conflict/:name", &conflicting_controller::second);
    }

private:
    struct construction_guard final {
        construction_guard() {
            ++controller_constructions;
            throw std::runtime_error("controller constructed before route validation");
        }
    } guard_;
    ruvia::task<ruvia::http_response> first(ruvia::buffered_context&) {
        co_return ruvia::response::text("first");
    }
    ruvia::task<ruvia::http_response> second(ruvia::buffered_context&) {
        co_return ruvia::response::text("second");
    }
};

class unused_middleware final {
public:
    unused_middleware() {
        ++middleware_constructions;
        throw std::runtime_error("unused middleware constructed");
    }
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) {
        co_await next();
    }
};

ruvia::task<void> serve_connection(ruvia::server_connection& conn) {
    (void)co_await conn.read();
    constexpr std::string_view resp = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\nConnection: close\r\n\r\nconnection";
    co_await conn.write(std::as_bytes(std::span(resp.data(), resp.size())));
    co_await conn.finish();
}

ruvia::task<void> serve_request(ruvia::request_stream& req) {
    auto writer = co_await req.response().stream().commit();
    if (!writer) {
        co_return;
    }
    co_await writer->write(std::string_view("request-stream"));
    co_await std::move(*writer).finish();
}

TEST(Ruvia, nonrouted_listeners_ignore_conflicts_and_unused_controller_and_middleware_constructors) {
    asio::io_context io;
    auto& app = ruvia::app();
    controller_constructions = 0;
    middleware_constructions = 0;
    app.clear_routes().controller<conflicting_controller>().set_workers({.worker_count_ = 2}).use<unused_middleware>().set_callbacks({.request_stream_ = &serve_request, .connection_ = &serve_connection}).clear_start_hooks().add_start_hook([] {
        started.release();
    });
    for (const bool raw : {true, false}) {
        ruvia::test::tcp_port_reservation res(io);
        const auto port = res.endpoint().port();
        const auto service = raw ? ruvia::listener_service{ruvia::connection_service{.port_ = port}} : ruvia::listener_service{ruvia::http_service{.port_ = port, .dispatch_ = ruvia::http_dispatch::request_stream}};
        app.set_listeners({{.address_ = "127.0.0.1", .service_ = service}});
        ruvia::test::app_run run(app);
        ASSERT_TRUE(started.try_acquire_for(10s));
        const auto response = ruvia::test::exchange(io, res.endpoint(), "GET /conflict/1 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
        EXPECT_NE(response.find(raw ? "connection" : "request-stream"), std::string::npos);
        app.request_stop();
        run.join();
    }
    EXPECT_EQ(controller_constructions.load(), 0);
    EXPECT_EQ(middleware_constructions.load(), 0);
}

TEST(Ruvia, mixed_routed_and_nonrouted_listeners_still_reject_conflicting_routes) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation raw(io);
    ruvia::test::tcp_port_reservation routed(io);
    controller_constructions = 0;
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2})
        .set_listeners({
            {.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = raw.endpoint().port()}},
            {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = routed.endpoint().port()}},
        })
        .set_callbacks({.connection_ = &serve_connection})
        .clear_start_hooks();
    EXPECT_THROW(app.run(), std::invalid_argument);
    EXPECT_EQ(controller_constructions.load(), 0);
}

TEST(Ruvia, adding_first_routed_listener_rejects_conflicts_without_interrupting_nonrouted_service) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation raw(io);
    ruvia::test::tcp_port_reservation routed(io);
    controller_constructions = 0;
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = raw.endpoint().port()}}}).set_callbacks({.connection_ = &serve_connection}).clear_start_hooks().add_start_hook([] {
        started.release();
    });
    ruvia::test::app_run run(app);
    ASSERT_TRUE(started.try_acquire_for(10s));
    ruvia::test::wait_until([&app] {
        try {
            controls().call0(app.remove_listener(controls().w0(), {.address_ = "0.0.0.0", .port_ = 9}));
        } catch (const std::invalid_argument&) {
            return true;
        } catch (const std::logic_error&) {
        }
        return false;
    }, 10s);
    EXPECT_THROW(controls().call0(app.add_listener(controls().w0(), {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = routed.endpoint().port()}})), std::invalid_argument);
    EXPECT_EQ(controller_constructions.load(), 0);
    EXPECT_TRUE(ruvia::test::exchange(io, raw.endpoint(), "GET /still-serving HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n").ends_with("connection"));
    app.request_stop();
    run.join();
}

}  // namespace route_dispatch_isolation_test
