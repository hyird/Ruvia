#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_date.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_response.h"

TEST(RuviaHttpPublicApi, cache_age_uses_only_the_first_received_member) {
    EXPECT_EQ(ruvia::parse_http_age(" \t12 \t, 99"), 12U);
    EXPECT_EQ(ruvia::parse_http_age("18446744073709551616, 1"), (std::numeric_limits<std::uint64_t>::max)());
    for (const std::string_view invalid : {", 99", "invalid, 99", "\"12\", 99", "12 3, 99"}) {
        EXPECT_EQ(ruvia::parse_http_age(invalid), std::nullopt) << invalid;
    }

    for (const auto& [first, expected] : {std::pair<std::string_view, std::uint64_t>{"12, 99", 17}, {"", 5}, {"bad, 12", 5}}) {
        const std::array<ruvia::http_header_view, 2> headers{{{"aGe", first}, {"Age", "99"}}};
        EXPECT_EQ(ruvia::compute_http_cache_age(headers, 100, 102, 105), expected) << first;
    }
}

TEST(RuviaHttpPublicApi, cache_freshness_accepts_mixed_case_http_dates) {
    constexpr std::time_t origin_time{784111777};
    const auto current_age = [](std::string_view date) {
        const std::array headers{ruvia::http_header_view{"Date", date}, ruvia::http_header_view{"Age", "5"}};
        return ruvia::compute_http_cache_age(headers, origin_time + 14, origin_time + 15, origin_time + 19);
    };
    EXPECT_EQ(current_age("sun, 06 nOv 1994 08:49:37 gmt"), 19U);
    EXPECT_EQ(current_age("SUN NOV  6 08:49:37 1994"), 19U);
    EXPECT_EQ(current_age("Sun, 06 Nov 1994 08:49:37 PST"), 10U);
}

TEST(RuviaHttpPublicApi, cache_age_distinguishes_a_leap_second_date_from_midnight) {
    constexpr std::time_t midnight{1'483'228'800};
    for (const auto date : {"Sat, 31 Dec 2016 23:59:60 GMT", "Sat Dec 31 23:59:60 2016"}) {
        SCOPED_TRACE(date);
        const std::array date_only{ruvia::http_header_view{"Date", date}};
        EXPECT_EQ(ruvia::compute_http_cache_age(date_only, midnight - 1, midnight - 1, midnight - 1), 0U);
        EXPECT_EQ(ruvia::compute_http_cache_age(date_only, midnight, midnight, midnight), 1U);
        EXPECT_EQ(ruvia::compute_http_cache_age(date_only, midnight + 1, midnight + 1, midnight + 3), 4U);

        const std::array with_age{ruvia::http_header_view{"Date", date}, ruvia::http_header_view{"Age", "8"}};
        EXPECT_EQ(ruvia::compute_http_cache_age(with_age, midnight - 1, midnight, midnight + 3), 12U);
        const std::array saturated_age{ruvia::http_header_view{"Date", date}, ruvia::http_header_view{"Age", "18446744073709551615"}};
        EXPECT_EQ(ruvia::compute_http_cache_age(saturated_age, midnight - 1, midnight, midnight + 3), (std::numeric_limits<std::uint64_t>::max)());
    }
}

TEST(RuviaHttpPublicApi, cache_age_counts_response_delay_and_residence_without_date) {
    const std::array headers{ruvia::http_header_view{"Age", "11"}};
    constexpr std::time_t sent{784111777};
    constexpr auto received = sent + 3;
    EXPECT_EQ(ruvia::compute_http_cache_age(headers, sent, received, received), 14U);
    EXPECT_EQ(ruvia::compute_http_cache_age(headers, sent, received, received + 4), 18U);

    const std::span<const ruvia::http_header_view> no_headers;
    EXPECT_EQ(ruvia::compute_http_cache_age(no_headers, sent, received, received), 3U);
    EXPECT_EQ(ruvia::compute_http_cache_age(no_headers, sent, received, received + 4), 7U);
}

TEST(RuviaHttpPublicApi, cache_age_counts_a_pre_epoch_date_and_residence_across_the_epoch) {
    const std::array headers{
        ruvia::http_header_view{"Age", "3"},
        ruvia::http_header_view{"Date", "Wed, 31 Dec 1969 23:59:52 GMT"},
    };
    const std::span without_date{headers.data(), 1};
    constexpr std::time_t sent{-3};
    constexpr std::time_t received{-1};
    constexpr std::time_t now{4};

    // At receipt, the apparent age of 7 wins over Age plus response delay (5).
    // Both cases then gain 5 seconds of residence across the epoch.
    EXPECT_EQ(ruvia::compute_http_cache_age(headers, sent, received, received), 7U);
    EXPECT_EQ(ruvia::compute_http_cache_age(headers, sent, received, now), 12U);
    EXPECT_EQ(ruvia::compute_http_cache_age(without_date, sent, received, now), 10U);
}

TEST(RuviaHttpPublicApi, cache_age_keeps_elapsed_time_when_clock_samples_move_backward) {
    constexpr std::time_t received{784111777};
    const std::array headers{
        ruvia::http_header_view{"Date", "Sun, 06 Nov 1994 08:49:42 GMT"},
        ruvia::http_header_view{"Age", "11"},
    };

    // A future Date cannot cancel the upstream Age. A backward adjustment
    // zeroes only the affected interval, not the other elapsed intervals.
    EXPECT_EQ(ruvia::compute_http_cache_age(headers, received + 2, received, received + 4), 15U);
    EXPECT_EQ(ruvia::compute_http_cache_age(headers, received - 2, received, received - 4), 13U);
}

TEST(RuviaHttpPublicApi, cache_age_reaches_max_age_despite_origin_clock_skew) {
    constexpr std::time_t received{784111777};
    constexpr auto sent = received - 3;
    ruvia::http_response cached;
    cached.header("Date", "Sun, 06 Nov 1994 08:49:42 GMT");
    cached.header("Age", "11");
    cached.header("Cache-Control", "max-age=20");
    const auto lifetime = ruvia::parse_cache_control(cached).max_age();
    ASSERT_EQ(lifetime, 20U);

    // RFC 9111 §4.2.3: Date is 5 s ahead at receipt, so the initial age
    // is 11 s of upstream age plus 3 s of response delay. Residence
    // starts at receipt, not at Date.
    EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, received, received), 14U);
    EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, received, received + 5), *lifetime - 1U);
    EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, received, received + 6), *lifetime);
}

TEST(RuviaHttpPublicApi, cache_age_reaches_expires_lifetime_without_age_header) {
    const std::array headers{
        ruvia::http_header_view{"Expires", "Sun, 06 Nov 1994 08:50:07 GMT"},
        ruvia::http_header_view{"Date", "Sun, 06 Nov 1994 08:49:37 GMT"},
    };
    const auto expires = ruvia::parse_http_date(headers[0].value());
    const auto date = ruvia::parse_http_date(headers[1].value());
    ASSERT_TRUE(expires.has_value());
    ASSERT_TRUE(date.has_value());
    constexpr std::time_t sent{784111784};
    constexpr auto received = sent + 3;

    // RFC 9111 §4.2.1 uses receipt time instead of Date when Date is absent.
    // Without Age, the response delay still contributes to the age at receipt.
    const std::span<const ruvia::http_header_view> without_date{headers.data(), 1};
    const auto dated_lifetime = static_cast<std::uint64_t>(*expires - *date);
    const auto undated_lifetime = static_cast<std::uint64_t>(*expires - received);
    ASSERT_EQ(dated_lifetime, 30U);
    ASSERT_EQ(undated_lifetime, 20U);

    EXPECT_LT(ruvia::compute_http_cache_age(headers, sent, received, received + 19), dated_lifetime);
    EXPECT_EQ(ruvia::compute_http_cache_age(headers, sent, received, received + 20), dated_lifetime);
    EXPECT_GT(ruvia::compute_http_cache_age(headers, sent, received, received + 21), dated_lifetime);
    EXPECT_LT(ruvia::compute_http_cache_age(without_date, sent, received, received + 16), undated_lifetime);
    EXPECT_EQ(ruvia::compute_http_cache_age(without_date, sent, received, received + 17), undated_lifetime);
    EXPECT_GT(ruvia::compute_http_cache_age(without_date, sent, received, received + 18), undated_lifetime);
}

TEST(RuviaHttpPublicApi, cache_control_keeps_explicit_zero_ages_separate_from_validation_directives) {
    ruvia::http_response cached;
    cached.header("ETag", "\"v1\"");
    cached.header("Cache-Control", "public, must-revalidate");

    const auto before = ruvia::parse_cache_control(cached);
    EXPECT_TRUE(before.is_public());
    EXPECT_TRUE(before.must_revalidate());
    EXPECT_FALSE(before.max_age().has_value());
    EXPECT_FALSE(before.s_maxage().has_value());
    EXPECT_TRUE(ruvia::strip_http_cache_no_cache_headers(cached, before));

    const std::array validation{
        ruvia::http_header_view{"ETag", "\"v1\""},
        ruvia::http_header_view{"Cache-Control", "public, no-cache, max-age=0, s-maxage=0"},
    };
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
    const auto after = ruvia::parse_cache_control(cached);
    // An explicit zero lifetime is not an absent lifetime (RFC 9111 §4.2.2).
    EXPECT_EQ(after.max_age(), 0U);
    EXPECT_EQ(after.s_maxage(), 0U);
    EXPECT_FALSE(after.must_revalidate());
    EXPECT_TRUE(after.is_unqualified_no_cache());
    EXPECT_FALSE(ruvia::strip_http_cache_no_cache_headers(cached, after));
    EXPECT_EQ(cached.header("ETag"), "\"v1\"");
}

