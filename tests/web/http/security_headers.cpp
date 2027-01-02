#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_header.h"
#include "ruvia/middleware.h"
#include "ruvia/routes.h"
#include "ruvia/security_middleware.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"
#include "worker_task_fixture.h"

namespace security_header_test {

using ruvia::default_security_header_policy;
using ruvia::http_known_method;
using ruvia::security_header_conflict_policy;
using ruvia::security_headers_config;
using ruvia::xss_protection_header_policy;

static_assert(std::is_copy_constructible_v<ruvia::security_headers_middleware> && std::is_nothrow_move_constructible_v<ruvia::security_headers_middleware> && !std::is_copy_assignable_v<ruvia::security_headers_middleware> && !std::is_move_assignable_v<ruvia::security_headers_middleware>);
static_assert(std::is_copy_constructible_v<ruvia::csrf_middleware> && std::is_nothrow_move_constructible_v<ruvia::csrf_middleware> && !std::is_copy_assignable_v<ruvia::csrf_middleware> && !std::is_move_assignable_v<ruvia::csrf_middleware>);
static_assert(std::is_copy_constructible_v<ruvia::cors_middleware> && std::is_nothrow_move_constructible_v<ruvia::cors_middleware> && !std::is_copy_assignable_v<ruvia::cors_middleware> && !std::is_move_assignable_v<ruvia::cors_middleware>);

constexpr std::string_view sts_name = "Strict-Transport-Security";
constexpr std::string_view default_sts = "max-age=31536000; includeSubDomains";

[[nodiscard]] ruvia::dispatch_response security_response(const security_headers_config& opts = {}, std::string_view existing_xfo = {}) {
    auto cb = [&](ruvia::context& c) -> ruvia::task<void> {
        if (existing_xfo.empty()) {
            c.response().set(ruvia::response::text("ok"));
        } else {
            const std::array h{ruvia::http_header_view{"X-Frame-Options", existing_xfo}};
            c.response().set(ruvia::response::text("ok", {.headers_ = h}));
        }
        co_return;
    };
    ruvia::test_app app;
    app.use<ruvia::security_headers_middleware>(opts);
    app.use<ruvia::test::context_callback<decltype(cb)>>(&cb);
    return app.dispatch(ruvia::test_request::get("/"));
}

[[nodiscard]] ruvia::test_request proxied_https(std::string_view path) {
    return ruvia::test_request::get(path).remote("192.0.2.1").set_header("X-Forwarded-For", "203.0.113.1").set_header("X-Forwarded-Proto", "https");
}

void expect_single_header(const ruvia::dispatch_response& r, std::string_view name, std::string_view val) {
    EXPECT_EQ(r.header(name), val);
    EXPECT_EQ(std::ranges::count_if(r.headers(), [name](const auto& f) {
        return ruvia::http_ascii_equals_ignore_case(f.name(), name);
    }),
        1);
}

bool active_tenant(std::string_view tenant) noexcept {
    return tenant == "active";
}

class cors_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto cors = r.group("/cors");
        cors.get("/data", &cors_controller::data);
        cors.get("/nested", &cors_controller::nested);
        cors.get("/tenant/:name", &cors_controller::data, ruvia::where("name", active_tenant));
        cors.get("/manual", &cors_controller::data);
        cors.options("/manual", &cors_controller::data);
    }

private:
    ruvia::task<ruvia::http_response> data(ruvia::buffered_context&) {
        const std::array headers{
            ruvia::http_header_view{"Vary", "Accept-Language"},
            ruvia::http_header_view{"vArY", "origin, Accept-Encoding"},
            ruvia::http_header_view{"Access-Control-Allow-Origin", "*"},
            ruvia::http_header_view{"Access-Control-Allow-Credentials", "true"},
            ruvia::http_header_view{"X-Data", "visible"},
        };
        co_return ruvia::response::text("data", {.headers_ = headers});
    }

    ruvia::task<ruvia::http_response> nested(ruvia::buffered_context& c) {
        const std::array headers{ruvia::http_header_view{"Origin", "https://app.test"}};
        auto pending = c.dispatch({.method_ = "GET", .target_ = "/cors/data", .headers_ = headers});
        const auto child = co_await std::move(pending);
        co_return ruvia::response::text(child.header("Access-Control-Allow-Origin").value_or("denied"));
    }
};

void configure_cors(ruvia::test_app& app, ruvia::http_cors_policy_options options) {
    app.controller<cors_controller>().use<ruvia::cors_middleware>(std::move(options));
}

TEST(Ruvia, cors_middleware_static_enforcement_and_automatic_options) {
    ruvia::test_app app;
    configure_cors(app, {.allowed_origins_ = ruvia::cors_origins{}.exact("https://app.test"), .allowed_methods_ = {"GET", "POST"}, .allowed_headers_ = ruvia::cors_request_headers::named({"X-Tag"}), .expose_headers_ = {"X-Data"}});
    const auto actual = app.dispatch(ruvia::test_request::get("/cors/data").set_header("Origin", "https://app.test"));
    expect_single_header(actual, "Access-Control-Allow-Origin", "https://app.test");
    expect_single_header(actual, "Access-Control-Expose-Headers", "X-Data");
    expect_single_header(actual, "Vary", "Accept-Language, origin, Accept-Encoding");
    EXPECT_EQ(actual.header("X-Data"), "visible");
    EXPECT_FALSE(actual.header("Access-Control-Allow-Credentials"));
    const auto absent = app.dispatch(ruvia::test_request::get("/cors/data"));
    EXPECT_FALSE(absent.header("Access-Control-Allow-Origin"));
    EXPECT_FALSE(absent.header("Access-Control-Allow-Credentials"));
    expect_single_header(absent, "Vary", "Accept-Language, origin, Accept-Encoding");

    auto preflight = ruvia::test_request::options("/cors/data").set_header("Origin", "https://app.test").set_header("Access-Control-Request-Method", "GET").set_header("Access-Control-Request-Headers", "x-tag");
    const auto allowed = app.dispatch(preflight);
    EXPECT_EQ(allowed.status(), ruvia::http_status::no_content);
    ASSERT_TRUE(allowed.header("Allow"));
    expect_single_header(allowed, "Access-Control-Allow-Methods", "GET");
    expect_single_header(allowed, "Access-Control-Allow-Headers", "X-Tag");
    expect_single_header(allowed, "Access-Control-Allow-Origin", "https://app.test");
    EXPECT_FALSE(allowed.header("Access-Control-Expose-Headers"));
    constexpr auto vary = "Origin, Access-Control-Request-Method, Access-Control-Request-Headers";
    expect_single_header(allowed, "Vary", vary);

    // POST is configured but not routed, HEAD is routed but not configured.
    for (const auto method : {"POST", "HEAD"}) {
        const auto refused = app.dispatch(preflight.set_header("Access-Control-Request-Method", method));
        EXPECT_EQ(refused.status(), ruvia::http_status::no_content);
        EXPECT_EQ(refused.header("Allow"), allowed.header("Allow"));
        EXPECT_FALSE(refused.header("Access-Control-Allow-Origin"));
        EXPECT_FALSE(refused.header("Access-Control-Allow-Methods"));
        expect_single_header(refused, "Vary", vary);
    }
    const auto missing = app.dispatch(ruvia::test_request::options("/missing").set_header("Origin", "https://app.test").set_header("Access-Control-Request-Method", "GET"));
    EXPECT_EQ(missing.status(), ruvia::http_status::not_found);
    EXPECT_FALSE(missing.header("Access-Control-Allow-Origin"));
    expect_single_header(missing, "Vary", vary);
    const auto unsupported = app.dispatch(ruvia::test_request::post("/cors/data").set_header("Origin", "https://app.test"));
    EXPECT_EQ(unsupported.status(), ruvia::http_status::method_not_allowed);
    EXPECT_EQ(unsupported.header("Allow"), allowed.header("Allow"));
    expect_single_header(unsupported, "Access-Control-Allow-Origin", "https://app.test");
    EXPECT_FALSE(unsupported.header("Access-Control-Allow-Methods"));
    expect_single_header(unsupported, "Vary", "Origin");

    const auto early = app.dispatch(ruvia::test_request::get("/cors/data").set_header("Origin", "https://app.test").set_header("Expect", "unsupported"));
    EXPECT_EQ(early.status(), ruvia::http_status::expectation_failed);
    expect_single_header(early, "Access-Control-Allow-Origin", "https://app.test");

    const auto nested = app.dispatch(ruvia::test_request::get("/cors/nested").set_header("Origin", "https://elsewhere.test"));
    EXPECT_EQ(nested.body(), "https://app.test");
    EXPECT_FALSE(nested.header("Access-Control-Allow-Origin"));
}

