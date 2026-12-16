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
#include "ruvia/controller.h"
#include "ruvia/http_header.h"
#include "ruvia/middleware.h"
#include "ruvia/security_middleware.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"
#include "worker_task_fixture.h"
namespace security_header_test {

using ruvia::default_security_header_policy;
using ruvia::security_header_conflict_policy;
using ruvia::security_headers_config;
using ruvia::xss_protection_header_policy;

[[nodiscard]] ruvia::dispatch_response security_response(const security_headers_config& options = {}, std::string_view existing_frame_options = {}) {
    auto callback = [&](ruvia::context& ctx) -> ruvia::task<void> {
        if (existing_frame_options.empty()) {
            ctx.respond(ctx.text("ok"));
        } else {
            const std::array headers{ruvia::http_header_view{"X-Frame-Options", existing_frame_options}};
            ctx.respond(ctx.text("ok", {.headers_ = headers}));
        }
        co_return;
    };
    ruvia::test_app app;
    app.use<ruvia::security_headers_middleware>(options);
    app.use<ruvia::test::context_callback<decltype(callback)>>(&callback);
    return app.dispatch(ruvia::test_request::get("/"));
}

constexpr std::string_view sts_name = "Strict-Transport-Security";
constexpr std::string_view default_sts = "max-age=31536000; includeSubDomains";

// test_app has no TLS transport; model an HTTPS request from a configured TLS-terminating proxy.
[[nodiscard]] ruvia::test_request proxied_https_request(std::string_view path) {
    return ruvia::test_request::get(path).remote("192.0.2.1").set_header("X-Forwarded-For", "203.0.113.1").set_header("X-Forwarded-Proto", "https");
}

void expect_single_sts(const ruvia::dispatch_response& response, std::string_view value) {
    EXPECT_EQ(response.header(sts_name), value);
    const auto count = std::ranges::count_if(response.headers(), [](const auto& field) {
        return ruvia::http_ascii_equals_ignore_case(field.name(), sts_name);
    });
    EXPECT_EQ(count, 1);
}

class no_content_on_empty_path final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    ruvia::task<void> invoke(ruvia::context& ctx, ruvia::next& next) {
        if (ctx.request().path() == "/empty") {
            ctx.respond(ctx.text("", {.status_ = ruvia::http_status::no_content}));
        } else {
            co_await next();
        }
    }
};

}  // namespace security_header_test

using ruvia::default_security_header_policy;
using ruvia::security_header_conflict_policy;
using ruvia::security_headers_config;
using ruvia::xss_protection_header_policy;
using security_header_test::security_response;

TEST(Ruvia, security_headers_default_set) {
    const auto response = security_response();

    EXPECT_EQ(response.header("X-Content-Type-Options"), std::string_view("nosniff"));
    EXPECT_EQ(response.header("X-Frame-Options"), std::string_view("DENY"));
    EXPECT_TRUE(!response.header("Strict-Transport-Security").has_value());
    // Modern guidance disables the legacy XSS auditor rather than enabling it.
    EXPECT_EQ(response.header("X-XSS-Protection"), std::string_view("0"));
    // Secure-by-default policy values ship out of the box.
    EXPECT_EQ(response.header("Content-Security-Policy"), std::string_view("default-src 'self'"));
    EXPECT_EQ(response.header("Referrer-Policy"), std::string_view("strict-origin-when-cross-origin"));
    EXPECT_EQ(response.header("Permissions-Policy"), std::string_view("geolocation=(), microphone=(), camera=()"));
}

TEST(Ruvia, security_headers_xss_protection_header_policy_is_explicit) {
    const security_headers_config options{
        .xss_protection_header_ = xss_protection_header_policy::omit,
    };
    const auto response = security_response(options);
    EXPECT_TRUE(!response.header("X-XSS-Protection").has_value());
}

