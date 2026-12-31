#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/env.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_server.h"
#include "ruvia/json_builder.h"
#include "ruvia/json_value.h"
#include "ruvia/jwt_model.h"
#include "ruvia/listen_config.h"
#include "ruvia/log.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/model_scalars.h"
#include "ruvia/model_schema.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/static_root.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace new_web_capabilities_test {

template <typename data_type>
RUVIA_TEMPLATE_MODEL(api_envelope, api_envelope<data_type>,
    RUVIA_REQUIRED_FIELD(code, std::int32_t),
    RUVIA_OPTIONAL_FIELD(message, ruvia::model_string, RUVIA_DEFAULT_VALUE("ok")),
    RUVIA_OPTIONAL_FIELD(retries, std::uint32_t, RUVIA_INITIAL_VALUE(3U)),
    RUVIA_OPTIONAL_FIELD(data, data_type));

RUVIA_MODEL(user_payload,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(name, ruvia::model_string));

RUVIA_MODEL(auth_claims,
    RUVIA_REQUIRED_FIELD(role, ruvia::model_string),
    RUVIA_REQUIRED_FIELD(tenant, std::int64_t));

class jwt_test_controller final {
public:
    ruvia::http_response handle_subject(ruvia::buffered_context& c) {
        const auto* verified = ruvia::try_jwt_payload(c);
        return ruvia::response::text(verified ? verified->subject() : "unbound");
    }

    ruvia::http_response handle_protected(ruvia::buffered_context& c) {
        const auto* verified = ruvia::try_jwt_claims<auth_claims>(c);
        EXPECT_NE(verified, nullptr);
        return ruvia::response::text(std::string(verified->claims().get<"role">().view()) + ":" + std::to_string(verified->claims().get<"tenant">()));
    }
};

void jwt_test_routes(ruvia::routes& r) {
    r.get("/protected", &jwt_test_controller::handle_protected);
    r.get("/subject", &jwt_test_controller::handle_subject);
}

ruvia::task<void> run_spa_fallback_test(const std::filesystem::path& root_dir, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
    auto ephemeral = ruvia::bind_ephemeral_tcp_listener("127.0.0.1", 1);
    const auto port = ephemeral.port();

    EXPECT_THROW((void)ruvia::static_root_publisher({.root_ = root_dir}), std::logic_error);
    std::string cache = "no-cache";
    auto opening = ruvia::static_root_publisher::open_async(worker, {
                                                                        .root_ = root_dir,
                                                                        .static_options_ = {
                                                                            .cache_control_ = cache,
                                                                            .spa_fallback_file_ = "index.html",
                                                                            .spa_fallback_exclude_prefixes_ = {"/%61pi", "/ws"},
                                                                        },
                                                                        .refresh_interval_ = std::nullopt,
                                                                    });
    cache.front() = 'x';
    auto publisher = co_await std::move(opening);
    EXPECT_THROW((void)publisher.refresh_now(), std::logic_error);
    EXPECT_EQ(publisher.refresh_failures(), 0U);

    ruvia::router routes(worker);
    routes.set_static_root(publisher);
    routes.get("/api/ping", [](ruvia::buffered_context&) -> ruvia::http_response {
        return ruvia::response::text("pong");
    });
    routes.freeze();

    ruvia::http_server server(loop, {.request_stream_ = [&routes](ruvia::request_stream& stream) {
        return routes.dispatch(stream);
    }});
    server.append_listener(ruvia::listen_config{
        .address_ = "127.0.0.1",
        .service_ = ruvia::http_service{.port_ = port, .dispatch_ = ruvia::http_dispatch::request_stream},
        .inherited_sockets_ = std::move(ephemeral).take_http_sockets(),
    });
    co_await server.start();

    const std::string base = "http://127.0.0.1:" + std::to_string(port.value());
    ruvia::http_client client(loop, ruvia::http_client_config{.base_url_ = base});

    const auto fetch = [&](std::string_view path) -> ruvia::task<std::pair<ruvia::http_status_code, std::string>> {
        auto res = co_await client.executor().get(path).send();
        EXPECT_TRUE(res.has_value());
        if (!res) {
            co_return std::pair<ruvia::http_status_code, std::string>{ruvia::http_status::internal_server_error, {}};
        }
        const auto status = res->status();
        if (path == "/app.js") {
            EXPECT_EQ(res->header("Cache-Control"), "no-cache");
        }
        auto body = co_await res->bytes();
        EXPECT_TRUE(body.has_value());
        co_return std::pair<ruvia::http_status_code, std::string>{status, body ? std::string(body->text()) : std::string{}};
    };

    EXPECT_EQ((co_await fetch("/app.js")).second, "console.log(1);");
    const auto spa = co_await fetch("/dashboard/settings");
    EXPECT_EQ(spa.first, ruvia::http_status::ok);
    EXPECT_EQ(spa.second, "<html>SPA</html>");
    EXPECT_EQ((co_await fetch("/assets/missing.js")).first, ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/api/unknown")).first, ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/%61pi/unknown")).first, ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/%61piary")).second, "<html>SPA</html>");
    const auto excluded = co_await client.executor().head("/%77s/stream").send();
    EXPECT_TRUE(excluded && excluded->status() == ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/ws/stream")).first, ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/api/ping")).second, "pong");

    co_await client.shutdown();
    co_await server.shutdown();
}