TEST(Ruvia, cors_middleware_preflight_respects_route_constraints_before_response_overrides) {
    ruvia::test_app app;
    configure_cors(app, {.allowed_origins_ = ruvia::cors_origins{}.exact("https://app.test")});
    app.use<ruvia::security_headers_middleware>(security_headers_config{.custom_headers_ = {{"Allow", "GET, POST"}, {"Access-Control-Allow-Origin", "*"}}, .existing_headers_ = security_header_conflict_policy::replace_existing})
        .on_not_found([](ruvia::context&) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::text("fallback");
    });
    app.on_error([](ruvia::context&, ruvia::http_error_view) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::text("rejection");
    });
    const auto rejected = app.dispatch(ruvia::test_request::options("/cors/manual").set_header("Origin", "https://app.test").set_header("Access-Control-Request-Method", "GET").set_header("Expect", "unsupported"));
    EXPECT_EQ(rejected.body(), "rejection");
    EXPECT_FALSE(rejected.header("Access-Control-Allow-Origin"));
    EXPECT_FALSE(rejected.header("Access-Control-Allow-Methods"));
    const auto preflight = [&app](std::string_view path, std::string_view method) {
        return app.dispatch(ruvia::test_request::options(path).set_header("Origin", "https://app.test").set_header("Access-Control-Request-Method", method));
    };
    const auto valid = preflight("/cors/tenant/active", "GET");
    expect_single_header(valid, "Access-Control-Allow-Methods", "GET");
    const auto unsupported = preflight("/cors/tenant/active", "POST");
    EXPECT_EQ(unsupported.header("Allow"), "GET, POST");
    EXPECT_FALSE(unsupported.header("Access-Control-Allow-Origin"));
    const auto missing = preflight("/cors/tenant/disabled", "GET");
    EXPECT_EQ(missing.body(), "fallback");
    EXPECT_FALSE(missing.header("Access-Control-Allow-Origin"));
    const auto manual = preflight("/cors/manual", "GET");
    EXPECT_EQ(manual.body(), "data");
    expect_single_header(manual, "Access-Control-Allow-Methods", "GET");
    expect_single_header(manual, "Access-Control-Allow-Origin", "https://app.test");
    const auto restricted = preflight("/cors/manual", "PATCH");
    EXPECT_EQ(restricted.body(), "data");
    EXPECT_FALSE(restricted.header("Access-Control-Allow-Origin"));
    EXPECT_FALSE(restricted.header("Access-Control-Allow-Methods"));
    EXPECT_FALSE(restricted.header("Access-Control-Allow-Credentials"));
}

TEST(Ruvia, cors_middleware_live_origin_credentials_and_denials) {
    bool enabled = true;
    unsigned calls = 0;
    ruvia::test_app app;
    app.controller<cors_controller>().use(ruvia::cors_middleware({.allowed_headers_ = ruvia::cors_request_headers::named({"X-Tag"}), .allow_credentials_ = true, .max_age_ = std::chrono::seconds(90)}, [&enabled, &calls](std::string_view origin) {
        ++calls;
        return enabled && origin == "https://app.test";
    }));
    auto actual = ruvia::test_request::get("/cors/data").set_header("Origin", "https://app.test");
    auto preflight = ruvia::test_request::options("/cors/data").set_header("Origin", "https://app.test").set_header("Access-Control-Request-Method", "GET").set_header("Access-Control-Request-Headers", "X-Tag");
    const auto first = app.dispatch(actual);
    expect_single_header(first, "Access-Control-Allow-Origin", "https://app.test");
    expect_single_header(first, "Access-Control-Allow-Credentials", "true");
    const auto allowed = app.dispatch(preflight);
    expect_single_header(allowed, "Access-Control-Allow-Origin", "https://app.test");
    expect_single_header(allowed, "Access-Control-Allow-Credentials", "true");
    expect_single_header(allowed, "Access-Control-Max-Age", "90");
    EXPECT_EQ(calls, 2U);

    enabled = false;
    const auto refused = app.dispatch(actual);
    EXPECT_EQ(refused.body(), "data");
    EXPECT_FALSE(refused.header("Access-Control-Allow-Origin"));
    EXPECT_FALSE(refused.header("Access-Control-Allow-Credentials"));
    expect_single_header(refused, "Vary", "Accept-Language, origin, Accept-Encoding");
    const auto denied = app.dispatch(preflight);
    EXPECT_FALSE(denied.header("Access-Control-Allow-Origin"));
    EXPECT_FALSE(denied.header("Access-Control-Max-Age"));
    expect_single_header(denied, "Vary", "Origin, Access-Control-Request-Method, Access-Control-Request-Headers");
    EXPECT_EQ(calls, 4U);

    enabled = true;
    auto repeated = preflight;
    const auto duplicate_preflight = app.dispatch(repeated.append_header("Origin", "https://app.test"));
    const auto duplicate = app.dispatch(actual.append_header("oRiGin", "https://app.test"));
    // Origin is a singleton field: duplicate lines fail admission before CORS.
    for (const auto* response : {&duplicate_preflight, &duplicate}) {
        EXPECT_EQ(response->status(), ruvia::http_status::bad_request);
        EXPECT_FALSE(response->header("Access-Control-Allow-Origin"));
        EXPECT_FALSE(response->header("Access-Control-Allow-Methods"));
        EXPECT_FALSE(response->header("Access-Control-Allow-Credentials"));
    }
    const auto invalid = app.dispatch(ruvia::test_request::get("/cors/data").set_header("Origin", "https://app.test/path"));
    const auto absent = app.dispatch(ruvia::test_request::get("/cors/data"));
    for (const auto* response : {&invalid, &absent}) {
        EXPECT_EQ(response->status(), ruvia::http_status::ok);
        EXPECT_EQ(response->body(), "data");
        EXPECT_FALSE(response->header("Access-Control-Allow-Origin"));
        EXPECT_FALSE(response->header("Access-Control-Allow-Credentials"));
    }
    EXPECT_EQ(calls, 4U);
    const auto bad_header = app.dispatch(preflight.set_header("Access-Control-Request-Headers", "X-Other"));
    EXPECT_FALSE(bad_header.header("Access-Control-Allow-Origin"));
    EXPECT_FALSE(bad_header.header("Access-Control-Allow-Headers"));

    const auto before_nested = calls;
    const auto nested = app.dispatch(ruvia::test_request::get("/cors/nested").set_header("Origin", "https://elsewhere.test"));
    EXPECT_EQ(nested.body(), "https://app.test");
    EXPECT_FALSE(nested.header("Access-Control-Allow-Origin"));
    EXPECT_EQ(calls, before_nested + 2U);
}