TEST(RuviaHttpPublicApi, rfc9111_shared_cache_primitives) {
    const auto cc = ruvia::parse_cache_control("public, max-age=120, s-maxage=300, stale-while-revalidate=30, stale-if-error=600, must-revalidate");
    EXPECT_TRUE(cc.is_public());
    EXPECT_TRUE(cc.must_revalidate());
    EXPECT_EQ(cc.max_age(), std::optional<std::uint64_t>(120));
    EXPECT_EQ(cc.s_maxage(), std::optional<std::uint64_t>(300));
    EXPECT_EQ(cc.stale_while_revalidate(), std::optional<std::uint64_t>(30));
    EXPECT_EQ(cc.stale_if_error(), std::optional<std::uint64_t>(600));

    std::vector<ruvia::http_header> resp_headers;
    resp_headers.emplace_back("Cache-Control", "public, s-maxage=300, max-age=120, must-revalidate");
    resp_headers.emplace_back("Expires", "Wed, 21 Oct 2015 07:28:00 GMT");
    ruvia::rewrite_http_response_cache_max_age(resp_headers, 45);
    ASSERT_EQ(resp_headers.size(), 1U);
    EXPECT_EQ(resp_headers[0].name(), "Cache-Control");
    EXPECT_EQ(resp_headers[0].value(), "public, s-maxage=300, must-revalidate, max-age=45");

    // Vary normalization & matching.
    const std::array<ruvia::http_header_view, 2> vary_headers{{
        {"Vary", "Origin, Accept-Encoding"},
        {"Vary", "accept-language, ORIGIN"},
    }};
    const auto vary = ruvia::parse_http_vary(vary_headers);
    EXPECT_FALSE(vary.is_wildcard());
    ASSERT_EQ(vary.field_names().size(), 3U);
    EXPECT_EQ(vary.field_names()[0], "accept-encoding");
    EXPECT_EQ(vary.field_names()[1], "accept-language");
    EXPECT_EQ(vary.field_names()[2], "origin");

    const std::array<ruvia::http_header_view, 3> req1{{
        {"Origin", "https://example.com"},
        {"Accept-Encoding", "gzip,  br"},
        {"Accept-Language", "en-US"},
    }};
    const std::array<ruvia::http_header_view, 3> req2{{
        {"Accept-Language", "en-US"},
        {"Accept-Encoding", "gzip,\tbr"},
        {"Origin", "https://example.com"},
    }};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, req1, req2));

    // RFC 9111 §4.2.3 Age calculation.
    const auto age = ruvia::compute_http_cache_age({
        .date_value_ = 1000,
        .age_value_ = 10,
        .request_time_ = 1005,
        .response_time_ = 1008,
        .now_ = 1020,
    });
    // apparent_age = 8, response_delay = 3, corrected_age_value = 13,
    // corrected_initial_age = 13, resident_time = 12 => 25.
    EXPECT_EQ(age, 25U);

    // 304 Not Modified sanitization & merging.
    EXPECT_TRUE(ruvia::is_http_304_forbidden_header("Content-Length"));
    EXPECT_TRUE(ruvia::is_http_304_forbidden_header("Content-Type"));
    EXPECT_FALSE(ruvia::is_http_304_forbidden_header("ETag"));
    EXPECT_FALSE(ruvia::is_http_304_forbidden_header("Cache-Control"));

    std::vector<ruvia::http_header> cached;
    cached.emplace_back("Content-Type", "text/plain");
    cached.emplace_back("Content-Length", "1024");
    cached.emplace_back("ETag", "\"v1\"");
    cached.emplace_back("Cache-Control", "max-age=60");

    const std::array<ruvia::http_header_view, 4> not_modified{{
        {"ETag", "\"v1\""},
        {"Cache-Control", "max-age=300"},
        {"Content-Length", "0"},
        {"Connection", "keep-alive"},
    }};
    EXPECT_TRUE(ruvia::merge_http_304_response_headers(cached, not_modified));
    EXPECT_EQ(ruvia::parse_cache_control(cached).max_age(), std::optional<std::uint64_t>(300));
    bool has_text_plain = false;
    bool has_len_1024 = false;
    bool has_etag_v2 = false;
    for (const auto& field : cached) {
        if (field.name() == "Content-Type" && field.value() == "text/plain") {
            has_text_plain = true;
        }
        if (field.name() == "Content-Length" && field.value() == "1024") {
            has_len_1024 = true;
        }
        if (field.name() == "ETag" && field.value() == "\"v1\"") {
            has_etag_v2 = true;
        }
    }
    EXPECT_TRUE(has_text_plain);
    EXPECT_TRUE(has_len_1024);
    EXPECT_TRUE(has_etag_v2);
}

TEST(RuviaHttpPublicApi, vary_cache_key_normalizes_repeated_and_empty_field_values) {
    const auto vary = ruvia::parse_http_vary("Accept, X-Empty, X-Missing");
    const std::array<ruvia::http_header_view, 4> request{{
        {"Accept", " \tapplication/vnd.example+json;\t  charset=utf-8 \t"},
        {"X-Empty", "\t  \t"},
        {"Accept", "\ttext/plain;  \tcharset=us-ascii\t"},
        {"Other", "ignored"},
    }};
    const auto key = ruvia::format_http_vary_cache_key(vary, request);
    ASSERT_TRUE(key.has_value());
    EXPECT_EQ(*key, "accept:1:application/vnd.example+json; charset=utf-8, text/plain; charset=us-ascii\nx-empty:1:\nx-missing:0\n");
}

TEST(RuviaHttpPublicApi, vary_preserves_whitespace_inside_quoted_values) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array request{
        ruvia::http_header_view{"Accept", R"(text/plain;profile="a\"  b")"},
        ruvia::http_header_view{"Accept", "text/html"},
    };
    const std::array equivalent{
        ruvia::http_header_view{"Accept", R"(text/plain;profile="a\"  b",   text/html)"},
    };
    const std::array different{
        ruvia::http_header_view{"Accept", R"(text/plain;profile="a\" b", text/html)"},
    };

    const auto key = ruvia::format_http_vary_cache_key(vary, request);
    ASSERT_TRUE(key.has_value());
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, request, equivalent));
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, request, different));
    EXPECT_EQ(key, ruvia::format_http_vary_cache_key(vary, equivalent));
    EXPECT_NE(key, ruvia::format_http_vary_cache_key(vary, different));
}

TEST(RuviaHttpPublicApi, vary_accept_fields_match_optional_whitespace_around_separators) {
    const auto vary = ruvia::parse_http_vary("Accept, Accept-Charset, Accept-Encoding, Accept-Language");
    const std::array split{
        ruvia::http_header_view{"Accept", R"(text/plain;profile="x, ;y")"},
        ruvia::http_header_view{"Accept", "text/html;q=0.5"},
        ruvia::http_header_view{"Accept-Charset", "utf-8, us-ascii"},
        ruvia::http_header_view{"Accept-Encoding", "br;q=0.9, gzip"},
        ruvia::http_header_view{"Accept-Language", "en, de;q=0.4"},
    };
    auto joined = std::array{
        ruvia::http_header_view{"Accept", "text/plain \t; \tprofile=\"x, ;y\"\t,text/html \t; q=0.5"},
        ruvia::http_header_view{"Accept-Charset", "utf-8,us-ascii"},
        ruvia::http_header_view{"Accept-Encoding", "br \t; q=0.9 ,gzip"},
        ruvia::http_header_view{"Accept-Language", "en,de \t;q=0.4"},
    };
    const auto key = ruvia::format_http_vary_cache_key(vary, split);
    ASSERT_TRUE(key.has_value());
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_EQ(key, ruvia::format_http_vary_cache_key(vary, joined));

    joined[0] = {"Accept", R"(text/plain;profile="x,;y",text/html;q=0.5)"};
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_NE(key, ruvia::format_http_vary_cache_key(vary, joined));
    joined[0] = {"Accept", R"(text/html;q=0.5,text/plain;profile="x, ;y")"};
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_NE(key, ruvia::format_http_vary_cache_key(vary, joined));
}

TEST(RuviaHttpPublicApi, vary_preserves_internal_whitespace_for_extension_fields) {
    const auto vary = ruvia::parse_http_vary("X-Label");
    const std::array original{ruvia::http_header_view{"X-Label", "red  rose"}};
    const std::array same_label{ruvia::http_header_view{"x-label", "\t red  rose \t"}};
    const auto key = ruvia::format_http_vary_cache_key(vary, original);
    ASSERT_TRUE(key.has_value());
    EXPECT_EQ(key, ruvia::format_http_vary_cache_key(vary, same_label));
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, original, same_label));

    for (const auto label : {"red rose", "red\trose"}) {
        const std::array other_label{ruvia::http_header_view{"X-Label", label}};
        EXPECT_NE(key, ruvia::format_http_vary_cache_key(vary, other_label));
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, original, other_label));
    }
}

TEST(RuviaHttpPublicApi, vary_compares_joined_bytes_across_empty_and_opaque_field_lines) {
    const auto vary = ruvia::parse_http_vary("X-Label, Accept-Encoding");
    const std::array split{
        ruvia::http_header_view{"X-Label", "alpha"},
        ruvia::http_header_view{"Accept-Encoding", "gzip"},
        ruvia::http_header_view{"x-label", "\t"},
        ruvia::http_header_view{"Accept-Encoding", ""},
        ruvia::http_header_view{"X-Label", "beta, gamma"},
    };
    std::array joined{
        ruvia::http_header_view{"X-Label", "alpha, , beta"},
        ruvia::http_header_view{"X-Label", "gamma"},
        ruvia::http_header_view{"Accept-Encoding", "gzip,"},
    };
    constexpr std::string_view key = "accept-encoding:1:gzip, \nx-label:1:alpha, , beta, gamma\n";
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split), key);
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, joined), key);
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));

    joined[1] = {"X-Label", "gamma, delta"};
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, split, joined));
    joined[0] = {"X-Label", "alpha, , beta, gamma"};
    joined[1] = {"X-Label", ""};
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, joined, split));
}

TEST(RuviaHttpPublicApi, vary_names_sort_folded_ascii_and_own_only_distinct_names) {
    ruvia::http_vary_spec vary;
    {
        const std::string names = "X-Cache-Variation-NameZ, x-cache-variation-namea, X-Cache-Variation-Name_, x-cache-variation-name!, X-Cache-Variation-Name";
        vary.update(names);
    }
    vary.update("X-CACHE-VARIATION-NAMEA, x-cache-variation-namez, X-CACHE-VARIATION-NAME_, x-cache-variation-name!, X-CACHE-VARIATION-NAME");
    vary.update(vary.field_names().front());

    const auto names = vary.field_names();
    ASSERT_EQ(names.size(), 5U);
    EXPECT_EQ(names[0], "x-cache-variation-name");
    EXPECT_EQ(names[1], "x-cache-variation-name!");
    EXPECT_EQ(names[2], "x-cache-variation-name_");
    EXPECT_EQ(names[3], "x-cache-variation-namea");
    EXPECT_EQ(names[4], "x-cache-variation-namez");
}

TEST(RuviaHttpPublicApi, vary_wildcard_is_found_past_an_unclosed_quote) {
    EXPECT_TRUE(ruvia::parse_http_vary("\"unclosed, Accept-Encoding, *").is_wildcard());
}

TEST(RuviaHttpPublicApi, targeted_cache_control_selects_first_valid_targeted_field) {
    // RFC 9213 §2.1: a targeted field is an SF-Dictionary; the first valid one in priority order wins.
    const auto cdn_cc = ruvia::parse_targeted_cache_control("max-age=60, max-age=300, stale-while-revalidate=45; param=1, no-store=?0, must-revalidate=?1");
    ASSERT_TRUE(cdn_cc.has_value());
    EXPECT_EQ(cdn_cc->max_age(), std::optional<std::uint64_t>(300));
    EXPECT_EQ(cdn_cc->stale_while_revalidate(), std::optional<std::uint64_t>(45));
    EXPECT_FALSE(cdn_cc->no_store());
    EXPECT_TRUE(cdn_cc->must_revalidate());

    // Invalid SF-Dictionary syntax (uppercase key or unterminated string) returns std::nullopt per RFC 9213 §2.1.
    EXPECT_FALSE(ruvia::parse_targeted_cache_control("MAX-AGE=60").has_value());
    EXPECT_FALSE(ruvia::parse_targeted_cache_control("").has_value());

    const std::array<ruvia::http_header_view, 3> response_headers{{
        {"Cache-Control", "private, no-store"},
        {"CDN-Cache-Control", "max-age=600, public"},
        {"Cloudflare-CDN-Cache-Control", "invalid=\"unterminated"},
    }};
    const std::array<ruvia::borrowed_text, 2> target_list{{
        "Cloudflare-CDN-Cache-Control",
        "CDN-Cache-Control",
    }};
    // Invalid first targeted header is ignored; second valid targeted header wins over Cache-Control.
    const auto selected = ruvia::resolve_targeted_cache_control(response_headers, target_list);
    EXPECT_TRUE(selected.targeted_);
    EXPECT_EQ(selected.selected_header_, "CDN-Cache-Control");
    EXPECT_TRUE(selected.control_.is_public());
    EXPECT_FALSE(selected.control_.no_store());
    EXPECT_EQ(selected.control_.max_age(), std::optional<std::uint64_t>(600));
}