TEST(Ruvia, security_headers_reject_invalid_xss_protection_header_policy) {
    const security_headers_config options{
        .xss_protection_header_ = std::bit_cast<xss_protection_header_policy>(std::uint8_t{0xFF}),
    };

    bool rejected = false;
    try {
        static_cast<void>(security_response(options));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, security_headers_reject_invalid_default_header_policy) {
    const security_headers_config options{
        .frame_options_header_ = std::bit_cast<default_security_header_policy>(std::uint8_t{0xFF}),
    };

    bool rejected = false;
    try {
        static_cast<void>(security_response(options));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, security_headers_empty_policy_is_not_emitted) {
    // An explicitly-cleared policy string produces no header (rather than an
    // empty-valued one).
    security_headers_config options;
    options.content_security_policy_ = "";
    options.referrer_policy_ = "";
    const auto response = security_response(options);
    EXPECT_TRUE(!response.header("Content-Security-Policy").has_value());
    EXPECT_TRUE(!response.header("Referrer-Policy").has_value());
}

TEST(Ruvia, security_headers_disabled_options_omit_headers) {
    security_headers_config options;
    options.frame_options_header_ = default_security_header_policy::omit;
    options.strict_transport_security_header_ = default_security_header_policy::omit;
    const auto response = security_response(options);

    EXPECT_TRUE(!response.header("X-Frame-Options").has_value());
    EXPECT_TRUE(!response.header("Strict-Transport-Security").has_value());
    EXPECT_EQ(response.header("X-Content-Type-Options"), std::string_view("nosniff"));
}

TEST(Ruvia, security_headers_emit_configured_policies) {
    security_headers_config options;
    options.content_security_policy_ = "default-src 'self'";
    options.referrer_policy_ = "no-referrer";
    const auto response = security_response(options);

    EXPECT_EQ(response.header("Content-Security-Policy"), std::string_view("default-src 'self'"));
    EXPECT_EQ(response.header("Referrer-Policy"), std::string_view("no-referrer"));
}

TEST(Ruvia, security_headers_apply_custom_headers) {
    const std::vector<ruvia::http_header> custom_value({
        {"X-Custom-Security", "value-1"},
        {"X-Report-To", "endpoint"},
    });
    security_headers_config options;
    options.custom_headers_ = custom_value;
    const auto response = security_response(options);

    EXPECT_EQ(response.header("X-Custom-Security"), std::string_view("value-1"));
    EXPECT_EQ(response.header("X-Report-To"), std::string_view("endpoint"));
    // Built-in defaults are still applied alongside custom headers.
    EXPECT_EQ(response.header("X-Frame-Options"), std::string_view("DENY"));
}

TEST(Ruvia, security_headers_reject_invalid_custom_header_at_construction) {
    bool invalid_name_rejected = false;
    try {
        static_cast<void>(ruvia::security_headers_middleware(security_headers_config{
            .custom_headers_ = {{"bad name", "value"}},
        }));
    } catch (const std::invalid_argument&) {
        invalid_name_rejected = true;
    }
    EXPECT_TRUE(invalid_name_rejected);

    bool invalid_value_rejected = false;
    try {
        static_cast<void>(ruvia::security_headers_middleware(security_headers_config{
            .custom_headers_ = {{"X-Security", "bad\r\nvalue"}},
        }));
    } catch (const std::invalid_argument&) {
        invalid_value_rejected = true;
    }
    EXPECT_TRUE(invalid_value_rejected);

    // A syntactically valid field may still be forbidden in a response.
    const security_headers_config request_only{.custom_headers_ = {{"TE", "trailers"}}};
    EXPECT_THROW((void)ruvia::security_headers_middleware(request_only), std::invalid_argument);
}

TEST(Ruvia, security_headers_respect_existing_header_conflict_policy) {
    // The default preserves a header a handler already set -- the middleware
    // only supplies defaults.
    const auto keep = security_response({}, "SAMEORIGIN");
    EXPECT_EQ(keep.header("X-Frame-Options"), std::string_view("SAMEORIGIN"));

    const auto replace = security_response(
        security_headers_config{
            .existing_headers_ = security_header_conflict_policy::replace_existing,
        },
        "SAMEORIGIN");
    EXPECT_EQ(replace.header("X-Frame-Options"), std::string_view("DENY"));
}

TEST(Ruvia, security_headers_policy_edits_are_local_to_one_request) {
    auto serve = [](ruvia::context& ctx) -> ruvia::task<void> {
        if (ctx.request().path() == "/edit") {
            ctx.response_overrides().remove_header("x-frame-options");
            ctx.response_overrides().header("X-Report", "edited");
        }
        ctx.respond(ctx.text("ok"));
        co_return;
    };
    ruvia::test_app app;
    app.use<ruvia::security_headers_middleware>(security_headers_config{
        .custom_headers_ = {{"X-Report", "configured"}},
        .existing_headers_ = security_header_conflict_policy::replace_existing,
    });
    app.use<ruvia::test::context_callback<decltype(serve)>>(&serve);

    const auto edited = app.dispatch(ruvia::test_request::get("/edit"));
    EXPECT_FALSE(edited.header("X-Frame-Options"));
    EXPECT_EQ(edited.header("X-Report"), "edited");
    EXPECT_EQ(edited.header("Content-Security-Policy"), "default-src 'self'");

    const auto next = app.dispatch(ruvia::test_request::get("/"));
    EXPECT_EQ(next.header("X-Frame-Options"), "DENY");
    EXPECT_EQ(next.header("X-Report"), "configured");
}

TEST(Ruvia, security_headers_stack_by_name_before_merging_with_the_response) {
    ruvia::test_app app;
    app.use<ruvia::security_headers_middleware>(security_headers_config{
        .custom_headers_ = {{"X-First", "kept"}, {"Set-Cookie", "first=1"}},
    });
    app.use<ruvia::security_headers_middleware>(security_headers_config{
        .custom_headers_ = {{"x-frame-options", "SAMEORIGIN"}, {"set-cookie", "second=2"}},
    });
    const auto response = app.dispatch(ruvia::test_request::get("/missing"));
    EXPECT_EQ(response.header("X-First"), "kept");
    EXPECT_EQ(response.header("X-Frame-Options"), "SAMEORIGIN");
    EXPECT_EQ(response.header("Set-Cookie"), "second=2");
    const auto cookies = std::ranges::count_if(response.headers(), [](const auto& field) {
        return ruvia::http_ascii_equals_ignore_case(field.name(), "Set-Cookie");
    });
    EXPECT_EQ(cookies, 1);
}

TEST(Ruvia, security_headers_hsts_follows_transport_for_shared_redirect) {
    using namespace security_header_test;
    constexpr std::string_view location = "https://example.test/docs";
    auto redirect = [&](ruvia::context& ctx) -> ruvia::task<void> {
        const std::array headers{ruvia::http_header_view{"strict-transport-security", "max-age=0"}};
        ctx.respond(ctx.redirect({.location_ = location, .status_ = ruvia::http_status::permanent_redirect}, {.headers_ = headers}));
        co_return;
    };

    for (const auto conflict : {security_header_conflict_policy::preserve_existing, security_header_conflict_policy::replace_existing}) {
        ruvia::test_app app;
        app.set_trusted_proxies({.cidrs_ = {"192.0.2.1/32"}, .trust_x_forwarded_proto_ = true});
        app.use<ruvia::security_headers_middleware>(security_headers_config{.existing_headers_ = conflict});
        app.use<ruvia::test::context_callback<decltype(redirect)>>(&redirect);

        const auto plain = app.dispatch(ruvia::test_request::get("/old"));
        EXPECT_EQ(plain.status(), ruvia::http_status::permanent_redirect);
        EXPECT_EQ(plain.header("Location"), location);
        EXPECT_FALSE(plain.header(sts_name).has_value());
        EXPECT_EQ(plain.header("X-Frame-Options"), "DENY");

        const auto secure = app.dispatch(proxied_https_request("/old"));
        EXPECT_EQ(secure.status(), ruvia::http_status::permanent_redirect);
        EXPECT_EQ(secure.header("Location"), location);
        expect_single_sts(secure, conflict == security_header_conflict_policy::preserve_existing ? std::string_view("max-age=0") : default_sts);
    }
}

TEST(Ruvia, security_headers_hsts_applies_to_https_no_content_and_not_found) {
    using namespace security_header_test;
    ruvia::test_app app;
    app.set_trusted_proxies({.cidrs_ = {"192.0.2.1/32"}, .trust_x_forwarded_proto_ = true});
    app.use<ruvia::security_headers_middleware>();
    app.use<no_content_on_empty_path>();

    const auto empty = app.dispatch(proxied_https_request("/empty"));
    EXPECT_EQ(empty.status(), ruvia::http_status::no_content);
    EXPECT_TRUE(empty.body().empty());
    expect_single_sts(empty, default_sts);

    const auto missing = app.dispatch(proxied_https_request("/missing"));
    EXPECT_EQ(missing.status(), ruvia::http_status::not_found);
    expect_single_sts(missing, default_sts);
}

TEST(Ruvia, security_headers_hsts_custom_value_can_disable_policy_over_https) {
    using namespace security_header_test;
    ruvia::test_app app;
    app.set_trusted_proxies({.cidrs_ = {"192.0.2.1/32"}, .trust_x_forwarded_proto_ = true});
    app.use<ruvia::security_headers_middleware>(security_headers_config{
        .custom_headers_ = {{"strict-transport-security", "max-age=0"}},
    });

    const auto secure = app.dispatch(proxied_https_request("/missing"));
    expect_single_sts(secure, "max-age=0");
    const auto plain = app.dispatch(ruvia::test_request::get("/missing"));
    EXPECT_FALSE(plain.header(sts_name).has_value());
}

TEST(Ruvia, security_headers_reject_invalid_conflict_policy) {
    const security_headers_config options{
        .existing_headers_ = std::bit_cast<security_header_conflict_policy>(std::uint8_t{0xFF}),
    };

    bool rejected = false;
    try {
        static_cast<void>(security_response(options));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
}

namespace {

class forward_security_headers final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    explicit forward_security_headers(const ruvia::security_headers_middleware* middleware_value) noexcept :
        middleware_(middleware_value) {}

    ruvia::task<void> invoke(ruvia::context& ctx, ruvia::next& next_step) const {
        return middleware_->invoke(ctx, next_step);
    }

private:
    const ruvia::security_headers_middleware* middleware_;
};

}  // namespace

TEST(Ruvia, security_headers_middleware_copy_preserves_original_and_replica_headers) {
    static_assert(std::is_copy_constructible_v<ruvia::security_headers_middleware>);
    static_assert(!std::is_copy_assignable_v<ruvia::security_headers_middleware>);
    static_assert(!std::is_move_assignable_v<ruvia::security_headers_middleware>);

    const ruvia::security_headers_middleware original(security_headers_config{
        .content_security_policy_ = "default-src 'self'; img-src https://cdn.example.test",
        .referrer_policy_ = "same-origin",
        .permissions_policy_ = "camera=(), geolocation=(), usb=()",
        .custom_headers_ = {
            {"X-Custom-Alpha", "alpha-value-long-enough-to-exceed-sso-buffer-1234567890"},
            {"X-Custom-Beta", "beta-value-long-enough-to-exceed-sso-buffer-1234567890"},
        },
    });
    const ruvia::security_headers_middleware replica(original);

    const auto verify_instance = [](const ruvia::security_headers_middleware& instance) {
        auto ok_handler = [](ruvia::context& ctx) -> ruvia::task<void> {
            ctx.respond(ctx.text("ok"));
            co_return;
        };
        ruvia::test_app app;
        app.set_trusted_proxies({.cidrs_ = {"192.0.2.1/32"}, .trust_x_forwarded_proto_ = true});
        app.use<forward_security_headers>(&instance);
        app.use<ruvia::test::context_callback<decltype(ok_handler)>>(&ok_handler);

        const auto response = app.dispatch(security_header_test::proxied_https_request("/"));
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.header("X-Content-Type-Options"), std::string_view("nosniff"));
        EXPECT_EQ(response.header("X-Frame-Options"), std::string_view("DENY"));
        EXPECT_EQ(response.header("X-XSS-Protection"), std::string_view("0"));
        security_header_test::expect_single_sts(response, security_header_test::default_sts);
        EXPECT_EQ(response.header("Content-Security-Policy"), std::string_view("default-src 'self'; img-src https://cdn.example.test"));
        EXPECT_EQ(response.header("Referrer-Policy"), std::string_view("same-origin"));
        EXPECT_EQ(response.header("Permissions-Policy"), std::string_view("camera=(), geolocation=(), usb=()"));
        EXPECT_EQ(response.header("X-Custom-Alpha"), std::string_view("alpha-value-long-enough-to-exceed-sso-buffer-1234567890"));
        EXPECT_EQ(response.header("X-Custom-Beta"), std::string_view("beta-value-long-enough-to-exceed-sso-buffer-1234567890"));
    };

    verify_instance(original);
    verify_instance(replica);
}

namespace csrf_test {

using ruvia::http_known_method;

bool is_lower_hex(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

[[nodiscard]] bool is_base64url_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

template <typename fn_type>
bool throws_invalid(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::invalid_argument&) {
        return true;
    }
}

struct csrf_outcome final {
    bool accepted_{false};
    bool reseeded_{false};
    std::uint16_t status_{0};
    std::string set_cookie_{};
};

[[nodiscard]] bool set_cookie_has_secure(std::string_view set_cookie) noexcept {
    return set_cookie.find("; Secure") != std::string_view::npos;
}

[[nodiscard]] bool set_cookie_has_http_only(std::string_view set_cookie) noexcept {
    return set_cookie.find("; HttpOnly") != std::string_view::npos;
}

[[nodiscard]] std::string_view cookie_value_from_set_cookie(std::string_view set_cookie) noexcept {
    const auto eq = set_cookie.find('=');
    if (eq == std::string_view::npos) {
        return {};
    }
    const auto start = eq + 1;
    const auto end = set_cookie.find(';', start);
    return set_cookie.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
}

class csrf_test_middleware final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    explicit csrf_test_middleware(ruvia::csrf_middleware* middleware_value) :
        middleware_(middleware_value) {}

    ruvia::task<void> invoke(ruvia::context& ctx, ruvia::next& next_step) {
        co_await middleware_->invoke(ctx, next_step);
    }

private:
    ruvia::csrf_middleware* middleware_;
};

class accepted_response final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    ruvia::task<void> invoke(ruvia::context& ctx, ruvia::next&) {
        ctx.respond(ctx.text("accepted"));
        co_return;
    }
};