ruvia::task<void> run_insecure_tls_client_test(const ruvia::test::tls_identity& identity, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
    auto ephemeral = ruvia::bind_ephemeral_tcp_listener("127.0.0.1", 1);
    const auto port = ephemeral.port();

    ruvia::router routes(worker);
    routes.get("/check", [](ruvia::buffered_context& c) -> ruvia::http_response {
        const auto auth = c.request().header("Authorization").value_or("");
        return ruvia::response::text(std::string(auth));
    });
    routes.freeze();

    ruvia::http_server server(loop, {.request_stream_ = [&routes](ruvia::request_stream& stream) {
        return routes.dispatch(stream);
    }});
    server.append_listener(ruvia::listen_config{
        .address_ = "127.0.0.1",
        .service_ = ruvia::https_service{
            .port_ = port,
            .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}},
            .dispatch_ = ruvia::http_dispatch::request_stream,
        },
        .inherited_sockets_ = std::move(ephemeral).take_https_sockets(),
    });
    co_await server.start();

    const std::string base = "https://127.0.0.1:" + std::to_string(port.value());
    // Default verify_identity must reject the untrusted self-signed cert.
    {
        ruvia::http_client strict_client(loop, ruvia::http_client_config{.base_url_ = base});
        const auto strict_res = co_await strict_client.executor().get("/check").send();
        EXPECT_FALSE(strict_res.has_value());
        if (!strict_res) {
            EXPECT_EQ(strict_res.error().code(), ruvia::make_error_code(ruvia::http_client_errc::tls_failed));
        }
        co_await strict_client.shutdown();
    }
    ruvia::http_client client(loop, ruvia::http_client_config{
                                        .alias_ = "selfsigned",
                                        .base_url_ = base,
                                        .connect_timeout_ = std::nullopt,
                                        .tls_ = {.mode_ = ruvia::http_client_tls_mode::insecure_skip_verify},
                                    });
    auto basic = client.executor("selfsigned").get("/check");
    basic.basic_auth("alice", "p:q");
    EXPECT_THROW(basic.basic_auth("a:b", "c"), std::invalid_argument);
    for (const char control : {'\0', '\t', '\x1f', '\x7f'}) {
        const std::string bad{'a', control, 'b'};
        EXPECT_THROW(basic.basic_auth(bad, "ok"), std::invalid_argument);
        EXPECT_THROW(basic.basic_auth("ok", bad), std::invalid_argument);
    }
    auto r1 = co_await std::move(basic).configure({.allow_replay_ = false}).send();
    EXPECT_TRUE(r1.has_value());
    if (r1) {
        auto body = co_await r1->bytes();
        EXPECT_TRUE(body.has_value());
        if (body) {
            EXPECT_EQ(body->text(), "Basic YWxpY2U6cDpx");
        }
    }
    auto bearer = client.executor("selfsigned").get("/check");
    bearer.bearer_auth("aZ09-._~+/==");
    for (const auto bad : {"", " ab", "a b", "a\tb", "a=b", "==", "a,b", "a\x80"}) {
        EXPECT_THROW(bearer.bearer_auth(bad), std::invalid_argument);
    }
    auto r2 = co_await std::move(bearer).send();
    EXPECT_TRUE(r2.has_value());
    if (r2) {
        auto body = co_await r2->bytes();
        EXPECT_TRUE(body.has_value());
        if (body) {
            EXPECT_EQ(body->text(), "Bearer aZ09-._~+/==");
        }
    }
    co_await client.shutdown();
    co_await server.shutdown();
}

