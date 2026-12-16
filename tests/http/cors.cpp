#include <array>
#include <chrono>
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

TEST(RuviaHttpPublicApi, cors_policy_preflight_and_response_rewrite) {
    ruvia::http_cors_policy_options config;
    config.allowed_origins_.emplace_back("https://app.example.com");
    config.allowed_origin_suffixes_.emplace_back(".trusted.example");
    config.allowed_origin_suffixes_.emplace_back("https://partner.test:8443");
    config.allowed_methods_.emplace_back("GET");
    config.allowed_methods_.emplace_back("POST");
    config.allowed_headers_.emplace_back("X-Custom-Auth");
    config.allowed_headers_.emplace_back("Content-Type");
    config.expose_headers_.emplace_back("X-Request-Id");
    config.expose_headers_.emplace_back("X-RateLimit-Remaining");
    config.allow_credentials_ = true;
    config.max_age_ = std::chrono::seconds(600);

    const ruvia::http_cors_policy policy(config);
    EXPECT_TRUE(policy.allows_origin("https://app.example.com"));
    EXPECT_TRUE(policy.allows_origin("https://sub.trusted.example"));
    EXPECT_TRUE(policy.allows_origin("http://a.b.trusted.example:8080"));
    EXPECT_FALSE(policy.allows_origin("https://trusted.example"));
    EXPECT_FALSE(policy.allows_origin("https://evil-trusted.example"));
    EXPECT_TRUE(policy.allows_origin("https://partner.test:8443"));
    EXPECT_TRUE(policy.allows_origin("https://api.partner.test:8443"));
    EXPECT_FALSE(policy.allows_origin("http://partner.test:8443"));
    EXPECT_FALSE(policy.allows_origin("https://partner.test:9443"));

    const auto preflight_ok = policy.evaluate_preflight({
        .method_ = "OPTIONS",
        .origin_ = "https://sub.trusted.example",
        .access_control_request_method_ = "POST",
        .access_control_request_headers_ = "content-type, x-custom-auth",
    });
    EXPECT_TRUE(preflight_ok.accepted());

    const auto find_header = [](std::span<const ruvia::http_header> headers, std::string_view name) -> std::optional<std::string_view> {
        for (const auto& field : headers) {
            if (ruvia::http_ascii_equals_ignore_case(field.name(), name)) {
                return field.value();
            }
        }
        return std::nullopt;
    };

    EXPECT_EQ(find_header(preflight_ok.headers(), "Access-Control-Allow-Origin"), std::optional<std::string_view>("https://sub.trusted.example"));
    EXPECT_EQ(find_header(preflight_ok.headers(), "Access-Control-Allow-Credentials"), std::optional<std::string_view>("true"));
    EXPECT_EQ(find_header(preflight_ok.headers(), "Access-Control-Allow-Methods"), std::optional<std::string_view>("GET, POST"));
    EXPECT_EQ(find_header(preflight_ok.headers(), "Access-Control-Allow-Headers"), std::optional<std::string_view>("X-Custom-Auth, Content-Type"));
    EXPECT_EQ(find_header(preflight_ok.headers(), "Access-Control-Max-Age"), std::optional<std::string_view>("600"));
    EXPECT_EQ(find_header(preflight_ok.headers(), "Vary"), std::optional<std::string_view>("Origin, Access-Control-Request-Method, Access-Control-Request-Headers"));

    // Disallowed header or method in preflight is rejected.
    const auto preflight_bad_header = policy.evaluate_preflight({
        .method_ = "OPTIONS",
        .origin_ = "https://sub.trusted.example",
        .access_control_request_method_ = "POST",
        .access_control_request_headers_ = "X-Forbidden-Header",
    });
    EXPECT_FALSE(preflight_bad_header.accepted());
    EXPECT_TRUE(preflight_bad_header.headers().empty());

    // Actual response header rewrite: strips upstream Access-Control-* headers,
    // writes policy headers, and merges Origin into Vary without duplicates.
    std::vector<ruvia::http_header> response_headers;
    response_headers.emplace_back("Content-Type", "application/json");
    response_headers.emplace_back("Access-Control-Allow-Origin", "*");
    response_headers.emplace_back("Access-Control-Allow-Methods", "DELETE");
    response_headers.emplace_back("Vary", "Accept-Encoding, Origin");

    EXPECT_TRUE(policy.rewrite_response_headers("https://app.example.com", response_headers));
    EXPECT_EQ(find_header(response_headers, "Access-Control-Allow-Origin"), std::optional<std::string_view>("https://app.example.com"));
    EXPECT_EQ(find_header(response_headers, "Access-Control-Allow-Credentials"), std::optional<std::string_view>("true"));
    EXPECT_EQ(find_header(response_headers, "Access-Control-Expose-Headers"), std::optional<std::string_view>("X-Request-Id, X-RateLimit-Remaining"));
    EXPECT_FALSE(find_header(response_headers, "Access-Control-Allow-Methods").has_value());
    EXPECT_EQ(find_header(response_headers, "Vary"), std::optional<std::string_view>("Accept-Encoding, Origin"));

    // Server-side apply_response_headers emits Vary tokens before rejecting disallowed Origin/method/headers.
    {
        const std::array<ruvia::http_header_view, 1> bad_origin_headers{
            ruvia::http_header_view{"Origin", "https://untrusted.example"},
        };
        const auto get_bad_origin = ruvia::make_http_request("GET", "/resource", bad_origin_headers, {}).value();
        ruvia::http_response get_resp;
        EXPECT_FALSE(policy.apply_response_headers(get_bad_origin, get_resp));
        EXPECT_FALSE(get_resp.header("Access-Control-Allow-Origin").has_value());
        EXPECT_EQ(get_resp.header("Vary"), std::optional<std::string_view>("Origin"));

        const std::array<ruvia::http_header_view, 3> bad_options_headers{
            ruvia::http_header_view{"Origin", "https://app.example.com"},
            ruvia::http_header_view{"Access-Control-Request-Method", "POST"},
            ruvia::http_header_view{"Access-Control-Request-Headers", "X-Forbidden"},
        };
        const auto opts_bad = ruvia::make_http_request("OPTIONS", "/resource", bad_options_headers, {}).value();
        ruvia::http_response opts_resp;
        EXPECT_FALSE(policy.apply_response_headers(opts_bad, opts_resp));
        EXPECT_FALSE(opts_resp.header("Access-Control-Allow-Origin").has_value());
        EXPECT_EQ(opts_resp.header("Vary"), std::optional<std::string_view>("Origin, Access-Control-Request-Method, Access-Control-Request-Headers"));

        ruvia::http_cors_policy reflecting_policy(ruvia::http_cors_policy_options{
            .allowed_origins_ = {"https://app.example.com"},
            .reflect_request_headers_ = true,
        });
        ruvia::http_response reflect_opts_resp;
        EXPECT_TRUE(reflecting_policy.apply_response_headers(opts_bad, reflect_opts_resp));
        EXPECT_EQ(reflect_opts_resp.header("Access-Control-Allow-Headers"), std::optional<std::string_view>("X-Forbidden"));
        EXPECT_EQ(reflect_opts_resp.header("Vary"), std::optional<std::string_view>("Origin, Access-Control-Request-Method, Access-Control-Request-Headers"));
    }

    // Vary uses non-quoted comma-token scanning.
    {
        std::vector<ruvia::http_header> vary_list;
        vary_list.emplace_back("Vary", "\"unclosed, Origin");
        ruvia::merge_http_vary_token(vary_list, "Origin");
        EXPECT_EQ(vary_list.size(), 1U);
        EXPECT_EQ(vary_list[0].value(), "\"unclosed, Origin");
    }
}