csrf_outcome run_csrf(ruvia::csrf_middleware& csrf, std::string_view cookie_name, std::string_view header_name, http_known_method method, bool with_cookie, std::string_view cookie_token, bool with_header, std::string_view header_token) {
    auto request = ruvia::test_request::method(ruvia::known_http_method_token(method), "/");
    if (with_cookie) {
        request.cookie(cookie_name, cookie_token);
    }
    if (with_header) {
        request.set_header(header_name, header_token);
    }
    ruvia::test_app app;
    app.use<csrf_test_middleware>(&csrf);
    app.use<accepted_response>();
    const auto response = app.dispatch(request);
    const auto cookie = response.header("Set-Cookie");
    return csrf_outcome{
        .accepted_ = response.body() == "accepted",
        .reseeded_ = cookie.has_value(),
        .status_ = response.status().value(),
        .set_cookie_ = cookie ? std::string(*cookie) : std::string{},
    };
}

csrf_outcome run_csrf(http_known_method method, bool with_cookie, std::string_view cookie_token, bool with_header, std::string_view header_token) {
    ruvia::csrf_middleware csrf;
    return run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", method, with_cookie, cookie_token, with_header, header_token);
}

[[nodiscard]] std::string issued_token(ruvia::csrf_middleware& csrf) {
    const auto outcome = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, false, {}, false, {});
    return std::string(cookie_value_from_set_cookie(outcome.set_cookie_));
}

[[nodiscard]] std::string issued_token() {
    ruvia::csrf_middleware csrf;
    return issued_token(csrf);
}

}  // namespace csrf_test

