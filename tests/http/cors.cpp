#include <array>
#include <chrono>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server_sent_events.h"
#include "ruvia/http_uri.h"
#include "ruvia/url_encoding.h"

namespace {

using ruvia::http_cors_policy;
using ruvia::http_cors_policy_options;
using ruvia::http_header;
using ruvia::http_header_view;
using header_expect = std::pair<std::string_view, std::optional<std::string_view>>;

auto make_req(std::string_view method, std::string_view target, std::initializer_list<http_header_view> headers) {
    return ruvia::make_http_request(method, target, std::span<const http_header_view>(headers.begin(), headers.size()), {}).value();
}

void expect_headers(std::span<const http_header> headers, std::initializer_list<header_expect> expected) {
    for (const auto& [name, value] : expected) {
        EXPECT_EQ(ruvia::find_first_http_header(headers, name), value) << name;
    }
}

void expect_resp(const ruvia::http_response& resp, std::initializer_list<header_expect> expected) {
    for (const auto& [name, value] : expected) {
        EXPECT_EQ(resp.header(name), value) << name;
    }
}

void check_apply(const http_cors_policy& policy, const ruvia::http_request& req, bool accepted, std::initializer_list<header_expect> expected) {
    ruvia::http_response resp;
    EXPECT_EQ(policy.apply_response_headers(req, resp), accepted);
    expect_resp(resp, expected);
}

}  // namespace

TEST(RuviaHttpPublicApi, cors_policy_validation_origin_matching_and_ownership) {
    for (const auto& bad : std::array<http_cors_policy_options, 8>{{
             {},
             {.allowed_methods_ = {"GET"}, .max_age_ = std::chrono::seconds{60}},
             {.allowed_origin_suffixes_ = {"*.example.com:0"}},
             {.allowed_origin_suffixes_ = {"*.example.com:0443"}},
             {.allow_any_origin_ = true, .allowed_methods_ = {"*", "bad method"}},
             {.allow_any_origin_ = true, .allowed_headers_ = {"*", "bad name"}},
             {.allow_any_origin_ = true, .allow_credentials_ = true},
             {.allowed_origins_ = {"*"}, .allow_credentials_ = true},
         }}) {
        EXPECT_THROW((void)http_cors_policy(bad), std::invalid_argument);
    }

    const http_cors_policy mixed({.allowed_origins_ = {"https://app.example.com"}, .allowed_origin_suffixes_ = {".trusted.example", "https://partner.test:8443"}});
    for (const auto& [origin, ok] : std::array<std::pair<std::string_view, bool>, 9>{{{"https://app.example.com", true}, {"https://sub.trusted.example", true}, {"http://a.b.trusted.example:8080", true}, {"https://trusted.example", false}, {"https://evil-trusted.example", false}, {"https://partner.test:8443", true}, {"https://api.partner.test:8443", true}, {"http://partner.test:8443", false}, {"https://partner.test:9443", false}}}) {
        EXPECT_EQ(mixed.allows_origin(origin), ok) << origin;
    }

    const http_cors_policy wss_suffix({.allowed_origin_suffixes_ = {"*.example.com:443"}});
    for (const auto& [origin, ok] : std::array<std::pair<std::string_view, bool>, 4>{{{"https://app.example.com", true}, {"wss://app.example.com", true}, {"http://app.example.com", false}, {"custom://app.example.com", false}}}) {
        EXPECT_EQ(wss_suffix.allows_origin(origin), ok) << origin;
    }

    const http_cors_policy https_suffix({.allowed_origin_suffixes_ = {"https://*.example.com:443"}});
    for (const auto& [origin, ok] : std::array<std::pair<std::string_view, bool>, 5>{{{"https://api.example.com", true}, {"https://api.example.com:443", false}, {"https://api.example.com:0443", false}, {"https://api.example.com:8443", false}, {"https://a\".example.com", false}}}) {
        EXPECT_EQ(https_suffix.allows_origin(origin), ok) << origin;
    }

    const http_cors_policy exact({.allowed_origins_ = {"null", "https://[::1]:8443", "https://a\".example.com"}});
    EXPECT_TRUE(exact.allows_origin("null") && exact.allows_origin("https://[::1]:8443") && exact.allows_origin("https://a\".example.com") && !exact.allows_origin("https://[0::1]:8443"));

    // Copy/move retains owned lookup keys without reordering configured grant lists.
    const auto moved = [] {
        const http_cors_policy orig({.allowed_origins_ = {"https://z.example", "https://a.example", "null"}, .allowed_methods_ = {"PUT", "Get", "GET"}, .allowed_headers_ = {"X-Zone", "Content-Type", "x-Alfa", "X-ALFA"}});
        auto copy = orig;
        return http_cors_policy(std::move(copy));
    }();
    EXPECT_TRUE(moved.allows_origin("https://a.example") && moved.allows_origin("https://z.example") && !moved.allows_origin("https://b.example"));
    EXPECT_TRUE(moved.allows_method("GET") && !moved.allows_method("get") && !moved.allows_request_header("X-Beta"));
    const auto pf = moved.evaluate_preflight({.origin_ = "null", .access_control_request_method_ = "Get", .access_control_request_headers_ = "x-zone, X-aLfA, content-type"});
    ASSERT_TRUE(pf);
    expect_headers(pf.headers(), {{"Access-Control-Allow-Methods", "PUT, Get, GET"}, {"Access-Control-Allow-Headers", "X-Zone, Content-Type, x-Alfa, X-ALFA"}});
}