TEST(RuviaHttpPublicApi, targeted_cache_control_distinguishes_empty_standard_field_from_absence) {
    const std::array headers{
        ruvia::http_header_view{"CDN-Cache-Control", "max-age=600"},
        ruvia::http_header_view{"cache-control", ""},
        ruvia::http_header_view{"CACHE-CONTROL", "max-age=20, immutable"},
    };
    const std::array<ruvia::borrowed_text, 3> targets{"CaChE-CoNtRoL", "Cache-Control", "CDN-Cache-Control"};

    const auto absent_standard = ruvia::resolve_targeted_cache_control(std::span(headers).first(1), targets);
    EXPECT_TRUE(absent_standard.targeted_);
    EXPECT_EQ(absent_standard.control_.max_age(), 600U);

    const auto empty_standard = ruvia::resolve_targeted_cache_control(std::span(headers).first(2), targets);
    EXPECT_FALSE(empty_standard.targeted_);
    EXPECT_EQ(empty_standard.selected_header_, "CaChE-CoNtRoL");
    EXPECT_FALSE(empty_standard.control_.max_age().has_value());

    const auto fallback = ruvia::resolve_targeted_cache_control(headers, {});
    EXPECT_FALSE(fallback.targeted_);
    EXPECT_EQ(fallback.selected_header_, "Cache-Control");
    EXPECT_EQ(fallback.control_.max_age(), 20U);
    EXPECT_TRUE(fallback.control_.immutable());
}

TEST(RuviaHttpPublicApi, targeted_cache_control_combines_only_the_selected_fields) {
    const std::array<ruvia::borrowed_text, 2> targets{"Partner-Cache-Control", "CDN-Cache-Control"};
    std::array headers{
        ruvia::http_header_view{"CDN-Cache-Control", "s-maxage=120, proxy-revalidate"},
        ruvia::http_header_view{"Partner-Cache-Control", R"(max-age=60, mode=Edge;profile="a,b")"},
        ruvia::http_header_view{"Cache-Control", "max-age=20, immutable"},
        ruvia::http_header_view{"partner-cache-control", "max-age=45, must-revalidate"},
    };
    const auto selected = ruvia::resolve_targeted_cache_control(headers, targets);
    EXPECT_TRUE(selected.targeted_);
    EXPECT_EQ(selected.selected_header_, "Partner-Cache-Control");
    EXPECT_EQ(selected.control_.max_age(), 45U);
    EXPECT_TRUE(selected.control_.must_revalidate());
    EXPECT_FALSE(selected.control_.s_maxage().has_value());
    EXPECT_FALSE(selected.control_.proxy_revalidate());
    EXPECT_FALSE(selected.control_.immutable());

    // A nonempty dictionary still wins even if all its directives are unknown.
    headers[1] = {"Partner-Cache-Control", R"(mode=Edge;profile="a,b")"};
    headers[3] = {"partner-cache-control", "experimental=?1"};
    const auto extension_only = ruvia::resolve_targeted_cache_control(headers, targets);
    EXPECT_TRUE(extension_only.targeted_);
    EXPECT_EQ(extension_only.selected_header_, "Partner-Cache-Control");
    EXPECT_FALSE(extension_only.control_.max_age().has_value());
    EXPECT_FALSE(extension_only.control_.s_maxage().has_value());
}

TEST(RuviaHttpPublicApi, targeted_cache_control_ignores_structured_extension_values_and_parameters) {
    constexpr std::string_view extension = R"sf(profile=(%"caf%c3%a9";tag=:AAE=: @0);deployed, max-age=75;at=@0, must-revalidate;note=%"cache")sf";
    const std::array headers{
        ruvia::http_header_view{"Cache-Control", "max-age=15, immutable"},
        ruvia::http_header_view{"CDN-Cache-Control", extension},
        ruvia::http_header_view{"cdn-cache-control", "stale-if-error=30"},
    };
    const std::array<ruvia::borrowed_text, 1> targets{"CDN-Cache-Control"};
    const auto selected = ruvia::resolve_targeted_cache_control(headers, targets);
    ASSERT_TRUE(selected.targeted_);
    EXPECT_EQ(selected.control_.max_age(), 75U);
    EXPECT_EQ(selected.control_.stale_if_error(), 30U);
    EXPECT_TRUE(selected.control_.must_revalidate());
    EXPECT_FALSE(selected.control_.immutable());
}

TEST(RuviaHttpPublicApi, cache_control_field_qualified_private_and_no_cache_strip_named_fields) {
    // RFC 9111 §5.2.2.7 private="field" and §5.2.2.3 no-cache="field".
    const auto field_priv = ruvia::parse_cache_control("public, max-age=120, private=\"Set-Cookie, X-User-Secret\", no-cache=\"X-Auth-State\"");
    EXPECT_TRUE(field_priv.is_private());
    EXPECT_FALSE(field_priv.is_unqualified_private());
    EXPECT_TRUE(field_priv.is_field_qualified_private());
    EXPECT_EQ(field_priv.private_field_count(), 2U);
    EXPECT_TRUE(field_priv.has_private_field("set-cookie"));
    EXPECT_TRUE(field_priv.has_private_field("X-USER-SECRET"));
    EXPECT_FALSE(field_priv.has_private_field("Content-Type"));

    EXPECT_TRUE(field_priv.no_cache());
    EXPECT_FALSE(field_priv.is_unqualified_no_cache());
    EXPECT_TRUE(field_priv.is_field_qualified_no_cache());
    EXPECT_EQ(field_priv.no_cache_field_count(), 1U);
    EXPECT_TRUE(field_priv.has_no_cache_field("x-auth-state"));

    std::vector<ruvia::http_header> strip_headers;
    strip_headers.emplace_back("Content-Type", "application/json");
    strip_headers.emplace_back("Set-Cookie", "sid=123");
    strip_headers.emplace_back("X-User-Secret", "top-secret");
    strip_headers.emplace_back("X-Public", "kept");
    EXPECT_TRUE(ruvia::strip_http_cache_private_headers(strip_headers, field_priv));
    ASSERT_EQ(strip_headers.size(), 2U);
    EXPECT_EQ(strip_headers[0].name(), "Content-Type");
    EXPECT_EQ(strip_headers[1].name(), "X-Public");

    // Unqualified private alongside field-qualified private forbids shared-cache storage.
    const auto unqual_priv = ruvia::parse_cache_control("private=\"Set-Cookie\", private");
    EXPECT_TRUE(unqual_priv.is_unqualified_private());
    EXPECT_FALSE(unqual_priv.is_field_qualified_private());
    EXPECT_FALSE(ruvia::strip_http_cache_private_headers(strip_headers, unqual_priv));
}

TEST(RuviaHttpPublicApi, qualified_no_cache_counts_decoded_field_names_not_list_whitespace) {
    const auto qualified = std::string(R"(no-cache="X-Refresh, )") + std::string(300, ' ') + R"(X-\Related")";
    const std::array cache_control{
        ruvia::http_header_view{"Cache-Control", "max-age=60"},
        ruvia::http_header_view{"cache-control", qualified},
    };
    ruvia::http_response cached;
    cached.header("X-Refresh", "stale");
    cached.header("X-Related", "stale");
    cached.header("X-Keep", "current");

    ASSERT_TRUE(ruvia::strip_http_cache_no_cache_headers(cached, ruvia::parse_cache_control(cache_control)));
    EXPECT_FALSE(cached.header("X-Refresh").has_value());
    EXPECT_FALSE(cached.header("X-Related").has_value());
    EXPECT_EQ(cached.header("X-Keep"), "current");
}

TEST(RuviaHttpPublicApi, qualified_no_cache_reuse_preserves_the_representation_and_its_validator) {
    constexpr std::string_view date = "Sun, 06 Nov 1994 08:49:37 GMT";
    ruvia::http_response reused;
    reused.header("Date", date);
    reused.header("X-Refresh", "initial");
    reused.header("ETag", R"("fr-v1")");
    reused.header("X-Related", "/guide");
    reused.header("Content-Language", "fr");
    reused.header("Cache-Control", R"(max-age=60, no-cache="x-refresh, X-RELATED")");
    reused.body("Bonjour");

    // RFC 9111 §5.2.2.4 allows reuse without validation when the named fields are omitted.
    ASSERT_TRUE(ruvia::strip_http_cache_no_cache_headers(reused, ruvia::parse_cache_control(reused)));
    EXPECT_FALSE(reused.header("X-Refresh").has_value());
    EXPECT_FALSE(reused.header("X-Related").has_value());
    EXPECT_EQ(reused.header("Date"), date);
    EXPECT_EQ(reused.header("Content-Language"), "fr");
    EXPECT_EQ(reused.body(), "Bonjour");

    const std::array validation{ruvia::http_header_view{"ETag", R"("fr-v1")"}};
    EXPECT_EQ(ruvia::match_http_cache_validators(reused, validation), ruvia::http_cache_validator_match::strong);
}

TEST(RuviaHttpPublicApi, header_rewrites_edit_header_blocks_and_responses_in_place) {
    ruvia::http_response response;
    response.header("Cache-Control", "public, s-maxage=300, max-age=120");
    response.header("Expires", "Wed, 21 Oct 2015 07:28:00 GMT");
    response.header("Content-Type", "text/plain");
    response.header("Content-Encoding", "gzip");
    response.header("X-User-Secret", "top-secret");
    response.header("ETag", "\"v2\"");
    response.header("content-encoding", "br", ruvia::http_response_header_mode::append);
    response.header("Content-Language", "fr");

    ruvia::rewrite_http_response_cache_max_age(response, 45);
    EXPECT_EQ(response.header("Cache-Control"), std::optional<std::string_view>("public, s-maxage=300, max-age=45"));
    EXPECT_FALSE(response.header("Expires").has_value());

    EXPECT_TRUE(ruvia::strip_http_cache_private_headers(response, ruvia::parse_cache_control("private=\"X-User-Secret\"")));
    EXPECT_FALSE(response.header("X-User-Secret").has_value());

    // A staged header block is edited the same way and leaves its source alone.
    auto staged = response.headers().clone();
    ruvia::sanitize_http_304_response_headers(staged);
    EXPECT_FALSE(staged.header("Content-Type").has_value());
    EXPECT_FALSE(staged.header("Content-Encoding").has_value());
    EXPECT_FALSE(staged.header("Content-Language").has_value());
    EXPECT_TRUE(staged.header("Cache-Control").has_value());
    EXPECT_EQ(staged.header("ETag"), "\"v2\"");
    EXPECT_TRUE(response.header("Content-Type").has_value());

    const std::array<ruvia::http_header_view, 2> not_modified{{
        {"ETag", "\"v2\""},
        {"Content-Type", "text/html"},
    }};
    EXPECT_TRUE(ruvia::merge_http_304_response_headers(response, not_modified));
    EXPECT_EQ(response.header("ETag"), std::optional<std::string_view>("\"v2\""));
    EXPECT_EQ(response.header("Content-Type"), std::optional<std::string_view>("text/plain"));

    ruvia::sanitize_http_304_response_headers(response);
    EXPECT_FALSE(response.header("Content-Type").has_value());
    EXPECT_FALSE(response.header("Content-Encoding").has_value());
    EXPECT_FALSE(response.header("Content-Language").has_value());
    EXPECT_EQ(response.header("ETag"), "\"v2\"");
}

TEST(RuviaHttpPublicApi, cache_freshening_updates_content_language_without_changing_body) {
    ruvia::http_response cached;
    cached.header("ETag", R"("menu-v1")");
    cached.header("Content-Language", "en");
    cached.body("Menu");

    const std::array validation{
        ruvia::http_header_view{"ETag", R"("menu-v1")"},
        ruvia::http_header_view{"content-language", "en, fr"},
    };
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
    EXPECT_EQ(cached.header("Content-Language"), "en, fr");
    EXPECT_EQ(cached.body(), "Menu");

    // The local 304 sender can still omit this optional representation field.
    auto outgoing = cached.headers().clone();
    ruvia::sanitize_http_304_response_headers(outgoing);
    EXPECT_FALSE(outgoing.header("Content-Language").has_value());
    EXPECT_EQ(outgoing.header("ETag"), R"("menu-v1")");
}

TEST(RuviaHttpPublicApi, merge_http_304_response_headers_reads_fields_that_view_part_of_the_cached_block) {
    std::vector<ruvia::http_header> cached;
    cached.emplace_back("X-First", "1");
    cached.emplace_back("ETag", "\"v1\"");
    cached.emplace_back("Cache-Control", "max-age=60");
    cached.emplace_back("X-Refresh", "old-value-borrowed-from-the-cached-header");

    const std::array validation{
        ruvia::http_header_view{cached[1].name(), cached[1].value()},
        ruvia::http_header_view{cached[2].name(), cached[2].value()},
        ruvia::http_header_view{"x-refresh", cached[3].value().substr(4)},
        ruvia::http_header_view{"X-Refresh", "external-value"},
    };
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
    ASSERT_EQ(cached.size(), 5U);
    EXPECT_EQ(ruvia::find_unique_http_header(cached, "X-First").value_, "1");
    EXPECT_EQ(ruvia::find_unique_http_header(cached, "ETag").value_, "\"v1\"");
    EXPECT_EQ(ruvia::find_unique_http_header(cached, "Cache-Control").value_, "max-age=60");
    EXPECT_EQ(cached[3].value(), "value-borrowed-from-the-cached-header");
    EXPECT_EQ(cached[4].value(), "external-value");
}

TEST(RuviaHttpPublicApi, cache_freshening_can_read_the_entire_stored_block_while_replacing_it) {
    ruvia::http_response_headers cached;
    cached.header("ETag", R"("v1")");
    cached.header("Content-Type", "text/plain");
    cached.header("Age", "42, 75");
    for (unsigned i = 0; i < 20; ++i) {
        cached.header("X-Update", std::to_string(i), ruvia::http_response_header_mode::append);
    }

    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, cached));
    EXPECT_EQ(cached.header("Content-Type"), "text/plain");
    EXPECT_EQ(cached.header("Age"), "42");
    EXPECT_EQ(cached.header("ETag"), R"("v1")");
    unsigned next = 0;
    for (const auto& field : cached) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "X-Update")) {
            EXPECT_EQ(field.value(), std::to_string(next++));
        }
    }
    EXPECT_EQ(next, 20U);
}

