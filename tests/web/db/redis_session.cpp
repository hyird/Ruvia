#include "ruvia/redis_session.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "backend_harness_common.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/decimal_text.h"
#include "ruvia/redis_executor.h"
#include "ruvia/session.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_timer.h"
#include "web/db/redis_session_peer.h"
#include "worker_task_fixture.h"

#ifdef RUVIA_ENABLE_REDIS

TEST(Ruvia, session_middleware_rejects_invalid_config_before_use) {
    const auto rejected = [](const ruvia::redis_session_config& config) {
        try {
            const ruvia::redis_session_middleware middleware(config);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };

    auto config = ruvia::redis_session_config{};
    config.redis_alias_ = "";
    EXPECT_TRUE(rejected(config));

    config = ruvia::redis_session_config{};
    config.session_.cookie_name_ = "bad cookie";
    EXPECT_TRUE(rejected(config));

    config = ruvia::redis_session_config{};
    config.key_prefix_ = "";
    EXPECT_TRUE(rejected(config));

    config = ruvia::redis_session_config{};
    config.session_.ttl_ = std::chrono::seconds::zero();
    EXPECT_TRUE(rejected(config));

    // A new session is written with a millisecond expiry.
    constexpr auto max_ttl = std::chrono::duration_cast<std::chrono::seconds>((std::chrono::milliseconds::max)());
    config.session_.ttl_ = max_ttl + std::chrono::seconds(1);
    EXPECT_TRUE(rejected(config));
    config.session_.ttl_ = (std::chrono::seconds::max)();
    EXPECT_TRUE(rejected(config));

    config = ruvia::redis_session_config{};
    config.session_.secret_ = "short-secret";
    EXPECT_TRUE(rejected(config));
    config.session_.secret_ = std::string(ruvia::min_session_secret_bytes - 1, 'k');
    EXPECT_TRUE(rejected(config));
    config.session_.secret_ = std::string(ruvia::min_session_secret_bytes, 'k');
    EXPECT_FALSE(rejected(config));
}

namespace session_test {

// Writes a cookie under the session's name before clearing the session, so the
// commit stage finds a same-name Set-Cookie already in the response. The
// session middleware only runs on matched requests, so this needs a route.
class same_name_cookie_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/session-test")
    RUVIA_ROUTES_BEGIN(same_name_cookie_controller)
    RUVIA_GET("/same-name-cookie", same_name_cookie);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> same_name_cookie(ruvia::context& c) {
        const std::array cookies{ruvia::set_cookie_options{.name_ = "ruvia_session", .value_ = "handler"}};
        ruvia::session(c).clear();
        co_return c.text("ok", {.cookies_ = cookies});
    }
};

class stored_session_controller final {
public:
    RUVIA_ROUTES_BEGIN(stored_session_controller)
    RUVIA_GET("/session-ids/:space/read", read);
    RUVIA_GET("/session-ids/:space/set", set);
    RUVIA_GET("/session-ids/:space/set-owned", set_owned);
    RUVIA_GET("/session-ids/:space/clear", clear);
    RUVIA_GET("/session-ids/:space/rotate", rotate);
    RUVIA_GET("/session-ids/b/stale", stale);
    RUVIA_GET("/session-store", stored);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> read(ruvia::context& c) {
        const auto& value = ruvia::session(c);
        co_return c.text(value.payload().empty() ? "empty" : value.payload());
    }

    ruvia::task<ruvia::http_response> set(ruvia::context& c) {
        ruvia::session(c).set_raw_payload("private");
        co_return c.text("set");
    }

    ruvia::task<ruvia::http_response> set_owned(ruvia::context& c) {
        std::string owned_payload(200, 's');
        const char* const ptr = owned_payload.data();
        auto& value = ruvia::session(c);
        value.set_raw_payload(std::move(owned_payload));
        if (value.payload().data() != ptr) {
            throw std::runtime_error("request_session::set_raw_payload(std::string&&) did not transfer buffer zero-copy");
        }
        co_return c.text("set-owned");
    }

    ruvia::task<ruvia::http_response> clear(ruvia::context& c) {
        ruvia::session(c).clear();
        co_return c.text("clear");
    }

    ruvia::task<ruvia::http_response> rotate(ruvia::context& c) {
        ruvia::session(c).regenerate();
        co_return c.text("rotate");
    }

    ruvia::task<ruvia::http_response> stale(ruvia::context& c) {
        // Revoke after middleware loaded the session but before response commit.
        const auto id = c.request().cookie("sid_b");
        if (id) {
            const std::string key = "sess:a" + std::string(*id);
            (void)co_await ruvia::redis(c).del(key);
        }
        ruvia::session(c).regenerate();
        co_return c.text("stale");
    }

    ruvia::task<ruvia::http_response> stored(ruvia::context& c) {
        const auto id = c.request().query("id");
        const std::string key = "sess:" + std::string(id.value_or(""));
        const auto value = co_await ruvia::redis(c).get(key);
        co_return c.text(value ? std::string_view(*value) : "empty");
    }
};

struct session_response final {
    unsigned status_;
    std::string body_{};
    std::string cookie_{};
};

[[nodiscard]] session_response request(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, std::string_view target, std::string_view cookie = {}) {
    asio::ip::tcp::socket socket(io);
    socket.connect(endpoint);
    const std::string wire = "GET " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nCookie: " + std::string(cookie) + "\r\n\r\n";
    asio::write(socket, asio::buffer(wire));
    socket.non_blocking(true);
    std::string response{};
    std::array<char, 4096> buffer;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        std::error_code error;
        const auto size = socket.read_some(asio::buffer(buffer), error);
        response.append(buffer.data(), size);
        if (error == asio::error::eof) {
            break;
        }
        if (error && error != asio::error::would_block && error != asio::error::try_again) {
            throw std::system_error(error);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("session HTTP response timed out");
        }
        if (error) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    const auto head_end = response.find("\r\n\r\n");
    if (!response.starts_with("HTTP/1.1 ") || head_end == std::string::npos) {
        throw std::runtime_error("invalid session HTTP response");
    }
    session_response result{ruvia::parse_integer<unsigned>(std::string_view(response).substr(9, 3)).value(), std::string(std::string_view(response).substr(head_end + 4)), std::string{}};
    const auto cookie_start = response.find("\r\nSet-Cookie: ");
    if (cookie_start != std::string::npos && cookie_start < head_end) {
        const auto start = cookie_start + std::string_view("\r\nSet-Cookie: ").size();
        result.cookie_.assign(std::string_view(response).substr(start, response.find(';', start) - start));
    }
    return result;
}

}  // namespace session_test