TEST(RuviaHttpPublicApi, cors_preflight_validation_reflection_wildcards_and_caps) {
    const http_cors_policy policy({.allowed_origins_ = {"https://app.example.com"}, .allowed_origin_suffixes_ = {".trusted.example"}, .allowed_methods_ = {"GET", "POST"}, .allowed_headers_ = {"X-Custom-Auth", "Content-Type"}, .allow_credentials_ = true, .max_age_ = std::chrono::seconds{600}});
    const auto ok = policy.evaluate_preflight({.method_ = "OPTIONS", .origin_ = "https://sub.trusted.example", .access_control_request_method_ = "POST", .access_control_request_headers_ = "content-type, x-custom-auth"});
    ASSERT_TRUE(ok.accepted());
    expect_headers(ok.headers(), {{"Access-Control-Allow-Origin", "https://sub.trusted.example"}, {"Access-Control-Allow-Credentials", "true"}, {"Access-Control-Allow-Methods", "GET, POST"}, {"Access-Control-Allow-Headers", "X-Custom-Auth, Content-Type"}, {"Access-Control-Max-Age", "600"}, {"Vary", "Origin, Access-Control-Request-Method, Access-Control-Request-Headers"}});

    const auto bad = policy.evaluate_preflight({.method_ = "OPTIONS", .origin_ = "https://sub.trusted.example", .access_control_request_method_ = "POST", .access_control_request_headers_ = "X-Forbidden-Header"});
    EXPECT_TRUE(!bad.accepted() && bad.headers().empty());

    // apply_response_headers emits Vary before rejecting; reflect_request_headers accepts.
    const auto bad_opts_req = make_req("OPTIONS", "/resource", {{"Origin", "https://app.example.com"}, {"Access-Control-Request-Method", "POST"}, {"Access-Control-Request-Headers", "X-Forbidden"}});
    check_apply(policy, bad_opts_req, false, {{"Access-Control-Allow-Origin", std::nullopt}, {"Vary", "Origin, Access-Control-Request-Method, Access-Control-Request-Headers"}});
    const http_cors_policy reflect_closed({.allowed_origins_ = {"https://app.example.com"}, .reflect_request_headers_ = true});
    check_apply(reflect_closed, bad_opts_req, true, {{"Access-Control-Allow-Headers", "X-Forbidden"}, {"Vary", "Origin, Access-Control-Request-Method, Access-Control-Request-Headers"}});

    // Exact case-sensitive method token matching & repeated singleton rejection.
    const http_cors_policy exact_method({.allow_any_origin_ = true, .allowed_methods_ = {"Report"}});
    for (const std::string_view m : {"Report", "REPORT", "report"}) {
        const auto req = make_req("OPTIONS", "/resource", {{"Origin", "https://app.example.com"}, {"Access-Control-Request-Method", m}});
        const bool allowed = m == "Report";
        EXPECT_EQ(exact_method.evaluate_preflight(req).accepted(), allowed);
        check_apply(exact_method, req, allowed, {{"Access-Control-Allow-Methods", allowed ? std::optional<std::string_view>("Report") : std::nullopt}});
    }
    for (const auto dup : {http_header_view{"oRiGiN", "https://app.example.com"}, http_header_view{"access-control-request-method", "POST"}}) {
        const std::array f{http_header_view{"Origin", "https://app.example.com"}, http_header_view{"Access-Control-Request-Method", "POST"}, dup};
        EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", f).accepted());
    }

    // Closed vs reflecting headers & preflight header count cap.
    const http_cors_policy closed_hdrs({.allow_any_origin_ = true, .allowed_methods_ = {"POST"}});
    const http_cors_policy reflect_any({.allow_any_origin_ = true, .allowed_methods_ = {"POST"}, .reflect_request_headers_ = true});
    EXPECT_FALSE(closed_hdrs.evaluate_preflight(bad_opts_req).accepted());
    EXPECT_TRUE(reflect_any.evaluate_preflight(bad_opts_req).accepted());
    std::string at_cap;
    for (std::size_t i = 0; i < ruvia::max_http_header_fields; ++i) {
        at_cap.append(i == 0 ? "x-h" : ", x-h").append(std::to_string(i));
    }
    const std::string over_cap = at_cap + ", x-overflow";
    EXPECT_TRUE(reflect_any.evaluate_preflight(make_req("OPTIONS", "/v1", {{"Origin", "https://app.example.com"}, {"Access-Control-Request-Method", "POST"}, {"Access-Control-Request-Headers", at_cap}})).accepted());
    EXPECT_FALSE(reflect_any.evaluate_preflight(make_req("OPTIONS", "/v1", {{"Origin", "https://app.example.com"}, {"Access-Control-Request-Method", "POST"}, {"Access-Control-Request-Headers", over_cap}})).accepted());
}