TEST(RuviaHttpPublicApi, cache_freshening_keeps_singleton_positions_and_target_cookie_rules) {
    constexpr std::array validation{
        ruvia::http_header_view{"Date", "Sun, 06 Nov 1994 08:49:37 GMT"},
        ruvia::http_header_view{"X-List", "first"},
        ruvia::http_header_view{"Content-Location", "/old"},
        ruvia::http_header_view{"Set-Cookie", "sid=first; Path=/"},
        ruvia::http_header_view{"x-list", "second"},
        ruvia::http_header_view{"date", "Sun, 06 Nov 1994 08:51:37 GMT"},
        ruvia::http_header_view{"content-location", "/current"},
        ruvia::http_header_view{"set-cookie", "sid=other; Path=/other"},
        ruvia::http_header_view{"SET-COOKIE", "sid=last; Path=/"},
    };
    std::vector<ruvia::http_header> raw;
    ruvia::http_response_headers response;
    for (auto target : {ruvia::editable_http_headers(raw), ruvia::editable_http_headers(response)}) {
        target.set("X-List", "obsolete");
        target.set("X-Keep", "preserved");
        target.append("x-list", "also obsolete");
        target.set("Age", "56");
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(target, validation));
        const auto result = target.headers();
        ASSERT_GE(result.size(), 7U);
        EXPECT_EQ(result[0].value(), "preserved");
        EXPECT_EQ(result[1].value(), "Sun, 06 Nov 1994 08:51:37 GMT");
        EXPECT_EQ(result[2].value(), "first");
        EXPECT_EQ(result[3].value(), "/current");
        EXPECT_EQ(result[5].value(), "second");
        EXPECT_EQ(result[6].value(), "sid=other; Path=/other");
    }
    ASSERT_EQ(raw.size(), 8U);
    EXPECT_EQ(raw[4].value(), "sid=first; Path=/");
    EXPECT_EQ(raw[7].value(), "sid=last; Path=/");
    ASSERT_EQ(response.size(), 7U);
    EXPECT_EQ(response.begin()[4].value(), "sid=last; Path=/");
    response.header("x-list", "collapsed");
    EXPECT_EQ(ruvia::find_unique_http_header(response, "X-List").value_, "collapsed");
}

TEST(RuviaHttpPublicApi, cache_freshening_discards_all_stale_age_lines_without_eligible_replacements) {
    constexpr std::array validation{
        ruvia::http_header_view{"Age", "invalid"},
        ruvia::http_header_view{"age", "10"},
        ruvia::http_header_view{"Content-Type", "text/html"},
    };
    std::vector<ruvia::http_header> raw;
    ruvia::http_response_headers response;
    for (auto target : {ruvia::editable_http_headers(raw), ruvia::editable_http_headers(response)}) {
        target.set("AGE", "80");
        target.set("Content-Type", "text/plain");
        target.append("aGe", "90");
        target.set("X-Keep", "preserved");
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(target, validation));
        const auto result = target.headers();
        ASSERT_EQ(result.size(), 2U);
        EXPECT_EQ(result[0].value(), "text/plain");
        EXPECT_EQ(result[1].value(), "preserved");
    }
}

TEST(RuviaHttpPublicApi, multi_write_header_edit_leaves_an_http_response_unchanged_when_a_write_fails) {
    ruvia::http_response response;
    response.header("ETag", "\"v1\"");
    response.header("X-Trace", "kept");
    response.header("Age", "60");
    const auto field_count = response.headers().size();

    // A second Server line must reject the entire update, including the ETag.
    const std::array<ruvia::http_header_view, 3> repeated_singleton{{
        {"ETag", "\"v1\""},
        {"Server", "edge-a"},
        {"Server", "edge-b"},
    }};
    EXPECT_THROW((void)ruvia::merge_http_304_response_headers(response, repeated_singleton), std::invalid_argument);
    EXPECT_EQ(response.header("ETag"), std::optional<std::string_view>("\"v1\""));
    EXPECT_EQ(response.header("Age"), "60");
    EXPECT_FALSE(response.header("Server").has_value());
    EXPECT_EQ(response.headers().size(), field_count);
}

TEST(Ruvia, parse_cache_control_flags_and_ages) {
    const auto cc = ruvia::parse_cache_control("public, max-age=60, s-maxage=120, stale-while-revalidate=30, immutable");
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::public_));
    EXPECT_TRUE(!cc.has(ruvia::cache_control_directive::no_store));
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::immutable));
    EXPECT_TRUE(!cc.has(static_cast<ruvia::cache_control_directive>(static_cast<std::uint16_t>(ruvia::cache_control_directive::public_) | static_cast<std::uint16_t>(ruvia::cache_control_directive::immutable))));
    EXPECT_TRUE(cc.max_age().has_value());
    EXPECT_EQ(*cc.max_age(), std::uint64_t{60});
    EXPECT_EQ(*cc.s_maxage(), std::uint64_t{120});
    EXPECT_EQ(*cc.stale_while_revalidate(), std::uint64_t{30});
}

TEST(Ruvia, parse_cache_control_request_directives) {
    const auto request = ruvia::parse_cache_control("only-if-cached, max-age=0, min-fresh=15, max-stale=30");
    EXPECT_TRUE(request.has(ruvia::cache_control_directive::only_if_cached));
    EXPECT_EQ(request.max_age().value_or(1), std::uint64_t{0});
    EXPECT_EQ(request.min_fresh().value_or(0), std::uint64_t{15});
    EXPECT_EQ(request.max_stale().value_or(0), std::uint64_t{30});
    EXPECT_TRUE(!request.has(ruvia::cache_control_directive::max_stale_any));

    const auto any_stale = ruvia::parse_cache_control("max-stale");
    EXPECT_TRUE(any_stale.has(ruvia::cache_control_directive::max_stale_any));
    EXPECT_TRUE(!any_stale.max_stale().has_value());

    const auto invalid = ruvia::parse_cache_control("only-if-cached=yes, min-fresh=bad, max-stale=bad");
    EXPECT_TRUE(!invalid.has(ruvia::cache_control_directive::only_if_cached));
    EXPECT_TRUE(!invalid.min_fresh().has_value());
    EXPECT_TRUE(!invalid.max_stale().has_value());
    EXPECT_TRUE(!invalid.has(ruvia::cache_control_directive::max_stale_any));
}

TEST(Ruvia, parse_cache_control_request_freshness_uses_first_occurrence) {
    ruvia::cache_control_field_parser parser;
    parser.update("min-fresh=5, max-stale=10");
    parser.update("min-fresh=50, max-stale");
    const auto request = parser.control();
    EXPECT_EQ(request.min_fresh().value_or(0), std::uint64_t{5});
    EXPECT_EQ(request.max_stale().value_or(0), std::uint64_t{10});
    EXPECT_TRUE(!request.has(ruvia::cache_control_directive::max_stale_any));
}

TEST(RuviaHttpPublicApi, cache_control_take_resets_request_freshness) {
    ruvia::cache_control_field_parser parser;
    parser.update("only-if-cached, max-age=120, min-fresh=15, max-stale");
    const auto first = std::move(parser).take_control();
    EXPECT_TRUE(first.only_if_cached());
    EXPECT_TRUE(first.max_stale_any());

    parser.update("max-age=60, min-fresh=5");
    parser.update("max-stale=10");
    const auto second = std::move(parser).take_control();
    EXPECT_EQ(second.max_age(), 60U);
    EXPECT_EQ(second.min_fresh(), 5U);
    EXPECT_EQ(second.max_stale(), 10U);
    EXPECT_FALSE(second.only_if_cached());
    EXPECT_FALSE(second.max_stale_any());
}

TEST(RuviaHttpPublicApi, cache_control_take_resets_response_freshness) {
    ruvia::cache_control_field_parser parser;
    parser.update("public, max-age=90, s-maxage=180, stale-while-revalidate=15, stale-if-error=120");
    const auto first = std::move(parser).take_control();
    EXPECT_TRUE(first.is_public());

    parser.update("max-age=70, s-maxage=140, stale-while-revalidate=25, stale-if-error=60");
    const auto second = std::move(parser).take_control();
    EXPECT_EQ(second.max_age(), 70U);
    EXPECT_EQ(second.s_maxage(), 140U);
    EXPECT_EQ(second.stale_while_revalidate(), 25U);
    EXPECT_EQ(second.stale_if_error(), 60U);
    EXPECT_FALSE(second.is_public());
}