TEST(RuviaHttpPublicApi, cors_proxy_wildcard_varies_by_origin_presence) {
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{.allowed_origins_ = {"*"}});
    for (const std::string_view origin : {"", "https://app.example.com"}) {
        ruvia::http_response response;
        response.header("Vary", "Accept-Encoding");
        const bool granted = !origin.empty();
        EXPECT_EQ(policy.rewrite_response_headers(origin, response), granted);
        EXPECT_EQ(response.header("Access-Control-Allow-Origin"), granted ? std::optional<std::string_view>("*") : std::nullopt);
        EXPECT_EQ(response.header("Vary"), std::optional<std::string_view>("Accept-Encoding, Origin"));
    }
}

TEST(RuviaHttpPublicApi, cors_proxy_rewrite_preserves_an_origin_borrowed_from_the_headers) {
    constexpr std::string_view origin = "https://client.apps.example.com";
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{.allowed_origins_ = {".example.com"}});
    std::vector<ruvia::http_header> response_headers;
    response_headers.emplace_back("Access-Control-Allow-Origin", origin);
    response_headers.emplace_back("Access-Control-Allow-Methods", "GET");
    response_headers.emplace_back("Vary", "Accept-Encoding");

    ASSERT_TRUE(policy.rewrite_response_headers(response_headers.front().value(), response_headers));
    EXPECT_EQ(ruvia::find_first_http_header(response_headers, "Access-Control-Allow-Origin"), origin);
    EXPECT_EQ(ruvia::find_first_http_header(response_headers, "Vary"), "Accept-Encoding, Origin");
    EXPECT_FALSE(ruvia::find_first_http_header(response_headers, "Access-Control-Allow-Methods"));
}