TEST(RuviaHttpPublicApi, cors_preflight_split_lines_route_grants_and_wildcard_methods) {
    const http_cors_policy split_policy({.allowed_origins_ = {"https://app.example.com"}, .allowed_methods_ = {"Report"}, .reflect_request_headers_ = true});
    const auto split_req = make_req("OPTIONS", "/report", {{"oRiGiN", "https://app.example.com"}, {"access-control-request-method", "Report"}, {"Access-Control-Request-Headers", "x-report-format"}, {"access-control-request-headers", "x-timezone"}});
    const auto split_pf = split_policy.evaluate_preflight(split_req, 2);
    ASSERT_TRUE(split_pf.accepted());
    expect_headers(split_pf.headers(), {{"Access-Control-Allow-Methods", "Report"}, {"Access-Control-Allow-Headers", "x-report-format, x-timezone"}});
    EXPECT_FALSE(split_policy.evaluate_preflight(split_req, 1).accepted());

    ruvia::http_response vary_resp;
    vary_resp.header("Vary", "Accept-Encoding, origin");
    vary_resp.header("Vary", "access-control-request-method, access-control-request-headers", ruvia::http_response_header_mode::append);
    ASSERT_TRUE(split_policy.apply_response_headers(split_req, vary_resp));
    EXPECT_EQ(ruvia::find_unique_http_header(vary_resp.headers(), "Vary").value_, "Accept-Encoding, origin, access-control-request-method, access-control-request-headers");

    // Promotes first Allow line without overwriting route Access-Control-Allow-Headers; idempotent.
    const http_cors_policy allow_policy({.allowed_origins_ = {"https://app.example.com"}, .reflect_request_headers_ = true, .allow_credentials_ = true, .max_age_ = std::chrono::seconds{60}});
    const auto post_req = make_req("OPTIONS", "/resource", {{"Origin", "https://app.example.com"}, {"Access-Control-Request-Method", "POST"}, {"Access-Control-Request-Headers", "X-Requested"}});
    for (const bool has_route : {false, true}) {
        ruvia::http_response r;
        r.header("Allow", "GET, HEAD, POST, OPTIONS");
        r.header("allow", "DELETE", ruvia::http_response_header_mode::append);
        if (has_route) {
            r.header("access-control-allow-headers", "X-Route");
        }
        ASSERT_TRUE(allow_policy.apply_response_headers(post_req, r) && allow_policy.apply_response_headers(post_req, r));
        EXPECT_EQ(ruvia::find_unique_http_header(r.headers(), "Access-Control-Allow-Methods").value_, "GET, HEAD, POST, OPTIONS");
        EXPECT_EQ(ruvia::find_unique_http_header(r.headers(), "Access-Control-Allow-Headers").value_, has_route ? "X-Route" : "X-Requested");
        expect_resp(r, {{"Access-Control-Allow-Origin", "https://app.example.com"}, {"Access-Control-Allow-Credentials", "true"}, {"Access-Control-Max-Age", "60"}});
    }

    // Wildcard headers reflect across split lines and reject invalid tokens even with a route grant.
    const http_cors_policy wild_hdrs({.allow_any_origin_ = true, .allowed_headers_ = {"X-A", "*"}});
    const std::array raw_f{http_header_view{"Access-Control-Request-Headers", "X-A,\t, "}, http_header_view{"Origin", "https://example.org"}, http_header_view{"Access-Control-Request-Method", "GET"}, http_header_view{"access-control-request-headers", " X-B , X-A"}};
    const auto wild_res = wild_hdrs.evaluate_preflight("OPTIONS", raw_f, 5);
    ASSERT_TRUE(wild_res);
    EXPECT_EQ(ruvia::find_first_http_header(wild_res.headers(), "Access-Control-Allow-Headers"), "X-A, X-B, X-A");
    EXPECT_FALSE(wild_hdrs.evaluate_preflight("OPTIONS", raw_f, 4));
    for (const auto bad : {"X-B X-C", "X-B, *", ", ,"}) {
        auto mod = raw_f;
        mod.back() = {"Access-Control-Request-Headers", bad};
        EXPECT_FALSE(wild_hdrs.evaluate_preflight("OPTIONS", mod));
    }
    ruvia::http_response route_resp;
    route_resp.header("Access-Control-Allow-Headers", "X-Route");
    EXPECT_FALSE(wild_hdrs.apply_response_headers(make_req("OPTIONS", "/", {{"Origin", "https://example.org"}, {"Access-Control-Request-Method", "GET"}, {"Access-Control-Request-Headers", "X-A"}, {"Access-Control-Request-Headers", "X-B, *"}}), route_resp));
    expect_resp(route_resp, {{"Access-Control-Allow-Headers", "X-Route"}, {"Access-Control-Allow-Origin", std::nullopt}, {"Vary", "Origin, Access-Control-Request-Method, Access-Control-Request-Headers"}});

    // Wildcard method supersedes explicit methods and reflects requested method under credentials.
    const http_cors_policy wild_method({.allowed_origins_ = {"https://app.example.com"}, .allowed_methods_ = {"GET", "*"}, .allow_credentials_ = true});
    const auto wm_req = make_req("OPTIONS", "/resource", {{"Origin", "https://app.example.com"}, {"Access-Control-Request-Method", "Report"}});
    const auto wm_pf = wild_method.evaluate_preflight(wm_req);
    ASSERT_TRUE(wm_pf.accepted());
    EXPECT_EQ(ruvia::find_unique_http_header(wm_pf.headers(), "Access-Control-Allow-Methods").value_, "Report");
    check_apply(wild_method, wm_req, true, {{"Access-Control-Allow-Methods", "Report"}});
}