TEST(Ruvia, parse_cache_control_no_transform_is_bare_and_quote_aware) {
    const auto present = ruvia::parse_cache_control("NO-TRANSFORM");
    EXPECT_TRUE(present.has(ruvia::cache_control_directive::no_transform));

    const auto quoted = ruvia::parse_cache_control(R"(extension="a, no-transform, b")");
    EXPECT_TRUE(!quoted.has(ruvia::cache_control_directive::no_transform));

    const auto qualified = ruvia::parse_cache_control("no-transform=ignored");
    EXPECT_TRUE(!qualified.has(ruvia::cache_control_directive::no_transform));

    const std::array headers{
        ruvia::http_header_view{"Cache-Control", R"(extension="a, no-transform, b")"},
        ruvia::http_header_view{"X-Test", "no-transform"},
        ruvia::http_header_view{"cache-control", "no-transform=ignored"},
        ruvia::http_header_view{"CACHE-CONTROL", "max-age=60, No-Transform"},
    };
    EXPECT_FALSE(ruvia::has_http_cache_no_transform(std::span(headers).first(3)));
    EXPECT_TRUE(ruvia::has_http_cache_no_transform(headers));
}

TEST(Ruvia, parse_cache_control_decodes_quoted_pairs_in_delta_seconds) {
    const auto cc = ruvia::parse_cache_control(R"(max-age="6\0", s-maxage="1\20", stale-while-revalidate="\30", stale-if-error="4\5")");
    EXPECT_EQ(cc.max_age().value_or(0), std::uint64_t{60});
    EXPECT_EQ(cc.s_maxage().value_or(0), std::uint64_t{120});
    EXPECT_EQ(cc.stale_while_revalidate().value_or(0), std::uint64_t{30});
    EXPECT_EQ(cc.stale_if_error().value_or(0), std::uint64_t{45});
}

TEST(Ruvia, parse_cache_control_rejects_whitespace_around_equals) {
    const auto cc = ruvia::parse_cache_control(
        "max-age =60, s-maxage= 120, stale-while-revalidate = 30, "
        "stale-if-error=\t45, no-cache =\"Set-Cookie\", private = auth, "
        "no-cache= \"ETag\", private= auth");
    EXPECT_TRUE(!cc.max_age().has_value());
    EXPECT_TRUE(!cc.s_maxage().has_value());
    EXPECT_TRUE(!cc.stale_while_revalidate().has_value());
    EXPECT_TRUE(!cc.stale_if_error().has_value());
    // Restrictive directives with malformed arguments fail closed to their
    // unqualified form rather than silently becoming publicly cacheable.
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::no_cache));
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::no_cache_unqualified));
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::private_));
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::private_unqualified));

    const auto malformed = ruvia::parse_cache_control("private=, no-cache=, no-store=1");
    EXPECT_TRUE(malformed.has(ruvia::cache_control_directive::private_unqualified));
    EXPECT_TRUE(malformed.has(ruvia::cache_control_directive::no_cache_unqualified));
    EXPECT_TRUE(malformed.has(ruvia::cache_control_directive::no_store));

    // OWS around comma separators remains valid list framing.
    const auto separated = ruvia::parse_cache_control(" max-age=60 \t,\t no-store ");
    EXPECT_EQ(separated.max_age().value_or(0), std::uint64_t{60});
    EXPECT_TRUE(separated.has(ruvia::cache_control_directive::no_store));
}

TEST(Ruvia, parse_cache_control_freshness_uses_first_occurrence) {
    const auto duplicated = ruvia::parse_cache_control(
        "max-age=60, MAX-AGE=3600, s-maxage=120, s-maxage=7200, "
        "stale-while-revalidate=30, stale-while-revalidate=300, "
        "stale-if-error=45, stale-if-error=450");
    EXPECT_EQ(duplicated.max_age().value_or(0), std::uint64_t{60});
    EXPECT_EQ(duplicated.s_maxage().value_or(0), std::uint64_t{120});
    EXPECT_EQ(duplicated.stale_while_revalidate().value_or(0), std::uint64_t{30});
    EXPECT_EQ(duplicated.stale_if_error().value_or(0), std::uint64_t{45});

    // An invalid first occurrence cannot be repaired by a later value; caches
    // must not accidentally turn invalid freshness information into freshness.
    const auto invalid_first = ruvia::parse_cache_control("max-age=invalid, max-age=3600, s-maxage=, s-maxage=7200");
    EXPECT_TRUE(!invalid_first.max_age().has_value());
    EXPECT_TRUE(!invalid_first.s_maxage().has_value());
}

TEST(Ruvia, cache_control_field_parser_combines_repeated_lines) {
    ruvia::cache_control_field_parser parser;
    parser.update("public, max-age=invalid, s-maxage=120");
    parser.update(R"(extension="a, no-transform, b", no-transform, max-age=3600, s-maxage=7200)");

    const auto cc = std::move(parser).take_control();
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::public_));
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::no_transform));
    EXPECT_TRUE(!cc.max_age().has_value());
    EXPECT_EQ(cc.s_maxage().value_or(0), std::uint64_t{120});

    parser.update("max-age=90");
    EXPECT_EQ(parser.control().max_age(), 90U);
}

TEST(RuviaHttpPublicApi, cache_control_reports_immutable_and_must_revalidate_independently) {
    // RFC 8246 §2 describes the fresh lifetime; RFC 9111 §5.2.2.2 applies once stale.
    const auto immutable = ruvia::parse_cache_control("max-age=300, Immutable, immutable");
    EXPECT_TRUE(immutable.immutable());
    EXPECT_FALSE(immutable.must_revalidate());
    EXPECT_EQ(immutable.max_age(), 300U);

    const auto must_revalidate = ruvia::parse_cache_control("MuSt-ReVaLiDaTe");
    EXPECT_FALSE(must_revalidate.immutable());
    EXPECT_TRUE(must_revalidate.must_revalidate());
    EXPECT_FALSE(must_revalidate.no_cache());
    EXPECT_EQ(must_revalidate.max_age(), std::nullopt);
}

TEST(Ruvia, parse_cache_control_delta_seconds_overflow_saturates) {
    const auto cc = ruvia::parse_cache_control(
        "max-age=184467440737095516150, "
        "s-maxage=\"184467440737095516150\"");
    EXPECT_EQ(cc.max_age().value_or(0), (std::numeric_limits<std::uint64_t>::max)());
    EXPECT_EQ(cc.s_maxage().value_or(0), (std::numeric_limits<std::uint64_t>::max)());
}

TEST(Ruvia, parse_cache_control_does_not_split_quoted_extension_values) {
    const auto cc = ruvia::parse_cache_control("extension=\"a, public, max-age=999, b\", private");
    EXPECT_TRUE(!cc.has(ruvia::cache_control_directive::public_));
    EXPECT_TRUE(!cc.max_age().has_value());
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::private_));

    // A quoted-pair keeps the escaped quote inside the extension value; its
    // commas likewise cannot introduce directives.
    const auto escaped = ruvia::parse_cache_control("extension=\"a\\\", no-store, b\", immutable");
    EXPECT_TRUE(!escaped.has(ruvia::cache_control_directive::no_store));
    EXPECT_TRUE(escaped.has(ruvia::cache_control_directive::immutable));

    // An unterminated quoted value is malformed through the end of the field,
    // so a comma within it must not accidentally enable caching directives.
    const auto unterminated = ruvia::parse_cache_control("extension=\"a, public, max-age=3600");
    EXPECT_TRUE(!unterminated.has(ruvia::cache_control_directive::public_));
    EXPECT_TRUE(!unterminated.max_age().has_value());
}

TEST(Ruvia, parse_cache_control_ignores_arguments_on_bare_directives) {
    const auto cc = ruvia::parse_cache_control(
        "public=ignored, no-store=ignored, must-revalidate=x, "
        "proxy-revalidate=\"x\", no-transform=ignored, immutable=");
    EXPECT_TRUE(!cc.has(ruvia::cache_control_directive::public_));
    // no-store is restrictive: carrying an unexpected argument still fails closed.
    EXPECT_TRUE(cc.has(ruvia::cache_control_directive::no_store));
    EXPECT_TRUE(!cc.has(ruvia::cache_control_directive::must_revalidate));
    EXPECT_TRUE(!cc.has(ruvia::cache_control_directive::proxy_revalidate));
    EXPECT_TRUE(!cc.has(ruvia::cache_control_directive::no_transform));
    EXPECT_TRUE(!cc.has(ruvia::cache_control_directive::immutable));

    // no-cache and private are different: their response forms can carry a
    // field-name list, so an argument does not invalidate the directive.
    const auto qualified = ruvia::parse_cache_control("no-cache=\"Set-Cookie\", private=\"Authorization\"");
    EXPECT_TRUE(qualified.has(ruvia::cache_control_directive::no_cache));
    EXPECT_TRUE(qualified.has(ruvia::cache_control_directive::private_));
}

TEST(Ruvia, format_http_vary_cache_key_distinguishes_absent_from_empty_header) {
    const auto vary = ruvia::parse_http_vary("Accept-Language, X-Mode");
    const std::array<ruvia::http_header_view, 1> absent{
        ruvia::http_header_view{"X-Mode", "fast"},
    };
    const std::array<ruvia::http_header_view, 2> empty_value{
        ruvia::http_header_view{"Accept-Language", ""},
        ruvia::http_header_view{"X-Mode", "fast"},
    };
    const std::array<ruvia::http_header_view, 2> ows_only{
        ruvia::http_header_view{"Accept-Language", " \t "},
        ruvia::http_header_view{"X-Mode", "fast"},
    };
    const auto absent_key = ruvia::format_http_vary_cache_key(vary, absent);
    const auto empty_key = ruvia::format_http_vary_cache_key(vary, empty_value);
    const auto ows_key = ruvia::format_http_vary_cache_key(vary, ows_only);
    ASSERT_TRUE(absent_key.has_value());
    ASSERT_TRUE(empty_key.has_value());
    ASSERT_TRUE(ows_key.has_value());
    EXPECT_NE(*absent_key, *empty_key);
    EXPECT_EQ(*empty_key, *ows_key);
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, absent, empty_value));
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, empty_value, ows_only));
}

TEST(RuviaHttpPublicApi, browser_ttl_removal_preserves_shared_and_explicit_expiry_policy) {
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age("public, max-age=30, s-maxage=900, immutable", std::nullopt), "public, s-maxage=900, immutable");
    ruvia::http_response response;
    response.header("Cache-Control", "max-age=30");
    response.header("Expires", "Wed, 21 Oct 2015 07:28:00 GMT");
    ruvia::rewrite_http_response_cache_max_age(response, std::nullopt);
    EXPECT_FALSE(response.header("Cache-Control").has_value());
    EXPECT_TRUE(response.header("Expires").has_value());
}

TEST(RuviaHttpPublicApi, browser_ttl_removal_keeps_zero_shared_lifetime_and_dated_expiry) {
    constexpr std::string_view date = "Wed, 21 Oct 2015 07:28:00 GMT";
    constexpr std::string_view expires = "Wed, 21 Oct 2015 07:29:30 GMT";
    ruvia::http_response response;
    response.header("Date", date);
    response.header("Cache-Control", "max-age=60, s-maxage=0");
    response.header("Expires", expires);

    const auto before = ruvia::parse_cache_control(response);
    EXPECT_EQ(before.max_age(), 60U);
    EXPECT_EQ(before.s_maxage(), 0U);

    ruvia::rewrite_http_response_cache_max_age(response, std::nullopt);

    // RFC 9111 §4.2.1: after removing max-age, a private cache can use
    // Expires - Date, whereas a shared cache still has an explicit zero TTL.
    const auto after = ruvia::parse_cache_control(response);
    EXPECT_EQ(after.max_age(), std::nullopt);
    EXPECT_EQ(after.s_maxage(), 0U);
    EXPECT_EQ(response.header("Date"), date);
    EXPECT_EQ(response.header("Expires"), expires);
}