TEST(RuviaHttpPublicApi, cors_proxy_merges_split_vary_with_origin_already_present) {
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{.allowed_origins_ = {"https://app.example.com"}});
    std::vector<ruvia::http_header> fields;
    fields.emplace_back("Vary", "Accept-Encoding");
    fields.emplace_back("vArY", "oRiGiN, Accept-Language");

    ASSERT_TRUE(policy.rewrite_response_headers("https://app.example.com", fields));
    const auto vary = ruvia::find_unique_http_header(fields, "Vary");
    ASSERT_EQ(vary.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(vary.value_, "Accept-Encoding, oRiGiN, Accept-Language");
}

TEST(RuviaHttpPublicApi, cors_vary_wildcard_stays_standalone_when_combining_lines) {
    for (const auto token : {"*", "Origin"}) {
        SCOPED_TRACE(token);
        std::vector<ruvia::http_header> fields;
        fields.emplace_back("Vary", "Accept-Encoding");
        fields.emplace_back("vArY", "*");

        ruvia::merge_http_vary_tokens(fields, {});
        EXPECT_EQ(ruvia::find_unique_http_header(fields, "Vary").status_, ruvia::unique_lookup_status::repeated);

        ruvia::merge_http_vary_token(fields, token);
        const auto vary = ruvia::find_unique_http_header(fields, "Vary");
        ASSERT_EQ(vary.status_, ruvia::unique_lookup_status::found);
        EXPECT_EQ(vary.value_, "*");
    }
}

TEST(RuviaHttpPublicApi, vary_rejects_invalid_names_after_a_wildcard_before_rewriting) {
    ruvia::http_response response;
    response.header("Vary", "Origin");
    EXPECT_THROW(ruvia::merge_http_vary_tokens(response, {"Accept", " * ", "bad name"}), std::invalid_argument);
    EXPECT_EQ(response.header("Vary"), "Origin");
}