TEST(Ruvia, UuidGenerateV7Properties) {
    const auto first = ruvia::uuid::generate_v7();
    ASSERT_FALSE(first.is_nil());
    EXPECT_EQ(first.version(), 7U);
    EXPECT_EQ((static_cast<std::uint8_t>(first.bytes()[8]) & 0xC0U), 0x80U);

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const auto second = ruvia::uuid::generate_v7();
    EXPECT_EQ(second.version(), 7U);
    EXPECT_LT(first, second);
    const auto parsed = ruvia::uuid::try_parse(second.to_string());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, second);
}

TEST(Ruvia, MutableJsonAndRfc7396MergePatch) {
    user_payload user;
    user.set<"id">(42).set<"name">("alice");

    auto doc = ruvia::mutable_json::object();
    doc.set("title", "hello")
        .set("count", 3)
        .set("active", true)
        .set("tags", ruvia::mutable_json::array().push_back("a").push_back("b"))
        .set("user", ruvia::mutable_json(user));
    doc.set("count", 5);
    EXPECT_TRUE(doc.contains("title"));
    EXPECT_FALSE(doc.erase("missing"));
    EXPECT_TRUE(doc.erase("active"));

    const auto obj = doc.to_json_object();
    EXPECT_EQ(obj.get<std::int64_t>("count").take_value(), std::optional<std::int64_t>(5));
    const auto title = obj.get<ruvia::model_string>("title").take_value();
    ASSERT_TRUE(title.has_value());
    EXPECT_EQ(title->view(), "hello");
    EXPECT_EQ(obj.get<bool>("active").status(), ruvia::unique_lookup_status::absent);
    const auto nested_user = obj.get<user_payload>("user").take_value();
    ASSERT_TRUE(nested_user.has_value());
    EXPECT_EQ(nested_user->get<"id">(), 42);
    EXPECT_EQ(nested_user->get<"name">().view(), "alice");

    // RFC 7396 Merge Patch: merge nested object, delete via null, replace array.
    const auto target = ruvia::json_object::parse(R"({"a":"b","c":{"d":"e","f":"g"},"arr":[1,2]})").value();
    const auto patch = ruvia::json_object::parse(R"({"a":"z","c":{"f":null,"h":9},"arr":[3]})").value();
    const auto merged = ruvia::json_merge_patch(target, patch);
    const auto a_val = merged.get<ruvia::model_string>("a").take_value();
    ASSERT_TRUE(a_val.has_value());
    EXPECT_EQ(a_val->view(), "z");
    const auto c_obj = merged.get<ruvia::json_object>("c").take_value();
    ASSERT_TRUE(c_obj.has_value());
    const auto d_val = c_obj->get<ruvia::model_string>("d").take_value();
    ASSERT_TRUE(d_val.has_value());
    EXPECT_EQ(d_val->view(), "e");
    EXPECT_EQ(c_obj->get<ruvia::model_string>("f").status(), ruvia::unique_lookup_status::absent);
    EXPECT_EQ(c_obj->get<std::int64_t>("h").take_value(), std::optional<std::int64_t>(9));
    const auto arr_val = merged.get<ruvia::json_value>("arr").take_value();
    ASSERT_TRUE(arr_val.has_value());
    EXPECT_EQ(arr_val->view(), "[3]");

    // Non-object patch replaces target completely.
    const auto scalar_target = ruvia::json_value::parse(R"({"a":1})").value();
    const auto scalar_patch = ruvia::json_value::parse(R"("replaced")").value();
    const auto scalar_merged = ruvia::json_merge_patch(scalar_target, scalar_patch);
    EXPECT_EQ(scalar_merged.view(), R"("replaced")");

    // Invariants: character types excluded at compile time; null C-strings, non-finite numbers, and invalid UTF-8 rejected eagerly.
    static_assert(!std::constructible_from<ruvia::mutable_json, char>);
    static_assert(!std::constructible_from<ruvia::mutable_json, signed char>);
    static_assert(!std::constructible_from<ruvia::mutable_json, unsigned char>);
    EXPECT_THROW((void)ruvia::mutable_json(static_cast<const char*>(nullptr)), std::invalid_argument);
    EXPECT_THROW((void)ruvia::mutable_json(std::numeric_limits<double>::quiet_NaN()), std::invalid_argument);
    EXPECT_THROW((void)ruvia::mutable_json(std::numeric_limits<double>::infinity()), std::invalid_argument);
    EXPECT_THROW((void)ruvia::mutable_json(-std::numeric_limits<float>::infinity()), std::invalid_argument);
    EXPECT_THROW((void)ruvia::mutable_json(std::string_view("\xFF\xFE", 2)), std::invalid_argument);
    EXPECT_THROW((void)ruvia::mutable_json(std::string("\xE2\x82", 2)), std::invalid_argument);
    auto invalid_key_obj = ruvia::mutable_json::object();
    EXPECT_THROW((void)invalid_key_obj.set(std::string_view("bad\xFF", 4), 1), std::invalid_argument);
}