TEST(RuviaHttpPublicApi, browser_ttl_rewrite_preserves_multiline_shared_policy_and_quoted_directives) {
    constexpr std::string_view expires = "Wed, 21 Oct 2015 07:28:00 GMT";
    constexpr std::string_view replaced = R"(public, extension="a\", max-age=999; b=c,  d", s-maxage=900, Immutable, max-age=0)";
    ruvia::http_response response;
    response.header("Cache-Control", R"(public, extension="a\", max-age=999; b=c,  d")");
    response.header("Age", "60");
    response.header("cache-control", "MAX-AGE=120, s-maxage=900, Immutable", ruvia::http_response_header_mode::append);
    response.header("Expires", expires);

    auto removal = response.headers().clone();
    ruvia::rewrite_http_response_cache_max_age(removal, std::nullopt);
    EXPECT_EQ(removal.header("Cache-Control"), R"(public, extension="a\", max-age=999; b=c,  d", s-maxage=900, Immutable)");
    EXPECT_EQ(removal.header("Expires"), expires);
    EXPECT_EQ(removal.header("Age"), "60");
    EXPECT_EQ(removal.size(), 3U);

    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(response.headers(), 0), replaced);
    ruvia::rewrite_http_response_cache_max_age(response, 0);
    EXPECT_EQ(response.header("Cache-Control"), replaced);
    EXPECT_FALSE(response.header("Expires").has_value());
    EXPECT_EQ(response.header("Age"), "60");
    EXPECT_EQ(response.headers().size(), 2U);
    const auto control = ruvia::parse_cache_control(response.headers());
    EXPECT_EQ(control.max_age(), 0U);
    EXPECT_EQ(control.s_maxage(), 900U);
    EXPECT_TRUE(control.immutable());
}

TEST(RuviaHttpPublicApi, browser_ttl_rewrite_keeps_directive_order_when_output_spills) {
    std::string extension = "extension=\"";
    extension.append(512, 'x');
    extension.append(", max-age=9\"");
    const auto field = "public, max-age=60, " + extension;
    const auto expected = "public, " + extension + ", immutable, max-age=18446744073709551615";
    const auto lifetime = (std::numeric_limits<std::uint64_t>::max)();
    ruvia::http_response response;
    response.header("Cache-Control", field);
    response.header("cache-control", "immutable", ruvia::http_response_header_mode::append);

    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(response.headers(), lifetime), expected);
    ruvia::rewrite_http_response_cache_max_age(response, lifetime);
    EXPECT_EQ(response.header("Cache-Control"), expected);
}

TEST(RuviaHttpPublicApi, browser_ttl_rewrite_keeps_private_immutable_and_must_revalidate_metadata) {
    ruvia::http_response response;
    response.header("Cache-Control", "private, max-age=300, Immutable");
    response.header("cache-control", "Must-Revalidate", ruvia::http_response_header_mode::append);

    const auto before = ruvia::parse_cache_control(response);
    EXPECT_TRUE(before.immutable());
    EXPECT_TRUE(before.must_revalidate());
    EXPECT_EQ(before.max_age(), 300U);

    ruvia::rewrite_http_response_cache_max_age(response, 0);

    const auto after = ruvia::parse_cache_control(response);
    EXPECT_TRUE(after.is_unqualified_private());
    EXPECT_TRUE(after.immutable());
    EXPECT_TRUE(after.must_revalidate());
    EXPECT_FALSE(after.no_cache());
    EXPECT_EQ(after.max_age(), 0U);
}

TEST(RuviaHttpPublicApi, browser_ttl_rewrite_preserves_age_and_stale_windows) {
    constexpr std::time_t origin_time{784111777};
    constexpr auto sent = origin_time + 5;
    constexpr auto received = origin_time + 7;
    ruvia::http_response response;
    response.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
    response.header("Cache-Control", "public, max-age=60, stale-while-revalidate=25");
    response.header("Age", "17");
    response.header("cache-control", "s-maxage=240, stale-if-error=300", ruvia::http_response_header_mode::append);

    ruvia::rewrite_http_response_cache_max_age(response, 22);

    const auto control = ruvia::parse_cache_control(response);
    EXPECT_EQ(control.max_age(), 22U);
    EXPECT_EQ(control.s_maxage(), 240U);
    EXPECT_EQ(control.stale_while_revalidate(), 25U);
    EXPECT_EQ(control.stale_if_error(), 300U);
    EXPECT_EQ(response.header("Age"), "17");
    // RFC 9111 §4.2.3: upstream Age + 2 seconds of response delay + 3
    // seconds of residence reaches the new max-age; Date alone would not.
    EXPECT_EQ(ruvia::compute_http_cache_age(response, sent, received, received + 3), 22U);
}

TEST(RuviaHttpPublicApi, private_field_stripping_preserves_date_based_expiry) {
    constexpr std::time_t origin_time{784111777};
    constexpr auto sent = origin_time + 11;
    constexpr auto received = origin_time + 14;
    constexpr std::string_view date = "Sun, 06 Nov 1994 08:49:37 GMT";
    constexpr std::string_view expires = "Sun, 06 Nov 1994 08:50:07 GMT";
    ruvia::http_response response;
    response.header("Date", date);
    response.header("Expires", expires);
    response.header("Age", "5");
    response.header("Cache-Control", R"(private="Set-Cookie")");
    response.header("Set-Cookie", "sid=123");

    ASSERT_TRUE(ruvia::strip_http_cache_private_headers(response, ruvia::parse_cache_control(response)));
    EXPECT_FALSE(response.header("Set-Cookie").has_value());
    EXPECT_EQ(response.header("Date"), date);
    ASSERT_EQ(response.header("Expires"), expires);
    EXPECT_EQ(response.header("Age"), "5");

    const auto expiry_time = ruvia::parse_http_date(*response.header("Expires"));
    ASSERT_EQ(expiry_time, origin_time + 30);
    const auto lifetime = static_cast<std::uint64_t>(*expiry_time - origin_time);
    // Apparent age at receipt (14 s) wins over upstream Age plus delay (8 s).
    EXPECT_EQ(ruvia::compute_http_cache_age(response, sent, received, *expiry_time - 1), lifetime - 1);
    EXPECT_EQ(ruvia::compute_http_cache_age(response, sent, received, *expiry_time), lifetime);
}

TEST(RuviaHttpPublicApi, private_field_protection_rejects_without_partial_stripping) {
    ruvia::http_response response;
    response.header("X-Secret", "secret");
    response.header("ETag", "\"v1\"");
    const std::array<std::string_view, 1> protected_fields{"etag"};
    const auto control = ruvia::parse_cache_control("private=\"X-Secret, ETag\"");
    EXPECT_FALSE(ruvia::strip_http_cache_private_headers(response, control, protected_fields));
    EXPECT_TRUE(response.header("X-Secret").has_value());
    EXPECT_TRUE(response.header("ETag").has_value());
    EXPECT_TRUE(ruvia::strip_http_cache_private_headers(response, control));
    EXPECT_FALSE(response.header("X-Secret").has_value());
    EXPECT_FALSE(response.header("ETag").has_value());
}

TEST(RuviaHttpPublicApi, cache_freshening_validates_etags_and_content_encoding_before_mutation) {
    ruvia::http_response cached;
    cached.header("ETag", "\"v1\"");
    cached.header("Content-Encoding", "gzip");
    cached.header("Cache-Control", "max-age=30");
    const std::array<ruvia::http_header_view, 2> mismatch{{
        {"ETag", "\"v2\""},
        {"Cache-Control", "max-age=900"},
    }};
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, mismatch));
    EXPECT_EQ(cached.header("Cache-Control"), std::optional<std::string_view>("max-age=30"));
    const std::array<ruvia::http_header_view, 2> different_coding{{
        {"ETag", "\"v1\""},
        {"Content-Encoding", "br"},
    }};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, different_coding), ruvia::http_cache_validator_match::none);
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, different_coding));
    const std::array<ruvia::http_header_view, 3> weak{{
        {"ETag", "W/\"v1\""},
        {"Content-Encoding", "GZip"},
        {"Cache-Control", "max-age=60"},
    }};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, weak), ruvia::http_cache_validator_match::weak);
    EXPECT_TRUE(ruvia::merge_http_304_response_headers(cached, weak));
    EXPECT_EQ(cached.header("Cache-Control"), std::optional<std::string_view>("max-age=60"));
    EXPECT_EQ(cached.header("Content-Encoding"), std::optional<std::string_view>("gzip"));
    cached.header("ETag", "\"v1\"");
    EXPECT_TRUE(ruvia::weaken_http_cache_etag(cached));
    EXPECT_EQ(cached.header("ETag"), std::optional<std::string_view>("W/\"v1\""));
    EXPECT_TRUE(ruvia::weaken_http_cache_etag(cached));
    EXPECT_EQ(cached.header("ETag"), std::optional<std::string_view>("W/\"v1\""));
    const std::array<ruvia::http_header_view, 1> strong{{
        {"ETag", "\"v1\""},
    }};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, strong), ruvia::http_cache_validator_match::none);
}

TEST(RuviaHttpPublicApi, weak_cache_freshening_keeps_multiline_vary_and_updates_content_location) {
    constexpr std::string_view etag = R"(W/"guide-en-v1")";
    ruvia::http_response cached;
    cached.header("ETag", etag);
    cached.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
    cached.header("Vary", "Accept");
    cached.header("Vary", "Accept-Language", ruvia::http_response_header_mode::append);
    cached.header("Content-Location", "/guides/en/previous.txt");
    cached.body("Guide");

    const std::array validation{
        ruvia::http_header_view{"ETag", etag},
        ruvia::http_header_view{"Date", "Sun, 06 Nov 1994 08:51:37 GMT"},
        ruvia::http_header_view{"Vary", "Accept"},
        ruvia::http_header_view{"vary", "Accept-Language"},
        ruvia::http_header_view{"content-location", "/guides/en/current.txt"},
    };
    ASSERT_EQ(ruvia::match_http_cache_validators(cached, validation), ruvia::http_cache_validator_match::weak);
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));

    std::vector<std::string_view> vary_lines;
    for (const auto field : cached.headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Vary")) {
            vary_lines.push_back(field.value());
        }
    }
    EXPECT_EQ(vary_lines, (std::vector<std::string_view>{"Accept", "Accept-Language"}));
    const auto location = ruvia::find_unique_http_header(cached, "Content-Location");
    EXPECT_EQ(location.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(location.value_, "/guides/en/current.txt");
    EXPECT_EQ(cached.body(), "Guide");
}