TEST(RuviaHttpPublicApi, vary_keeps_first_spelling_and_order_across_split_lines_and_many_names) {
    std::vector<ruvia::http_header> fields{
        {"Vary", " X-One, X-Two "},
        {"vary", "x-four"},
        {"X-Source", "X-Nine"},
    };
    ruvia::merge_http_vary_tokens(fields, {"x-one", "X-Three", "X-Four", "x-five", "x-two", "X-Six", "X-Seven", "X-Eight", fields.back().value(), " x-THREE ", "X-Ten"});
    const auto vary = ruvia::find_unique_http_header(fields, "Vary");
    ASSERT_EQ(vary.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(vary.value_, "X-One, X-Two, x-four, X-Three, x-five, X-Six, X-Seven, X-Eight, X-Nine, X-Ten");
}

TEST(Ruvia, cors_suffix_rejects_zero_port_and_matches_ws_default_ports) {
    EXPECT_THROW((void)ruvia::http_cors_policy({.allowed_origin_suffixes_ = {"*.example.com:0"}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_cors_policy({.allowed_origin_suffixes_ = {"*.example.com:0443"}}), std::invalid_argument);
    const ruvia::http_cors_policy wss_policy({.allowed_origin_suffixes_ = {"*.example.com:443"}});
    EXPECT_TRUE(wss_policy.allows_origin("https://app.example.com"));
    EXPECT_TRUE(wss_policy.allows_origin("wss://app.example.com"));
    EXPECT_FALSE(wss_policy.allows_origin("http://app.example.com"));
    EXPECT_FALSE(wss_policy.allows_origin("custom://app.example.com"));
}

TEST(RuviaHttpPublicApi, cors_preflight_merges_already_listed_vary_and_respects_split_request_headers) {
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{
        .allowed_origins_ = {"https://app.example.com"},
        .allowed_methods_ = {"Report"},
        .reflect_request_headers_ = true,
    });
    const std::array fields{
        ruvia::http_header_view{"oRiGiN", "https://app.example.com"},
        ruvia::http_header_view{"access-control-request-method", "Report"},
        ruvia::http_header_view{"Access-Control-Request-Headers", "x-report-format"},
        ruvia::http_header_view{"access-control-request-headers", "x-timezone"},
    };
    const auto request = ruvia::make_http_request("OPTIONS", "/report", fields, {}).value();
    const auto preflight = policy.evaluate_preflight(request, 2);
    ASSERT_TRUE(preflight.accepted());
    EXPECT_EQ(ruvia::find_first_http_header(preflight.headers(), "Access-Control-Allow-Methods"), "Report");
    EXPECT_EQ(ruvia::find_first_http_header(preflight.headers(), "Access-Control-Allow-Headers"), "x-report-format, x-timezone");
    EXPECT_FALSE(policy.evaluate_preflight(request, 1).accepted());

    ruvia::http_response response;
    response.header("Vary", "Accept-Encoding, origin");
    response.header("Vary", "access-control-request-method, access-control-request-headers", ruvia::http_response_header_mode::append);
    ASSERT_TRUE(policy.apply_response_headers(request, response));
    EXPECT_EQ(response.header("Access-Control-Allow-Methods"), "Report");
    EXPECT_EQ(response.header("Access-Control-Allow-Headers"), "x-report-format, x-timezone");
    const auto vary = ruvia::find_unique_http_header(response.headers(), "Vary");
    ASSERT_EQ(vary.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(vary.value_, "Accept-Encoding, origin, access-control-request-method, access-control-request-headers");
}

TEST(RuviaHttpPublicApi, cors_preflight_promotes_first_allow_without_overwriting_route_headers) {
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{
        .allowed_origins_ = {"https://app.example.com"},
        .reflect_request_headers_ = true,
        .allow_credentials_ = true,
        .max_age_ = std::chrono::seconds{60},
    });
    const std::array fields{
        ruvia::http_header_view{"Origin", "https://app.example.com"},
        ruvia::http_header_view{"Access-Control-Request-Method", "POST"},
        ruvia::http_header_view{"Access-Control-Request-Headers", "X-Requested"},
    };
    const auto request = ruvia::make_http_request("OPTIONS", "/resource", fields, {}).value();
    for (const bool has_route_header : {false, true}) {
        SCOPED_TRACE(has_route_header);
        ruvia::http_response response;
        response.header("Allow", "GET, HEAD, POST, OPTIONS");
        response.header("allow", "DELETE", ruvia::http_response_header_mode::append);
        if (has_route_header) {
            response.header("access-control-allow-headers", "X-Route");
        }
        ASSERT_TRUE(policy.apply_response_headers(request, response));
        ASSERT_TRUE(policy.apply_response_headers(request, response));
        const auto methods = ruvia::find_unique_http_header(response.headers(), "Access-Control-Allow-Methods");
        const auto headers = ruvia::find_unique_http_header(response.headers(), "Access-Control-Allow-Headers");
        EXPECT_EQ(methods.status_, ruvia::unique_lookup_status::found);
        EXPECT_EQ(methods.value_, "GET, HEAD, POST, OPTIONS");
        EXPECT_EQ(headers.status_, ruvia::unique_lookup_status::found);
        EXPECT_EQ(headers.value_, has_route_header ? "X-Route" : "X-Requested");
        EXPECT_EQ(response.header("Access-Control-Allow-Origin"), "https://app.example.com");
        EXPECT_EQ(response.header("Access-Control-Allow-Credentials"), "true");
        EXPECT_EQ(response.header("Access-Control-Max-Age"), "60");
    }
}

TEST(RuviaHttpPublicApi, cors_preflight_raw_fields_reject_repeated_singletons) {
    constexpr char origin[] = "https://app.example.com";
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{.allowed_origins_ = {origin}, .allowed_methods_ = {"POST"}});
    const std::array duplicates{
        ruvia::http_header_view{"oRiGiN", origin},
        ruvia::http_header_view{"access-control-request-method", "POST"},
    };
    for (const auto duplicate : duplicates) {
        SCOPED_TRACE(duplicate.name());
        const std::array fields{
            ruvia::http_header_view{"Origin", origin},
            ruvia::http_header_view{"Access-Control-Request-Method", "POST"},
            duplicate,
        };
        EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", fields).accepted());
    }
}

TEST(RuviaHttpPublicApi, cors_preflight_matches_the_exact_method_token) {
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{.allow_any_origin_ = true, .allowed_methods_ = {"Report"}});
    for (const std::string_view method : {"Report", "REPORT", "report"}) {
        SCOPED_TRACE(method);
        const std::array fields{
            ruvia::http_header_view{"Origin", "https://app.example.com"},
            ruvia::http_header_view{"Access-Control-Request-Method", method},
        };
        const auto request = ruvia::make_http_request("OPTIONS", "/resource", fields, {}).value();
        const bool allowed = method == "Report";
        EXPECT_EQ(policy.evaluate_preflight(request).accepted(), allowed);
        ruvia::http_response response;
        EXPECT_EQ(policy.apply_response_headers(request, response), allowed);
        EXPECT_EQ(response.header("Access-Control-Allow-Methods"), allowed ? std::optional<std::string_view>("Report") : std::nullopt);
    }
}