TEST(RuviaHttpPublicApi, cors_response_rewrite_credentials_ows_and_aliasing) {
    const http_cors_policy policy({.allowed_origins_ = {"https://app.example.com"}, .allowed_origin_suffixes_ = {"https://*.example.com:443"}, .expose_headers_ = {"X-Request-Id", "X-RateLimit-Remaining"}, .allow_credentials_ = true});
    std::vector<http_header> hdrs{{"Content-Type", "application/json"}, {"Access-Control-Allow-Origin", "*"}, {"Access-Control-Allow-Methods", "DELETE"}, {"Vary", "Accept-Encoding, Origin"}};
    ASSERT_TRUE(policy.rewrite_response_headers("https://app.example.com", hdrs));
    expect_headers(hdrs, {{"Access-Control-Allow-Origin", "https://app.example.com"}, {"Access-Control-Allow-Credentials", "true"}, {"Access-Control-Expose-Headers", "X-Request-Id, X-RateLimit-Remaining"}, {"Access-Control-Allow-Methods", std::nullopt}, {"Vary", "Accept-Encoding, Origin"}});

    // Trims OWS on origin; omits CORS headers on same-origin GET; emits Vary on rejected origin.
    ruvia::http_response ows_resp;
    EXPECT_TRUE(policy.rewrite_response_headers(" \thttps://api.example.com\t ", ows_resp));
    expect_resp(ows_resp, {{"Access-Control-Allow-Origin", "https://api.example.com"}, {"Access-Control-Allow-Credentials", "true"}, {"Access-Control-Expose-Headers", "X-Request-Id, X-RateLimit-Remaining"}});
    check_apply(policy, make_req("GET", "/v1", {}), true, {{"Access-Control-Allow-Origin", std::nullopt}, {"Access-Control-Allow-Credentials", std::nullopt}, {"Access-Control-Expose-Headers", std::nullopt}});
    check_apply(policy, make_req("GET", "/resource", {{"Origin", "https://untrusted.example"}}), false, {{"Access-Control-Allow-Origin", std::nullopt}, {"Vary", "Origin"}});
    check_apply(policy, make_req("GET", "/resource", {{"Origin", "https://app.example.com"}}), true, {{"Access-Control-Allow-Origin", "https://app.example.com"}, {"Access-Control-Allow-Credentials", "true"}});

    // Wildcard origin varies by Origin presence; aliased origin & split Vary merge cleanly.
    const http_cors_policy star_policy({.allowed_origins_ = {"*"}});
    for (const std::string_view origin : {"", "https://app.example.com"}) {
        ruvia::http_response r;
        r.header("Vary", "Accept-Encoding");
        const bool granted = !origin.empty();
        EXPECT_EQ(star_policy.rewrite_response_headers(origin, r), granted);
        expect_resp(r, {{"Access-Control-Allow-Origin", granted ? std::optional<std::string_view>("*") : std::nullopt}, {"Vary", "Accept-Encoding, Origin"}});
    }

    const http_cors_policy dot_policy({.allowed_origins_ = {".example.com"}});
    std::vector<http_header> aliased{{"Access-Control-Allow-Origin", "https://client.apps.example.com"}, {"Access-Control-Allow-Methods", "GET"}, {"Vary", "Accept-Encoding"}};
    ASSERT_TRUE(dot_policy.rewrite_response_headers(aliased.front().value(), aliased));
    expect_headers(aliased, {{"Access-Control-Allow-Origin", "https://client.apps.example.com"}, {"Vary", "Accept-Encoding, Origin"}, {"Access-Control-Allow-Methods", std::nullopt}});

    std::vector<http_header> split_vary{{"Vary", "Accept-Encoding"}, {"vArY", "oRiGiN, Accept-Language"}};
    ASSERT_TRUE(policy.rewrite_response_headers("https://app.example.com", split_vary));
    EXPECT_EQ(ruvia::find_unique_http_header(split_vary, "Vary").value_, "Accept-Encoding, oRiGiN, Accept-Language");
}