TEST(Ruvia, cors_middleware_recovery_reuses_the_decision_and_callback_failure_stays_closed) {
    unsigned calls = 0;
    ruvia::test_app app;
    app.controller<cors_controller>().use<ruvia::cors_middleware>(ruvia::http_cors_policy_options{}, [&calls](std::string_view origin) {
        ++calls;
        if (origin == "https://error.test") {
            throw std::runtime_error("origin lookup failed");
        }
        return origin == "https://app.test";
    });
    const auto recovered = app.dispatch(ruvia::test_request::get("/cors/data").set_header("Origin", "https://app.test").set_header("Accept-Encoding", "identity;q=0, *;q=0"));
    EXPECT_EQ(recovered.status(), ruvia::http_status::not_acceptable);
    expect_single_header(recovered, "Access-Control-Allow-Origin", "https://app.test");
    EXPECT_EQ(calls, 1U);
    const auto failed = app.dispatch(ruvia::test_request::get("/cors/data").set_header("Origin", "https://error.test"));
    EXPECT_EQ(failed.status(), ruvia::http_status::internal_server_error);
    EXPECT_FALSE(failed.header("Access-Control-Allow-Origin"));
    expect_single_header(failed, "Vary", "Origin");
    EXPECT_EQ(calls, 2U);
}

TEST(Ruvia, cors_middleware_does_not_combine_grants_with_other_policies) {
    ruvia::test_app app;
    app.controller<cors_controller>()
        .use<ruvia::cors_middleware>(ruvia::http_cors_policy_options{}, [](std::string_view) {
        return true;
    }).use<ruvia::cors_middleware>(ruvia::http_cors_policy_options{.allowed_origins_ = ruvia::cors_origins{}.any()});
    const auto denied = app.dispatch(ruvia::test_request::get("/cors/data").set_header("Origin", "https://app.test"));
    EXPECT_EQ(denied.body(), "data");
    EXPECT_FALSE(denied.header("Access-Control-Allow-Origin"));
    EXPECT_FALSE(denied.header("Access-Control-Allow-Credentials"));
    expect_single_header(denied, "Vary", "Accept-Language, origin, Accept-Encoding");
    const auto nested = app.dispatch(ruvia::test_request::get("/cors/nested").set_header("Origin", "https://app.test"));
    EXPECT_EQ(nested.body(), "denied");
    EXPECT_FALSE(nested.header("Access-Control-Allow-Origin"));
}

struct no_content_mw final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& n) {
        if (c.request().path() == "/empty") {
            c.response().set(ruvia::response::text("", {.status_ = ruvia::http_status::no_content}));
        } else {
            co_await n();
        }
    }
};

struct forward_sec final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    const ruvia::security_headers_middleware* mw_;
    explicit forward_sec(const ruvia::security_headers_middleware* m) noexcept :
        mw_(m) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& n) const {
        return mw_->invoke(c, n);
    }
};

struct forward_csrf final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::csrf_middleware* mw_;
    explicit forward_csrf(ruvia::csrf_middleware* m) noexcept :
        mw_(m) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& n) {
        co_await mw_->invoke(c, n);
    }
};

struct accepted_mw final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) {
        c.response().set(ruvia::response::text("accepted"));
        co_return;
    }
};

template <typename policy>
struct deferred_policy final {
    policy source_;

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& n) const {
        auto local = source_;
        auto pending = local.invoke(c, n);
        [[maybe_unused]] auto moved = std::move(local);
        co_await std::move(pending);
    }
};

TEST(Ruvia, security_middleware_cold_tasks_keep_policy_after_move) {
    ruvia::test_app app;
    app.controller<cors_controller>()
        .use(deferred_policy{ruvia::cors_middleware({.allowed_origins_ = ruvia::cors_origins{}.exact("https://app.test"), .allowed_methods_ = {"GET"}})})
        .use(deferred_policy{ruvia::security_headers_middleware({.referrer_policy_ = "no-referrer"})})
        .use(deferred_policy{ruvia::csrf_middleware({.secret_ = ruvia::csrf_config::generate_secret()})});
    const auto result = app.dispatch(ruvia::test_request::get("/cors/data").set_header("Origin", "https://app.test"));
    EXPECT_EQ(result.body(), "data");
    EXPECT_EQ(result.header("Access-Control-Allow-Origin"), "https://app.test");
    EXPECT_EQ(result.header("Referrer-Policy"), "no-referrer");
    EXPECT_TRUE(result.header("Set-Cookie"));
}

struct csrf_outcome final {
    bool accepted_{false}, reseeded_{false};
    std::uint16_t status_{0};
    std::string set_cookie_{};
};

[[nodiscard]] std::string_view cookie_val(std::string_view sc) noexcept {
    const auto eq = sc.find('=');
    if (eq == std::string_view::npos) {
        return {};
    }
    const auto end = sc.find(';', eq + 1);
    return sc.substr(eq + 1, end == std::string_view::npos ? std::string_view::npos : end - eq - 1);
}