TEST(Ruvia, JsonRejectDuplicateKeysOption) {
    const std::string small_dup = R"({"a":1,"b":2,"a":3})";
    EXPECT_TRUE(ruvia::json_object::parse(small_dup).has_value());
    EXPECT_FALSE(ruvia::json_object::parse(small_dup, {.reject_duplicate_keys_ = true}).has_value());

    const std::string nested_dup = R"({"outer":{"x":1,"y":2,"x":3}})";
    EXPECT_FALSE(ruvia::json_value::parse(nested_dup, {.reject_duplicate_keys_ = true}).has_value());

    // Large object (> 64 keys) exercises the sorted-index path.
    std::string large_dup = "{";
    for (int i = 0; i < 70; ++i) {
        large_dup += "\"k" + std::to_string(i) + "\":" + std::to_string(i) + ",";
    }
    large_dup += "\"k15\":999}";
    EXPECT_TRUE(ruvia::json_object::parse(large_dup).has_value());
    EXPECT_FALSE(ruvia::json_object::parse(large_dup, {.reject_duplicate_keys_ = true}).has_value());
}

TEST(Ruvia, TemplateModelAndConstantDefaults) {
    api_envelope<user_payload> env;
    EXPECT_TRUE(env.has_value<"retries">());
    EXPECT_EQ(env.get<"retries">(), 3U);

    const auto parsed = ruvia::parse_json<api_envelope<user_payload>>(R"({"code":200,"data":{"id":7,"name":"bob"}})");
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message();
    EXPECT_EQ(parsed->get<"code">(), 200);
    EXPECT_EQ(parsed->get<"message">().view(), "ok");
    ASSERT_TRUE(parsed->has_value<"data">());
    EXPECT_EQ(parsed->get<"data">()->get<"name">().view(), "bob");
}