using csrf_test::cookie_value_from_set_cookie;
using csrf_test::is_base64url_char;
using csrf_test::is_lower_hex;
using csrf_test::issued_token;
using csrf_test::run_csrf;
using csrf_test::set_cookie_has_http_only;
using csrf_test::set_cookie_has_secure;
using csrf_test::throws_invalid;
using ruvia::http_known_method;

TEST(Ruvia, csrf_token_has_signed_format) {
    const auto token = issued_token();
    const std::string_view sv(token);
    const auto dot1 = sv.find('.');
    ASSERT_NE(dot1, std::string_view::npos);
    const auto dot2 = sv.find('.', dot1 + 1);
    ASSERT_NE(dot2, std::string_view::npos);
    const auto dot3 = sv.find('.', dot2 + 1);
    ASSERT_NE(dot3, std::string_view::npos);
    EXPECT_EQ(sv.find('.', dot3 + 1), std::string_view::npos);

    const auto version = sv.substr(0, dot1);
    const auto ts = sv.substr(dot1 + 1, dot2 - dot1 - 1);
    const auto nonce = sv.substr(dot2 + 1, dot3 - dot2 - 1);
    const auto mac = sv.substr(dot3 + 1);

    EXPECT_EQ(version, std::string_view("1a"));
    EXPECT_FALSE(ts.empty());
    for (const char c : ts) {
        EXPECT_TRUE(c >= '0' && c <= '9');
    }
    EXPECT_EQ(nonce.size(), std::size_t{32});
    for (const char c : nonce) {
        EXPECT_TRUE(is_lower_hex(c));
    }
    EXPECT_EQ(mac.size(), std::size_t{43});
    for (const char c : mac) {
        EXPECT_TRUE(is_base64url_char(c));
    }
}

TEST(Ruvia, csrf_custom_names_validate_at_construction) {
    EXPECT_TRUE(throws_invalid([] {
        (void)ruvia::csrf_middleware({.cookie_name_ = "", .header_name_ = "X-XSRF-TOKEN"});
    }));
    EXPECT_TRUE(throws_invalid([] {
        (void)ruvia::csrf_middleware({.cookie_name_ = "bad;name", .header_name_ = "X-XSRF-TOKEN"});
    }));
    EXPECT_TRUE(throws_invalid([] {
        (void)ruvia::csrf_middleware({.cookie_name_ = "XSRF-TOKEN", .header_name_ = "Bad Header"});
    }));
    for (const std::string_view bad_origin : {"https://[::not-an-ip]", "https://bad\\host", "https://example.com:0", "https://example.com:", "https://user@example.com", "https://example.com/path"}) {
        EXPECT_TRUE(throws_invalid([bad_origin] {
            (void)ruvia::csrf_middleware({.trusted_origins_ = {std::string(bad_origin)}});
        })) << bad_origin;
    }
}

TEST(Ruvia, csrf_rejects_safelisted_and_ambient_token_fields) {
    for (const std::string_view name : {"Accept", "aCcEpT-LaNgUaGe", "Content-Language", "CONTENT-TYPE", "Range", "Origin", "Host", "Content-Length", "Cookie", "uSeR-aGeNt", "Sec-Fetch-Site", "sEc-Ch-Ua", "Proxy-Authorization", "Access-Control-Request-Headers", "X-Forwarded-For", "Forwarded", "X-Real-IP", "Save-Data", "DPR", "X-Requested-With"}) {
        EXPECT_TRUE(throws_invalid([name] {
            (void)ruvia::csrf_middleware({.header_name_ = std::string(name)});
        }));
    }
}

TEST(Ruvia, csrf_custom_token_fields_preserve_issue_and_validation_round_trip) {
    for (const std::string_view name : {"X-App-Csrf", "Csrf-Token", "Security-Token"}) {
        ruvia::csrf_middleware csrf({.cookie_name_ = "APP-XSRF", .header_name_ = std::string(name)});
        const auto issued = run_csrf(csrf, "APP-XSRF", name, http_known_method::get, false, {}, false, {});
        EXPECT_TRUE(issued.accepted_);
        EXPECT_TRUE(issued.reseeded_);
        const auto token = cookie_value_from_set_cookie(issued.set_cookie_);
        const auto accepted = run_csrf(csrf, "APP-XSRF", name, http_known_method::post, true, token, true, token);
        EXPECT_TRUE(accepted.accepted_);
        const auto missing = run_csrf(csrf, "APP-XSRF", name, http_known_method::post, true, token, false, {});
        EXPECT_EQ(missing.status_, std::uint16_t{403});
        const auto mismatched = run_csrf(csrf, "APP-XSRF", name, http_known_method::post, true, token, true, "different");
        EXPECT_EQ(mismatched.status_, std::uint16_t{403});
    }
}

TEST(Ruvia, csrf_middleware_owns_custom_names_after_source_destruction) {
    std::unique_ptr<ruvia::csrf_middleware> csrf;
    const std::string cookie_name(80, 'c');
    const std::string header_name(80, 'h');
    {
        ruvia::csrf_config config{
            .cookie_name_ = cookie_name,
            .header_name_ = header_name,
        };
        csrf = std::make_unique<ruvia::csrf_middleware>(config);
    }

    const auto safe = run_csrf(*csrf, cookie_name, header_name, http_known_method::get, false, {}, false, {});
    EXPECT_TRUE(safe.accepted_);
    EXPECT_TRUE(safe.reseeded_);
    const auto token = cookie_value_from_set_cookie(safe.set_cookie_);
    ASSERT_FALSE(token.empty());

    const auto unsafe = run_csrf(*csrf, cookie_name, header_name, http_known_method::post, true, token, true, token);
    EXPECT_TRUE(unsafe.accepted_);
    EXPECT_EQ(unsafe.status_, std::uint16_t{200});
}

TEST(Ruvia, csrf_token_is_unpredictable) {
    const auto first = issued_token();
    const auto second = issued_token();
    EXPECT_FALSE(first.empty());
    EXPECT_GE(first.size(), std::size_t{80});
    EXPECT_EQ(first.size(), second.size());
    // 128 bits of CSPRNG nonce entropy: a repeat is astronomically unlikely.
    EXPECT_TRUE(first != second);
}