csrf_outcome run_csrf(ruvia::csrf_middleware& csrf, std::string_view cname, std::string_view hname, http_known_method m, bool has_c, std::string_view ctok, bool has_h, std::string_view htok) {
    auto req = ruvia::test_request::method(ruvia::known_http_method_token(m), "/");
    if (has_c) {
        req.cookie(cname, ctok);
    }
    if (has_h) {
        req.set_header(hname, htok);
    }
    ruvia::test_app app;
    app.use<forward_csrf>(&csrf);
    app.use<accepted_mw>();
    const auto r = app.dispatch(req);
    const auto ck = r.header("Set-Cookie");
    return {.accepted_ = r.body() == "accepted", .reseeded_ = ck.has_value(), .status_ = r.status().value(), .set_cookie_ = ck ? std::string(*ck) : std::string{}};
}

std::string issue_csrf(ruvia::csrf_middleware& csrf, std::string_view cname = "XSRF-TOKEN", std::string_view hname = "X-XSRF-TOKEN") {
    return std::string(cookie_val(run_csrf(csrf, cname, hname, http_known_method::get, false, {}, false, {}).set_cookie_));
}

TEST(Ruvia, security_headers_defaults_policies_hsts_stacking_and_copy) {
    // 1. Default header set, omit policies, empty strings, custom policies & headers, invalid config rejection.
    const auto def = security_response();
    EXPECT_TRUE(def.header("X-Content-Type-Options") == "nosniff" && def.header("X-Frame-Options") == "DENY" && !def.header(sts_name).has_value() && def.header("X-XSS-Protection") == "0" && def.header("Content-Security-Policy") == "default-src 'self'" && def.header("Referrer-Policy") == "strict-origin-when-cross-origin" && def.header("Permissions-Policy") == "geolocation=(), microphone=(), camera=()");

    const auto omitted = security_response({.frame_options_header_ = default_security_header_policy::omit, .strict_transport_security_header_ = default_security_header_policy::omit, .xss_protection_header_ = xss_protection_header_policy::omit, .content_security_policy_ = "", .referrer_policy_ = ""});
    EXPECT_TRUE(omitted.header("X-Content-Type-Options") == "nosniff" && !omitted.header("X-Frame-Options").has_value() && !omitted.header(sts_name).has_value() && !omitted.header("X-XSS-Protection").has_value() && !omitted.header("Content-Security-Policy").has_value() && !omitted.header("Referrer-Policy").has_value());

    const auto custom = security_response({.content_security_policy_ = "default-src 'none'", .referrer_policy_ = "no-referrer", .custom_headers_ = {{"X-Custom-Security", "v1"}, {"X-Report-To", "ep"}}});
    EXPECT_TRUE(custom.header("Content-Security-Policy") == "default-src 'none'" && custom.header("Referrer-Policy") == "no-referrer" && custom.header("X-Custom-Security") == "v1" && custom.header("X-Report-To") == "ep" && custom.header("X-Frame-Options") == "DENY");

    EXPECT_THROW((void)ruvia::security_headers_middleware({.xss_protection_header_ = std::bit_cast<xss_protection_header_policy>(std::uint8_t{0xFF})}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::security_headers_middleware({.frame_options_header_ = std::bit_cast<default_security_header_policy>(std::uint8_t{0xFF})}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::security_headers_middleware({.existing_headers_ = std::bit_cast<security_header_conflict_policy>(std::uint8_t{0xFF})}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::security_headers_middleware({.custom_headers_ = {{"bad name", "v"}}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::security_headers_middleware({.custom_headers_ = {{"X-Sec", "bad\r\nv"}}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::security_headers_middleware({.custom_headers_ = {{"TE", "trailers"}}}), std::invalid_argument);

    // 2. Conflict policy, request-local overrides, and middleware stacking by header name.
    const auto keep = security_response({}, "SAMEORIGIN");
    const auto repl = security_response({.existing_headers_ = security_header_conflict_policy::replace_existing}, "SAMEORIGIN");
    EXPECT_TRUE(keep.header("X-Frame-Options") == "SAMEORIGIN" && repl.header("X-Frame-Options") == "DENY");
    {
        auto serve = [](ruvia::context& c) -> ruvia::task<void> {
            if (c.request().path() == "/edit") {
                c.response().overrides().remove_header("x-frame-options");
                c.response().overrides().header("X-Report", "edited");
            }
            c.response().set(ruvia::response::text("ok"));
            co_return;
        };
        ruvia::test_app app;
        app.use<ruvia::security_headers_middleware>(security_headers_config{.custom_headers_ = {{"X-Report", "configured"}}, .existing_headers_ = security_header_conflict_policy::replace_existing});
        app.use<ruvia::test::context_callback<decltype(serve)>>(&serve);
        const auto e = app.dispatch(ruvia::test_request::get("/edit")), n = app.dispatch(ruvia::test_request::get("/"));
        EXPECT_TRUE(!e.header("X-Frame-Options") && e.header("X-Report") == "edited" && e.header("Content-Security-Policy") == "default-src 'self'" && n.header("X-Frame-Options") == "DENY" && n.header("X-Report") == "configured");
    }
    {
        ruvia::test_app app;
        app.use<ruvia::security_headers_middleware>(security_headers_config{.custom_headers_ = {{"X-First", "kept"}, {"Set-Cookie", "first=1"}}});
        app.use<ruvia::security_headers_middleware>(security_headers_config{.custom_headers_ = {{"x-frame-options", "SAMEORIGIN"}, {"set-cookie", "second=2"}}});
        const auto r = app.dispatch(ruvia::test_request::get("/missing"));
        EXPECT_TRUE(r.header("X-First") == "kept" && r.header("X-Frame-Options") == "SAMEORIGIN");
        expect_single_header(r, "Set-Cookie", "second=2");
    }

    // 3. HSTS transport-awareness (redirect, 204, 404, custom max-age=0) & copy semantics.
    for (const auto conflict : {security_header_conflict_policy::preserve_existing, security_header_conflict_policy::replace_existing}) {
        auto redir = [](ruvia::context& c) -> ruvia::task<void> {
            const std::array h{ruvia::http_header_view{"strict-transport-security", "max-age=0"}};
            c.response().set(ruvia::response::redirect({.location_ = "https://example.test/docs", .status_ = ruvia::http_status::permanent_redirect}, {.headers_ = h}));
            co_return;
        };
        ruvia::test_app app;
        app.set_trusted_proxies({.cidrs_ = {"192.0.2.1/32"}, .trust_x_forwarded_proto_ = true});
        app.use<ruvia::security_headers_middleware>(security_headers_config{.existing_headers_ = conflict});
        app.use<ruvia::test::context_callback<decltype(redir)>>(&redir);
        const auto plain = app.dispatch(ruvia::test_request::get("/old")), sec = app.dispatch(proxied_https("/old"));
        EXPECT_TRUE(plain.status() == ruvia::http_status::permanent_redirect && !plain.header(sts_name).has_value() && plain.header("X-Frame-Options") == "DENY");
        expect_single_header(sec, sts_name, conflict == security_header_conflict_policy::preserve_existing ? "max-age=0" : default_sts);
    }
    {
        ruvia::test_app app;
        app.set_trusted_proxies({.cidrs_ = {"192.0.2.1/32"}, .trust_x_forwarded_proto_ = true});
        app.use<ruvia::security_headers_middleware>().use<no_content_mw>();
        const auto emp = app.dispatch(proxied_https("/empty")), miss = app.dispatch(proxied_https("/missing"));
        EXPECT_TRUE(emp.status() == ruvia::http_status::no_content && emp.body().empty() && miss.status() == ruvia::http_status::not_found);
        expect_single_header(emp, sts_name, default_sts);
        expect_single_header(miss, sts_name, default_sts);
    }
    {
        ruvia::test_app app;
        app.set_trusted_proxies({.cidrs_ = {"192.0.2.1/32"}, .trust_x_forwarded_proto_ = true});
        app.use<ruvia::security_headers_middleware>(security_headers_config{.custom_headers_ = {{"strict-transport-security", "max-age=0"}}});
        expect_single_header(app.dispatch(proxied_https("/missing")), sts_name, "max-age=0");
        const auto plain = app.dispatch(ruvia::test_request::get("/missing"));
        EXPECT_FALSE(plain.header(sts_name).has_value());
    }
    {
        const ruvia::security_headers_middleware orig({.content_security_policy_ = "default-src 'self'; img-src https://cdn.example.test", .referrer_policy_ = "same-origin", .permissions_policy_ = "camera=()", .custom_headers_ = {{"X-A", std::string(60, 'a')}, {"X-B", std::string(60, 'b')}}});
        const ruvia::security_headers_middleware copy(orig);
        for (const auto* inst : {&orig, &copy}) {
            auto ok_h = [](ruvia::context& c) -> ruvia::task<void> {
                c.response().set(ruvia::response::text("ok"));
                co_return;
            };
            ruvia::test_app app;
            app.set_trusted_proxies({.cidrs_ = {"192.0.2.1/32"}, .trust_x_forwarded_proto_ = true});
            app.use<forward_sec>(inst).use<ruvia::test::context_callback<decltype(ok_h)>>(&ok_h);
            const auto r = app.dispatch(proxied_https("/"));
            EXPECT_TRUE(r.header("Content-Security-Policy") == "default-src 'self'; img-src https://cdn.example.test" && r.header("Referrer-Policy") == "same-origin" && r.header("Permissions-Policy") == "camera=()" && r.header("X-A") == std::string(60, 'a') && r.header("X-B") == std::string(60, 'b'));
            expect_single_header(r, sts_name, default_sts);
        }
    }
}

TEST(Ruvia, csrf_format_config_validation_double_submit_ipv6_and_secret_isolation) {
    static_assert(!std::is_default_constructible_v<ruvia::csrf_middleware>);
    const std::string primary_secret = ruvia::csrf_config::generate_secret();
    const std::string secondary_secret = ruvia::csrf_config::generate_secret();
    // 1. Signed format (1a.<digits>.<32hex>.<43b64url>) & unpredictability.
    ruvia::csrf_middleware base({.secret_ = primary_secret});
    const auto tok1 = issue_csrf(base), tok2 = issue_csrf(base);
    EXPECT_TRUE(tok1 != tok2 && tok1.size() >= 80U && tok1.size() == tok2.size());
    const std::string_view sv(tok1);
    const auto d1 = sv.find('.'), d2 = sv.find('.', d1 + 1), d3 = sv.find('.', d2 + 1);
    ASSERT_TRUE(d1 != std::string_view::npos && d2 != std::string_view::npos && d3 != std::string_view::npos && sv.find('.', d3 + 1) == std::string_view::npos);
    const auto ts = sv.substr(d1 + 1, d2 - d1 - 1), nonce = sv.substr(d2 + 1, d3 - d2 - 1), mac = sv.substr(d3 + 1);
    EXPECT_TRUE(sv.substr(0, d1) == "1a" && !ts.empty() && nonce.size() == 32U && mac.size() == 43U);
    EXPECT_TRUE(std::ranges::all_of(ts, [](char c) {
        return c >= '0' && c <= '9';
    }));
    EXPECT_TRUE(std::ranges::all_of(nonce, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    }));
    EXPECT_TRUE(std::ranges::all_of(mac, [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    }));

    // 2. Construction validation: missing/short secret, bad cookie/header names, bad origins, and all 20 safelisted/ambient fields.
    EXPECT_THROW((void)ruvia::csrf_middleware({}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::csrf_middleware({.secret_ = "too-short"}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::csrf_middleware({.cookie_name_ = "", .secret_ = primary_secret}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::csrf_middleware({.cookie_name_ = "bad;name", .secret_ = primary_secret}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::csrf_middleware({.header_name_ = "Bad Header", .secret_ = primary_secret}), std::invalid_argument);
    for (const std::string_view bad_o : {"https://[::not-an-ip]", "https://bad\\host", "https://example.com:0", "https://example.com:", "https://user@example.com", "https://example.com/path"}) {
        EXPECT_THROW((void)ruvia::csrf_middleware({.secret_ = primary_secret, .trusted_origins_ = {std::string(bad_o)}}), std::invalid_argument) << bad_o;
    }
    for (const std::string_view bad_h : {"Accept", "aCcEpT-LaNgUaGe", "Content-Language", "CONTENT-TYPE", "Range", "Origin", "Host", "Content-Length", "Cookie", "uSeR-aGeNt", "Sec-Fetch-Site", "sEc-Ch-Ua", "Proxy-Authorization", "Access-Control-Request-Headers", "X-Forwarded-For", "Forwarded", "X-Real-IP", "Save-Data", "DPR", "X-Requested-With"}) {
        EXPECT_THROW((void)ruvia::csrf_middleware({.header_name_ = std::string(bad_h), .secret_ = primary_secret}), std::invalid_argument) << bad_h;
    }

    // 3. Custom fields & owned long names after source destruction.
    for (const std::string_view name : {"X-App-Csrf", "Csrf-Token", "Security-Token"}) {
        ruvia::csrf_middleware c({.cookie_name_ = "APP-XSRF", .header_name_ = std::string(name), .secret_ = primary_secret});
        const auto t = issue_csrf(c, "APP-XSRF", name);
        EXPECT_TRUE(run_csrf(c, "APP-XSRF", name, http_known_method::post, true, t, true, t).accepted_);
        EXPECT_EQ(run_csrf(c, "APP-XSRF", name, http_known_method::post, true, t, false, {}).status_, 403U);
        EXPECT_EQ(run_csrf(c, "APP-XSRF", name, http_known_method::post, true, t, true, "diff").status_, 403U);
    }
    {
        const std::string cn(80, 'c'), hn(80, 'h');
        std::unique_ptr<ruvia::csrf_middleware> owned;
        {
            ruvia::csrf_config cfg{.cookie_name_ = cn, .header_name_ = hn, .secret_ = primary_secret};
            owned = std::make_unique<ruvia::csrf_middleware>(cfg);
        }
        const auto t = issue_csrf(*owned, cn, hn);
        EXPECT_TRUE(!t.empty() && run_csrf(*owned, cn, hn, http_known_method::post, true, t, true, t).accepted_);
    }

    // 4. Double-submit, safe methods/reseed, cookie attributes, IPv6 origin canonicalization, secret isolation & copy interop, on_error code.
    EXPECT_TRUE(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, tok1, true, tok1).accepted_);
    EXPECT_EQ(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, tok1, true, "DIFF").status_, 403U);
    EXPECT_EQ(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, tok1, false, {}).status_, 403U);
    EXPECT_EQ(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, false, {}, true, tok1).status_, 403U);
    EXPECT_TRUE(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, "bad", false, {}).reseeded_);
    EXPECT_TRUE(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, "", false, {}).reseeded_);
    EXPECT_FALSE(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, tok1, false, {}).reseeded_);
    EXPECT_EQ(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::head, true, "one", true, "two").status_, 200U);

    const auto plain_sc = run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, false, {}, false, {}).set_cookie_;
    EXPECT_TRUE(plain_sc.find("; Secure") == std::string::npos && plain_sc.find("; HttpOnly") == std::string::npos);
    ruvia::csrf_middleware ho_csrf({.secret_ = primary_secret, .http_only_ = true});
    EXPECT_NE(run_csrf(ho_csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, false, {}, false, {}).set_cookie_.find("; HttpOnly"), std::string::npos);

    ruvia::csrf_middleware second({.secret_ = secondary_secret}), copy(base);
    const auto tok_s = issue_csrf(second), tok_c = issue_csrf(copy);
    EXPECT_EQ(run_csrf(second, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, tok1, true, tok1).status_, 403U);
    EXPECT_TRUE(run_csrf(second, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, tok1, false, {}).reseeded_);
    EXPECT_EQ(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, tok_s, true, tok_s).status_, 403U);
    EXPECT_TRUE(run_csrf(copy, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, tok1, true, tok1).accepted_ && !run_csrf(copy, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, tok1, false, {}).reseeded_);
    EXPECT_TRUE(run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, tok_c, true, tok_c).accepted_ && !run_csrf(base, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, tok_c, false, {}).reseeded_);
    EXPECT_EQ(run_csrf(second, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, tok_c, true, tok_c).status_, 403U);

    {
        ruvia::csrf_middleware ipv6_csrf({.secret_ = primary_secret, .trusted_origins_ = {"http://[0:0:0:0:0:0:0:1]:8080"}});
        const auto t = issue_csrf(ipv6_csrf);
        std::string seen_code;
        ruvia::test_app app;
        app.on_error([&seen_code](ruvia::context&, ruvia::http_error_view e) -> ruvia::task<ruvia::http_response> {
            seen_code = std::string(e.code());
            co_return ruvia::response::text("handled", {.status_ = e.status()});
        });
        app.use<forward_csrf>(&ipv6_csrf).use<accepted_mw>();
        EXPECT_EQ(app.dispatch(ruvia::test_request::post("/").cookie("XSRF-TOKEN", t).set_header("X-XSRF-TOKEN", t).set_header("Host", "other.internal:8080").set_header("Origin", "http://[::1]:8080")).status(), ruvia::http_status::ok);
        EXPECT_EQ(app.dispatch(ruvia::test_request::post("/").cookie("XSRF-TOKEN", t).set_header("X-XSRF-TOKEN", t).set_header("Host", "[0:0:0:0:0:0:0:2]:9090").set_header("Origin", "http://[::2]:9090")).status(), ruvia::http_status::ok);
        const auto rej = app.dispatch(ruvia::test_request::post("/").cookie("XSRF-TOKEN", "bad").set_header("X-XSRF-TOKEN", "diff"));
        EXPECT_TRUE(rej.status() == ruvia::http_status::forbidden && rej.body() == "handled" && seen_code == "csrf_token_mismatch");
    }

    // 5. Path-scoped cors_middleware and security_headers_middleware via use_at cover automatic OPTIONS and 404 under prefix only.
    {
        ruvia::test_app app;
        app.use_at<ruvia::cors_middleware>({.prefix_ = "/api"}, ruvia::http_cors_policy_options{.allowed_origins_ = ruvia::cors_origins{}.exact("https://api.example.test"), .allowed_methods_ = {"GET", "POST"}})
            .use_at<ruvia::cors_middleware>({.prefix_ = "/public"}, ruvia::http_cors_policy_options{.allowed_origins_ = ruvia::cors_origins{}.any(), .allowed_methods_ = {"GET"}})
            .use_at<ruvia::security_headers_middleware>({.prefix_ = "/api"}, ruvia::security_headers_config{.content_security_policy_ = "default-src 'none'"});
        const auto api_miss = app.dispatch(ruvia::test_request::get("/api/missing").https().set_header("Origin", "https://api.example.test"));
        EXPECT_EQ(api_miss.status(), ruvia::http_status::not_found);
        EXPECT_EQ(api_miss.header("Access-Control-Allow-Origin"), "https://api.example.test");
        EXPECT_EQ(api_miss.header("Content-Security-Policy"), "default-src 'none'");
        EXPECT_EQ(api_miss.header(sts_name), default_sts);
        const auto pub_miss = app.dispatch(ruvia::test_request::get("/public/missing").set_header("Origin", "https://anywhere.test"));
        EXPECT_EQ(pub_miss.header("Access-Control-Allow-Origin"), "*");
        EXPECT_FALSE(pub_miss.header("Content-Security-Policy").has_value());
        const auto other_miss = app.dispatch(ruvia::test_request::get("/other/missing").set_header("Origin", "https://api.example.test"));
        EXPECT_FALSE(other_miss.header("Access-Control-Allow-Origin").has_value());
        EXPECT_FALSE(other_miss.header("Content-Security-Policy").has_value());
    }
}

}  // namespace security_header_test