TEST(RuviaHttpPublicApi, cors_policy_owns_lookup_keys_without_reordering_grants) {
    const auto policy = [] {
        const ruvia::http_cors_policy_options config{
            .allowed_origins_ = {"https://z.example", "https://a.example", "null"},
            .allowed_methods_ = {"PUT", "Get", "GET"},
            .allowed_headers_ = {"X-Zone", "Content-Type", "x-Alfa", "X-ALFA"},
        };
        const ruvia::http_cors_policy original(config);
        auto copy = original;
        return ruvia::http_cors_policy(std::move(copy));
    }();
    EXPECT_TRUE(policy.allows_origin("https://a.example"));
    EXPECT_TRUE(policy.allows_origin("https://z.example"));
    EXPECT_FALSE(policy.allows_origin("https://b.example"));
    EXPECT_TRUE(policy.allows_method("GET"));
    EXPECT_FALSE(policy.allows_method("get"));
    EXPECT_FALSE(policy.allows_request_header("X-Beta"));
    const auto result = policy.evaluate_preflight({
        .origin_ = "null",
        .access_control_request_method_ = "Get",
        .access_control_request_headers_ = "x-zone, X-aLfA, content-type",
    });
    ASSERT_TRUE(result);
    EXPECT_EQ(ruvia::find_first_http_header(result.headers(), "Access-Control-Allow-Methods"), "PUT, Get, GET");
    EXPECT_EQ(ruvia::find_first_http_header(result.headers(), "Access-Control-Allow-Headers"), "X-Zone, Content-Type, x-Alfa, X-ALFA");
}

TEST(RuviaHttpPublicApi, cors_reflection_validates_all_lines_even_with_a_route_grant) {
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{.allow_any_origin_ = true, .allowed_headers_ = {"X-A", "*"}});
    const std::array fields{
        ruvia::http_header_view{"Access-Control-Request-Headers", "X-A,\t, "},
        ruvia::http_header_view{"Origin", "https://example.org"},
        ruvia::http_header_view{"Access-Control-Request-Method", "GET"},
        ruvia::http_header_view{"access-control-request-headers", " X-B , X-A"},
    };
    const auto result = policy.evaluate_preflight("OPTIONS", fields, 5);
    ASSERT_TRUE(result);
    EXPECT_EQ(ruvia::find_first_http_header(result.headers(), "Access-Control-Allow-Headers"), "X-A, X-B, X-A");
    EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", fields, 4));
    for (const auto invalid : {"X-B X-C", "X-B, *", ", ,"}) {
        auto raw = fields;
        raw.back() = ruvia::http_header_view{"Access-Control-Request-Headers", invalid};
        EXPECT_FALSE(policy.evaluate_preflight("OPTIONS", raw));
    }
    const std::array request_fields{
        ruvia::http_header_view{"Origin", "https://example.org"},
        ruvia::http_header_view{"Access-Control-Request-Method", "GET"},
        ruvia::http_header_view{"Access-Control-Request-Headers", "X-A"},
        ruvia::http_header_view{"Access-Control-Request-Headers", "X-B, *"},
    };
    const auto request = ruvia::make_http_request("OPTIONS", "/", request_fields, {}).value();
    ruvia::http_response response;
    response.header("Access-Control-Allow-Headers", "X-Route");
    EXPECT_FALSE(policy.apply_response_headers(request, response));
    EXPECT_EQ(response.header("Access-Control-Allow-Headers"), "X-Route");
    EXPECT_FALSE(response.header("Access-Control-Allow-Origin"));
    EXPECT_EQ(response.header("Vary"), "Origin, Access-Control-Request-Method, Access-Control-Request-Headers");
}