TEST(Ruvia, csrf_unsafe_method_requires_matching_double_submit) {
    ruvia::csrf_middleware csrf;
    const auto token = issued_token(csrf);
    const auto ok = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token, true, token);
    EXPECT_TRUE(ok.accepted_);
    EXPECT_EQ(ok.status_, std::uint16_t{200});

    const auto mismatch = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token, true, "DIFFERENTtoken");
    EXPECT_TRUE(!mismatch.accepted_);
    EXPECT_EQ(mismatch.status_, std::uint16_t{403});

    const auto no_header = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token, false, {});
    EXPECT_TRUE(!no_header.accepted_);
    EXPECT_EQ(no_header.status_, std::uint16_t{403});
    {
        ruvia::csrf_middleware ipv6_csrf({.trusted_origins_ = {"http://[0:0:0:0:0:0:0:1]:8080"}});
        const auto ipv6_token = issued_token(ipv6_csrf);
        ruvia::test_app app;
        app.use<csrf_test::csrf_test_middleware>(&ipv6_csrf);
        app.use<csrf_test::accepted_response>();

        auto trusted_req = ruvia::test_request::post("/")
                               .cookie("XSRF-TOKEN", ipv6_token)
                               .set_header("X-XSRF-TOKEN", ipv6_token)
                               .set_header("Host", "other.internal:8080")
                               .set_header("Origin", "http://[::1]:8080");
        EXPECT_EQ(app.dispatch(trusted_req).status(), ruvia::http_status::ok);

        auto same_ipv6_req = ruvia::test_request::post("/")
                                 .cookie("XSRF-TOKEN", ipv6_token)
                                 .set_header("X-XSRF-TOKEN", ipv6_token)
                                 .set_header("Host", "[0:0:0:0:0:0:0:2]:9090")
                                 .set_header("Origin", "http://[::2]:9090");
        EXPECT_EQ(app.dispatch(same_ipv6_req).status(), ruvia::http_status::ok);
    }

    const auto no_cookie = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, false, {}, true, token);
    EXPECT_TRUE(!no_cookie.accepted_);
    EXPECT_EQ(no_cookie.status_, std::uint16_t{403});
}

TEST(Ruvia, csrf_safe_method_skips_validation) {
    const auto get = run_csrf(http_known_method::get, true, "abcdef123456", false, {});
    EXPECT_TRUE(get.accepted_);
    EXPECT_EQ(get.status_, std::uint16_t{200});

    const auto head = run_csrf(http_known_method::head, true, "one", true, "two");
    EXPECT_EQ(head.status_, std::uint16_t{200});
}

TEST(Ruvia, csrf_safe_method_reseeds_absent_or_empty_cookie) {
    ruvia::csrf_middleware csrf;
    const auto absent = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, false, {}, false, {});
    EXPECT_TRUE(absent.accepted_);
    EXPECT_TRUE(absent.reseeded_);

    const auto empty = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, "", false, {});
    EXPECT_TRUE(empty.accepted_);
    EXPECT_TRUE(empty.reseeded_);

    const auto invalid = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, "abcdef123456", false, {});
    EXPECT_TRUE(invalid.accepted_);
    EXPECT_TRUE(invalid.reseeded_);

    const auto token = issued_token(csrf);
    const auto present = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, token, false, {});
    EXPECT_TRUE(present.accepted_);
    EXPECT_TRUE(!present.reseeded_);
}

TEST(Ruvia, csrf_default_instances_use_independent_random_secrets_and_copies_interoperate) {
    static_assert(std::is_copy_constructible_v<ruvia::csrf_middleware>);
    static_assert(!std::is_copy_assignable_v<ruvia::csrf_middleware>);
    static_assert(!std::is_move_assignable_v<ruvia::csrf_middleware>);

    ruvia::csrf_middleware first;
    ruvia::csrf_middleware second;

    const auto token_first = issued_token(first);
    const auto token_second = issued_token(second);
    ASSERT_FALSE(token_first.empty());
    ASSERT_FALSE(token_second.empty());

    // Two default-constructed instances generate independent CSPRNG keys: tokens do not cross-authenticate.
    EXPECT_EQ(run_csrf(first, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token_first, true, token_first).status_, std::uint16_t{200});
    EXPECT_EQ(run_csrf(second, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token_first, true, token_first).status_, std::uint16_t{403});
    EXPECT_TRUE(run_csrf(second, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, token_first, false, {}).reseeded_);

    EXPECT_EQ(run_csrf(second, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token_second, true, token_second).status_, std::uint16_t{200});
    EXPECT_EQ(run_csrf(first, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token_second, true, token_second).status_, std::uint16_t{403});

    // A copy-constructed replica shares the secret, and the original instance remains intact.
    ruvia::csrf_middleware copy(first);
    EXPECT_EQ(run_csrf(copy, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token_first, true, token_first).status_, std::uint16_t{200});
    EXPECT_FALSE(run_csrf(copy, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, token_first, false, {}).reseeded_);

    const auto token_from_copy = issued_token(copy);
    ASSERT_FALSE(token_from_copy.empty());
    EXPECT_EQ(run_csrf(first, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token_from_copy, true, token_from_copy).status_, std::uint16_t{200});
    EXPECT_FALSE(run_csrf(first, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, true, token_from_copy, false, {}).reseeded_);
    EXPECT_EQ(run_csrf(second, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::post, true, token_from_copy, true, token_from_copy).status_, std::uint16_t{403});
}

TEST(Ruvia, csrf_reseed_cookie_omits_secure_on_plaintext) {
    ruvia::csrf_middleware csrf;
    const auto issued = run_csrf(csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, false, {}, false, {});
    EXPECT_TRUE(issued.reseeded_);
    EXPECT_TRUE(!set_cookie_has_secure(issued.set_cookie_));
    EXPECT_TRUE(!set_cookie_has_http_only(issued.set_cookie_));

    ruvia::csrf_middleware http_only_csrf({.http_only_ = true});
    const auto http_only_issued = run_csrf(http_only_csrf, "XSRF-TOKEN", "X-XSRF-TOKEN", http_known_method::get, false, {}, false, {});
    EXPECT_TRUE(http_only_issued.reseeded_);
    EXPECT_TRUE(set_cookie_has_http_only(http_only_issued.set_cookie_));
}

TEST(Ruvia, csrf_rejection_reaches_the_error_handler) {
    ruvia::csrf_middleware csrf;
    ruvia::test_app app;
    std::string seen_code{};
    app.on_error([seen = &seen_code](ruvia::context& c, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
        *seen = std::string(error.code());
        co_return c.text("handled", {.status_ = error.status()});
    });
    app.use<csrf_test::csrf_test_middleware>(&csrf);
    app.use<csrf_test::accepted_response>();
    auto request = ruvia::test_request::method("POST", "/");
    request.cookie("XSRF-TOKEN", "abcdef123456");
    request.set_header("X-XSRF-TOKEN", "DIFFERENTtoken");
    const auto response = app.dispatch(request);
    EXPECT_EQ(response.status(), ruvia::http_status::forbidden);
    EXPECT_EQ(response.body(), std::string_view("handled"));
    EXPECT_EQ(seen_code, std::string("csrf_token_mismatch"));
}