TEST(Ruvia, EnvDurationParsing) {
    ruvia::env e;
    e.set("SHORT", "500ms")
        .set("SECS", "30s")
        .set("MINS", "5m")
        .set("HOURS", "2h")
        .set("DAYS", "1d")
        .set("ZERO", "0ms")
        .set("BAD", "15w");

    EXPECT_EQ(e.get<std::chrono::milliseconds>("SHORT"), std::chrono::milliseconds(500));
    EXPECT_EQ(e.get<std::chrono::seconds>("SECS"), std::chrono::seconds(30));
    EXPECT_EQ(e.get<std::chrono::milliseconds>("MINS"), std::chrono::minutes(5));
    EXPECT_EQ(e.get<std::chrono::seconds>("HOURS"), std::chrono::hours(2));
    EXPECT_EQ(e.get<std::chrono::seconds>("DAYS"), std::chrono::hours(24));
    EXPECT_EQ(e.get<ruvia::timeout_duration>("SECS")->value(), std::chrono::seconds(30));
    EXPECT_THROW((void)e.get<ruvia::timeout_duration>("ZERO"), std::invalid_argument);
    EXPECT_THROW((void)e.get<std::chrono::seconds>("SHORT"), std::invalid_argument);
    EXPECT_THROW((void)e.get<std::chrono::milliseconds>("BAD"), std::invalid_argument);
}