TEST(RuviaHttpPublicApi, cache_freshening_updates_date_and_etag_without_dropping_omitted_vary) {
    ruvia::http_response cached;
    cached.header("Date", "Wed, 21 Oct 2015 07:27:00 GMT");
    cached.header("ETag", R"("guide-v1")");
    cached.header("Vary", "Accept-Language");
    cached.body("Guide");

    // The origin no longer sends Vary and now identifies equivalent content
    // with a weak validator. The cached response still varies by language.
    const std::array validation{
        ruvia::http_header_view{"Date", "Wed, 21 Oct 2015 07:29:00 GMT"},
        ruvia::http_header_view{"ETag", R"(W/"guide-v1")"},
    };
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));

    const auto date = ruvia::find_unique_http_header(cached, "Date");
    EXPECT_EQ(date.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(date.value_, "Wed, 21 Oct 2015 07:29:00 GMT");
    const auto etag = ruvia::find_unique_http_header(cached, "ETag");
    EXPECT_EQ(etag.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(etag.value_, R"(W/"guide-v1")");
    EXPECT_EQ(cached.body(), "Guide");

    const auto vary = ruvia::parse_http_vary(cached.headers());
    const std::array stored_request{ruvia::http_header_view{"Accept-Language", "en"}};
    const std::array other_request{ruvia::http_header_view{"Accept-Language", "fr"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, stored_request, stored_request));
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, stored_request, other_request));
}

TEST(RuviaHttpPublicApi, cache_freshening_uses_the_validation_response_age) {
    constexpr std::time_t validation_time{784111897};
    for (const bool has_age : {false, true}) {
        SCOPED_TRACE(has_age);
        ruvia::http_response cached;
        cached.header("ETag", "\"v1\"");
        cached.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
        cached.header("Expires", "Sun, 06 Nov 1994 08:50:37 GMT");
        cached.header("Age", "70");
        cached.header("Cache-Control", "max-age=30, s-maxage=60");
        const std::array not_modified{
            ruvia::http_header_view{"ETag", "\"v1\""},
            ruvia::http_header_view{"Date", "Sun, 06 Nov 1994 08:51:37 GMT"},
            ruvia::http_header_view{"Expires", "Sun, 06 Nov 1994 08:55:37 GMT"},
            ruvia::http_header_view{"Cache-Control", "max-age=90"},
            ruvia::http_header_view{"Cache-Control", "s-maxage=240"},
            ruvia::http_header_view{"aGe", "10"},
        };
        const auto validation_headers = std::span(not_modified).first(not_modified.size() - (has_age ? 0U : 1U));
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation_headers));
        EXPECT_EQ(cached.header("Age"), has_age ? std::optional<std::string_view>("10") : std::nullopt);
        EXPECT_EQ(cached.header("Expires"), "Sun, 06 Nov 1994 08:55:37 GMT");
        const auto control = ruvia::parse_cache_control(cached);
        EXPECT_EQ(control.max_age(), 90U);
        EXPECT_EQ(control.s_maxage(), 240U);
        EXPECT_EQ(ruvia::compute_http_cache_age(cached, validation_time - 1, validation_time + 1, validation_time + 3), has_age ? 14U : 4U);
    }
}

TEST(RuviaHttpPublicApi, cache_freshening_uses_epoch_date_and_keeps_stored_freshness_policy) {
    constexpr std::string_view epoch = "Thu, 01 Jan 1970 00:00:00 GMT";
    constexpr std::string_view expires = "Thu, 01 Jan 1970 00:01:00 GMT";
    constexpr std::time_t sent{1};
    constexpr std::time_t received{3};
    for (const bool has_age : {false, true}) {
        SCOPED_TRACE(has_age ? "Age: 0" : "no Age");
        ruvia::http_response cached;
        cached.header("ETag", "W/\"v1\"");
        cached.header("Date", "Wed, 31 Dec 1969 23:58:00 GMT");
        cached.header("Age", "100");
        cached.header("Cache-Control", "public, s-maxage=120");
        cached.header("Expires", expires);
        const std::array validation{
            ruvia::http_header_view{"ETag", "W/\"v1\""},
            ruvia::http_header_view{"Date", epoch},
            ruvia::http_header_view{"Age", "0"},
        };
        const auto headers = std::span(validation).first(validation.size() - (has_age ? 0U : 1U));

        ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, headers));
        EXPECT_EQ(cached.header("Date"), epoch);
        EXPECT_EQ(cached.header("Age"), has_age ? std::optional<std::string_view>("0") : std::nullopt);
        EXPECT_EQ(cached.header("Expires"), expires);
        const auto control = ruvia::parse_cache_control(cached);
        EXPECT_TRUE(control.is_public());
        EXPECT_EQ(control.max_age(), std::nullopt);
        EXPECT_EQ(control.s_maxage(), 120U);
        // Epoch is a genuine Date: apparent age is 3, not the response delay of 2.
        EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, received, received), 3U);
        EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, received, 60), 60U);
    }
}

TEST(RuviaHttpPublicApi, cache_freshening_saturates_large_validation_age_across_the_epoch) {
    constexpr std::string_view near_limit = "18446744073709551608";  // UINT64_MAX - 7
    constexpr auto limit = (std::numeric_limits<std::uint64_t>::max)();
    constexpr std::time_t sent{-2};
    constexpr std::time_t received{1};
    ruvia::http_response cached;
    cached.header("ETag", "\"v1\"");
    cached.header("Age", "70");
    const std::array validation{
        ruvia::http_header_view{"ETag", "\"v1\""},
        ruvia::http_header_view{"Date", "Wed, 31 Dec 1969 23:59:59 GMT"},
        ruvia::http_header_view{"Age", near_limit},
    };

    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
    EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, received, received), limit - 4U);
    EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, received, 4), limit - 1U);
    EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, received, 5), limit);
    EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, received, 6), limit);
    // A slower receipt can also saturate the corrected age before any residence time.
    EXPECT_EQ(ruvia::compute_http_cache_age(cached, sent, 6, 6), limit);
}

TEST(RuviaHttpPublicApi, cache_freshening_replaces_the_entire_cache_control_list) {
    ruvia::http_response cached;
    cached.body("cached representation");
    cached.header("Content-Type", "text/plain");
    cached.header("ETag", "\"v1\"");
    cached.header("Cache-Control", "max-age=30, must-revalidate");
    cached.header("cache-control", "stale-if-error=15", ruvia::http_response_header_mode::append);
    const std::array validation{
        ruvia::http_header_view{"ETag", "\"v1\""},
        ruvia::http_header_view{"Date", "Sun, 06 Nov 1994 08:51:37 GMT"},
        ruvia::http_header_view{"Cache-Control", R"(public, max-age=90, policy="stable, no-transform")"},
        ruvia::http_header_view{"cache-control", "MAX-AGE=900, s-maxage=240, proxy-revalidate"},
    };

    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
    const auto control = ruvia::parse_cache_control(cached);
    EXPECT_EQ(control.max_age(), 90U);
    EXPECT_EQ(control.s_maxage(), 240U);
    EXPECT_TRUE(control.is_public());
    EXPECT_TRUE(control.proxy_revalidate());
    EXPECT_FALSE(control.no_transform());
    EXPECT_FALSE(control.must_revalidate());
    EXPECT_FALSE(control.stale_if_error().has_value());
    EXPECT_EQ(cached.status(), ruvia::http_status::ok);
    EXPECT_EQ(cached.header("Content-Type"), "text/plain");
    EXPECT_EQ(cached.body(), "cached representation");
}

TEST(RuviaHttpPublicApi, cache_freshening_preserves_omitted_date_expires_and_cache_control) {
    ruvia::http_response cached;
    cached.header("ETag", "\"v1\"");
    cached.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
    cached.header("Expires", "Sun, 06 Nov 1994 08:50:37 GMT");
    cached.header("Cache-Control", "max-age=60");
    cached.header("Age", "40");
    const std::array validation{ruvia::http_header_view{"ETag", "\"v1\""}};

    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
    EXPECT_EQ(cached.header("Date"), "Sun, 06 Nov 1994 08:49:37 GMT");
    EXPECT_EQ(cached.header("Expires"), "Sun, 06 Nov 1994 08:50:37 GMT");
    EXPECT_EQ(ruvia::parse_cache_control(cached).max_age(), 60U);
    EXPECT_EQ(cached.header("Age"), std::nullopt);
}

TEST(RuviaHttpPublicApi, cache_freshening_uses_the_first_expires_and_age_values) {
    constexpr std::time_t validation_time{784111897};
    ruvia::http_response cached;
    cached.header("ETag", "\"v1\"");
    cached.header("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
    cached.header("Expires", "Sun, 06 Nov 1994 08:50:37 GMT");
    cached.header("Age", "70");
    std::array validation{
        ruvia::http_header_view{"ETag", "\"v1\""},
        ruvia::http_header_view{"Date", "Sun, 06 Nov 1994 08:51:37 GMT"},
        ruvia::http_header_view{"Expires", "Sun, 06 Nov 1994 08:55:37 GMT"},
        ruvia::http_header_view{"Age", "0010 \t, 100"},
        ruvia::http_header_view{"expires", "Sun, 06 Nov 1994 09:55:37 GMT"},
        ruvia::http_header_view{"age", "200"},
    };

    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
    EXPECT_EQ(cached.header("Date"), "Sun, 06 Nov 1994 08:51:37 GMT");
    EXPECT_EQ(cached.header("Expires"), "Sun, 06 Nov 1994 08:55:37 GMT");
    const auto age = ruvia::find_unique_http_header(cached, "Age");
    EXPECT_EQ(age.status_, ruvia::unique_lookup_status::found);
    EXPECT_EQ(age.value_, "0010");
    EXPECT_EQ(ruvia::compute_http_cache_age(cached, validation_time - 1, validation_time + 1, validation_time + 3), 14U);

    validation[3] = {"Age", "invalid, 100"};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
    EXPECT_EQ(cached.header("Age"), std::nullopt);
}

TEST(RuviaHttpPublicApi, cache_freshening_replaces_multiline_allow_and_accept_ranges_in_order) {
    ruvia::http_response cached;
    cached.header("ETag", "\"v1\"");
    cached.header("Allow", "GET, HEAD, PUT");
    cached.header("Accept-Ranges", "none");
    const std::array validation{
        ruvia::http_header_view{"ETag", "\"v1\""},
        ruvia::http_header_view{"Allow", "GET, HEAD"},
        ruvia::http_header_view{"Accept-Ranges", "bytes"},
        ruvia::http_header_view{"allow", "OPTIONS"},
        ruvia::http_header_view{"accept-ranges", "example-units"},
    };

    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
    std::vector<std::string_view> allowed_methods;
    std::vector<std::string_view> accepted_ranges;
    for (const auto field : cached.headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Allow")) {
            allowed_methods.push_back(field.value());
        } else if (ruvia::http_ascii_equals_ignore_case(field.name(), "Accept-Ranges")) {
            accepted_ranges.push_back(field.value());
        }
    }
    EXPECT_EQ(allowed_methods, (std::vector<std::string_view>{"GET, HEAD", "OPTIONS"}));
    EXPECT_EQ(accepted_ranges, (std::vector<std::string_view>{"bytes", "example-units"}));
}