TEST(Ruvia, session_cookie_replaces_a_same_name_cookie_set_by_the_handler) {
    ruvia::test_app app;
    app.controllers<session_test::same_name_cookie_controller>();
    {
        ruvia::redis_session_config config;
        config.session_.cookie_name_ = "ruvia_session";
        app.use<ruvia::redis_session_middleware>(config);
    }

    const auto response = app.dispatch(ruvia::test_request::get("/session-test/same-name-cookie"));
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
    std::size_t session_cookies = 0;
    bool expired = false;
    for (const auto& header : response.headers()) {
        if (header.name() != std::string_view("Set-Cookie") || !header.value().starts_with("ruvia_session=")) {
            continue;
        }
        ++session_cookies;
        expired = expired || (header.value().starts_with("ruvia_session=;") && header.value().find("; Expires=Thu, 01 Jan 1970 00:00:00 GMT") != std::string_view::npos && header.value().find("Max-Age") == std::string_view::npos);
    }
    EXPECT_EQ(session_cookies, std::size_t{1});
    EXPECT_TRUE(expired);
}

TEST(Ruvia, session_ids_isolate_prefixes_and_preserve_fixed_length_lifecycle) {
    // Construct before the shared HTTP runtime so the server retires its Redis
    // client before this peer is destroyed at process exit.
    static ruvia::test::redis_session_store_peer peer([] {
        std::map<std::string, std::string> store;
        for (const auto size : {47, 48, 49, 128}) {
            store.emplace("sess:" + std::string(size, 'b'), "existing");
        }
        store.emplace("sess:" + std::string(48, 'B'), "existing");
        store.emplace("sess:" + std::string(48, 'g'), "existing");
        store.emplace("sess:" + std::string(48, 'c'), "existing");
        return store;
    }());
    ruvia::app()
        .install(ruvia::use_redis({.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(2), .command_timeout_ = std::chrono::seconds(2)}))
        .use_at<ruvia::redis_session_middleware>({.prefix_ = "/session-ids/a"}, ruvia::redis_session_config{.key_prefix_ = "sess:", .session_ = {.cookie_name_ = "sid_a"}})
        .use_at<ruvia::redis_session_middleware>({.prefix_ = "/session-ids/b"}, ruvia::redis_session_config{.key_prefix_ = "sess:a", .session_ = {.cookie_name_ = "sid_b"}});
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    const auto request = [&](std::string_view path, std::string_view cookie = {}) {
        return session_test::request(io, server.endpoint(), path, cookie);
    };
    const auto expect = [&](std::string_view path, std::string_view cookie, std::string_view body) {
        const auto response = request(path, cookie);
        EXPECT_EQ(response.status_, 200U);
        EXPECT_EQ(response.body_, body);
        return response;
    };

    // These IDs have actual stored values. Rejection must hide the data and
    // leave it unchanged across both clear and regenerate, not merely avoid a
    // backend error. Uppercase and non-hex IDs still remain invalid at length 48.
    for (const auto& id : {std::string(47, 'b'), std::string(49, 'b'), std::string(128, 'b'), std::string(48, 'B'), std::string(48, 'g')}) {
        const auto cookie = std::string("sid_a=") + id;
        expect("/session-ids/a/read", cookie, "empty");
        expect("/session-ids/a/clear", cookie, "clear");
        const auto rotated = expect("/session-ids/a/rotate", cookie, "rotate");
        EXPECT_TRUE(rotated.cookie_.empty());
        expect(std::string("/session-store?id=") + id, {}, "existing");
    }

    // A freshly minted B session must not be loadable or mutable through A's
    // shorter prefix, even though raw prefix + presented ID names the same key.
    for (const auto action : {"read", "clear", "rotate"}) {
        const auto created = expect("/session-ids/b/set", {}, "set");
        EXPECT_TRUE(created.cookie_.starts_with("sid_b="));
        EXPECT_EQ(created.cookie_.size(), std::size_t{6 + 48});
        const auto alias = "sid_a=a" + std::string(std::string_view(created.cookie_).substr(6));
        const auto response = expect(std::string("/session-ids/a/") + action, alias, std::string_view(action) == "read" ? "empty" : action);
        if (std::string_view(action) != "clear") {
            EXPECT_TRUE(response.cookie_.empty());
        }
        expect("/session-ids/b/read", created.cookie_, "private");
        expect("/session-ids/b/clear", created.cookie_, "clear");
        expect("/session-ids/b/read", created.cookie_, "empty");
    }

    // An already-stored 48-character ID retains the same raw key format.
    const auto existing = "sid_a=" + std::string(48, 'b');
    const auto loaded = expect("/session-ids/a/read", existing, "existing");
    EXPECT_TRUE(loaded.cookie_.empty());
    const auto rotated = expect("/session-ids/a/rotate", existing, "rotate");
    EXPECT_EQ(rotated.cookie_.size(), std::size_t{6 + 48});
    EXPECT_TRUE(rotated.cookie_ != existing);
    expect("/session-ids/a/read", existing, "empty");
    expect("/session-ids/a/read", rotated.cookie_, "existing");
    expect("/session-ids/a/clear", rotated.cookie_, "clear");
    expect("/session-ids/a/read", rotated.cookie_, "empty");

    // A repeated session cookie resolves to neither occurrence: nothing is
    // loaded or cleared, and a write mints a fresh ID.
    const auto stored_id = std::string(48, 'c');
    for (const auto& duplicated : {"sid_a=" + stored_id + "; sid_a=" + stored_id, "sid_a=" + std::string(48, 'd') + "; sid_a=" + stored_id}) {
        const auto read = expect("/session-ids/a/read", duplicated, "empty");
        EXPECT_TRUE(read.cookie_.empty());
        expect("/session-ids/a/clear", duplicated, "clear");
        const auto written = expect("/session-ids/a/set", duplicated, "set");
        EXPECT_TRUE(written.cookie_.starts_with("sid_a="));
        EXPECT_EQ(written.cookie_.size(), std::size_t{6 + 48});
        EXPECT_NE(written.cookie_, "sid_a=" + stored_id);
        expect(std::string("/session-store?id=") + stored_id, {}, "existing");
    }

    const auto owned_written = expect("/session-ids/a/set-owned", {}, "set-owned");
    EXPECT_TRUE(owned_written.cookie_.starts_with("sid_a="));
    EXPECT_EQ(owned_written.cookie_.size(), std::size_t{6 + 48});
    expect("/session-ids/a/read", owned_written.cookie_, std::string(200, 's'));

    const auto created = expect("/session-ids/b/set", {}, "set");
    const auto stale = request("/session-ids/b/stale", created.cookie_);
    EXPECT_EQ(stale.status_, 409U);
    EXPECT_TRUE(stale.cookie_.empty());
    expect("/session-ids/b/read", created.cookie_, "empty");
    server.finish();
}