// The per-worker rate-limit table: each key's sliding-window estimate, the
// refusal headers derived from it, slot reclamation, and the overflow policy
// for keys a saturated table cannot place.
//
// Every request pins its arrival at an exact offset from one origin, so the
// window arithmetic includes sub-millisecond arrivals without reading a clock.

namespace rate_limit_header_tests {

class rate_limit_table_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/rate-limit-table")
    RUVIA_ROUTES_BEGIN(rate_limit_table_controller)
    RUVIA_GET("/ok", ok);
    RUVIA_GET("/route-limited", ok, ruvia::rate_limit<2, 1000>);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> ok(ruvia::context& context_value) {
        co_return context_value.text("ok");
    }
};

constexpr std::array<std::string_view, 4> held_addresses{"192.0.2.1", "192.0.2.2", "192.0.2.3", "192.0.2.4"};

constexpr std::chrono::steady_clock::time_point window_origin{std::chrono::hours(1)};

[[nodiscard]] ruvia::dispatch_response request_at(ruvia::test_app& app, std::string_view address, std::chrono::steady_clock::duration offset, std::string_view target = "/rate-limit-table/ok") {
    return app.dispatch(ruvia::test_request::get(target).remote(address).arrival(window_origin + offset));
}

[[nodiscard]] ruvia::http_status_code request_from(ruvia::test_app& app, std::string_view address, std::chrono::steady_clock::duration offset = {}) {
    return request_at(app, address, offset).status();
}

[[nodiscard]] std::optional<std::uint64_t> header_number(const ruvia::dispatch_response& response, std::string_view name) {
    const auto text = response.header(name);
    std::uint64_t value = 0;
    if (!text.has_value() || text->empty()) {
        return std::nullopt;
    }
    const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), value);
    if (error != std::errc{} || end != text->data() + text->size()) {
        return std::nullopt;
    }
    return value;
}

void configure_saturating_limit(ruvia::test_app& app, ruvia::rate_limit_overflow_policy overflow_policy) {
    app.set_rate_limit(ruvia::rate_limit_config{.rule_ = {.max_requests_ = 2, .window_ = std::chrono::minutes(10), .overflow_policy_ = overflow_policy}, .capacity_per_worker_ = held_addresses.size()});
}

void configure_window_limit(ruvia::test_app& app, std::size_t max_requests, std::chrono::milliseconds window, std::size_t capacity = ruvia::default_rate_limit_capacity_per_worker) {
    app.set_rate_limit(ruvia::rate_limit_config{.rule_ = {.max_requests_ = max_requests, .window_ = window}, .capacity_per_worker_ = capacity});
}

TEST(Ruvia, rate_limit_saturated_table_denies_new_keys_and_keeps_counting_held_keys) {
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    configure_saturating_limit(app, ruvia::rate_limit_overflow_policy::deny);
    for (const auto address : held_addresses) {
        EXPECT_TRUE(request_from(app, address) == ruvia::http_status::ok);
    }
    // Every slot holds a live entry, so a fifth address cannot be placed.
    EXPECT_TRUE(request_from(app, "192.0.2.5") == ruvia::http_status::too_many_requests);
    EXPECT_TRUE(request_from(app, "192.0.2.6") == ruvia::http_status::too_many_requests);
    // Held keys are still found and counted against their own budget.
    for (const auto address : held_addresses) {
        EXPECT_TRUE(request_from(app, address) == ruvia::http_status::ok);
        EXPECT_TRUE(request_from(app, address) == ruvia::http_status::too_many_requests);
    }
}

TEST(Ruvia, rate_limit_saturated_table_admits_new_keys_under_allow_overflow) {
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    configure_saturating_limit(app, ruvia::rate_limit_overflow_policy::allow);
    for (const auto address : held_addresses) {
        EXPECT_TRUE(request_from(app, address) == ruvia::http_status::ok);
    }
    // An unplaced key is admitted without a counter, so it is never limited.
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(request_from(app, "192.0.2.5") == ruvia::http_status::ok);
    }
    EXPECT_TRUE(request_from(app, held_addresses.front()) == ruvia::http_status::ok);
    EXPECT_TRUE(request_from(app, held_addresses.front()) == ruvia::http_status::too_many_requests);
}

TEST(Ruvia, rate_limit_budget_spent_before_a_window_boundary_does_not_refill_after_it) {
    using std::chrono::milliseconds;
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    configure_window_limit(app, 10, milliseconds(1000));
    constexpr std::string_view client = "198.51.100.1";
    // The first request opens the key's window at 0; the other nine go in its
    // last millisecond.
    EXPECT_TRUE(request_from(app, client) == ruvia::http_status::ok);
    for (int i = 1; i < 10; ++i) {
        EXPECT_TRUE(request_from(app, client, milliseconds(999)) == ruvia::http_status::ok);
    }
    EXPECT_TRUE(request_from(app, client, milliseconds(999)) == ruvia::http_status::too_many_requests);

    // At the boundary a fixed window would grant ten fresh requests; here the
    // previous ten still count in full, so the estimate sits at the limit.
    const auto at_boundary = request_at(app, client, milliseconds(1000));
    EXPECT_TRUE(at_boundary.status() == ruvia::http_status::too_many_requests);
    // 10 * 999 / 1000 < 10 one millisecond later; draining 10 takes the rest
    // of this window. Both round up to one second.
    EXPECT_TRUE(header_number(at_boundary, "Retry-After") == std::optional<std::uint64_t>(1));
    EXPECT_TRUE(header_number(at_boundary, "X-RateLimit-Reset") == std::optional<std::uint64_t>(1));

    int admitted = 0;
    for (int i = 0; i < 10; ++i) {
        admitted += request_from(app, client, milliseconds(1001)) == ruvia::http_status::ok ? 1 : 0;
    }
    EXPECT_EQ(admitted, 1);

    // With one admitted, 10 * remaining / 1000 + 1 < 10 needs remaining
    // below 900 ms: exactly 100 ms after 1001, which Retry-After rounds up.
    const auto refused = request_at(app, client, milliseconds(1001));
    EXPECT_TRUE(refused.status() == ruvia::http_status::too_many_requests);
    EXPECT_TRUE(header_number(refused, "Retry-After") == std::optional<std::uint64_t>(1));
    EXPECT_TRUE(header_number(refused, "X-RateLimit-Remaining") == std::optional<std::uint64_t>(0));
    // The current request fades out across the next window: 999 + 1000 ms.
    EXPECT_TRUE(header_number(refused, "X-RateLimit-Reset") == std::optional<std::uint64_t>(2));
    EXPECT_TRUE(request_from(app, client, milliseconds(1100)) == ruvia::http_status::too_many_requests);
    EXPECT_TRUE(request_from(app, client, milliseconds(1101)) == ruvia::http_status::ok);
}