namespace rate_limit_header_tests {

class rl_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto group = r.group("/rate-limit-table");
        group.get("/ok", &rl_controller::ok);
        group.get("/route-limited", &rl_controller::ok, ruvia::rate_limit(ruvia::rate_limit_rule::per_second(2)));
    }

private:
    ruvia::task<ruvia::http_response> ok(ruvia::buffered_context&) {
        co_return ruvia::response::text("ok");
    }
};

constexpr std::array<std::string_view, 4> held_addrs{"192.0.2.1", "192.0.2.2", "192.0.2.3", "192.0.2.4"};
constexpr std::chrono::steady_clock::time_point origin{std::chrono::hours(1)};

ruvia::dispatch_response req_at(ruvia::test_app& app, std::string_view addr, std::chrono::steady_clock::duration off = {}, std::string_view target = "/rate-limit-table/ok") {
    return app.dispatch(ruvia::test_request::get(target).remote(addr).arrival(origin + off));
}

std::optional<std::uint64_t> hdr_num(const ruvia::dispatch_response& r, std::string_view name) {
    const auto t = r.header(name);
    std::uint64_t v = 0;
    if (!t || t->empty()) {
        return std::nullopt;
    }
    const auto [e, ec] = std::from_chars(t->data(), t->data() + t->size(), v);
    return ec == std::errc{} && e == t->data() + t->size() ? std::optional{v} : std::nullopt;
}