TEST(RuviaHttpPublicApi, cors_wildcards_do_not_mask_invalid_configuration) {
    EXPECT_THROW((void)ruvia::http_cors_policy(ruvia::http_cors_policy_options{.allow_any_origin_ = true, .allowed_methods_ = {"*", "bad method"}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_cors_policy(ruvia::http_cors_policy_options{.allow_any_origin_ = true, .allowed_headers_ = {"*", "bad name"}}), std::invalid_argument);
}

TEST(RuviaHttpPublicApi, cors_preflight_wildcard_supersedes_explicit_methods) {
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{
        .allowed_origins_ = {"https://app.example.com"},
        .allowed_methods_ = {"GET", "*"},
        .allow_credentials_ = true,
    });
    const std::array fields{
        ruvia::http_header_view{"Origin", "https://app.example.com"},
        ruvia::http_header_view{"Access-Control-Request-Method", "Report"},
    };
    const auto request = ruvia::make_http_request("OPTIONS", "/resource", fields, {}).value();
    const auto preflight = policy.evaluate_preflight(request);
    ASSERT_TRUE(preflight.accepted());
    const auto methods = ruvia::find_unique_http_header(preflight.headers(), "Access-Control-Allow-Methods");
    EXPECT_EQ(methods.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(methods.value_, "Report");

    ruvia::http_response response;
    ASSERT_TRUE(policy.apply_response_headers(request, response));
    EXPECT_EQ(response.header("Access-Control-Allow-Methods"), std::optional<std::string_view>("Report"));
}

// Fetch forbids credentials with a wildcard origin, so a policy that would
// answer any origin cannot also allow credentials.
TEST(RuviaHttpPublicApi, cors_policy_rejects_credentials_with_any_origin) {
    EXPECT_THROW((void)ruvia::http_cors_policy(ruvia::http_cors_policy_options{}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_cors_policy(ruvia::http_cors_policy_options{.allow_any_origin_ = true, .allow_credentials_ = true}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_cors_policy(ruvia::http_cors_policy_options{.allowed_origins_ = {"*"}, .allow_credentials_ = true}), std::invalid_argument);

    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{.allowed_origins_ = {"https://example.com"}, .allow_credentials_ = true});
    const std::array<ruvia::http_header_view, 1> headers{
        ruvia::http_header_view{"Origin", "https://example.com"},
    };
    const auto request = ruvia::make_http_request("GET", "/resource", headers, {}).value();
    ruvia::http_response response;
    EXPECT_TRUE(policy.apply_response_headers(request, response));
    EXPECT_EQ(response.header("Access-Control-Allow-Origin"), std::optional<std::string_view>("https://example.com"));
    EXPECT_EQ(response.header("Access-Control-Allow-Credentials"), std::optional<std::string_view>("true"));
}

TEST(RuviaHttpPublicApi, cors_policy_trims_origin_ows_normalizes_default_ports_and_omits_credentials_without_origin) {
    const ruvia::http_cors_policy suffix_policy(ruvia::http_cors_policy_options{
        .allowed_origin_suffixes_ = {"https://*.example.com:443"},
        .expose_headers_ = {"X-Request-Id"},
        .allow_credentials_ = true,
    });
    EXPECT_TRUE(suffix_policy.allows_origin("https://api.example.com"));
    EXPECT_FALSE(suffix_policy.allows_origin("https://api.example.com:443"));
    EXPECT_FALSE(suffix_policy.allows_origin("https://api.example.com:0443"));
    EXPECT_FALSE(suffix_policy.allows_origin("https://api.example.com:8443"));
    EXPECT_FALSE(suffix_policy.allows_origin("https://a\".example.com"));

    const ruvia::http_cors_policy exact_policy(ruvia::http_cors_policy_options{
        .allowed_origins_ = {"null", "https://[::1]:8443", "https://a\".example.com"},
    });
    EXPECT_TRUE(exact_policy.allows_origin("null"));
    EXPECT_TRUE(exact_policy.allows_origin("https://[::1]:8443"));
    EXPECT_TRUE(exact_policy.allows_origin("https://a\".example.com"));
    EXPECT_FALSE(exact_policy.allows_origin("https://[0::1]:8443"));

    ruvia::http_response matched_res;
    EXPECT_TRUE(suffix_policy.rewrite_response_headers(" \thttps://api.example.com\t ", matched_res));
    EXPECT_EQ(matched_res.header("Access-Control-Allow-Origin"), std::optional<std::string_view>("https://api.example.com"));
    EXPECT_EQ(matched_res.header("Access-Control-Allow-Credentials"), std::optional<std::string_view>("true"));
    EXPECT_EQ(matched_res.header("Access-Control-Expose-Headers"), std::optional<std::string_view>("X-Request-Id"));

    // Without an Origin request header, credentials and expose-headers must not be emitted.
    const auto same_origin_req = ruvia::make_http_request("GET", "/v1", {}, {}).value();
    ruvia::http_response same_origin_res;
    EXPECT_TRUE(suffix_policy.apply_response_headers(same_origin_req, same_origin_res));
    EXPECT_FALSE(same_origin_res.header("Access-Control-Allow-Origin").has_value());
    EXPECT_FALSE(same_origin_res.header("Access-Control-Allow-Credentials").has_value());
    EXPECT_FALSE(same_origin_res.header("Access-Control-Expose-Headers").has_value());
}

TEST(RuviaHttpPublicApi, cors_policy_enforces_explicit_any_origin_header_reflection_and_preflight_header_cap) {
    EXPECT_THROW((void)ruvia::http_cors_policy(ruvia::http_cors_policy_options{.allowed_methods_ = {"GET"}, .max_age_ = std::chrono::seconds{60}}), std::invalid_argument);

    const ruvia::http_cors_policy closed_headers_policy(ruvia::http_cors_policy_options{
        .allow_any_origin_ = true,
        .allowed_methods_ = {"POST"},
    });
    const std::array custom_header_fields{
        ruvia::http_header_view{"Origin", "https://app.example.com"},
        ruvia::http_header_view{"Access-Control-Request-Method", "POST"},
        ruvia::http_header_view{"Access-Control-Request-Headers", "X-Custom"},
    };
    const auto custom_header_req = ruvia::make_http_request("OPTIONS", "/v1", custom_header_fields, {}).value();
    EXPECT_FALSE(closed_headers_policy.evaluate_preflight(custom_header_req).accepted());

    const ruvia::http_cors_policy reflect_policy(ruvia::http_cors_policy_options{
        .allow_any_origin_ = true,
        .allowed_methods_ = {"POST"},
        .reflect_request_headers_ = true,
    });
    EXPECT_TRUE(reflect_policy.evaluate_preflight(custom_header_req).accepted());

    std::string at_cap_headers;
    for (std::size_t i = 0; i < ruvia::max_http_header_fields; ++i) {
        if (i != 0) {
            at_cap_headers.append(", ");
        }
        at_cap_headers.append("x-h").append(std::to_string(i));
    }
    const std::array at_cap_fields{
        ruvia::http_header_view{"Origin", "https://app.example.com"},
        ruvia::http_header_view{"Access-Control-Request-Method", "POST"},
        ruvia::http_header_view{"Access-Control-Request-Headers", at_cap_headers},
    };
    const auto at_cap_req = ruvia::make_http_request("OPTIONS", "/v1", at_cap_fields, {}).value();
    EXPECT_TRUE(reflect_policy.evaluate_preflight(at_cap_req).accepted());

    std::string over_cap_headers = at_cap_headers + ", x-overflow";
    const std::array over_cap_fields{
        ruvia::http_header_view{"Origin", "https://app.example.com"},
        ruvia::http_header_view{"Access-Control-Request-Method", "POST"},
        ruvia::http_header_view{"Access-Control-Request-Headers", over_cap_headers},
    };
    const auto over_cap_req = ruvia::make_http_request("OPTIONS", "/v1", over_cap_fields, {}).value();
    EXPECT_FALSE(reflect_policy.evaluate_preflight(over_cap_req).accepted());
}
