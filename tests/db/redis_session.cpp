#include "ruvia/redis_session.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "backend_harness_common.h"
#include "db/redis_session_peer.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/http_client.h"
#include "ruvia/http_server.h"
#include "ruvia/http_status.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/session.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

#ifdef RUVIA_ENABLE_REDIS
namespace redis_session_test {
namespace {

struct http_reply final {
    ruvia::http_status_code status_{ruvia::http_status::internal_server_error};
    std::string body_{};
    std::string cookie_{};
    ruvia::http_header_block headers_{};
};

ruvia::task<http_reply> get_http(ruvia::http_client& client, std::string_view path, std::string_view cookie = {}) {
    auto req = client.executor().get(path);
    if (!cookie.empty()) {
        req.set_header("Cookie", cookie);
    }
    auto r = ruvia::http_client_test::unwrap_client(co_await std::move(req).send());
    std::string sc(r.header("Set-Cookie").value_or(""));
    const auto body = ruvia::http_client_test::unwrap_client(co_await r.bytes());
    co_return http_reply{r.status(), std::string(body.text()), sc.substr(0, sc.find(';')), std::move(r).take_headers()};
}

ruvia::task<http_reply> expect_ok(ruvia::http_client& client, std::string_view path, std::string_view cookie, std::string_view expected) {
    auto reply = co_await get_http(client, path, cookie);
    EXPECT_TRUE(reply.status_ == ruvia::http_status::ok && reply.body_ == expected) << path;
    co_return reply;
}

class session_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.add("GET", "/session-ids/:space/read", &session_controller::read);
        r.add("GET", "/session-ids/:space/set", &session_controller::set);
        r.add("GET", "/session-ids/:space/set-owned", &session_controller::set_owned);
        r.add("GET", "/session-ids/:space/clear", &session_controller::clear);
        r.add("GET", "/session-ids/:space/rotate", &session_controller::rotate);
        r.add("GET", "/session-ids/b/stale", &session_controller::stale);
        r.add("GET", "/session-store", &session_controller::stored);
    }

private:
    ruvia::task<ruvia::http_response> read(ruvia::buffered_context& c) {
        const auto& v = ruvia::session(c);
        co_return ruvia::response::text(v.payload().empty() ? "empty" : v.payload());
    }

    ruvia::task<ruvia::http_response> set(ruvia::buffered_context& c) {
        ruvia::session(c).set_raw_payload("private");
        co_return ruvia::response::text("set");
    }

    ruvia::task<ruvia::http_response> set_owned(ruvia::buffered_context& c) {
        std::string owned(200, 's');
        const char* const ptr = owned.data();
        auto& v = ruvia::session(c);
        v.set_raw_payload(std::move(owned));
        EXPECT_EQ(v.payload().data(), ptr);
        co_return ruvia::response::text("set-owned");
    }

    ruvia::task<ruvia::http_response> clear(ruvia::buffered_context& c) {
        ruvia::session(c).clear();
        co_return ruvia::response::text("clear");
    }

    ruvia::task<ruvia::http_response> rotate(ruvia::buffered_context& c) {
        ruvia::session(c).regenerate();
        co_return ruvia::response::text("rotate");
    }

    ruvia::task<ruvia::http_response> stale(ruvia::buffered_context& c) {
        if (const auto id = c.request().cookie("sid_b")) {
            (void)co_await ruvia::redis(c).del("sess:a" + std::string(*id));
        }
        ruvia::session(c).regenerate();
        co_return ruvia::response::text("stale");
    }

    ruvia::task<ruvia::http_response> stored(ruvia::buffered_context& c) {
        const auto v = co_await ruvia::redis(c).get("sess:" + std::string(c.request().query("id").value_or("")));
        co_return ruvia::response::text(v ? std::string_view(*v) : "empty");
    }
};

