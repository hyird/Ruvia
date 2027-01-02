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

#include "controller_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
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
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

template <typename data_type>
RUVIA_TEMPLATE_MODEL(api_envelope, api_envelope<data_type>,
    RUVIA_REQUIRED_FIELD(code, std::int32_t),
    RUVIA_OPTIONAL_FIELD(message, std::string, RUVIA_DEFAULT_VALUE("ok")),
    RUVIA_OPTIONAL_FIELD(retries, std::uint32_t, RUVIA_INITIAL_VALUE(3U)),
    RUVIA_OPTIONAL_FIELD(data, data_type));

RUVIA_MODEL(user_payload,
    RUVIA_REQUIRED_FIELD(id, std::int64_t),
    RUVIA_REQUIRED_FIELD(name, std::string));

RUVIA_MODEL(auth_claims,
    RUVIA_REQUIRED_FIELD(role, std::string),
    RUVIA_REQUIRED_FIELD(tenant, std::int64_t));

class jwt_test_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/protected", &jwt_test_controller::handle_protected);
        r.get("/subject", &jwt_test_controller::handle_subject);
    }

private:
    ruvia::http_response handle_subject(ruvia::buffered_context& c) {
        const auto* verified = ruvia::try_jwt_payload(c);
        return ruvia::response::text(verified ? verified->subject() : "unbound");
    }

    ruvia::http_response handle_protected(ruvia::buffered_context& c) {
        const auto* verified = ruvia::try_jwt_claims<auth_claims>(c);
        if (!verified) {
            throw std::logic_error("missing verified JWT claims");
        }
        return ruvia::response::text(verified->claims().get<"role">() + ":" + std::to_string(verified->claims().get<"tenant">()));
    }
};

ruvia::task<void> run_spa_fallback_test(const std::filesystem::path& root_dir, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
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
    struct api_controller final {
        static void routes(ruvia::routes& r) {
            r.get("/api/ping", [](ruvia::buffered_context&) -> ruvia::http_response {
                return ruvia::response::text("pong");
            });
        }
    };
    routes.controller<api_controller>();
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
        auto res = unwrap_client(co_await client.executor().get(path).send());
        if (path == "/app.js") {
            EXPECT_EQ(res.header("Cache-Control"), "no-cache");
        }
        co_return std::pair{res.status(), unwrap_client(co_await res.bytes()).take_text()};
    };

    EXPECT_EQ((co_await fetch("/app.js")).second, "console.log(1);");
    const auto spa = co_await fetch("/dashboard/settings");
    EXPECT_EQ(spa.first, ruvia::http_status::ok);
    EXPECT_EQ(spa.second, "<html>SPA</html>");
    EXPECT_EQ((co_await fetch("/assets/missing.js")).first, ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/api/unknown")).first, ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/%61pi/unknown")).first, ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/%61piary")).second, "<html>SPA</html>");
    const auto excluded = unwrap_client(co_await client.executor().head("/%77s/stream").send());
    EXPECT_EQ(excluded.status(), ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/ws/stream")).first, ruvia::http_status::not_found);
    EXPECT_EQ((co_await fetch("/api/ping")).second, "pong");

    co_await client.shutdown();
    co_await server.shutdown();
}