TEST(Ruvia, make_redis_session_store_enforces_prefix_expiration_and_rotation_conflict_contracts) {
    static_assert(!std::is_default_constructible_v<ruvia::redis_session_middleware>);

    ruvia::test::redis_session_store_peer peer;
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(io);
    ruvia::redis_client client(attachment.loop(), {
                                                      .host_ = "127.0.0.1",
                                                      .port_ = peer.port(),
                                                      .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                      .pool_size_per_worker_ = 1,
                                                      .connect_timeout_ = std::chrono::seconds(2),
                                                      .command_timeout_ = std::chrono::seconds(2),
                                                  });

    const std::string id_a(48, 'a');
    const std::string id_b(48, 'b');
    const std::string id_c(48, 'c');
    const std::string missing_id(48, 'f');

    const auto run = [&]() -> ruvia::task<void> {
        co_await client.connect();
        const auto redis = client.executor();
        EXPECT_THROW((void)ruvia::make_redis_session_store(redis, ""), std::invalid_argument);

        auto store = ruvia::make_redis_session_store(redis, "custom:");
        EXPECT_TRUE(co_await store->save(id_a, "payload-a", std::chrono::seconds(60)));
        EXPECT_FALSE(co_await store->save(id_a, "overwrite-attempt", std::chrono::seconds(60)));
        EXPECT_EQ(co_await store->load(id_a), std::optional<std::string>("payload-a"));

        // Rotating a missing source session fails without creating the target key.
        EXPECT_FALSE(co_await store->rotate(missing_id, id_c, "from-missing", std::chrono::seconds(60)));
        EXPECT_FALSE((co_await store->load(id_c)).has_value());

        // Rotating onto an already-occupied target ID fails without overwriting target or deleting source.
        EXPECT_TRUE(co_await store->save(id_b, "payload-b", std::chrono::seconds(60)));
        EXPECT_FALSE(co_await store->rotate(id_a, id_b, "collided", std::chrono::seconds(60)));
        EXPECT_EQ(co_await store->load(id_a), std::optional<std::string>("payload-a"));
        EXPECT_EQ(co_await store->load(id_b), std::optional<std::string>("payload-b"));

        // Valid rotation atomically replaces old key with new key.
        EXPECT_TRUE(co_await store->rotate(id_a, id_c, "rotated-a", std::chrono::seconds(60)));
        EXPECT_FALSE((co_await store->load(id_a)).has_value());
        EXPECT_EQ(co_await store->load(id_c), std::optional<std::string>("rotated-a"));
        EXPECT_TRUE(co_await store->destroy(id_b));

        // Once the owning worker's redis_executor scope expires, every store entrypoint throws std::logic_error.
        co_await client.shutdown();
        EXPECT_THROW((void)co_await store->load(id_c), std::logic_error);
        EXPECT_THROW((void)co_await store->save(id_a, "x", std::chrono::seconds(60)), std::logic_error);
        EXPECT_THROW((void)co_await store->rotate(id_c, id_a, "x", std::chrono::seconds(60)), std::logic_error);
        EXPECT_THROW((void)co_await store->destroy(id_c), std::logic_error);
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, redis_session_store_live_redis_enforces_lua_rotation_and_ttl_expiry) {
    const auto port = ruvia::test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT to an isolated Redis instance";
    }
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(io);
    ruvia::redis_client client(attachment.loop(), {
                                                      .host_ = "127.0.0.1",
                                                      .port_ = *port,
                                                      .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                      .pool_size_per_worker_ = 1,
                                                      .connect_timeout_ = std::chrono::seconds(2),
                                                      .command_timeout_ = std::chrono::seconds(2),
                                                  });

    const std::string prefix = "ruvia_live_sess_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ":";
    const std::string id_a(48, 'a');
    const std::string id_b(48, 'b');
    const std::string id_c(48, 'c');
    const std::string id_ttl(48, 'e');
    const std::string missing_id(48, 'f');

    const auto run = [&]() -> ruvia::task<void> {
        co_await client.connect();
        const auto redis = client.executor();
        std::exception_ptr failure;
        try {
            auto store = ruvia::make_redis_session_store(redis, prefix);

            // Real Redis SET NX PX: first save succeeds, duplicate save is rejected.
            EXPECT_TRUE(co_await store->save(id_a, "live-payload-a", std::chrono::seconds(30)));
            EXPECT_FALSE(co_await store->save(id_a, "overwrite", std::chrono::seconds(30)));
            EXPECT_EQ(co_await store->load(id_a), std::optional<std::string>("live-payload-a"));

            // Real Redis Lua EVALSHA/EVAL rotation checks: missing source rejected.
            EXPECT_FALSE(co_await store->rotate(missing_id, id_c, "from-missing", std::chrono::seconds(30)));
            EXPECT_FALSE((co_await store->load(id_c)).has_value());

            // Real Redis Lua rotation rejects occupied target without deleting source.
            EXPECT_TRUE(co_await store->save(id_b, "live-payload-b", std::chrono::seconds(30)));
            EXPECT_FALSE(co_await store->rotate(id_a, id_b, "collision", std::chrono::seconds(30)));
            EXPECT_EQ(co_await store->load(id_a), std::optional<std::string>("live-payload-a"));
            EXPECT_EQ(co_await store->load(id_b), std::optional<std::string>("live-payload-b"));

            // Real Redis Lua rotation atomically swaps old key for new key.
            EXPECT_TRUE(co_await store->rotate(id_a, id_c, "live-rotated-a", std::chrono::seconds(30)));
            EXPECT_FALSE((co_await store->load(id_a)).has_value());
            EXPECT_EQ(co_await store->load(id_c), std::optional<std::string>("live-rotated-a"));

            // Real Redis DEL destroys existing keys and returns false on already-deleted keys.
            EXPECT_TRUE(co_await store->destroy(id_b));
            EXPECT_FALSE(co_await store->destroy(id_b));
            EXPECT_TRUE(co_await store->destroy(id_c));

            // Real Redis TTL expiration: 1-second session expires automatically.
            EXPECT_TRUE(co_await store->save(id_ttl, "short-lived", std::chrono::seconds(1)));
            EXPECT_EQ(co_await store->load(id_ttl), std::optional<std::string>("short-lived"));
            const auto loop = attachment.loop();
            (void)co_await ruvia::sleep_for(loop.worker(), std::chrono::milliseconds(1200));
            EXPECT_FALSE((co_await store->load(id_ttl)).has_value());
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await redis.del(prefix + id_a);
        (void)co_await redis.del(prefix + id_b);
        (void)co_await redis.del(prefix + id_c);
        (void)co_await redis.del(prefix + id_ttl);
        co_await client.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, redis_session_middleware_live_redis_roundtrip_rotate_and_clear) {
    const auto port = ruvia::test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT to an isolated Redis instance";
    }
    const std::string prefix = "ruvia_live_mw_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ":";
    ruvia::test_app app;
    app.install(ruvia::use_redis({
                    .host_ = "127.0.0.1",
                    .port_ = *port,
                    .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                    .pool_size_per_worker_ = 1,
                    .connect_timeout_ = std::chrono::seconds(2),
                    .command_timeout_ = std::chrono::seconds(2),
                }))
        .controllers<session_test::stored_session_controller>()
        .use_at<ruvia::redis_session_middleware>({.prefix_ = "/session-ids/live"}, ruvia::redis_session_config{.key_prefix_ = prefix, .session_ = {.cookie_name_ = "sid_live", .ttl_ = std::chrono::seconds(30)}});

    const auto extract_cookie_value = [](const ruvia::dispatch_response& response, std::string_view name) -> std::string {
        const std::string needle = std::string(name) + "=";
        for (const auto& header : response.headers()) {
            if (header.name() == "Set-Cookie" && header.value().starts_with(needle)) {
                const auto semi = header.value().find(';');
                return std::string(header.value().substr(needle.size(), semi == std::string_view::npos ? std::string_view::npos : semi - needle.size()));
            }
        }
        return {};
    };

    const auto created = app.dispatch(ruvia::test_request::get("/session-ids/live/set"));
    EXPECT_EQ(created.status(), ruvia::http_status::ok);
    const auto first_id = extract_cookie_value(created, "sid_live");
    ASSERT_EQ(first_id.size(), std::size_t{48});

    const auto loaded = app.dispatch(ruvia::test_request::get("/session-ids/live/read").cookie("sid_live", first_id));
    EXPECT_EQ(loaded.status(), ruvia::http_status::ok);
    EXPECT_EQ(loaded.body(), "private");

    const auto rotated = app.dispatch(ruvia::test_request::get("/session-ids/live/rotate").cookie("sid_live", first_id));
    EXPECT_EQ(rotated.status(), ruvia::http_status::ok);
    const auto second_id = extract_cookie_value(rotated, "sid_live");
    ASSERT_EQ(second_id.size(), std::size_t{48});
    EXPECT_NE(second_id, first_id);

    const auto old_read = app.dispatch(ruvia::test_request::get("/session-ids/live/read").cookie("sid_live", first_id));
    EXPECT_EQ(old_read.body(), "empty");

    const auto new_read = app.dispatch(ruvia::test_request::get("/session-ids/live/read").cookie("sid_live", second_id));
    EXPECT_EQ(new_read.body(), "private");

    const auto cleared = app.dispatch(ruvia::test_request::get("/session-ids/live/clear").cookie("sid_live", second_id));
    EXPECT_EQ(cleared.status(), ruvia::http_status::ok);
    EXPECT_EQ(extract_cookie_value(cleared, "sid_live"), "");

    const auto after_clear = app.dispatch(ruvia::test_request::get("/session-ids/live/read").cookie("sid_live", second_id));
    EXPECT_EQ(after_clear.body(), "empty");
}

#endif