TEST(Ruvia, rate_limit_cold_task_keeps_shared_declaration_after_move) {
    ruvia::test_app app;
    app.controller<rl_controller>().use(security_header_test::deferred_policy{ruvia::rate_limit(ruvia::rate_limit_rule::per_second(1), ruvia::rate_limit_scope::shared)});
    EXPECT_EQ(req_at(app, held_addrs[0]).status(), ruvia::http_status::ok);
    EXPECT_EQ(req_at(app, held_addrs[0], {}, "/rate-limit-table/route-limited").status(), ruvia::http_status::too_many_requests);
}

TEST(Ruvia, rate_limit_table_overflow_sliding_window_headers_reclamation_and_route_limit) {
    using namespace std::chrono;

    // 1. Saturated table overflow policies (deny vs allow).
    for (const bool allow : {false, true}) {
        ruvia::test_app app;
        app.controller<rl_controller>().set_rate_limit({.rule_ = {.max_requests_ = 2, .window_ = minutes(10), .overflow_policy_ = allow ? ruvia::rate_limit_overflow_policy::allow : ruvia::rate_limit_overflow_policy::deny}, .capacity_per_worker_ = held_addrs.size()});
        for (const auto a : held_addrs) {
            EXPECT_EQ(req_at(app, a).status(), ruvia::http_status::ok);
        }
        for (int i = 0; i < 3; ++i) {
            EXPECT_EQ(req_at(app, "192.0.2.5").status(), allow ? ruvia::http_status::ok : ruvia::http_status::too_many_requests);
        }
        EXPECT_EQ(req_at(app, held_addrs[0]).status(), ruvia::http_status::ok);
        EXPECT_EQ(req_at(app, held_addrs[0]).status(), ruvia::http_status::too_many_requests);
    }

    // 2. Sliding-window boundary non-refill, steady paced traffic, and route rate_limit<2, 1000>.
    {
        ruvia::test_app app;
        app.controller<rl_controller>().set_rate_limit({.rule_ = {.max_requests_ = 10, .window_ = milliseconds(1000)}});
        EXPECT_EQ(req_at(app, "198.51.100.1").status(), ruvia::http_status::ok);
        for (int i = 1; i < 10; ++i) {
            EXPECT_EQ(req_at(app, "198.51.100.1", milliseconds(999)).status(), ruvia::http_status::ok);
        }
        EXPECT_EQ(req_at(app, "198.51.100.1", milliseconds(999)).status(), ruvia::http_status::too_many_requests);
        const auto bnd = req_at(app, "198.51.100.1", milliseconds(1000));
        EXPECT_TRUE(bnd.status() == ruvia::http_status::too_many_requests && hdr_num(bnd, "Retry-After") == 1U && hdr_num(bnd, "X-RateLimit-Reset") == 1U);
        int adm = 0;
        for (int i = 0; i < 10; ++i) {
            adm += req_at(app, "198.51.100.1", milliseconds(1001)).status() == ruvia::http_status::ok ? 1 : 0;
        }
        const auto ref = req_at(app, "198.51.100.1", milliseconds(1001));
        EXPECT_TRUE(adm == 1 && ref.status() == ruvia::http_status::too_many_requests && hdr_num(ref, "Retry-After") == 1U && hdr_num(ref, "X-RateLimit-Remaining") == 0U && hdr_num(ref, "X-RateLimit-Reset") == 2U);
        EXPECT_EQ(req_at(app, "198.51.100.1", milliseconds(1100)).status(), ruvia::http_status::too_many_requests);
        EXPECT_EQ(req_at(app, "198.51.100.1", milliseconds(1101)).status(), ruvia::http_status::ok);
    }
    {
        ruvia::test_app app;
        app.controller<rl_controller>().set_rate_limit({.rule_ = {.max_requests_ = 4, .window_ = milliseconds(400)}});
        for (int i = 0; i < 13; ++i) {
            EXPECT_EQ(req_at(app, "198.51.100.2", milliseconds(101 * i)).status(), ruvia::http_status::ok);
        }
        for (int i = 0; i < 4; ++i) {
            EXPECT_EQ(req_at(app, "198.51.100.3", milliseconds(100 * i)).status(), ruvia::http_status::ok);
        }
        EXPECT_EQ(req_at(app, "198.51.100.3", milliseconds(400)).status(), ruvia::http_status::too_many_requests);
        EXPECT_EQ(req_at(app, "198.51.100.3", milliseconds(401)).status(), ruvia::http_status::ok);
    }
    {
        ruvia::test_app app;
        app.controller<rl_controller>();
        constexpr std::string_view t = "/rate-limit-table/route-limited";
        EXPECT_EQ(req_at(app, "198.51.100.6", {}, t).status(), ruvia::http_status::ok);
        EXPECT_EQ(req_at(app, "198.51.100.6", {}, t).status(), ruvia::http_status::ok);
        EXPECT_EQ(req_at(app, "198.51.100.6", {}, t).status(), ruvia::http_status::too_many_requests);
        EXPECT_EQ(req_at(app, "198.51.100.6", milliseconds(1000), t).status(), ruvia::http_status::too_many_requests);
        EXPECT_EQ(req_at(app, "198.51.100.6", milliseconds(1001), t).status(), ruvia::http_status::ok);
    }

    // 3. Refusal headers (10-min window & milliseconds::max() non-saturating), fractional window origins, and 2-window slot reclamation.
    {
        ruvia::test_app app;
        app.controller<rl_controller>().set_rate_limit({.rule_ = {.max_requests_ = 2, .window_ = minutes(10)}});
        EXPECT_EQ(req_at(app, "198.51.100.4").status(), ruvia::http_status::ok);
        EXPECT_EQ(req_at(app, "198.51.100.4").status(), ruvia::http_status::ok);
        const auto r = req_at(app, "198.51.100.4");
        EXPECT_TRUE(r.status() == ruvia::http_status::too_many_requests && hdr_num(r, "X-RateLimit-Limit") == 2U && hdr_num(r, "X-RateLimit-Remaining") == 0U && hdr_num(r, "Retry-After") == 601U && hdr_num(r, "X-RateLimit-Reset") == 1200U);
    }
    {
        ruvia::test_app app;
        app.controller<rl_controller>().set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = milliseconds::max()}});
        EXPECT_EQ(req_at(app, "198.51.100.5").status(), ruvia::http_status::ok);
        const auto r = req_at(app, "198.51.100.5");
        const auto max_ms = static_cast<std::uint64_t>(ruvia::ceil_milliseconds((ruvia::timeout_duration::duration_type::max)()).count());
        const auto expected_retry_after = (max_ms + 1U + 999U) / 1000U;
        const auto expected_reset = (max_ms * 2U + 999U) / 1000U;
        EXPECT_TRUE(r.status() == ruvia::http_status::too_many_requests && hdr_num(r, "Retry-After") == expected_retry_after && hdr_num(r, "X-RateLimit-Reset") == expected_reset);
    }
    {
        ruvia::test_app app;
        app.controller<rl_controller>().set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = milliseconds(1000)}});
        EXPECT_EQ(req_at(app, held_addrs[0], microseconds(900)).status(), ruvia::http_status::ok);
        const auto b = req_at(app, held_addrs[0], milliseconds(1000)), at = req_at(app, held_addrs[0], milliseconds(1000) + microseconds(900));
        EXPECT_TRUE(b.status() == ruvia::http_status::too_many_requests && hdr_num(b, "X-RateLimit-Reset") == 2U && at.status() == ruvia::http_status::too_many_requests && hdr_num(at, "X-RateLimit-Reset") == 1U);
        EXPECT_EQ(req_at(app, held_addrs[0], milliseconds(1001) + microseconds(900)).status(), ruvia::http_status::ok);
    }
    {
        ruvia::test_app app;
        app.controller<rl_controller>().set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = milliseconds(1000)}, .capacity_per_worker_ = 1});
        EXPECT_EQ(req_at(app, held_addrs[0], microseconds(900)).status(), ruvia::http_status::ok);
        const auto refused = req_at(app, held_addrs[0], milliseconds(1000) + microseconds(900));
        EXPECT_EQ(refused.status(), ruvia::http_status::too_many_requests);
        EXPECT_EQ(hdr_num(refused, "X-RateLimit-Reset"), 1U);
        EXPECT_EQ(req_at(app, held_addrs[1], milliseconds(2000)).status(), ruvia::http_status::too_many_requests);
        EXPECT_EQ(req_at(app, held_addrs[1], milliseconds(2000) + microseconds(900)).status(), ruvia::http_status::ok);
    }
    {
        ruvia::test_app app;
        app.controller<rl_controller>().set_rate_limit({.rule_ = {.max_requests_ = 2, .window_ = milliseconds(1000)}, .capacity_per_worker_ = held_addrs.size()});
        for (const auto a : held_addrs) {
            EXPECT_EQ(req_at(app, a).status(), ruvia::http_status::ok);
        }
        EXPECT_EQ(req_at(app, "192.0.2.5").status(), ruvia::http_status::too_many_requests);
        EXPECT_EQ(req_at(app, "192.0.2.5", milliseconds(1999)).status(), ruvia::http_status::too_many_requests);
        EXPECT_EQ(req_at(app, "192.0.2.5", milliseconds(2000)).status(), ruvia::http_status::ok);
    }
}

}  // namespace rate_limit_header_tests