TEST(Ruvia, KeyedSlidingWindowRateLimiterThreadSafe) {
    ruvia::keyed_sliding_window_rate_limiter limiter(ruvia::rate_limit_config{
        .rule_ = {.max_requests_ = 5, .window_ = std::chrono::seconds(60)},
        .capacity_per_worker_ = 64,
    });
    const auto now = std::chrono::steady_clock::now();
    std::atomic<int> allowed{0};
    std::atomic<int> denied{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 4; ++i) {
                if (limiter.decide("user:alice", now).allowed()) {
                    ++allowed;
                } else {
                    ++denied;
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    EXPECT_EQ(allowed.load(), 5);
    EXPECT_EQ(denied.load(), 11);
    EXPECT_TRUE(limiter.decide("user:bob", now).allowed());

    // Keys > 64 bytes (long RFC 5321 emails / tenant+user UUIDs / Bearer digests) are hashed cleanly without hitting the overflow cliff.
    const std::string long_key_a = "tenant:018f3b5c-7d8e-7000-8000-112233445566:email:very.long.enterprise.account.alpha@subdomain.example.org";
    const std::string long_key_b = "tenant:018f3b5c-7d8e-7000-8000-112233445566:email:very.long.enterprise.account.bravo@subdomain.example.org";
    ASSERT_GT(long_key_a.size(), 64U);
    const ruvia::rate_limit_rule allow_overflow_rule{.max_requests_ = 2, .window_ = std::chrono::seconds(60), .overflow_policy_ = ruvia::rate_limit_overflow_policy::allow};
    EXPECT_TRUE(limiter.decide(long_key_a, allow_overflow_rule, 7, now).allowed());
    EXPECT_TRUE(limiter.decide(long_key_a, allow_overflow_rule, 7, now).allowed());
    EXPECT_FALSE(limiter.decide(long_key_a, allow_overflow_rule, 7, now).allowed());
    EXPECT_TRUE(limiter.decide(long_key_b, allow_overflow_rule, 7, now).allowed());
}

TEST(Ruvia, LoggerLevelFilterCategoryAndSink) {
    std::vector<std::string> captured;
    ruvia::logger base({
        .min_level_ = ruvia::log_level::warn,
        .category_ = "app",
        .sink_ = [&captured](const ruvia::log_record& rec) {
        std::string entry(ruvia::log_level_name(rec.level_));
        entry.push_back(':');
        entry.append(rec.category_);
        entry.push_back(':');
        entry.append(rec.message_);
        for (const auto& f : rec.fields_) {
            entry.push_back(' ');
            entry.append(f.key_);
            entry.push_back('=');
            entry.append(f.value_);
        }
        captured.push_back(std::move(entry));
    },
    });

    base.info("ignored");
    auto child = base.with_category("http");
    child.warn("slow", {{"ms", "120"}});
    base.set_level(ruvia::log_level::debug);
    child.debug("visible");

    ASSERT_EQ(captured.size(), 2U);
    EXPECT_EQ(captured[0], "WARN:http:slow ms=120");
    EXPECT_EQ(captured[1], "DEBUG:http:visible");
}

TEST(Ruvia, LoggerNestedCategoriesAndSinkErrors) {
    std::optional<ruvia::logger> child;
    std::vector<std::string> seen;
    const ruvia::logger log({.category_ = "root", .sink_ = [&child, &seen](const ruvia::log_record& record) {
        seen.emplace_back(record.category_);
        if (record.category_ == "root") {
            child->info("nested");
        } else {
            throw std::domain_error("sink failed");
        }
    }});
    child.emplace(log.with_category("child"));
    EXPECT_FALSE(log.enabled(ruvia::log_level::off));
    EXPECT_THROW(log.info("outer"), std::domain_error);
    EXPECT_EQ(seen, (std::vector<std::string>{"root", "child"}));
}

TEST(Ruvia, JwtAuthMiddlewareTypedClaimsAndRejection) {
    const std::string secret(32, 's');
    ruvia::jwt_auth_config auth_cfg;
    auth_cfg.keys_.push_back(ruvia::jwt_auth_hmac_key{.algorithm_ = ruvia::jwt_hmac_algorithm::hs256, .secret_ = secret});
    auth_cfg.issuer_ = "ruvia-test";
    auth_cfg.realm_ = "api";

    ruvia::test_app app;
    app.routes(jwt_test_routes);
    app.use(ruvia::jwt_auth_middleware<auth_claims>(auth_cfg));

    // Missing header -> 401 with WWW-Authenticate.
    const auto unauth = app.dispatch(ruvia::test_request::get("/protected"));
    EXPECT_EQ(unauth.status(), ruvia::http_status::unauthorized);
    EXPECT_EQ(unauth.header("WWW-Authenticate"), "Bearer realm=\"api\"");

    // Valid signed token -> 200 with bound claims.
    auth_claims claims;
    claims.set<"role">("admin").set<"tenant">(99);
    const auto token = ruvia::sign_jwt_claims(claims, {
                                                          .key_ = ruvia::jwt_signing_key::hs256(secret),
                                                          .issuer_ = "ruvia-test",
                                                          .subject_ = "u1",
                                                      });
    const auto ok = app.dispatch(ruvia::test_request::get("/protected").set_header("Authorization", "Bearer " + token));
    EXPECT_EQ(ok.status(), ruvia::http_status::ok);
    EXPECT_EQ(ok.body(), "admin:99");
    // Typed jwt_auth_middleware<auth_claims> also binds jwt_payload for generic downstream observers.
    const auto subject_obs = app.dispatch(ruvia::test_request::get("/subject").set_header("Authorization", "Bearer " + token));
    EXPECT_EQ(subject_obs.status(), ruvia::http_status::ok);
    EXPECT_EQ(subject_obs.body(), "u1");
    const auto spaces = app.dispatch(ruvia::test_request::get("/protected").set_header("Authorization", "bEaReR   " + token));
    EXPECT_EQ(spaces.body(), "admin:99");
    const auto tab = app.dispatch(ruvia::test_request::get("/protected").set_header("Authorization", "Bearer\t" + token));
    EXPECT_EQ(tab.status(), ruvia::http_status::unauthorized);

    // Invalid token -> 401.
    const auto invalid = app.dispatch(ruvia::test_request::get("/protected").set_header("Authorization", "Bearer invalid.jwt.token"));
    EXPECT_EQ(invalid.status(), ruvia::http_status::unauthorized);

    // Repeated Authorization headers -> fail-closed 400 at HTTP parser boundary.
    const auto repeated = app.dispatch(ruvia::test_request::get("/protected")
            .append_header("Authorization", "Bearer " + token)
            .append_header("Authorization", "Bearer " + token));
    EXPECT_EQ(repeated.status(), ruvia::http_status::bad_request);
}

TEST(Ruvia, JwtAuthCustomSchemeAndQueryRequireOneSource) {
    const std::string secret(32, 's');
    ruvia::jwt_auth_config policy;
    policy.keys_.push_back(ruvia::jwt_auth_hmac_key{.secret_ = secret, .key_id_ = "active"});
    policy.header_name_ = "X-Token";
    policy.scheme_ = "Token";
    policy.allow_query_token_ = true;
    const auto token = ruvia::sign_jwt({.key_ = ruvia::jwt_signing_key::hs256(secret), .key_id_ = "active", .subject_ = "u1"});
    ruvia::test_app app;
    app.routes(jwt_test_routes);
    app.use(ruvia::jwt_auth_middleware<>(std::move(policy)));
    const auto header = app.dispatch(ruvia::test_request::get("/subject").set_header("X-Token", "Token " + token));
    EXPECT_EQ(header.body(), "u1");
    const auto path = "/subject?access_token=" + token;
    const auto query = app.dispatch(ruvia::test_request::get(path));
    EXPECT_EQ(query.body(), "u1");
    const auto both = app.dispatch(ruvia::test_request::get(path).set_header("X-Token", "Token " + token));
    EXPECT_EQ(both.status(), ruvia::http_status::unauthorized);
    EXPECT_EQ(both.header("WWW-Authenticate"), "Token");
    const auto repeated = app.dispatch(ruvia::test_request::get(path + "&access_token=" + token));
    EXPECT_EQ(repeated.status(), ruvia::http_status::unauthorized);
}

TEST(Ruvia, JwtAuthRejectsInvalidLocalPolicyBeforeDispatch) {
    ruvia::jwt_auth_config config;
    config.keys_.push_back(ruvia::jwt_auth_hmac_key{.secret_ = std::string(32, 's')});
    config.leeway_ = std::chrono::seconds(-1);
    EXPECT_THROW((void)ruvia::jwt_auth_middleware<>(config), std::invalid_argument);
    config.leeway_ = std::chrono::seconds(0);
    config.expiration_claim_ = static_cast<ruvia::jwt_expiration_claim_policy>(99);
    EXPECT_THROW((void)ruvia::jwt_auth_middleware<>(config), std::invalid_argument);
    config.expiration_claim_ = ruvia::jwt_expiration_claim_policy::require;
    config.keys_.push_back(ruvia::jwt_auth_hmac_key{.secret_ = std::string(32, 't')});
    EXPECT_THROW((void)ruvia::jwt_auth_middleware<>(config), std::invalid_argument);
    config.keys_ = {ruvia::jwt_auth_hmac_key{.secret_ = "short"}};
    EXPECT_THROW((void)ruvia::jwt_auth_middleware<>(config), std::invalid_argument);
    config.keys_ = {ruvia::jwt_auth_public_key{.public_key_pem_ = "invalid PEM"}};
    EXPECT_THROW((void)ruvia::jwt_auth_middleware<>(config), std::invalid_argument);
}

TEST(Ruvia, StaticRootSpaFallbackAndExclusions) {
    ruvia::test::scoped_temp_directory dir("spa_fallback");
    {
        std::ofstream out(dir.path() / "index.html", std::ios::binary);
        out << "<html>SPA</html>";
    }
    {
        std::ofstream out(dir.path() / "app.js", std::ios::binary);
        out << "console.log(1);";
    }
    ruvia::blocking_pool pool({.thread_count_ = 1});
    ruvia::test::run_on_loop([&dir](asio::io_context&, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
        return run_spa_fallback_test(dir.path(), loop, worker);
    }, {.blocking_pool_ = &pool});
}

TEST(Ruvia, HttpClientInsecureSkipVerifyAuthHelpersAndClassify) {
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::blocking_pool pool({.thread_count_ = 1});
    ruvia::test::run_on_loop([&identity](asio::io_context&, const ruvia::event_loop_ref& loop, const ruvia::worker_ref& worker) {
        return run_insecure_tls_client_test(identity, loop, worker);
    }, {.blocking_pool_ = &pool});

    // classify_http_client_exception extracts http_client_error and ignores unrelated exceptions.
    const auto client_ep = std::make_exception_ptr(ruvia::http_client_error(ruvia::make_error_code(ruvia::http_client_errc::connect_failed), "dial failed"));
    const auto classified = ruvia::classify_http_client_exception(client_ep);
    ASSERT_TRUE(classified.has_value());
    EXPECT_EQ(classified->code(), ruvia::make_error_code(ruvia::http_client_errc::connect_failed));
    EXPECT_FALSE(ruvia::classify_http_client_exception(std::make_exception_ptr(std::runtime_error("other"))).has_value());
}

RUVIA_MODEL(header_bracket_model,
    RUVIA_REQUIRED_FIELD_NAME("x-tag", tags, ruvia::model_array<ruvia::model_string>));

struct clear_test_middleware final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        c.response().overrides().header("X-MW", "active");
        co_await next();
    }
};