TEST(Ruvia, rate_limit_admits_steady_traffic_paced_at_the_limit) {
    using std::chrono::milliseconds;
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    configure_window_limit(app, 4, milliseconds(400));
    // Gaps longer than window / limit keep the estimate below the limit at
    // every arrival, across three window boundaries.
    for (int i = 0; i < 13; ++i) {
        EXPECT_TRUE(request_from(app, "198.51.100.2", milliseconds(101 * i)) == ruvia::http_status::ok);
    }

    // Gaps of exactly window / limit put the estimate exactly at the limit
    // whenever an arrival coincides with a window start; one millisecond
    // later the previous window has faded enough.
    constexpr std::string_view aligned = "198.51.100.3";
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(request_from(app, aligned, milliseconds(100 * i)) == ruvia::http_status::ok);
    }
    EXPECT_TRUE(request_from(app, aligned, milliseconds(400)) == ruvia::http_status::too_many_requests);
    EXPECT_TRUE(request_from(app, aligned, milliseconds(401)) == ruvia::http_status::ok);
}

TEST(Ruvia, rate_limit_refusal_headers_follow_the_estimate) {
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    configure_window_limit(app, 2, std::chrono::minutes(10));
    constexpr std::string_view client = "198.51.100.4";
    EXPECT_TRUE(request_from(app, client) == ruvia::http_status::ok);
    EXPECT_TRUE(request_from(app, client) == ruvia::http_status::ok);
    const auto refused = request_at(app, client, {});
    EXPECT_TRUE(refused.status() == ruvia::http_status::too_many_requests);
    EXPECT_TRUE(header_number(refused, "X-RateLimit-Limit") == std::optional<std::uint64_t>(2));
    EXPECT_TRUE(header_number(refused, "X-RateLimit-Remaining") == std::optional<std::uint64_t>(0));
    // The spent window carries its full count into the next one, which admits
    // once its first millisecond has passed: 600'001 ms, rounded up.
    EXPECT_TRUE(header_number(refused, "Retry-After") == std::optional<std::uint64_t>(601));
    // The two requests fade out across the next window: zero after 1'200'000 ms.
    EXPECT_TRUE(header_number(refused, "X-RateLimit-Reset") == std::optional<std::uint64_t>(1200));
}

TEST(Ruvia, rate_limit_refusal_headers_do_not_saturate_for_the_longest_window) {
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    configure_window_limit(app, 1, std::chrono::milliseconds::max());
    constexpr std::string_view client = "198.51.100.5";
    EXPECT_TRUE(request_from(app, client) == ruvia::http_status::ok);
    const auto refused = request_at(app, client, {});
    EXPECT_TRUE(refused.status() == ruvia::http_status::too_many_requests);
    // Retry: the whole window plus one millisecond, 2^63 ms. Reset: two whole
    // windows, 2^64 - 2 ms, beyond any signed millisecond count. Both are
    // rounded up to seconds without clamping.
    EXPECT_TRUE(header_number(refused, "Retry-After") == std::optional<std::uint64_t>(9'223'372'036'854'776ULL));
    EXPECT_TRUE(header_number(refused, "X-RateLimit-Reset") == std::optional<std::uint64_t>(18'446'744'073'709'552ULL));
}

TEST(Ruvia, rate_limit_reset_preserves_fractional_window_origin) {
    using namespace std::chrono;
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    configure_window_limit(app, 1, milliseconds(1000));
    constexpr std::string_view client = "198.51.100.7";
    EXPECT_EQ(request_from(app, client, microseconds(900)), ruvia::http_status::ok);
    const auto before_roll = request_at(app, client, milliseconds(1000));
    EXPECT_EQ(before_roll.status(), ruvia::http_status::too_many_requests);
    EXPECT_EQ(header_number(before_roll, "X-RateLimit-Reset"), std::optional<std::uint64_t>(2));
    const auto at_roll = request_at(app, client, milliseconds(1000) + microseconds(900));
    EXPECT_EQ(at_roll.status(), ruvia::http_status::too_many_requests);
    EXPECT_EQ(header_number(at_roll, "X-RateLimit-Reset"), std::optional<std::uint64_t>(1));
    EXPECT_EQ(request_from(app, client, milliseconds(1001) + microseconds(900)), ruvia::http_status::ok);
}

TEST(Ruvia, rate_limit_reclamation_preserves_fractional_window_origin) {
    using namespace std::chrono;
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    configure_window_limit(app, 1, milliseconds(1000), 1);
    EXPECT_EQ(request_from(app, held_addresses[0], microseconds(900)), ruvia::http_status::ok);
    EXPECT_EQ(request_from(app, held_addresses[1], milliseconds(2000)), ruvia::http_status::too_many_requests);
    EXPECT_EQ(request_from(app, held_addresses[1], milliseconds(2000) + microseconds(900)), ruvia::http_status::ok);
}

TEST(Ruvia, rate_limit_table_reclaims_a_slot_only_after_two_windows) {
    using std::chrono::milliseconds;
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    configure_window_limit(app, 2, milliseconds(1000), held_addresses.size());
    for (const auto address : held_addresses) {
        EXPECT_TRUE(request_from(app, address) == ruvia::http_status::ok);
    }
    constexpr std::string_view newcomer = "192.0.2.5";
    EXPECT_TRUE(request_from(app, newcomer) == ruvia::http_status::too_many_requests);
    // After one window each held count has only become its key's previous
    // count, which the estimate still reads.
    EXPECT_TRUE(request_from(app, newcomer, milliseconds(1999)) == ruvia::http_status::too_many_requests);
    EXPECT_TRUE(request_from(app, newcomer, milliseconds(2000)) == ruvia::http_status::ok);
}

TEST(Ruvia, route_rate_limit_counts_with_the_sliding_window_estimate) {
    using std::chrono::milliseconds;
    ruvia::test_app app;
    app.controllers<rate_limit_table_controller>();
    constexpr std::string_view client = "198.51.100.6";
    constexpr std::string_view target = "/rate-limit-table/route-limited";
    EXPECT_TRUE(request_at(app, client, {}, target).status() == ruvia::http_status::ok);
    EXPECT_TRUE(request_at(app, client, {}, target).status() == ruvia::http_status::ok);
    EXPECT_TRUE(request_at(app, client, {}, target).status() == ruvia::http_status::too_many_requests);
    // rate_limit<2, 1000>: 2 * 1000 / 1000 is still the limit at the
    // boundary, 2 * 999 / 1000 is below it a millisecond later.
    EXPECT_TRUE(request_at(app, client, milliseconds(1000), target).status() == ruvia::http_status::too_many_requests);
    EXPECT_TRUE(request_at(app, client, milliseconds(1001), target).status() == ruvia::http_status::ok);
}

}  // namespace rate_limit_header_tests

namespace static_files_test {

namespace fs = std::filesystem;

// A throwaway document root mixing a normal asset with hidden files and a
// hidden directory (the .git checkout an operator might accidentally deploy).
void populate_dotfile_root(const fs::path& dir) {
    fs::create_directories(dir / ".git");
    const auto write = [](const fs::path& path, std::string_view body) {
        std::ofstream file(path);
        file << body;
    };
    write(dir / "app.js", "console.log(1)");
    write(dir / ".env", "SECRET=1");
    write(dir / ".htpasswd", "user:hash");
    write(dir / ".backup.json", "{}");
    write(dir / ".git" / "config", "[core]");
}

[[nodiscard]] bool served(const ruvia::static_root_snapshot& root, std::string_view path) {
    bool found = false;
    static_cast<void>(ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& ctx) -> ruvia::task<void> {
        found = (co_await ctx.static_file(root, {.relative_path_ = path})).status() == ruvia::http_status::ok;
        ctx.respond(ctx.text("ok"));
        co_return;
    }));
    return found;
}

struct served_body final {
    ruvia::http_status_code status_{ruvia::http_status::internal_server_error};
    bool file_backed_{false};
    std::string bytes_{};
};

// Serves `path` and reports whether the response names a file for the
// transport or carries its bytes in memory.
[[nodiscard]] served_body serve_body(const ruvia::static_root_snapshot& root, std::string_view path) {
    served_body result;
    static_cast<void>(ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context& ctx) -> ruvia::task<void> {
        const auto response = co_await ctx.static_file(root, {.relative_path_ = path});
        result.status_ = response.status();
        result.file_backed_ = response.file_body().has_value();
        result.bytes_.assign(response.body());
        ctx.respond(ctx.text("ok"));
        co_return;
    }));
    return result;
}