TEST(RuviaHttpPublicApi, cache_freshening_can_add_an_etag_when_a_strong_last_modified_matches) {
    for (const std::string_view etag : {"\"v1\"", "W/\"v1\""}) {
        SCOPED_TRACE(etag);
        ruvia::http_response cached;
        cached.header("Date", "Wed, 21 Oct 2015 07:26:59 GMT");
        cached.header("Last-Modified", "Wed, 21 Oct 2015 07:26:00 GMT");
        cached.header("Cache-Control", "max-age=60");
        std::array validation{
            ruvia::http_header_view{"Date", "Wed, 21 Oct 2015 07:27:00 GMT"},
            ruvia::http_header_view{"Last-Modified", "Wed, 21 Oct 2015 07:26:00 GMT"},
            ruvia::http_header_view{"ETag", etag},
            ruvia::http_header_view{"Cache-Control", "max-age=300"},
        };

        EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, validation));
        EXPECT_FALSE(cached.header("ETag").has_value());
        EXPECT_EQ(cached.header("Cache-Control"), "max-age=60");

        cached.header("Date", "Wed, 21 Oct 2015 07:27:00 GMT");
        validation[0] = {"Date", "Wed, 21 Oct 2015 07:26:59 GMT"};
        EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, validation));
        EXPECT_FALSE(cached.header("ETag").has_value());
        EXPECT_EQ(cached.header("Cache-Control"), "max-age=60");

        validation[0] = {"Date", "Wed, 21 Oct 2015 07:27:00 GMT"};
        EXPECT_EQ(ruvia::match_http_cache_validators(cached.headers(), validation), ruvia::http_cache_validator_match::strong);
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
        EXPECT_EQ(cached.header("ETag"), etag);
        EXPECT_EQ(cached.header("Cache-Control"), "max-age=300");

        validation[2] = {"ETag", "\"v2\""};
        validation[3] = {"Cache-Control", "max-age=900"};
        EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, validation));
        EXPECT_EQ(cached.header("ETag"), etag);
        EXPECT_EQ(cached.header("Cache-Control"), "max-age=300");
    }
}

TEST(RuviaHttpPublicApi, cache_date_validators_use_exact_match_and_sixty_second_strength) {
    ruvia::http_response cached;
    cached.header("Last-Modified", "Wed, 21 Oct 2015 07:28:00 GMT");
    cached.header("Date", "Wed, 21 Oct 2015 07:28:59 GMT");
    const std::array<ruvia::http_header_view, 1> validated{{
        {"Last-Modified", "Wed, 21 Oct 2015 07:28:00 GMT"},
    }};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, validated), ruvia::http_cache_validator_match::weak);
    cached.header("Date", "Wed, 21 Oct 2015 07:29:00 GMT");
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, validated), ruvia::http_cache_validator_match::strong);
    const std::array<ruvia::http_header_view, 1> changed{{
        {"Last-Modified", "Wed, 21 Oct 2015 07:27:59 GMT"},
    }};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, changed), ruvia::http_cache_validator_match::none);
    const std::array<ruvia::http_header_view, 0> no_validator{};
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, no_validator));
    ruvia::http_response unvalidated;
    EXPECT_TRUE(ruvia::merge_http_304_response_headers(unvalidated, no_validator));
}

TEST(RuviaHttpPublicApi, cache_revalidation_keeps_leap_second_distinct_from_midnight) {
    constexpr std::string_view leap = "Sat, 31 Dec 2016 23:59:60 GMT";
    constexpr std::string_view midnight = "Sun, 01 Jan 2017 00:00:00 GMT";
    for (const auto& [stored, different, same] : std::array<std::array<std::string_view, 3>, 2>{{
             {leap, midnight, "sat dec 31 23:59:60 2016"},
             {midnight, leap, "sun jan  1 00:00:00 2017"},
         }}) {
        ruvia::http_response cached;
        cached.header("Last-Modified", stored);
        cached.header("Date", "Sun, 01 Jan 2017 00:01:00 GMT");
        cached.header("Cache-Control", "max-age=30");
        const std::array different_fields{
            ruvia::http_header_view{"Last-Modified", different},
            ruvia::http_header_view{"Cache-Control", "max-age=120"},
        };
        EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, different_fields));
        EXPECT_EQ(ruvia::parse_cache_control(cached).max_age(), 30U);
        EXPECT_EQ(cached.header("Last-Modified"), stored);

        const std::array same_fields{
            ruvia::http_header_view{"Last-Modified", same},
            ruvia::http_header_view{"Cache-Control", "max-age=120"},
        };
        EXPECT_EQ(ruvia::match_http_cache_validators(cached, same_fields), ruvia::http_cache_validator_match::strong);
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, same_fields));
        EXPECT_EQ(ruvia::parse_cache_control(cached).max_age(), 120U);
    }
}

TEST(RuviaHttpPublicApi, cache_leap_second_counts_toward_validator_strength) {
    using ruvia::http_cache_validator_match;
    ruvia::http_response cached;
    constexpr std::string_view leap = "Sat, 31 Dec 2016 23:59:60 GMT";
    constexpr std::string_view midnight = "Sun, 01 Jan 2017 00:00:00 GMT";
    const std::array leap_validator{ruvia::http_header_view{"Last-Modified", "Sat Dec 31 23:59:60 2016"}};
    const std::array midnight_validator{ruvia::http_header_view{"Last-Modified", midnight}};

    cached.header("Last-Modified", leap);
    cached.header("Date", "Sun, 01 Jan 2017 00:00:58 GMT");
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, leap_validator), http_cache_validator_match::weak);
    cached.header("Date", "Sun, 01 Jan 2017 00:00:59 GMT");
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, leap_validator), http_cache_validator_match::strong);
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, midnight_validator), http_cache_validator_match::none);

    cached.header("Last-Modified", midnight);
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, midnight_validator), http_cache_validator_match::weak);
    cached.header("Date", "Sun, 01 Jan 2017 00:01:00 GMT");
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, midnight_validator), http_cache_validator_match::strong);
}

TEST(RuviaHttpPublicApi, cache_etag_weakening_accepts_field_boundary_whitespace) {
    std::vector<ruvia::http_header> cached{{"ETag", "\t\"v1\"\t "}};
    const std::array validating{ruvia::http_header_view{"ETag", "\"v1\""}};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, validating), ruvia::http_cache_validator_match::strong);
    ASSERT_TRUE(ruvia::weaken_http_cache_etag(cached));
    EXPECT_EQ(ruvia::find_unique_http_header(cached, "ETag").value_, "W/\"v1\"");
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, validating), ruvia::http_cache_validator_match::none);
}

TEST(RuviaHttpPublicApi, cache_validators_compare_multiline_coding_stacks_without_reordering) {
    const std::array<ruvia::http_header_view, 3> cached{{
        {"ETag", "\"v1\""},
        {"Content-Encoding", "gzip"},
        {"Content-Encoding", "br"},
    }};
    const std::array<ruvia::http_header_view, 2> same{{
        {"ETag", "\"v1\""},
        {"Content-Encoding", "x-gzip, BR"},
    }};
    const std::array<ruvia::http_header_view, 2> reordered{{
        {"ETag", "\"v1\""},
        {"Content-Encoding", "br, gzip"},
    }};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, same), ruvia::http_cache_validator_match::strong);
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, reordered), ruvia::http_cache_validator_match::none);
    std::vector<ruvia::http_header> repeated;
    repeated.emplace_back("ETag", "\"v1\"");
    repeated.emplace_back("ETag", "\"v1\"");
    EXPECT_FALSE(ruvia::weaken_http_cache_etag(repeated));
    EXPECT_EQ(repeated[0].value(), "\"v1\"");
    EXPECT_EQ(repeated[1].value(), "\"v1\"");
    EXPECT_EQ(ruvia::match_http_cache_validators(repeated, same), ruvia::http_cache_validator_match::none);
}

TEST(RuviaHttpPublicApi, cache_revalidation_checks_validators_after_the_last_coding) {
    const std::array cached{
        ruvia::http_header_view{"Content-Encoding", "gzip, br"},
        ruvia::http_header_view{"ETag", R"("stored")"},
    };
    std::array validation{
        ruvia::http_header_view{"ETag", R"("stored")"},
        ruvia::http_header_view{"Content-Encoding", " , x-gzip,"},
        ruvia::http_header_view{"Content-Encoding", "br"},
        ruvia::http_header_view{"etag", R"("other")"},
    };
    using match = ruvia::http_cache_validator_match;
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, std::span(validation).first(1)), match::strong);
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, std::span(validation).first(3)), match::strong);
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, validation), match::none);
    validation[3] = {"Content-Encoding", "bad token"};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, validation), match::none);
    validation[1] = {"Content-Encoding", ""};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, std::span(validation).first(2)), match::none);
}

TEST(RuviaHttpPublicApi, cache_revalidation_accepts_legacy_compress_aliases_without_reordering) {
    constexpr std::array<std::string_view, 2> codings{"compress, br", "X-Compress, br"};
    for (std::size_t i = 0; i < codings.size(); ++i) {
        SCOPED_TRACE(codings[i]);
        ruvia::http_response cached;
        cached.header("ETag", "\"legacy-v1\"");
        cached.header("Content-Encoding", codings[i]);
        cached.header("Cache-Control", "max-age=30");
        const std::array validation{
            ruvia::http_header_view{"ETag", "\"legacy-v1\""},
            ruvia::http_header_view{"Content-Encoding", codings[1 - i]},
            ruvia::http_header_view{"Cache-Control", "max-age=120"},
        };
        EXPECT_EQ(ruvia::match_http_cache_validators(cached, validation), ruvia::http_cache_validator_match::strong);
        EXPECT_TRUE(ruvia::merge_http_304_response_headers(cached, validation));
        EXPECT_EQ(ruvia::parse_cache_control(cached).max_age(), 120U);
        EXPECT_EQ(cached.header("Content-Encoding"), codings[i]);
        const std::array reordered{
            ruvia::http_header_view{"ETag", "\"legacy-v1\""},
            ruvia::http_header_view{"Content-Encoding", "br, x-compress"},
        };
        EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, reordered));
    }
}

namespace {

template <typename vary_type>
concept http_vary_allows_rvalue_field_names = requires(vary_type spec) { std::move(spec).field_names(); };

}  // namespace

TEST(RuviaHttpPublicApi, vary_spec_take_field_names_moves_without_copy_and_resets) {
    static_assert(!http_vary_allows_rvalue_field_names<ruvia::http_vary_spec>);
    auto vary = ruvia::parse_http_vary("Accept-Encoding, User-Agent");
    ASSERT_FALSE(vary.empty());
    const auto* const names_ptr = vary.field_names().data();
    const auto taken = std::move(vary).take_field_names();
    EXPECT_EQ(taken.data(), names_ptr);
    EXPECT_EQ(taken.size(), std::size_t{2});
    EXPECT_TRUE(vary.empty());
}

TEST(RuviaHttpPublicApi, targeted_cache_control_rejects_excessive_members_or_parameters) {
    std::string many_members;
    for (std::size_t i = 0; i < 257; ++i) {
        if (i != 0) {
            many_members.append(", ");
        }
        many_members.append("k").append(std::to_string(i));
    }
    EXPECT_FALSE(ruvia::parse_targeted_cache_control(many_members).has_value());

    std::string many_params = "max-age=60";
    for (std::size_t i = 0; i < 65; ++i) {
        many_params.append(";p").append(std::to_string(i)).append("=1");
    }
    EXPECT_FALSE(ruvia::parse_targeted_cache_control(many_params).has_value());
}

TEST(RuviaHttpPublicApi, targeted_cache_control_rejects_leading_tab_and_falls_back_to_cache_control) {
    EXPECT_FALSE(ruvia::parse_targeted_cache_control("\tmax-age=600").has_value());
    EXPECT_TRUE(ruvia::parse_targeted_cache_control(" max-age=600").has_value());

    const std::array headers{
        ruvia::http_header_view{"CDN-Cache-Control", "\tmax-age=600, public"},
        ruvia::http_header_view{"Cache-Control", "private, no-store"},
    };
    const std::array targets{ruvia::borrowed_text{"CDN-Cache-Control"}};
    const auto resolved = ruvia::resolve_targeted_cache_control(headers, targets);
    EXPECT_FALSE(resolved.targeted_);
    EXPECT_TRUE(resolved.control_.no_store());
    EXPECT_TRUE(resolved.control_.is_private());
}