TEST(RuviaHttpPublicApi, vary_token_merging_wildcards_ordering_and_validation) {
    std::vector<http_header> unclosed{{"Vary", "\"unclosed, Origin"}};
    ruvia::merge_http_vary_token(unclosed, "Origin");
    EXPECT_TRUE(unclosed.size() == 1U && unclosed[0].value() == "\"unclosed, Origin");

    for (const auto token : {"*", "Origin"}) {
        std::vector<http_header> f{{"Vary", "Accept-Encoding"}, {"vArY", "*"}};
        ruvia::merge_http_vary_tokens(f, {});
        EXPECT_EQ(ruvia::find_unique_http_header(f, "Vary").status_, ruvia::unique_lookup_status::repeated);
        ruvia::merge_http_vary_token(f, token);
        const auto v = ruvia::find_unique_http_header(f, "Vary");
        EXPECT_TRUE(v.status_ == ruvia::unique_lookup_status::found && v.value_ == "*");
    }

    ruvia::http_response resp;
    resp.header("Vary", "Origin");
    EXPECT_THROW(ruvia::merge_http_vary_tokens(resp, {"Accept", " * ", "bad name"}), std::invalid_argument);
    EXPECT_EQ(resp.header("Vary"), "Origin");

    std::vector<http_header> many{{"Vary", " X-One, X-Two "}, {"vary", "x-four"}, {"X-Source", "X-Nine"}};
    ruvia::merge_http_vary_tokens(many, {"x-one", "X-Three", "X-Four", "x-five", "x-two", "X-Six", "X-Seven", "X-Eight", many.back().value(), " x-THREE ", "X-Ten"});
    const auto v = ruvia::find_unique_http_header(many, "Vary");
    EXPECT_TRUE(v.status_ == ruvia::unique_lookup_status::found && v.value_ == "X-One, X-Two, x-four, X-Three, x-five, X-Six, X-Seven, X-Eight, X-Nine, X-Ten");
}