void populate_resident_root(const fs::path& dir) {
    fs::create_directories(dir / "nested");
    std::ofstream(dir / "small.txt", std::ios::binary) << "small-v1";
    std::ofstream(dir / "nested" / "page.txt", std::ios::binary) << "nested-v1";
    std::ofstream(dir / "large.txt", std::ios::binary) << std::string(64, 'L');
}

}  // namespace static_files_test

using static_files_test::populate_dotfile_root;
using static_files_test::populate_resident_root;
using static_files_test::serve_body;
using static_files_test::served;
namespace fs = std::filesystem;

TEST(Ruvia, static_root_hides_dotfiles_even_under_all_policy) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_dotfiles");
    const auto& dir = directory.path();
    populate_dotfile_root(dir);
    ruvia::static_root_options options;
    // The hidden-path default-deny must still keep secrets out of responses.
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    ruvia::static_root_snapshot root(dir, std::move(options));

    EXPECT_TRUE(served(root, "app.js"));
    EXPECT_TRUE(!served(root, ".env"));
    EXPECT_TRUE(!served(root, ".htpasswd"));
    EXPECT_TRUE(!served(root, ".backup.json"));
    EXPECT_TRUE(!served(root, ".git/config"));
}

TEST(Ruvia, static_root_serves_dotfiles_when_opted_in) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_dotfiles");
    const auto& dir = directory.path();
    populate_dotfile_root(dir);
    ruvia::static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    options.dotfiles_ = ruvia::static_dotfile_policy::serve;
    ruvia::static_root_snapshot root(dir, std::move(options));

    EXPECT_TRUE(served(root, ".env"));
    EXPECT_TRUE(served(root, ".git/config"));
    EXPECT_TRUE(served(root, "app.js"));
}

TEST(Ruvia, static_root_without_resident_opt_in_stays_file_backed_and_fails_closed) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_resident");
    const auto& dir = directory.path();
    populate_resident_root(dir);
    ruvia::static_root_snapshot root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt});

    const auto before = serve_body(root, "nested/page.txt");
    EXPECT_EQ(before.status_, ruvia::http_status::ok);
    EXPECT_TRUE(before.file_backed_);

    std::ofstream(dir / "nested" / "page.txt", std::ios::binary | std::ios::trunc) << "nested-v2-longer";
    // A HEAD has no body for the transport to check, so the identity check
    // runs while framing.
    bool head_failed = false;
    static_cast<void>(ruvia::test::with_context(ruvia::test_request::head("/"), [&](ruvia::context& ctx) -> ruvia::task<void> {
        head_failed = (co_await ctx.static_file(root, {.relative_path_ = "nested/page.txt"})).status() == ruvia::http_status::internal_server_error;
        ctx.respond(ctx.text("ok"));
        co_return;
    }));
    EXPECT_TRUE(head_failed);
}

TEST(Ruvia, static_root_resident_opt_in_serves_indexed_bytes_from_memory) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_resident");
    const auto& dir = directory.path();
    populate_resident_root(dir);
    ruvia::static_root_snapshot root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = 32, .resident_budget_bytes_ = 1024});

    // Rewrite and delete after indexing: resident files keep serving the
    // indexed bytes; the file over resident_max_bytes_ stays on disk.
    std::ofstream(dir / "small.txt", std::ios::binary | std::ios::trunc) << "small-v2-longer";
    fs::remove(dir / "nested" / "page.txt");

    const auto small = serve_body(root, "small.txt");
    EXPECT_EQ(small.status_, ruvia::http_status::ok);
    EXPECT_TRUE(!small.file_backed_);
    EXPECT_EQ(small.bytes_, std::string("small-v1"));

    const auto nested = serve_body(root, "nested/page.txt");
    EXPECT_EQ(nested.status_, ruvia::http_status::ok);
    EXPECT_TRUE(!nested.file_backed_);
    EXPECT_EQ(nested.bytes_, std::string("nested-v1"));

    const auto large = serve_body(root, "large.txt");
    EXPECT_EQ(large.status_, ruvia::http_status::ok);
    EXPECT_TRUE(large.file_backed_);
}

TEST(Ruvia, static_root_resident_budget_bounds_the_kept_bytes) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_resident");
    const auto& dir = directory.path();
    populate_resident_root(dir);
    // Index order is large.txt, nested/page.txt, small.txt; only the first
    // eligible files that fit the budget stay resident.
    ruvia::static_root_snapshot root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = 9, .resident_budget_bytes_ = 9});
    EXPECT_TRUE(!serve_body(root, "nested/page.txt").file_backed_);
    EXPECT_TRUE(serve_body(root, "small.txt").file_backed_);
}