namespace static_files_test {

namespace fs = std::filesystem;

struct served_info final {
    ruvia::http_status_code status_{ruvia::http_status::internal_server_error};
    bool file_backed_{false};
    std::string bytes_{};
};

served_info serve_static(const ruvia::static_root_snapshot& root, std::string_view path, const ruvia::test_request& req = ruvia::test_request::get("/")) {
    served_info out;
    (void)ruvia::test::with_context(req, [&](ruvia::context& c) -> ruvia::task<void> {
        const auto r = co_await c.response().static_file(root, {.relative_path_ = path});
        out = {r.status(), r.has_external_body(), std::string(r.body())};
        c.response().set(ruvia::response::text("ok"));
    });
    return out;
}

TEST(Ruvia, static_root_dotfiles_and_resident_memory_policies) {
    const ruvia::test::scoped_temp_directory tmp("ruvia_static_sec_res");
    const auto& dir = tmp.path();
    fs::create_directories(dir / ".git");
    fs::create_directories(dir / "nested");
    std::ofstream(dir / "app.js") << "console.log(1)";
    std::ofstream(dir / ".env") << "SECRET=1";
    std::ofstream(dir / ".htpasswd") << "user:hash";
    std::ofstream(dir / ".backup.json") << "{}";
    std::ofstream(dir / ".git" / "config") << "[core]";
    std::ofstream(dir / "small.txt", std::ios::binary) << "small-v1";
    std::ofstream(dir / "nested" / "page.txt", std::ios::binary) << "nested-v1";
    std::ofstream(dir / "large.txt", std::ios::binary) << std::string(64, 'L');

    // 1. Dotfiles hidden by default even under file_types::all; served only on explicit opt-in.
    const ruvia::static_root_snapshot hidden(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    EXPECT_EQ(serve_static(hidden, "app.js").status_, ruvia::http_status::ok);
    for (const auto* p : {".env", ".htpasswd", ".backup.json", ".git/config"}) {
        EXPECT_NE(serve_static(hidden, p).status_, ruvia::http_status::ok) << p;
    }
    const ruvia::static_root_snapshot shown(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .dotfiles_ = ruvia::static_dotfile_policy::serve});
    for (const auto* p : {"app.js", ".env", ".git/config"}) {
        EXPECT_EQ(serve_static(shown, p).status_, ruvia::http_status::ok) << p;
    }

    // 2. Non-resident fails closed on HEAD when modified; resident opt-in serves from memory & obeys budget.
    const ruvia::static_root_snapshot disk_root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt});
    const ruvia::static_root_snapshot res_root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = 32, .resident_budget_bytes_ = 1024});
    const ruvia::static_root_snapshot budget_root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = 9, .resident_budget_bytes_ = 9});
    EXPECT_TRUE(serve_static(disk_root, "nested/page.txt").file_backed_);
    EXPECT_TRUE(!serve_static(budget_root, "nested/page.txt").file_backed_ && serve_static(budget_root, "small.txt").file_backed_);

    std::ofstream(dir / "small.txt", std::ios::binary | std::ios::trunc) << "small-v2-longer";
    std::ofstream(dir / "nested" / "page.txt", std::ios::binary | std::ios::trunc) << "nested-v2-longer";
    EXPECT_EQ(serve_static(disk_root, "nested/page.txt", ruvia::test_request::head("/")).status_, ruvia::http_status::internal_server_error);
    fs::remove(dir / "nested" / "page.txt");

    const auto sm = serve_static(res_root, "small.txt"), ns = serve_static(res_root, "nested/page.txt"), lg = serve_static(res_root, "large.txt");
    EXPECT_TRUE(sm.status_ == ruvia::http_status::ok && !sm.file_backed_ && sm.bytes_ == "small-v1");
    EXPECT_TRUE(ns.status_ == ruvia::http_status::ok && !ns.file_backed_ && ns.bytes_ == "nested-v1");
    EXPECT_TRUE(lg.status_ == ruvia::http_status::ok && lg.file_backed_);
}

}  // namespace static_files_test