TEST(RuviaHttpPublicApi, url_encode_options_normalize_url_and_sse_comment) {
    std::string buf;
    EXPECT_EQ(ruvia::percent_encode_url_component("a b/c", buf, {.space_as_plus_ = true, .lowercase_hex_ = true}), "a+b%2fc");
    EXPECT_EQ(ruvia::percent_encode_url_component("a b/c", buf, {.space_as_plus_ = false, .lowercase_hex_ = false}), "a%20b%2Fc");

    EXPECT_EQ(ruvia::normalize_http_url("HTTPS://Example.COM.:443/path?x=1#frag"), "https://example.com/path?x=1#frag");
    EXPECT_EQ(ruvia::normalize_http_url("HTTP://Example.COM:80"), "http://example.com/");
    EXPECT_EQ(ruvia::normalize_http_url("https://Example.COM:8443/p#f", {.preserve_fragment_ = false}), "https://example.com:8443/p");
    EXPECT_FALSE(ruvia::normalize_http_url("ftp://example.com/").has_value());

    EXPECT_EQ(ruvia::format_sse_comment("keepalive"), ": keepalive\n\n");
    EXPECT_EQ(ruvia::format_sse_comment(""), ":\n\n");
    EXPECT_EQ(ruvia::format_sse_comment("line1\r\nline2"), ": line1\n: line2\n\n");
    EXPECT_THROW((void)ruvia::format_sse_comment("\xff"), std::invalid_argument);
}