ruvia::task<void> run_insecure_tls_client_test(const ruvia::test::tls_identity& identity, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
    auto ephemeral = ruvia::bind_ephemeral_tcp_listener("127.0.0.1", 1);
    const auto port = ephemeral.port();

    ruvia::router routes(worker);
    struct check_controller final {
        static void routes(ruvia::routes& r) {
            r.get("/check", [](ruvia::buffered_context& c) -> ruvia::http_response {
                const auto auth = c.request().header("Authorization").value_or("");
                return ruvia::response::text(std::string(auth));
            });
        }
    };
    routes.controller<check_controller>();
    routes.freeze();

    ruvia::http_server server(loop, {.request_stream_ = [&routes](ruvia::request_stream& stream) {
        return routes.dispatch(stream);
    }});
    server.append_listener(ruvia::listen_config{
        .address_ = "127.0.0.1",
        .service_ = ruvia::https_service{
            .port_ = port,
            .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}}},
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
    auto r1 = unwrap_client(co_await std::move(basic).configure({.allow_replay_ = false}).send());
    const auto basic_body = unwrap_client(co_await r1.bytes());
    EXPECT_EQ(basic_body.text(), "Basic YWxpY2U6cDpx");
    auto bearer = client.executor("selfsigned").get("/check");
    bearer.bearer_auth("aZ09-._~+/==");
    for (const auto bad : {"", " ab", "a b", "a\tb", "a=b", "==", "a,b", "a\x80"}) {
        EXPECT_THROW(bearer.bearer_auth(bad), std::invalid_argument);
    }
    auto r2 = unwrap_client(co_await std::move(bearer).send());
    const auto bearer_body = unwrap_client(co_await r2.bytes());
    EXPECT_EQ(bearer_body.text(), "Bearer aZ09-._~+/==");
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
    const auto title = obj.get<std::string>("title").take_value();
    ASSERT_TRUE(title.has_value());
    EXPECT_EQ(*title, "hello");
    EXPECT_EQ(obj.get<bool>("active").status(), ruvia::unique_lookup_status::absent);
    const auto nested_user = obj.get<user_payload>("user").take_value();
    ASSERT_TRUE(nested_user.has_value());
    EXPECT_EQ(nested_user->get<"id">(), 42);
    EXPECT_EQ(nested_user->get<"name">(), "alice");

    // mutable_json is move-only with explicit .clone().
    static_assert(!std::copy_constructible<ruvia::mutable_json>);
    static_assert(!std::is_copy_assignable_v<ruvia::mutable_json>);
    auto cloned_doc = doc.clone();
    cloned_doc.set("count", 99);
    const auto doc_obj = doc.to_json_object();
    const auto cloned_obj = cloned_doc.to_json_object();
    EXPECT_EQ(doc_obj.get<std::int64_t>("count").take_value(), std::optional<std::int64_t>(5));
    EXPECT_EQ(cloned_obj.get<std::int64_t>("count").take_value(), std::optional<std::int64_t>(99));

    // RFC 7396 Merge Patch: merge nested object, delete via null, replace array.
    const auto target = ruvia::json_object::parse(R"({"a":"b","c":{"d":"e","f":"g"},"arr":[1,2]})").value();
    const auto patch = ruvia::json_object::parse(R"({"a":"z","c":{"f":null,"h":9},"arr":[3]})").value();
    const auto merged = ruvia::json_merge_patch(target, patch);
    const auto a_val = merged.get<std::string>("a").take_value();
    ASSERT_TRUE(a_val.has_value());
    EXPECT_EQ(*a_val, "z");
    const auto c_obj = merged.get<ruvia::json_object>("c").take_value();
    ASSERT_TRUE(c_obj.has_value());
    const auto d_val = c_obj->get<std::string>("d").take_value();
    ASSERT_TRUE(d_val.has_value());
    EXPECT_EQ(*d_val, "e");
    EXPECT_EQ(c_obj->get<std::string>("f").status(), ruvia::unique_lookup_status::absent);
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
    ruvia::mutable_json item(42);
    EXPECT_THROW((void)invalid_key_obj.as_object().insert_or_assign("bad\xFF", std::move(item)), std::invalid_argument);
    EXPECT_EQ(item.to_json_string(), "42");
    EXPECT_EQ(invalid_key_obj.to_json_string(), "{}");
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
    EXPECT_EQ(parsed->get<"message">(), "ok");
    ASSERT_TRUE(parsed->has_value<"data">());
    EXPECT_EQ(parsed->get<"data">().get<"name">(), "bob");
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

TEST(Ruvia, LoggerSinkCanReplaceItsLastHandleDuringDelivery) {
    std::optional<ruvia::logger> active;
    std::weak_ptr<int> lifetime;
    auto owner = std::make_shared<int>(1);
    lifetime = owner;
    active.emplace(ruvia::logger_options{.category_ = "original", .sink_ = [&active, &lifetime, keep = std::move(owner)](const ruvia::log_record& record) {
        active.emplace();
        ASSERT_FALSE(lifetime.expired());
        EXPECT_EQ(record.category_, "original");
        EXPECT_EQ(*keep, 1);
    }});
    active->info("replace");
    EXPECT_TRUE(lifetime.expired());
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

TEST(Ruvia, UnstartedMiddlewareTasksExpireWithRequest) {
    struct retain_operations final {
        std::vector<ruvia::task<void>>* pending_;

        ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
            ruvia::jwt_auth_config config;
            config.keys_.push_back(ruvia::jwt_verification_key::hs256(std::string(32, 's')));
            pending_->push_back(ruvia::jwt_auth_middleware<>(config).invoke(c, next));
            pending_->push_back(ruvia::jwt_auth_middleware<auth_claims>(std::move(config)).invoke(c, next));
            pending_->push_back(ruvia::json_body<user_payload>{}.invoke(c, next));
            for (const auto& operation : *pending_) {
                EXPECT_TRUE(operation.valid());
            }
            co_await next();
        }
    };

    std::vector<ruvia::task<void>> pending;
    ruvia::test_app app;
    app.controller<jwt_test_controller>().use(retain_operations{&pending});
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/subject")).status(), ruvia::http_status::ok);
    ASSERT_EQ(pending.size(), 3U);
    for (const auto& operation : pending) {
        EXPECT_FALSE(operation.valid());
    }
}

TEST(Ruvia, JwtAuthMiddlewareTypedClaimsAndRejection) {
    const std::string secret(32, 's');
    ruvia::jwt_auth_config auth_cfg;
    auth_cfg.keys_.push_back(ruvia::jwt_verification_key::hs256(secret));
    auth_cfg.issuer_ = "ruvia-test";
    auth_cfg.realm_ = "api";

    ruvia::test_app app;
    app.controller<jwt_test_controller>();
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
    EXPECT_EQ(invalid.header("WWW-Authenticate"), "Bearer realm=\"api\", error=\"invalid_token\"");

    // Repeated Authorization headers -> fail-closed 400 at HTTP parser boundary.
    const auto repeated = app.dispatch(ruvia::test_request::get("/protected")
            .append_header("Authorization", "Bearer " + token)
            .append_header("Authorization", "Bearer " + token));
    EXPECT_EQ(repeated.status(), ruvia::http_status::bad_request);
}

TEST(Ruvia, JwtAuthBearerDistinguishesMissingInvalidAndAmbiguousCredentials) {
    ruvia::jwt_auth_config config;
    config.keys_.push_back(ruvia::jwt_verification_key::hs256(std::string(32, 's')));
    config.allow_query_token_ = true;
    ruvia::test_app app;
    app.controller<jwt_test_controller>();
    app.use(ruvia::jwt_auth_middleware<>(std::move(config)));

    const auto missing = app.dispatch(ruvia::test_request::get("/subject").set_header("Authorization", "Basic YTpi"));
    EXPECT_EQ(missing.status(), ruvia::http_status::unauthorized);
    EXPECT_EQ(missing.header("WWW-Authenticate"), "Bearer realm=\"\"");
    const auto invalid = app.dispatch(ruvia::test_request::get("/subject?access_token=invalid"));
    EXPECT_EQ(invalid.status(), ruvia::http_status::unauthorized);
    EXPECT_EQ(invalid.header("WWW-Authenticate"), "Bearer realm=\"\", error=\"invalid_token\"");
    const auto both = app.dispatch(ruvia::test_request::get("/subject?access_token=one").set_header("Authorization", "Bearer two"));
    EXPECT_EQ(both.status(), ruvia::http_status::bad_request);
    EXPECT_EQ(both.header("WWW-Authenticate"), "Bearer realm=\"\", error=\"invalid_request\"");
    const auto repeated = app.dispatch(ruvia::test_request::get("/subject?access_token=one&access_token=two"));
    EXPECT_EQ(repeated.status(), ruvia::http_status::bad_request);
    EXPECT_EQ(repeated.header("WWW-Authenticate"), "Bearer realm=\"\", error=\"invalid_request\"");
}

TEST(Ruvia, JwtAuthQueryBearerDefaultsOnlySuccessfulResponsesToPrivate) {
    const std::string secret(32, 's');
    const auto token = ruvia::sign_jwt({.key_ = ruvia::jwt_signing_key::hs256(secret), .subject_ = "u1"});
    ruvia::jwt_auth_config config;
    config.keys_.push_back(ruvia::jwt_verification_key::hs256(secret));
    config.allow_query_token_ = true;
    ruvia::test_app app;
    struct explicit_controller final {
        static void routes(ruvia::routes& r) {
            jwt_test_controller::routes(r);
            r.get("/explicit", [](ruvia::buffered_context&) {
                auto response = ruvia::response::text("explicit");
                response.header("Cache-Control", "no-store");
                return response;
            });
            r.get("/denied", [](ruvia::buffered_context&) {
                return ruvia::response::text("denied", {.status_ = ruvia::http_status::forbidden});
            });
        }
    };
    app.controller<explicit_controller>();
    app.use(ruvia::jwt_auth_middleware<>(std::move(config)));

    const auto query = app.dispatch(ruvia::test_request::get("/subject?access_token=" + token));
    EXPECT_EQ(query.body(), "u1");
    EXPECT_EQ(query.header("Cache-Control"), "private");
    const auto explicit_policy = app.dispatch(ruvia::test_request::get("/explicit?access_token=" + token));
    EXPECT_EQ(explicit_policy.header("Cache-Control"), "no-store");
    const auto denied = app.dispatch(ruvia::test_request::get("/denied?access_token=" + token));
    EXPECT_EQ(denied.status(), ruvia::http_status::forbidden);
    EXPECT_FALSE(denied.header("Cache-Control"));
    const auto header = app.dispatch(ruvia::test_request::get("/subject").set_header("Authorization", "Bearer " + token));
    EXPECT_EQ(header.body(), "u1");
    EXPECT_FALSE(header.header("Cache-Control"));
}

TEST(Ruvia, JwtAuthCustomSchemeAndQueryRequireOneSource) {
    const std::string secret(32, 's');
    ruvia::jwt_auth_config policy;
    policy.keys_.push_back(ruvia::jwt_verification_key::hs256(secret, "active"));
    policy.header_name_ = "X-Token";
    policy.scheme_ = "Token";
    policy.allow_query_token_ = true;
    const auto token = ruvia::sign_jwt({.key_ = ruvia::jwt_signing_key::hs256(secret), .key_id_ = "active", .subject_ = "u1"});
    ruvia::test_app app;
    app.controller<jwt_test_controller>();
    app.use(ruvia::jwt_auth_middleware<>(std::move(policy)));
    const auto header = app.dispatch(ruvia::test_request::get("/subject").set_header("X-Token", "Token " + token));
    EXPECT_EQ(header.body(), "u1");
    const auto path = "/subject?access_token=" + token;
    const auto query = app.dispatch(ruvia::test_request::get(path));
    EXPECT_EQ(query.body(), "u1");
    EXPECT_FALSE(query.header("Cache-Control"));
    const auto both = app.dispatch(ruvia::test_request::get(path).set_header("X-Token", "Token " + token));
    EXPECT_EQ(both.status(), ruvia::http_status::unauthorized);
    EXPECT_EQ(both.header("WWW-Authenticate"), "Token");
    const auto repeated = app.dispatch(ruvia::test_request::get(path + "&access_token=" + token));
    EXPECT_EQ(repeated.status(), ruvia::http_status::unauthorized);
}

TEST(Ruvia, JwtAuthRejectsInvalidLocalPolicyBeforeDispatch) {
    ruvia::jwt_auth_config config;
    config.keys_.push_back(ruvia::jwt_verification_key::hs256(std::string(32, 's')));
    config.leeway_ = std::chrono::seconds(-1);
    EXPECT_THROW((void)ruvia::jwt_auth_middleware<>(config), std::invalid_argument);
    config.leeway_ = std::chrono::seconds(0);
    config.expiration_claim_ = static_cast<ruvia::jwt_expiration_claim_policy>(99);
    EXPECT_THROW((void)ruvia::jwt_auth_middleware<>(config), std::invalid_argument);
    config.expiration_claim_ = ruvia::jwt_expiration_claim_policy::require;
    config.keys_.push_back(ruvia::jwt_verification_key::hs256(std::string(32, 't')));
    EXPECT_THROW((void)ruvia::jwt_auth_middleware<>(config), std::invalid_argument);
    config.keys_ = {ruvia::jwt_verification_key::hs256("short")};
    EXPECT_THROW((void)ruvia::jwt_auth_middleware<>(config), std::invalid_argument);
    config.keys_ = {ruvia::jwt_verification_key::rs256("invalid PEM")};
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
    ruvia::test::run_on_loop([&dir](asio::io_context&, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
        return run_spa_fallback_test(dir.path(), loop, worker);
    }, {.blocking_pool_ = &pool});
}

TEST(Ruvia, HttpClientInsecureSkipVerifyAuthHelpers) {
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::blocking_pool pool({.thread_count_ = 1});
    ruvia::test::run_on_loop([&identity](asio::io_context&, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
        return run_insecure_tls_client_test(identity, loop, worker);
    }, {.blocking_pool_ = &pool});
}

RUVIA_MODEL(header_bracket_model,
    RUVIA_REQUIRED_FIELD_NAME("x-tag", tags, ruvia::model_array<std::string>));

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
    static void routes(ruvia::routes& r) {
        r.get("/hdr", &capability_check_controller::header_bracket);
        r.get("/ok", &capability_check_controller::clear_check);
    }

private:
    ruvia::http_response header_bracket(ruvia::buffered_context& c) {
        const auto parsed = ruvia::read_headers<header_bracket_model>(c);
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

TEST(Ruvia, HeaderBracketCaseFoldingAndDispatchConfigurationClears) {
    // Header bracket mode folds root header names ASCII case-insensitively.
    {
        ruvia::test_app app;
        app.controller<capability_check_controller>();
        const auto resp = app.dispatch(ruvia::test_request::get("/hdr").append_header("X-Tag", "alpha").append_header("x-tag", "beta"));
        EXPECT_EQ(resp.status(), ruvia::http_status::ok);
        EXPECT_EQ(resp.body(), R"({"x-tag":["alpha","beta"]})");
    }

    // dispatch_configuration::clear_* drops staged middlewares, worker states, handlers, and rate limits.
    {
        ruvia::test_app app;
        app.controller<capability_check_controller>()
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

RUVIA_MODEL(wave5a_query_model, RUVIA_REQUIRED_FIELD(q, std::string));

TEST(Ruvia, ContextHierarchyFacetContractsAndGeneralizedModelReaders) {
    // 1. All 4 context classes are final, non-inheriting siblings.
    static_assert(std::is_final_v<ruvia::context>);
    static_assert(std::is_final_v<ruvia::buffered_context>);
    static_assert(std::is_final_v<ruvia::stream_context>);
    static_assert(std::is_final_v<ruvia::upgraded_context>);
    static_assert(!std::is_base_of_v<ruvia::context, ruvia::buffered_context>);
    static_assert(!std::is_base_of_v<ruvia::context, ruvia::stream_context>);
    static_assert(!std::is_base_of_v<ruvia::context, ruvia::upgraded_context>);

    // 2. Response facets expose only sound operations; overrides() never exposes status().
    static_assert(![]<typename t> {
        return requires(t& c) { c.response().set(ruvia::http_response{}); };
    }.template operator()<ruvia::buffered_context>());
    static_assert(![]<typename t> {
        return requires(t& c) { c.response().edit(); };
    }.template operator()<ruvia::buffered_context>());
    static_assert(![]<typename t> {
        return requires(t& c) { c.response().current(); };
    }.template operator()<ruvia::buffered_context>());
    static_assert(![]<typename t> {
        return requires(t& c) { c.response().respond_error(ruvia::http_status::bad_request); };
    }.template operator()<ruvia::buffered_context>());
    static_assert(![]<typename t> {
        return requires(t& c) { c.response().set(ruvia::http_response{}); };
    }.template operator()<ruvia::stream_context>());
    static_assert(![]<typename t> {
        return requires(t& c) { c.response().edit(); };
    }.template operator()<ruvia::stream_context>());
    static_assert(![]<typename t> {
        return requires(t& c) { c.response().current(); };
    }.template operator()<ruvia::stream_context>());
    static_assert(![]<typename t> {
        return requires(t& c) { c.response().respond_error(ruvia::http_status::bad_request); };
    }.template operator()<ruvia::stream_context>());
    static_assert(![]<typename t> {
        return requires(t o) { o.status(ruvia::http_status::ok); };
    }.template operator()<ruvia::context_response_overrides>());
    static_assert([]<typename t> {
        return requires(t& c) { c.response().respond_not_found(); };
    }.template operator()<ruvia::context>());

    // 3. request_stream shares context_request, context_body, and http_context_transport.
    static_assert(std::same_as<decltype(std::declval<const ruvia::request_stream&>().request()), ruvia::context_request>);
    static_assert(std::same_as<decltype(std::declval<ruvia::request_stream&>().body()), ruvia::context_body>);
    static_assert(std::same_as<decltype(std::declval<ruvia::request_stream&>().transport()), ruvia::http_context_transport>);
    static_assert([]<typename t> {
        return requires(t& c) { c.transport().reset_stream(); };
    }.template operator()<ruvia::stream_context>());
    static_assert([]<typename t> {
        return requires(t& s) { s.websocket_requested(); };
    }.template operator()<ruvia::request_stream>());
    static_assert(![]<typename t> {
        return requires(t& s) { s.response().invoke_error(ruvia::http_status::bad_request); };
    }.template operator()<ruvia::request_stream>());
    static_assert(![]<typename t> {
        return requires(t& s) { s.response().respond_error(ruvia::http_status::bad_request); };
    }.template operator()<ruvia::request_stream>());

    // 4. model_binding field readers accept every context type and context_request directly.
    static_assert([]<typename t> {
        return requires(const t& c) { ruvia::read_query<wave5a_query_model>(c); };
    }.template operator()<ruvia::context>());
    static_assert([]<typename t> {
        return requires(const t& c) { ruvia::read_query<wave5a_query_model>(c); };
    }.template operator()<ruvia::buffered_context>());
    static_assert([]<typename t> {
        return requires(const t& c) { ruvia::read_query<wave5a_query_model>(c); };
    }.template operator()<ruvia::stream_context>());
    static_assert([]<typename t> {
        return requires(const t& c) { ruvia::read_query<wave5a_query_model>(c); };
    }.template operator()<ruvia::upgraded_context>());
    static_assert([]<typename t> {
        return requires(const t& s) { ruvia::read_query<wave5a_query_model>(s); };
    }.template operator()<ruvia::request_stream>());
    static_assert([]<typename t> {
        return requires(t r) { ruvia::read_query<wave5a_query_model>(r); };
    }.template operator()<ruvia::context_request>());

    // 5. router and test_app refuse raw static_root_publisher_config.
    static_assert(![]<typename t> {
        return requires(t& r, ruvia::static_root_publisher_config cfg) { r.set_static_root(std::move(cfg)); };
    }.template operator()<ruvia::router>());
    static_assert(![]<typename t> {
        return requires(t& a, ruvia::static_root_publisher_config cfg) { a.set_static_root(std::move(cfg)); };
    }.template operator()<ruvia::test_app>());
}

TEST(Ruvia, AccessLogRoutePatternAttributesSendStaticFileAndPublisherWorkerGuards) {
    ruvia::test::scoped_temp_directory dir("wave5a_access_log_and_static");
    const std::string asset_payload(2048, 'S');
    {
        std::ofstream out(dir.path() / "doc.txt", std::ios::binary);
        out << asset_payload;
    }

    struct logged_entry final {
        std::string path_;
        std::string route_pattern_;
        ruvia::http_status_code status_{ruvia::http_status::ok};
        std::vector<std::pair<std::string, std::string>> attributes_;
    };
    std::vector<logged_entry> records;

    ruvia::blocking_pool pool({.thread_count_ = 1});
    ruvia::test::run_on_loop([&](asio::io_context&, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        // Synchronous static_root_publisher construction must reject execution on a worker thread.
        EXPECT_THROW((void)ruvia::static_root_publisher({.root_ = dir.path(), .refresh_interval_ = std::nullopt}), std::logic_error);

        // open_async offloads indexing to blocking_pool and returns a live publisher.
        auto publisher = co_await ruvia::static_root_publisher::open_async(worker, {
                                                                                       .root_ = dir.path(),
                                                                                       .static_options_ = {.resident_max_bytes_ = std::nullopt},
                                                                                       .refresh_interval_ = std::nullopt,
                                                                                   });
        EXPECT_TRUE(publisher.valid());
        EXPECT_THROW((void)publisher.refresh_now(), std::logic_error);
        const auto snap = publisher.snapshot();
        EXPECT_NE(snap, nullptr);
        if (!snap) {
            co_return;
        }

        auto ephemeral = ruvia::bind_ephemeral_tcp_listener("127.0.0.1", 1);
        const auto port = ephemeral.port();

        ruvia::router routes(worker);
        {
            const ruvia::test::controller_fixture fixture([snap](ruvia::routes& r) {
                r.get("/users/:id", [](ruvia::buffered_context& c) -> ruvia::http_response {
                    const auto query_res = ruvia::read_query<wave5a_query_model>(c.request());
                    c.set_log_attribute("trace_id", "initial");
                    c.set_log_attribute("trace_id", "tr-99");
                    c.set_log_attribute("user_id", c.request().param("id").value_or(""));
                    c.set_log_attribute("", "ignored-empty-key");
                    if (query_res) {
                        c.set_log_attribute("q", query_res->get<"q">());
                    }
                    for (int i = 0; i < 24; ++i) {
                        c.set_log_attribute("extra_" + std::to_string(i), "v");
                    }
                    return ruvia::response::text("user:" + std::string(c.request().param("id").value_or("")));
                });
                r.get("/static-stream", [snap](ruvia::stream_context& c) -> ruvia::task<void> {
                    c.set_log_attribute("mode", "send_static_file");
                    const auto sent = co_await c.response().send_static_file(*snap, {.relative_path_ = "doc.txt"});
                    EXPECT_EQ(sent.status_, ruvia::http_status::ok);
                    EXPECT_EQ(sent.body_bytes_, 2048U);
                    const auto progress = c.response().send_progress();
                    EXPECT_EQ(progress.body_bytes_, 2048U);
                });
            });
            routes.controller<decltype(fixture)::controller>();
        }
        routes.freeze();

        bool saw_ws_false_on_http = false;
        ruvia::http_server server(
            loop,
            {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            if (stream.request().path() == "/ws-check") {
                saw_ws_false_on_http = !stream.websocket_requested() && stream.request().raw().path() == "/ws-check";
                const auto state = stream.body().state();
                EXPECT_EQ(state.framing_, ruvia::request_body_framing::none);
                stream.set_log_attribute("direct", "yes");
                stream.response().set(ruvia::response::text("checked"));
                co_return;
            }
            co_await routes.dispatch(stream);
        },
                .access_ = [&records](const ruvia::access_log_record& rec) noexcept {
            logged_entry entry;
            entry.path_ = std::string(rec.path());
            entry.route_pattern_ = std::string(rec.route_pattern());
            entry.status_ = rec.status();
            for (const auto& attr : rec.attributes()) {
                entry.attributes_.emplace_back(std::string(attr.key_), std::string(attr.value_));
            }
            records.push_back(std::move(entry));
        }});
        server.append_listener(ruvia::listen_config{
            .address_ = "127.0.0.1",
            .service_ = ruvia::http_service{.port_ = port, .dispatch_ = ruvia::http_dispatch::request_stream},
            .inherited_sockets_ = std::move(ephemeral).take_http_sockets(),
        });
        co_await server.start();

        const std::string base = "http://127.0.0.1:" + std::to_string(port.value());
        ruvia::http_client client(loop, ruvia::http_client_config{.base_url_ = base});

        auto r1 = unwrap_client(co_await client.executor().get("/users/42?q=hi").send());
        EXPECT_EQ(r1.status(), ruvia::http_status::ok);
        const auto user_body = unwrap_client(co_await r1.bytes());
        EXPECT_EQ(user_body.text(), "user:42");

        auto r2 = unwrap_client(co_await client.executor().get("/static-stream").send());
        EXPECT_EQ(r2.status(), ruvia::http_status::ok);
        const auto static_body = unwrap_client(co_await r2.bytes());
        EXPECT_EQ(static_body.text(), asset_payload);

        auto r3 = unwrap_client(co_await client.executor().get("/no-such-route").send());
        EXPECT_EQ(r3.status(), ruvia::http_status::not_found);
        check_client(co_await r3.bytes());

        auto r4 = unwrap_client(co_await client.executor().get("/ws-check").send());
        EXPECT_EQ(r4.status(), ruvia::http_status::ok);
        check_client(co_await r4.bytes());

        co_await client.shutdown();
        co_await server.shutdown();

        EXPECT_TRUE(saw_ws_false_on_http);
    }, {.blocking_pool_ = &pool});

    ASSERT_EQ(records.size(), 4U);

    EXPECT_EQ(records[0].path_, "/users/42");
    EXPECT_EQ(records[0].route_pattern_, "/users/:id");
    EXPECT_EQ(records[0].status_, ruvia::http_status::ok);
    ASSERT_EQ(records[0].attributes_.size(), 16U);  // Bounded at max_attributes (16)
    EXPECT_EQ(records[0].attributes_[0], (std::pair<std::string, std::string>{"trace_id", "tr-99"}));
    EXPECT_EQ(records[0].attributes_[1], (std::pair<std::string, std::string>{"user_id", "42"}));
    EXPECT_EQ(records[0].attributes_[2], (std::pair<std::string, std::string>{"q", "hi"}));

    EXPECT_EQ(records[1].path_, "/static-stream");
    EXPECT_EQ(records[1].route_pattern_, "/static-stream");
    EXPECT_EQ(records[1].status_, ruvia::http_status::ok);
    ASSERT_EQ(records[1].attributes_.size(), 1U);
    EXPECT_EQ(records[1].attributes_[0], (std::pair<std::string, std::string>{"mode", "send_static_file"}));

    EXPECT_EQ(records[2].path_, "/no-such-route");
    EXPECT_TRUE(records[2].route_pattern_.empty());
    EXPECT_EQ(records[2].status_, ruvia::http_status::not_found);
    EXPECT_TRUE(records[2].attributes_.empty());

    EXPECT_EQ(records[3].path_, "/ws-check");
    EXPECT_TRUE(records[3].route_pattern_.empty());
    ASSERT_EQ(records[3].attributes_.size(), 1U);
    EXPECT_EQ(records[3].attributes_[0], (std::pair<std::string, std::string>{"direct", "yes"}));
}

RUVIA_MODEL(wave5b_item_input, RUVIA_REQUIRED_FIELD(name, std::string));

struct wave5b_module_header_mw final {
    std::string tag_;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        c.response().overrides().header("X-Module", tag_);
        co_await next();
    }
};

struct wave5b_worker_tag final {
    std::string label_{"worker-state-ok"};
};

TEST(Ruvia, Wave5BUnifiedHostsEnvPureHttpClientAndRoutingPolicies) {
    // 1. test_app defaults to an empty env (no ambient process env leak) and exposes env().
    {
        ruvia::test_app isolated;
        EXPECT_FALSE(isolated.env().get("PATH").has_value());
        ruvia::env custom_env;
        custom_env.set("APP_MODE", "testing").set("BODY_CAP", "12");
        isolated.set_env(std::move(custom_env));
        EXPECT_EQ(isolated.env().get("APP_MODE"), "testing");
    }

    // 2. Standalone http_server supports full dispatch_configuration (set_env, use, use_worker_state, clear_routes).
    {
        ruvia::test::run_on_loop([](const ruvia::worker_ref& loop) -> ruvia::task<void> {
            auto ephemeral = ruvia::bind_ephemeral_tcp_listener("127.0.0.1", 1);
            const auto port = ephemeral.port();
            ruvia::http_server server(loop);
            ruvia::env srv_env;
            srv_env.set("WAVE5B_SRV_ENV", "standalone-ok");
            server.set_env(std::move(srv_env));
            EXPECT_EQ(server.env().get("WAVE5B_SRV_ENV"), "standalone-ok");
            struct stale_controller final {
                static void routes(ruvia::routes& r) {
                    r.get("/stale", [](ruvia::buffered_context&) {
                        return ruvia::response::text("stale");
                    });
                }
            };
            struct ping_controller final {
                static void routes(ruvia::routes& r) {
                    r.get("/ping", [](ruvia::buffered_context& c) {
                        return ruvia::response::text(c.worker_state<wave5b_worker_tag>().label_);
                    });
                }
            };
            server.use(wave5b_module_header_mw{"standalone-mw"})
                .use_worker_state<wave5b_worker_tag>()
                .controller<stale_controller>()
                .clear_routes()
                .controller<ping_controller>();
            server.append_listener({
                .address_ = "127.0.0.1",
                .service_ = ruvia::http_service{.port_ = port},
                .inherited_sockets_ = std::move(ephemeral).take_http_sockets(),
            });
            co_await server.start();
            const std::string base = "http://127.0.0.1:" + std::to_string(port.value());
            ruvia::http_client client(loop, {.base_url_ = base, .versions_ = {.http2_ = false}});
            auto stale = unwrap_client(co_await client.executor().get("/stale").send());
            EXPECT_EQ(stale.status(), ruvia::http_status::not_found);
            check_client(co_await stale.bytes());
            auto ok = unwrap_client(co_await client.executor().get("/ping").send());
            EXPECT_EQ(ok.status(), ruvia::http_status::ok);
            EXPECT_EQ(ok.header("X-Module"), "standalone-mw");
            const auto body = unwrap_client(co_await ok.bytes());
            EXPECT_EQ(body.text(), "worker-state-ok");
            co_await client.shutdown();
            co_await server.shutdown();
        });
    }

    // 3. routes::use, delete_, on({post,put}) auto JSON binding, move-only callable deduplication in on()/all(),
    //    HEAD auto-fallback on all(), eager add("CONNECT") rejection, and runtime body_limit/where/rate_limit.
    {
        std::atomic<int> move_only_constructions{0};
        struct move_only_handler final {
            std::atomic<int>* counter_;
            std::unique_ptr<std::string> payload_;
            move_only_handler(std::atomic<int>* counter, std::string payload) :
                counter_(counter),
                payload_(std::make_unique<std::string>(std::move(payload))) {
                counter_->fetch_add(1, std::memory_order_relaxed);
            }
            move_only_handler(const move_only_handler&) = delete;
            move_only_handler(move_only_handler&&) noexcept = default;
            ruvia::http_response operator()(ruvia::buffered_context& c) const {
                return ruvia::response::text(std::string(c.request().method()) + ":" + *payload_);
            }
        };

        ruvia::test_app app;
        ruvia::env route_env;
        route_env.set("LIMIT_BYTES", "10");
        app.set_env(std::move(route_env));
        const auto runtime_limit = app.env().get<std::size_t>("LIMIT_BYTES").value_or(0);
        {
            const ruvia::test::controller_fixture fixture([&](ruvia::routes& r) {
                r.use(wave5b_module_header_mw{"from-routes-use"});
                r.delete_("/items/:id", [](ruvia::buffered_context& c) {
                    return ruvia::response::text("deleted:" + std::string(c.request().param("id").value_or("")));
                }, ruvia::where("id", [](std::string_view v) {
                    return v == "42";
                }));
                r.on({ruvia::http_known_method::post, ruvia::http_known_method::put}, "/upsert", [](ruvia::buffered_context& c, const wave5b_item_input& item) {
                    return ruvia::response::text(std::string(c.request().method()) + ":" + item.get<"name">());
                });
                r.all("/multi", move_only_handler(&move_only_constructions, "once"));
                r.post("/capped", [](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
                    co_return ruvia::response::text(co_await c.body().read_text());
                }, ruvia::body_limit{runtime_limit});
                EXPECT_THROW(r.add("CONNECT", "/nope", [](ruvia::buffered_context&) {
                    return ruvia::response::text("no");
                }),
                    std::invalid_argument);
                EXPECT_THROW(r.on({ruvia::http_known_method::get, ruvia::http_known_method::post}, "/bad-auto", [](ruvia::buffered_context&, const wave5b_item_input& item) {
                    return ruvia::response::text(item.get<"name">());
                }),
                    std::invalid_argument);
                EXPECT_THROW(r.add("GET", "/bad-add-auto", [](ruvia::buffered_context&, const wave5b_item_input& item) {
                    return ruvia::response::text(item.get<"name">());
                }),
                    std::invalid_argument);
            });
            app.controller<decltype(fixture)::controller>();
        }

        const auto del_ok = app.dispatch(ruvia::test_request::delete_("/items/42"));
        EXPECT_EQ(del_ok.status(), ruvia::http_status::ok);
        EXPECT_EQ(del_ok.body(), "deleted:42");
        EXPECT_EQ(del_ok.header("X-Module"), "from-routes-use");
        EXPECT_EQ(app.dispatch(ruvia::test_request::delete_("/items/99")).status(), ruvia::http_status::not_found);

        for (const auto method : {"POST", "PUT"}) {
            const auto res = app.dispatch(ruvia::test_request::method(method, "/upsert").set_header("Content-Type", "application/json").body(R"({"name":"widget"})"));
            EXPECT_EQ(res.status(), ruvia::http_status::ok);
            EXPECT_EQ(res.body(), std::string(method) + ":widget");
            EXPECT_EQ(res.header("X-Module"), "from-routes-use");
        }

        // Move-only callable in all() was constructed once and serves GET, HEAD (auto-fallback), POST, DELETE.
        EXPECT_EQ(move_only_constructions.load(), 1);
        const auto get_multi = app.dispatch(ruvia::test_request::get("/multi"));
        EXPECT_EQ(get_multi.body(), "GET:once");
        const auto head_res = app.dispatch(ruvia::test_request::head("/multi"));
        EXPECT_EQ(head_res.status(), ruvia::http_status::ok);
        EXPECT_TRUE(head_res.body().empty());
        const auto post_multi = app.dispatch(ruvia::test_request::post("/multi"));
        EXPECT_EQ(post_multi.body(), "POST:once");
        const auto del_multi = app.dispatch(ruvia::test_request::delete_("/multi"));
        EXPECT_EQ(del_multi.body(), "DELETE:once");

        EXPECT_EQ(app.dispatch(ruvia::test_request::post("/capped").body("0123456789")).status(), ruvia::http_status::ok);
        EXPECT_EQ(app.dispatch(ruvia::test_request::post("/capped").body("01234567890")).status(), ruvia::http_status::content_too_large);
    }

    // 4. Unified standalone http_server & http_server_group: shared compiled_route_plan,
    //    worker_capability_runtime (use_http_client_worker + use_http_client), worker state, env,
    //    and combined routes + request_stream listeners.
    {
        ruvia::worker_pool pool({.worker_count_ = 2});
        pool.start();
        const auto loop0 = pool.worker(0);
        const std::array loops{loop0, pool.worker(1)};

        auto routes_sock = ruvia::bind_ephemeral_tcp_listener("127.0.0.1", 2);
        auto stream_sock = ruvia::bind_ephemeral_tcp_listener("127.0.0.1", 2);
        const auto routes_port = routes_sock.port();
        const auto stream_port = stream_sock.port();
        const std::string stream_base = "http://127.0.0.1:" + std::to_string(stream_port.value());

        std::atomic<int> route_registrations{0};
        ruvia::http_server_group group(loops, [](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{.request_stream_ = [](ruvia::request_stream& s) -> ruvia::task<void> {
                s.response().set(ruvia::response::text("upstream:" + std::string(s.request().path())));
                co_return;
            }};
        });
        ruvia::env group_env;
        group_env.set("SVC_NAME", "group-svc");
        group.set_env(std::move(group_env));
        group.use(wave5b_module_header_mw{"group-mw"});
        group.use_worker_state<wave5b_worker_tag>();
        group.install(ruvia::use_http_client_worker({.max_idle_http1_ = 4}));
        group.install(ruvia::use_http_client({.base_url_ = stream_base}));
        {
            const ruvia::test::controller_fixture fixture([&route_registrations](ruvia::routes& r) {
                route_registrations.fetch_add(1, std::memory_order_relaxed);
                r.get("/relay", [](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
                    auto resp = unwrap_client(co_await ruvia::http(c).get("/backend").send());
                    const auto body = unwrap_client(co_await resp.bytes());
                    co_return ruvia::response::text(c.worker_state<wave5b_worker_tag>().label_ + "|" + std::string(body.text()));
                });
            });
            group.controller<decltype(fixture)::controller>();
        }
        group.append_listener({
            .address_ = "127.0.0.1",
            .service_ = ruvia::http_service{.port_ = routes_port, .dispatch_ = ruvia::http_dispatch::routes},
            .inherited_sockets_ = std::move(routes_sock).take_http_sockets(),
        });
        group.append_listener({
            .address_ = "127.0.0.1",
            .service_ = ruvia::http_service{.port_ = stream_port, .dispatch_ = ruvia::http_dispatch::request_stream},
            .inherited_sockets_ = std::move(stream_sock).take_http_sockets(),
        });

        EXPECT_EQ(group.env().get("SVC_NAME"), "group-svc");
        loop0.submit(group.start(loop0)).take_value().take_value();
        // Route plan compiled ONCE for all 2 workers!
        EXPECT_EQ(route_registrations.load(), 1);

        const std::string routes_base = "http://127.0.0.1:" + std::to_string(routes_port.value());
        loop0.submit([&]() -> ruvia::task<void> {
            ruvia::http_client client(loop0, {.base_url_ = routes_base, .versions_ = {.http2_ = false}});
            auto res = unwrap_client(co_await client.executor().get("/relay").send());
            EXPECT_EQ(res.status(), ruvia::http_status::ok);
            EXPECT_EQ(res.header("X-Module"), "group-mw");
            const auto body = unwrap_client(co_await res.bytes());
            EXPECT_EQ(body.text(), "worker-state-ok|upstream:/backend");
            co_await client.shutdown();
        }())
            .take_value()
            .take_value();

        loop0.submit(group.shutdown(loop0)).take_value().take_value();
        pool.request_stop();
        pool.join();
    }
}

}  // namespace new_web_capabilities_test