struct clear_test_state final {
    int value_{42};
};

class capability_check_controller final {
public:
    ruvia::http_response header_bracket(ruvia::buffered_context& c) {
        const auto parsed = ruvia::read_headers<header_bracket_model>(c, {.parse_ = {.bracket_notation_ = true}});
        if (!parsed) {
            return ruvia::response::error(parsed.error());
        }
        return ruvia::response::json(*parsed);
    }

    ruvia::http_response clear_check(ruvia::buffered_context& c) {
        EXPECT_THROW((void)c.worker_state<clear_test_state>(), std::logic_error);
        return ruvia::response::text("ok");
    }
};

void capability_check_routes(ruvia::routes& r) {
    r.get("/hdr", &capability_check_controller::header_bracket);
    r.get("/ok", &capability_check_controller::clear_check);
}

TEST(Ruvia, HeaderBracketCaseFoldingAndDispatchConfigurationClears) {
    // Header bracket mode folds root header names ASCII case-insensitively.
    {
        ruvia::test_app app;
        app.routes(capability_check_routes);
        const auto resp = app.dispatch(ruvia::test_request::get("/hdr").append_header("X-Tag", "alpha").append_header("x-tag", "beta"));
        EXPECT_EQ(resp.status(), ruvia::http_status::ok);
        EXPECT_EQ(resp.body(), R"({"x-tag":["alpha","beta"]})");
    }

    // dispatch_configuration::clear_* drops staged middlewares, worker states, handlers, and rate limits.
    {
        ruvia::test_app app;
        app.routes(capability_check_routes)
            .use<clear_test_middleware>()
            .use_worker_state<clear_test_state>()
            .on_error([](ruvia::context&, ruvia::http_error_view) -> ruvia::task<ruvia::http_response> {
            co_return ruvia::response::text("custom-err", {.status_ = ruvia::http_status::internal_server_error});
        })
            .on_error_at({.prefix_ = "/api", .handler_ = [](ruvia::context&, ruvia::http_error_view) -> ruvia::task<ruvia::http_response> {
            co_return ruvia::response::text("api-err", {.status_ = ruvia::http_status::internal_server_error});
        }}).on_not_found([](ruvia::context&) -> ruvia::task<ruvia::http_response> {
            co_return ruvia::response::text("custom-404", {.status_ = ruvia::http_status::not_found});
        }).on_not_found_at({.prefix_ = "/api", .handler_ = [](ruvia::context&) -> ruvia::task<ruvia::http_response> {
            co_return ruvia::response::text("api-404", {.status_ = ruvia::http_status::not_found});
        }}).set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = std::chrono::minutes(1)}})
            .clear_middlewares()
            .clear_worker_states()
            .clear_error_handler()
            .clear_error_handlers()
            .clear_not_found_handler()
            .clear_not_found_handlers()
            .clear_rate_limit();

        const auto r1 = app.dispatch(ruvia::test_request::get("/ok"));
        const auto r2 = app.dispatch(ruvia::test_request::get("/ok"));
        EXPECT_TRUE(r1.status() == ruvia::http_status::ok && !r1.header("X-MW").has_value());
        EXPECT_EQ(r2.status(), ruvia::http_status::ok);
        const auto miss = app.dispatch(ruvia::test_request::get("/api/missing"));
        EXPECT_TRUE(miss.status() == ruvia::http_status::not_found && miss.body() != "api-404" && miss.body() != "custom-404");
    }
}

}  // namespace new_web_capabilities_test