template <typename cfg_fn, typename run_fn>
ruvia::task<void> run_server(asio::io_context& io, ruvia::worker_ref loop, ruvia::worker_ref worker, std::uint16_t redis_port, cfg_fn configure, run_fn exercise) {
    using namespace std::chrono_literals;
    ruvia::test::tcp_port_reservation port(io);
    ruvia::redis_client redis(loop, {.host_ = "127.0.0.1", .port_ = redis_port, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = 2s, .command_timeout_ = 2s});
    const auto base_url = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
    ruvia::http_client client(loop, ruvia::http_client_config{.base_url_ = base_url, .versions_ = {.http2_ = false}});
    std::exception_ptr failure;
    try {
        co_await redis.connect();
        ruvia::router routes(worker);
        routes.install(ruvia::bind_client(redis));
        configure(routes);
        routes.freeze();
        ruvia::http_server server(loop, {.request_stream_ = [&routes](ruvia::request_stream& s) {
            return routes.dispatch(s);
        }});
        server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
        std::exception_ptr err;
        try {
            co_await server.start();
            co_await exercise(client, redis);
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

ruvia::task<void> check_store_contracts(const std::shared_ptr<ruvia::session_store>& store) {
    const std::string a(48, 'a'), b(48, 'b'), c(48, 'c'), miss(48, 'f');
    const auto ttl = std::chrono::seconds(30);
    EXPECT_TRUE(co_await store->save(a, "payload-a", ttl));
    EXPECT_FALSE(co_await store->save(a, "overwrite", ttl));
    EXPECT_EQ(co_await store->load(a), "payload-a");
    EXPECT_TRUE(co_await store->update(a, "payload-a-updated", ttl));
    EXPECT_EQ(co_await store->load(a), "payload-a-updated");
    EXPECT_FALSE(co_await store->update(miss, "missing-update", ttl));
    EXPECT_FALSE(co_await store->rotate(miss, c, "from-missing", ttl));
    EXPECT_FALSE((co_await store->load(c)).has_value());
    EXPECT_TRUE(co_await store->save(b, "payload-b", ttl));
    EXPECT_FALSE(co_await store->rotate(a, b, "collision", ttl));
    EXPECT_EQ(co_await store->load(a), "payload-a-updated");
    EXPECT_EQ(co_await store->load(b), "payload-b");
    EXPECT_TRUE(co_await store->rotate(a, c, "rotated-a", ttl));
    EXPECT_FALSE((co_await store->load(a)).has_value());
    EXPECT_EQ(co_await store->load(c), "rotated-a");
    EXPECT_TRUE(co_await store->destroy(b));
    EXPECT_FALSE(co_await store->destroy(b));
}

ruvia::task<void> exercise_prefix_and_same_name(ruvia::http_client& client, ruvia::redis_client&) {
    // 1. Same-name cookie written by handler is replaced with single expired Set-Cookie.
    const auto rep = co_await get_http(client, "/session-test/same-name-cookie");
    EXPECT_EQ(rep.status_, ruvia::http_status::ok);
    std::size_t count = 0;
    bool expired = false;
    for (const auto& h : rep.headers_) {
        if (h.name() == "Set-Cookie" && h.value().starts_with("ruvia_session=")) {
            ++count;
            expired |= h.value().starts_with("ruvia_session=;") && h.value().find("; Expires=Thu, 01 Jan 1970 00:00:00 GMT") != std::string_view::npos && h.value().find("Max-Age") == std::string_view::npos;
        }
    }
    EXPECT_TRUE(count == 1U && expired);

    // 2. Invalid IDs stay hidden and untouched in Redis across read/clear/rotate.
    for (const auto& id : {std::string(47, 'b'), std::string(49, 'b'), std::string(128, 'b'), std::string(48, 'B'), std::string(48, 'g')}) {
        const auto ck = "sid_a=" + id;
        (void)co_await expect_ok(client, "/session-ids/a/read", ck, "empty");
        (void)co_await expect_ok(client, "/session-ids/a/clear", ck, "clear");
        EXPECT_TRUE((co_await expect_ok(client, "/session-ids/a/rotate", ck, "rotate")).cookie_.empty());
        (void)co_await expect_ok(client, "/session-store?id=" + id, {}, "existing");
    }

    // 3. B sessions cannot alias through A's shorter prefix.
    for (const std::string_view act : {"read", "clear", "rotate"}) {
        const auto created = co_await expect_ok(client, "/session-ids/b/set", {}, "set");
        EXPECT_TRUE(created.cookie_.starts_with("sid_b=") && created.cookie_.size() == 54U);
        const auto resp = co_await expect_ok(client, "/session-ids/a/" + std::string(act), "sid_a=a" + created.cookie_.substr(6), act == "read" ? "empty" : act);
        EXPECT_TRUE(act == "clear" || resp.cookie_.empty());
        (void)co_await expect_ok(client, "/session-ids/b/read", created.cookie_, "private");
        (void)co_await expect_ok(client, "/session-ids/b/clear", created.cookie_, "clear");
        (void)co_await expect_ok(client, "/session-ids/b/read", created.cookie_, "empty");
    }

    // 4. Existing valid 48-char ID loads, rotates, clears; duplicate cookie resolves to neither; owned payload zero-copy; stale rotate -> 409.
    const auto existing = "sid_a=" + std::string(48, 'b');
    EXPECT_TRUE((co_await expect_ok(client, "/session-ids/a/read", existing, "existing")).cookie_.empty());
    const auto rotated = co_await expect_ok(client, "/session-ids/a/rotate", existing, "rotate");
    EXPECT_TRUE(rotated.cookie_.size() == 54U && rotated.cookie_ != existing);
    (void)co_await expect_ok(client, "/session-ids/a/read", existing, "empty");
    (void)co_await expect_ok(client, "/session-ids/a/read", rotated.cookie_, "existing");
    (void)co_await expect_ok(client, "/session-ids/a/clear", rotated.cookie_, "clear");
    (void)co_await expect_ok(client, "/session-ids/a/read", rotated.cookie_, "empty");

    const auto cid = std::string(48, 'c');
    for (const auto& dup : {"sid_a=" + cid + "; sid_a=" + cid, "sid_a=" + std::string(48, 'd') + "; sid_a=" + cid}) {
        EXPECT_TRUE((co_await expect_ok(client, "/session-ids/a/read", dup, "empty")).cookie_.empty());
        (void)co_await expect_ok(client, "/session-ids/a/clear", dup, "clear");
        const auto w = co_await expect_ok(client, "/session-ids/a/set", dup, "set");
        EXPECT_TRUE(w.cookie_.starts_with("sid_a=") && w.cookie_.size() == 54U && w.cookie_ != "sid_a=" + cid);
        (void)co_await expect_ok(client, "/session-store?id=" + cid, {}, "existing");
    }

    const auto owned = co_await expect_ok(client, "/session-ids/a/set-owned", {}, "set-owned");
    EXPECT_TRUE(owned.cookie_.starts_with("sid_a=") && owned.cookie_.size() == 54U);
    (void)co_await expect_ok(client, "/session-ids/a/read", owned.cookie_, std::string(200, 's'));

    const auto created = co_await expect_ok(client, "/session-ids/b/set", {}, "set");
    const auto stale = co_await get_http(client, "/session-ids/b/stale", created.cookie_);
    EXPECT_TRUE(stale.status_ == ruvia::http_status::conflict && stale.cookie_.empty());
    (void)co_await expect_ok(client, "/session-ids/b/read", created.cookie_, "empty");
}

}  // namespace
}  // namespace redis_session_test

TEST(Ruvia, session_middleware_rejects_invalid_config_before_use) {
    static_assert(!std::is_default_constructible_v<ruvia::session_middleware>);
    EXPECT_THROW((void)ruvia::redis_session_store_resolver(""), std::invalid_argument);
    EXPECT_THROW((void)ruvia::redis_session_store_resolver("default", {.key_prefix_ = ""}), std::invalid_argument);
    constexpr auto max_ttl = std::chrono::duration_cast<std::chrono::seconds>((std::chrono::milliseconds::max)());
    for (const auto& cfg : {ruvia::session_config{.cookie_name_ = "bad cookie"}, ruvia::session_config{.ttl_ = std::chrono::seconds::zero()}, ruvia::session_config{.ttl_ = max_ttl + std::chrono::seconds(1)}, ruvia::session_config{.ttl_ = (std::chrono::seconds::max)()}, ruvia::session_config{.secret_ = "short-secret"}, ruvia::session_config{.secret_ = std::string(ruvia::min_hmac_sha256_secret_bytes - 1, 'k')}}) {
        EXPECT_THROW((void)ruvia::session_middleware(ruvia::redis_session_store_resolver(), cfg), std::invalid_argument);
    }
    EXPECT_NO_THROW((void)ruvia::session_middleware(ruvia::redis_session_store_resolver(), {.secret_ = std::string(ruvia::min_hmac_sha256_secret_bytes, 'k')}));
}

TEST(Ruvia, session_ids_isolate_prefixes_and_preserve_fixed_length_lifecycle) {
    std::map<std::string, std::string> seed{{"sess:" + std::string(48, 'B'), "existing"}, {"sess:" + std::string(48, 'g'), "existing"}, {"sess:" + std::string(48, 'c'), "existing"}};
    for (const auto n : {47, 48, 49, 128}) {
        seed.emplace("sess:" + std::string(n, 'b'), "existing");
    }
    ruvia::test::redis_session_store_peer peer(std::move(seed));
    ruvia::test::run_on_loop([p = peer.port()](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
        return redis_session_test::run_server(
            io, loop, worker, p,
            [](ruvia::router& r) {
            r.use_at({.prefix_ = "/session-test"}, ruvia::session_middleware(ruvia::redis_session_store_resolver(), ruvia::session_config{.cookie_name_ = "ruvia_session"}))
                .use_at({.prefix_ = "/session-ids/a"}, ruvia::session_middleware(ruvia::redis_session_store_resolver("default", {.key_prefix_ = "sess:"}), ruvia::session_config{.cookie_name_ = "sid_a"}))
                .use_at({.prefix_ = "/session-ids/b"}, ruvia::session_middleware(ruvia::redis_session_store_resolver("default", {.key_prefix_ = "sess:a"}), ruvia::session_config{.cookie_name_ = "sid_b"}));
            class session_test_controller final {
            public:
                static void routes(ruvia::routes& rt) {
                    rt.add("GET", "/session-test/same-name-cookie", &session_test_controller::same_name_cookie);
                }

            private:
                ruvia::task<ruvia::http_response> same_name_cookie(ruvia::buffered_context& c) {
                    const std::array cookies{ruvia::set_cookie_options{.name_ = "ruvia_session", .value_ = "handler"}};
                    ruvia::session(c).clear();
                    co_return ruvia::response::text("ok", {.cookies_ = cookies});
                }
            };
            r.controller<session_test_controller>();
            r.controller<redis_session_test::session_controller>();
        },
            &redis_session_test::exercise_prefix_and_same_name);
    });
}

TEST(Ruvia, make_redis_session_store_enforces_prefix_expiration_and_rotation_conflict_contracts) {
    using namespace std::chrono_literals;
    ruvia::test::redis_session_store_peer peer;
    ruvia::test::run_on_loop([p = peer.port()](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        return [](ruvia::worker_ref l, std::uint16_t port) -> ruvia::task<void> {
            ruvia::redis_client client(l, {.host_ = "127.0.0.1", .port_ = port, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = 2s, .command_timeout_ = 2s});
            co_await client.connect();
            const auto redis = client.executor();
            EXPECT_THROW((void)ruvia::make_redis_session_store(redis, ""), std::invalid_argument);
            auto store = ruvia::make_redis_session_store(redis, "custom:");
            co_await redis_session_test::check_store_contracts(store);
            const std::string a(48, 'a'), c(48, 'c');
            auto transient = ruvia::make_redis_session_store(redis, std::string(160, 'p'));
            auto save = transient->save(a, "first", 60s);
            auto update = transient->update(a, "updated", 60s);
            auto load = transient->load(a);
            auto rotate = transient->rotate(a, c, "rotated", 60s);
            auto destroy = transient->destroy(c);
            transient.reset();
            EXPECT_TRUE(co_await std::move(save));
            EXPECT_TRUE(co_await std::move(update));
            EXPECT_EQ(co_await std::move(load), "updated");
            EXPECT_TRUE(co_await std::move(rotate));
            EXPECT_TRUE(co_await std::move(destroy));
            co_await client.shutdown();
            EXPECT_THROW((void)co_await store->load(c), std::logic_error);
            EXPECT_THROW((void)co_await store->save(a, "x", 60s), std::logic_error);
            EXPECT_THROW((void)co_await store->rotate(c, a, "x", 60s), std::logic_error);
            EXPECT_THROW((void)co_await store->destroy(c), std::logic_error);
        }(loop, p);
    });
}

TEST(Ruvia, redis_session_live_store_lua_rotation_ttl_and_middleware_roundtrip) {
    using namespace std::chrono_literals;
    const auto port = ruvia::test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT to an isolated Redis instance";
    }
    const std::string prefix = ruvia::test::isolated_name("ruvia_live_sess") + ":";
    ruvia::test::run_on_loop([p = *port, prefix](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
        return redis_session_test::run_server(
            io, loop, worker, p,
            [prefix](ruvia::router& r) {
            r.use_at({.prefix_ = "/session-ids/live"}, ruvia::session_middleware(ruvia::redis_session_store_resolver("default", {.key_prefix_ = prefix + "mw:"}), ruvia::session_config{.cookie_name_ = "sid_live", .ttl_ = 30s}));
            r.controller<redis_session_test::session_controller>();
        },
            [prefix, worker](ruvia::http_client& client, ruvia::redis_client& redis) -> ruvia::task<void> {
            return [](ruvia::http_client& cli, ruvia::redis_client& rc, ruvia::worker_ref w, std::string pfx) -> ruvia::task<void> {
                const auto ex = rc.executor();
                const std::string a(48, 'a'), b(48, 'b'), c(48, 'c'), ttl_id(48, 'e');
                std::string ck1, ck2;
                std::exception_ptr err;
                try {
                    auto store = ruvia::make_redis_session_store(ex, pfx);
                    co_await redis_session_test::check_store_contracts(store);
                    EXPECT_TRUE(co_await store->destroy(c));
                    EXPECT_TRUE(co_await store->save(ttl_id, "short-lived", 1s));
                    EXPECT_EQ(co_await store->load(ttl_id), "short-lived");
                    (void)co_await ruvia::sleep_for(w, 1200ms);
                    EXPECT_FALSE((co_await store->load(ttl_id)).has_value());

                    ck1 = (co_await redis_session_test::expect_ok(cli, "/session-ids/live/set", {}, "set")).cookie_;
                    EXPECT_TRUE(ck1.starts_with("sid_live=") && ck1.size() == 57U);
                    (void)co_await redis_session_test::expect_ok(cli, "/session-ids/live/read", ck1, "private");
                    ck2 = (co_await redis_session_test::expect_ok(cli, "/session-ids/live/rotate", ck1, "rotate")).cookie_;
                    EXPECT_TRUE(ck2.starts_with("sid_live=") && ck2.size() == 57U && ck2 != ck1);
                    (void)co_await redis_session_test::expect_ok(cli, "/session-ids/live/read", ck1, "empty");
                    (void)co_await redis_session_test::expect_ok(cli, "/session-ids/live/read", ck2, "private");
                    EXPECT_EQ((co_await redis_session_test::expect_ok(cli, "/session-ids/live/clear", ck2, "clear")).cookie_, "sid_live=");
                    (void)co_await redis_session_test::expect_ok(cli, "/session-ids/live/read", ck2, "empty");
                } catch (...) {
                    err = std::current_exception();
                }
                (void)co_await ex.del(pfx + a, pfx + b, pfx + c, pfx + ttl_id);
                for (const auto& ck : {ck1, ck2}) {
                    if (ck.size() > 9) {
                        (void)co_await ex.del(pfx + "mw:" + ck.substr(9));
                    }
                }
                if (err) {
                    std::rethrow_exception(err);
                }
            }(client, redis, worker, prefix);
        });
    });
}

#endif
