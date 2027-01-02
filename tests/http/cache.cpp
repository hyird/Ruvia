#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace {

using ruvia::cache_control_directive;
using ruvia::http_cache_validator_match;
using ruvia::http_header;
using ruvia::http_header_view;
using ruvia::http_response;
using ruvia::http_response_header_mode;

constexpr std::time_t kOriginTime{784111777};
constexpr std::string_view kOriginDate = "Sun, 06 Nov 1994 08:49:37 GMT";
constexpr auto kMaxU64 = (std::numeric_limits<std::uint64_t>::max)();

template <typename vary_type>
concept http_vary_allows_rvalue_field_names = requires(vary_type spec) { std::move(spec).field_names(); };

http_response make_resp(std::initializer_list<http_header_view> headers, std::string_view body = {}) {
    http_response resp;
    for (const auto& h : headers) {
        if (resp.header(h.name()).has_value()) {
            resp.header(h.name(), h.value(), http_response_header_mode::append);
        } else {
            resp.header(h.name(), h.value());
        }
    }
    if (!body.empty()) {
        resp.body(body);
    }
    return resp;
}

std::vector<std::string_view> collect_values(const http_response& resp, std::string_view name) {
    std::vector<std::string_view> out;
    for (const auto field : resp.headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), name)) {
            out.push_back(field.value());
        }
    }
    return out;
}

std::uint64_t age_of(std::initializer_list<http_header_view> headers, std::time_t sent, std::time_t recv, std::time_t now) {
    return ruvia::compute_http_cache_age(std::span<const http_header_view>(headers.begin(), headers.size()), sent, recv, now);
}

bool merge_304(http_response& cached, std::initializer_list<http_header_view> validation) {
    return ruvia::merge_http_304_response_headers(cached, std::span<const http_header_view>(validation.begin(), validation.size()));
}

http_cache_validator_match match_validators(const http_response& cached, std::initializer_list<http_header_view> validation) {
    return ruvia::match_http_cache_validators(cached, std::span<const http_header_view>(validation.begin(), validation.size()));
}

}  // namespace

TEST(RuviaHttpPublicApi, cache_age_parsing_and_rfc9111_freshness_calculation) {
    EXPECT_EQ(ruvia::parse_http_age(" \t12 \t, 99"), 12U);
    EXPECT_EQ(ruvia::parse_http_age("18446744073709551616, 1"), kMaxU64);
    for (const std::string_view bad : {", 99", "invalid, 99", "\"12\", 99", "12 3, 99"}) {
        EXPECT_EQ(ruvia::parse_http_age(bad), std::nullopt) << bad;
    }
    for (const auto& [first, expected] : {std::pair<std::string_view, std::uint64_t>{"12, 99", 17}, {"", 5}, {"bad, 12", 5}}) {
        EXPECT_EQ(age_of({{"aGe", first}, {"Age", "99"}}, 100, 102, 105), expected) << first;
    }
    EXPECT_EQ(ruvia::compute_http_cache_age({.date_value_ = 1000, .age_value_ = 10, .request_time_ = 1005, .response_time_ = 1008, .now_ = 1020}), 25U);

    // Mixed-case HTTP dates & invalid timezone rejection.
    for (const auto& [date, expected] : {std::pair<std::string_view, std::uint64_t>{"sun, 06 nOv 1994 08:49:37 gmt", 19}, {"6 nov 1994 08:49:37 gmt", 19}, {"SUN NOV  6 08:49:37 1994", 19}, {"Sun, 06 Nov 1994 08:49:37 PST", 10}}) {
        EXPECT_EQ(age_of({{"Date", date}, {"Age", "5"}}, kOriginTime + 14, kOriginTime + 15, kOriginTime + 19), expected) << date;
    }

    for (const auto date : {"Sun, 06 Nov 1994 08:49:37 UTC", "Sun, 06 Nov 1994 08:49:37ut", "Sun, 06 Nov 1994 08:49:37 UtC"}) {
        EXPECT_EQ(age_of({{"Date", date}, {"Age", "5"}}, kOriginTime + 14, kOriginTime + 15, kOriginTime + 19), 10U) << date;
    }
    EXPECT_EQ(age_of({{"Date", "Sun, 06 Nov 1994 08:49:37 +0000"}}, kOriginTime + 15, kOriginTime + 15, kOriginTime + 19), 19U);

    // A later Date must not be hidden by an intervening Age or an invalid first Date.
    for (const auto first : {kOriginDate, std::string_view{"Wed, 31 Dec 1969 23:59:52 GMT"}, std::string_view{"invalid"}, std::string_view{}}) {
        EXPECT_EQ(age_of({{"Date", first}, {"Age", "5"}, {"dAtE", kOriginDate}}, kOriginTime, kOriginTime, kOriginTime), kMaxU64);
        EXPECT_EQ(age_of({{"Age", "5"}, {"Date", kOriginDate}, {"Date", first}}, kOriginTime, kOriginTime, kOriginTime), kMaxU64);
    }

    // Leap-second dates stay distinct from midnight (IMF-fixdate & asctime).
    constexpr std::time_t midnight{1'483'228'800};
    for (const auto date : {"Sat, 31 Dec 2016 23:59:60 GMT", "Sat Dec 31 23:59:60 2016"}) {
        SCOPED_TRACE(date);
        EXPECT_EQ(age_of({{"Date", date}}, midnight - 1, midnight - 1, midnight - 1), 0U);
        EXPECT_EQ(age_of({{"Date", date}}, midnight, midnight, midnight), 1U);
        EXPECT_EQ(age_of({{"Date", date}}, midnight + 1, midnight + 1, midnight + 3), 4U);
        EXPECT_EQ(age_of({{"Date", date}, {"Age", "8"}}, midnight - 1, midnight, midnight + 3), 12U);
        EXPECT_EQ(age_of({{"Date", date}, {"Age", "18446744073709551615"}}, midnight - 1, midnight, midnight + 3), kMaxU64);
    }

    // Response delay & residence without Date; pre-epoch Date across epoch; backward clocks.
    constexpr auto recv = kOriginTime + 3;
    EXPECT_TRUE(age_of({{"Age", "11"}}, kOriginTime, recv, recv) == 14U && age_of({{"Age", "11"}}, kOriginTime, recv, recv + 4) == 18U);
    EXPECT_TRUE(age_of({}, kOriginTime, recv, recv) == 3U && age_of({}, kOriginTime, recv, recv + 4) == 7U);
    EXPECT_TRUE(age_of({{"Age", "3"}, {"Date", "Wed, 31 Dec 1969 23:59:52 GMT"}}, -3, -1, -1) == 7U && age_of({{"Age", "3"}, {"Date", "Wed, 31 Dec 1969 23:59:52 GMT"}}, -3, -1, 4) == 12U && age_of({{"Age", "3"}}, -3, -1, 4) == 10U);
    EXPECT_TRUE(age_of({{"Date", "Sun, 06 Nov 1994 08:49:42 GMT"}, {"Age", "11"}}, kOriginTime + 2, kOriginTime, kOriginTime + 4) == 15U && age_of({{"Date", "Sun, 06 Nov 1994 08:49:42 GMT"}, {"Age", "11"}}, kOriginTime - 2, kOriginTime, kOriginTime - 4) == 13U);

    // Reaching max-age despite future origin clock skew.
    const auto skewed = make_resp({{"Date", "Sun, 06 Nov 1994 08:49:42 GMT"}, {"Age", "11"}, {"Cache-Control", "max-age=20"}});
    const auto lifetime = ruvia::parse_cache_control(skewed).max_age();
    ASSERT_EQ(lifetime, 20U);
    EXPECT_EQ(ruvia::compute_http_cache_age(skewed, kOriginTime - 3, kOriginTime, kOriginTime), 14U);
    EXPECT_EQ(ruvia::compute_http_cache_age(skewed, kOriginTime - 3, kOriginTime, kOriginTime + 5), *lifetime - 1U);
    EXPECT_EQ(ruvia::compute_http_cache_age(skewed, kOriginTime - 3, kOriginTime, kOriginTime + 6), *lifetime);

    // Reaching Expires lifetime without Age header (dated vs undated receipt reference).
    constexpr std::string_view expires_str = "Sun, 06 Nov 1994 08:50:07 GMT";
    const auto exp_t = ruvia::parse_http_date(expires_str), date_t = ruvia::parse_http_date(kOriginDate);
    ASSERT_TRUE(exp_t.has_value() && date_t.has_value());
    constexpr std::time_t sent_exp{784111784}, recv_exp{sent_exp + 3};
    const auto dated_lt = static_cast<std::uint64_t>(*exp_t - *date_t), undated_lt = static_cast<std::uint64_t>(*exp_t - recv_exp);
    ASSERT_EQ(std::pair(dated_lt, undated_lt), std::pair(std::uint64_t{30}, std::uint64_t{20}));
    EXPECT_TRUE(age_of({{"Expires", expires_str}, {"Date", kOriginDate}}, sent_exp, recv_exp, recv_exp + 19) < dated_lt && age_of({{"Expires", expires_str}, {"Date", kOriginDate}}, sent_exp, recv_exp, recv_exp + 20) == dated_lt && age_of({{"Expires", expires_str}, {"Date", kOriginDate}}, sent_exp, recv_exp, recv_exp + 21) > dated_lt);
    EXPECT_TRUE(age_of({{"Expires", expires_str}}, sent_exp, recv_exp, recv_exp + 16) < undated_lt && age_of({{"Expires", expires_str}}, sent_exp, recv_exp, recv_exp + 17) == undated_lt && age_of({{"Expires", expires_str}}, sent_exp, recv_exp, recv_exp + 18) > undated_lt);
}

TEST(RuviaHttpPublicApi, cache_control_generation_checks_directive_arguments_by_direction) {
    for (const auto value : {"", "max-age=000, no-store", "max-age=18446744073709551616", R"(Ext="a,b\"c", flag, test=ok)", "stale-if-error=10"}) {
        SCOPED_TRACE(value);
        EXPECT_TRUE(ruvia::is_valid_http_request_application_field("Cache-Control", value));
        EXPECT_TRUE(ruvia::is_valid_http_response_field("cache-control", value));
    }
    for (const auto value : {"MAX-AGE", "max-age=", "max-age=-1", R"(max-age="60")", "no-store=yes", "no-transform=1", "stale-if-error=bad", "a,,b", ",a", "a,", "x =a", "x= a", "x=a=b", "x=\"open", "bad name"}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(ruvia::is_valid_http_request_application_field("cache-control", value));
        EXPECT_FALSE(ruvia::is_valid_http_response_field("CACHE-CONTROL", value));
    }

    EXPECT_TRUE(ruvia::is_valid_http_request_application_field("Cache-Control", "max-stale, min-fresh=01, only-if-cached"));
    for (const auto value : {"no-cache=ETag", "only-if-cached=0", "min-fresh", R"(max-stale="1")", "max-stale="}) {
        EXPECT_FALSE(ruvia::is_valid_http_request_application_field("Cache-Control", value)) << value;
    }
    EXPECT_TRUE(ruvia::is_valid_http_response_field("Cache-Control", R"(s-maxage=60, private="Set-Cookie\, X-\Key", no-cache="ETag")"));
    EXPECT_FALSE(ruvia::is_valid_http_response_field("Cache-Control", "private=Set-Cookie"));
    EXPECT_FALSE(ruvia::is_valid_http_response_field("Cache-Control", "no-cache=ETag"));
    for (const auto value : {"s-maxage=1.5", R"(S-MAXAGE="3")", "public=1", "immutable=true", "must-understand=yes", "stale-while-revalidate", R"(private="X, ,Y")", R"(no-cache="Bad Name")", R"(private="X,")"}) {
        EXPECT_FALSE(ruvia::is_valid_http_response_field("Cache-Control", value)) << value;
    }
}

TEST(RuviaHttpPublicApi, generated_cache_directives_cannot_switch_message_direction) {
    for (const auto value : {"max-stale", "max-stale=5", "min-fresh=10", "only-if-cached"}) {
        SCOPED_TRACE(value);
        EXPECT_TRUE(ruvia::is_valid_http_request_application_field("Cache-Control", value));
        EXPECT_FALSE(ruvia::is_valid_http_response_field("Cache-Control", value));
        EXPECT_FALSE(ruvia::is_valid_http_response_field("CDN-Cache-Control", value));
    }
    for (const auto value : {"private", "public", "immutable", "s-maxage=5", "stale-while-revalidate=10", "must-revalidate", "must-understand", "proxy-revalidate"}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(ruvia::is_valid_http_request_application_field("Cache-Control", value));
        EXPECT_TRUE(ruvia::is_valid_http_response_field("Cache-Control", value));
        EXPECT_TRUE(ruvia::is_valid_http_response_field("CDN-Cache-Control", value));
    }
}

TEST(Ruvia, parse_cache_control_directives_quotes_whitespace_and_duplicates) {
    const auto full = ruvia::parse_cache_control("public, max-age=120, s-maxage=300, stale-while-revalidate=30, stale-if-error=600, must-revalidate, immutable");
    EXPECT_TRUE(full.is_public() && full.must_revalidate() && full.immutable() && !full.has(cache_control_directive::no_store));
    EXPECT_FALSE(full.has(static_cast<cache_control_directive>(static_cast<std::uint16_t>(cache_control_directive::public_) | static_cast<std::uint16_t>(cache_control_directive::immutable))));
    EXPECT_EQ(std::tuple(full.max_age(), full.s_maxage(), full.stale_while_revalidate(), full.stale_if_error()), std::tuple(std::optional<std::uint64_t>{120}, std::optional<std::uint64_t>{300}, std::optional<std::uint64_t>{30}, std::optional<std::uint64_t>{600}));

    // Independent immutable vs must-revalidate; request directives & invalid arguments.
    const auto imm = ruvia::parse_cache_control("max-age=300, Immutable, immutable");
    EXPECT_TRUE(imm.immutable() && !imm.must_revalidate() && imm.max_age() == 300U);
    EXPECT_TRUE(ruvia::parse_cache_control("Immutable=0").immutable());
    const auto quoted_imm = ruvia::parse_cache_control(R"(immutable="ignored, no-store")");
    EXPECT_TRUE(quoted_imm.immutable() && !quoted_imm.no_store());
    const auto mr = ruvia::parse_cache_control("MuSt-ReVaLiDaTe");
    EXPECT_TRUE(!mr.immutable() && mr.must_revalidate() && !mr.no_cache() && !mr.max_age().has_value());

    const auto req = ruvia::parse_cache_control("only-if-cached, max-age=0, min-fresh=15, max-stale=30");
    EXPECT_TRUE(req.only_if_cached() && !req.max_stale_any() && req.max_age() == 0U && req.min_fresh() == 15U && req.max_stale() == 30U);
    const auto any_stale = ruvia::parse_cache_control("max-stale");
    EXPECT_TRUE(any_stale.max_stale_any() && !any_stale.max_stale().has_value());
    const auto bad_req = ruvia::parse_cache_control("only-if-cached=yes, min-fresh=bad, max-stale=bad");
    EXPECT_TRUE(!bad_req.only_if_cached() && !bad_req.min_fresh() && !bad_req.max_stale() && !bad_req.max_stale_any());

    // First-occurrence precedence (request & response), invalid first cannot be repaired, and take_control() reset.
    ruvia::cache_control_field_parser parser;
    parser.update("min-fresh=5, max-stale=10");
    parser.update("min-fresh=50, max-stale");
    EXPECT_TRUE(parser.control().min_fresh() == 5U && parser.control().max_stale() == 10U && !parser.control().max_stale_any());

    (void)std::move(parser).take_control();
    parser.update("only-if-cached, max-age=120, min-fresh=15, max-stale");
    const auto r1 = std::move(parser).take_control();
    EXPECT_TRUE(r1.only_if_cached() && r1.max_stale_any());
    parser.update("max-age=60, min-fresh=5");
    parser.update("max-stale=10");
    const auto r2 = std::move(parser).take_control();
    EXPECT_TRUE(r2.max_age() == 60U && r2.min_fresh() == 5U && r2.max_stale() == 10U && !r2.only_if_cached() && !r2.max_stale_any());

    parser.update("public, max-age=90, s-maxage=180, stale-while-revalidate=15, stale-if-error=120");
    EXPECT_TRUE(std::move(parser).take_control().is_public());
    parser.update("max-age=70, s-maxage=140, stale-while-revalidate=25, stale-if-error=60");
    const auto s2 = std::move(parser).take_control();
    EXPECT_TRUE(s2.max_age() == 70U && s2.s_maxage() == 140U && s2.stale_while_revalidate() == 25U && s2.stale_if_error() == 60U && !s2.is_public());

    parser.update("public, max-age=invalid, s-maxage=120");
    parser.update(R"(extension="a, no-transform, b", no-transform, max-age=3600, s-maxage=7200)");
    const auto comb = std::move(parser).take_control();
    EXPECT_TRUE(comb.is_public() && comb.no_transform() && !comb.max_age() && comb.s_maxage() == 120U);
    parser.update("max-age=90");
    EXPECT_EQ(std::move(parser).take_control().max_age(), 90U);

    const auto dup = ruvia::parse_cache_control("max-age=60, MAX-AGE=3600, s-maxage=120, s-maxage=7200, stale-while-revalidate=30, stale-while-revalidate=300, stale-if-error=45, stale-if-error=450");
    EXPECT_EQ(std::tuple(dup.max_age(), dup.s_maxage(), dup.stale_while_revalidate(), dup.stale_if_error()), std::tuple(std::optional<std::uint64_t>{60}, std::optional<std::uint64_t>{120}, std::optional<std::uint64_t>{30}, std::optional<std::uint64_t>{45}));
    const auto bad_first = ruvia::parse_cache_control("max-age=invalid, max-age=3600, s-maxage=, s-maxage=7200");
    EXPECT_TRUE(!bad_first.max_age() && !bad_first.s_maxage());

    parser.update("max-age =60, s-maxage\t=120, min-fresh =5, max-stale =30, stale-while-revalidate =15, stale-if-error =45, MAX-AGE=600");
    parser.update("s-maxage=900, min-fresh=10, max-stale, stale-while-revalidate=300, stale-if-error=600, public");
    const auto malformed_first = std::move(parser).take_control();
    EXPECT_TRUE(malformed_first.is_public());
    EXPECT_FALSE(malformed_first.max_age() || malformed_first.s_maxage() || malformed_first.min_fresh() || malformed_first.max_stale() || malformed_first.max_stale_any() || malformed_first.stale_while_revalidate() || malformed_first.stale_if_error());

    // Quoted-pairs in delta-seconds & overflow saturation.
    const auto qp = ruvia::parse_cache_control(R"(max-age="6\0", s-maxage="1\20", stale-while-revalidate="\30", stale-if-error="4\5")");
    EXPECT_EQ(std::tuple(qp.max_age(), qp.s_maxage(), qp.stale_while_revalidate(), qp.stale_if_error()), std::tuple(std::optional<std::uint64_t>{60}, std::optional<std::uint64_t>{120}, std::optional<std::uint64_t>{30}, std::optional<std::uint64_t>{45}));
    const auto ovf = ruvia::parse_cache_control(R"(max-age=184467440737095516150, s-maxage="184467440737095516150")");
    EXPECT_TRUE(ovf.max_age() == kMaxU64 && ovf.s_maxage() == kMaxU64);

    // Whitespace around '=', fail-closed restrictive directives, OWS framing, bare-directive args, and quoted extensions.
    const auto ws = ruvia::parse_cache_control("max-age =60, s-maxage= 120, stale-while-revalidate = 30, stale-if-error=\t45, no-cache =\"Set-Cookie\", private = auth, no-cache= \"ETag\", private= auth");
    EXPECT_TRUE(!ws.max_age() && !ws.s_maxage() && !ws.stale_while_revalidate() && !ws.stale_if_error() && ws.is_unqualified_no_cache() && ws.is_unqualified_private());
    const auto malf = ruvia::parse_cache_control("private=, no-cache=, no-store=1");
    EXPECT_TRUE(malf.is_unqualified_private() && malf.is_unqualified_no_cache() && malf.no_store());
    const auto sep = ruvia::parse_cache_control(" max-age=60 \t,\t no-store ");
    EXPECT_TRUE(sep.max_age() == 60U && sep.no_store());

    const auto bare = ruvia::parse_cache_control("public=ignored, no-store=ignored, must-revalidate=x, proxy-revalidate=\"x\", no-transform=ignored, immutable=");
    EXPECT_TRUE(!bare.is_public() && bare.no_store() && !bare.must_revalidate() && !bare.proxy_revalidate() && !bare.no_transform() && !bare.immutable());
    const auto qual = ruvia::parse_cache_control("no-cache=\"Set-Cookie\", private=\"Authorization\"");
    EXPECT_TRUE(qual.no_cache() && qual.is_private());

    const auto ext_q = ruvia::parse_cache_control("extension=\"a, public, max-age=999, b\", private");
    EXPECT_TRUE(!ext_q.is_public() && !ext_q.max_age() && ext_q.is_private());
    const auto ext_esc = ruvia::parse_cache_control("extension=\"a\\\", no-store, b\", immutable");
    EXPECT_TRUE(!ext_esc.no_store() && ext_esc.immutable());
    const auto ext_unterm = ruvia::parse_cache_control("extension=\"a, public, max-age=3600");
    EXPECT_TRUE(!ext_unterm.is_public() && !ext_unterm.max_age());

    // no-transform bare & quote-aware + header span helper.
    EXPECT_TRUE(ruvia::parse_cache_control("NO-TRANSFORM").no_transform());
    EXPECT_FALSE(ruvia::parse_cache_control(R"(extension="a, no-transform, b")").no_transform());
    EXPECT_FALSE(ruvia::parse_cache_control("no-transform=ignored").no_transform());
    const std::array nt_hdrs{http_header_view{"Cache-Control", R"(extension="a, no-transform, b")"}, http_header_view{"X-Test", "no-transform"}, http_header_view{"cache-control", "no-transform=ignored"}, http_header_view{"CACHE-CONTROL", "max-age=60, No-Transform"}};
    EXPECT_FALSE(ruvia::has_http_cache_no_transform(std::span(nt_hdrs).first(3)));
    EXPECT_TRUE(ruvia::has_http_cache_no_transform(nt_hdrs));
}

TEST(RuviaHttpPublicApi, cache_control_combines_quoted_values_before_parsing_and_rewriting) {
    const std::array lines{http_header_view{"Cache-Control", R"(public, ext="a)"}, http_header_view{"X-Other", "ignored"}, http_header_view{"cache-control", R"(no-transform, max-age=900, no-store, b\")"}, http_header_view{"CACHE-CONTROL", R"(c", max-age=30, must-revalidate)"}};
    const auto cc = ruvia::parse_cache_control(lines);
    EXPECT_TRUE(cc.is_public() && cc.must_revalidate());
    EXPECT_FALSE(cc.no_store() || cc.no_transform() || ruvia::has_http_cache_no_transform(lines));
    EXPECT_EQ(cc.max_age(), 30U);
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(lines, 45), R"(public, ext="a, no-transform, max-age=900, no-store, b\", c", must-revalidate, max-age=45)");

    const std::array restricted{http_header_view{"Cache-Control", "private=\"Set-Cookie\\"}, http_header_view{"Cache-Control", R"(X-\Secret", no-cache="ETag)"}, http_header_view{"Cache-Control", R"(X-Refresh", no-transform, no-store)"}};
    const auto policy = ruvia::parse_cache_control(restricted);
    EXPECT_TRUE(policy.has_private_field("set-cookie") && policy.has_private_field("x-secret"));
    EXPECT_TRUE(policy.has_no_cache_field("ETag") && policy.has_no_cache_field("X-Refresh"));
    EXPECT_TRUE(policy.no_store() && policy.no_transform() && ruvia::has_http_cache_no_transform(restricted));

    ruvia::cache_control_field_parser parser;
    parser.update(R"(no-cache="ETag)");
    EXPECT_TRUE(parser.control().is_unqualified_no_cache());
    parser.update(R"(bad name", immutable="a)");
    parser.update(R"(b", max-age=5)");
    EXPECT_TRUE(parser.control().is_unqualified_no_cache() && parser.control().immutable());
    EXPECT_EQ(parser.control().max_age(), 5U);
}

TEST(RuviaHttpPublicApi, cache_control_reports_must_understand_without_overriding_no_store) {
    const auto cc = ruvia::parse_cache_control("MuSt-UnDeRsTaNd, no-store");
    EXPECT_TRUE(cc.must_understand() && cc.no_store());
    EXPECT_FALSE(ruvia::parse_cache_control("must-understand=1").must_understand());
    const auto targeted = ruvia::parse_targeted_cache_control("must-understand=?1, no-store");
    ASSERT_TRUE(targeted);
    EXPECT_TRUE(targeted->must_understand() && targeted->no_store());
}

TEST(RuviaHttpPublicApi, cache_control_qualified_private_and_no_cache_stripping) {
    const auto fp = ruvia::parse_cache_control("public, max-age=120, private=\"Set-Cookie, X-User-Secret\", no-cache=\"X-Auth-State\"");
    EXPECT_TRUE(fp.is_private() && !fp.is_unqualified_private() && fp.is_field_qualified_private());
    EXPECT_EQ(fp.private_field_count(), 2U);
    EXPECT_TRUE(fp.has_private_field("set-cookie") && fp.has_private_field("X-USER-SECRET") && !fp.has_private_field("Content-Type"));
    EXPECT_TRUE(fp.no_cache() && !fp.is_unqualified_no_cache() && fp.is_field_qualified_no_cache());
    EXPECT_EQ(fp.no_cache_field_count(), 1U);
    EXPECT_TRUE(fp.has_no_cache_field("x-auth-state"));

    std::vector<http_header> strip_hdrs{{"Content-Type", "application/json"}, {"Set-Cookie", "sid=123"}, {"X-User-Secret", "top-secret"}, {"X-Public", "kept"}};
    EXPECT_TRUE(ruvia::strip_http_cache_private_headers(strip_hdrs, fp));
    ASSERT_EQ(strip_hdrs.size(), 2U);
    EXPECT_EQ(std::pair(strip_hdrs[0].name(), strip_hdrs[1].name()), std::pair(std::string_view("Content-Type"), std::string_view("X-Public")));

    const auto unqual = ruvia::parse_cache_control("private=\"Set-Cookie\", private");
    EXPECT_TRUE(unqual.is_unqualified_private() && !unqual.is_field_qualified_private());
    EXPECT_FALSE(ruvia::strip_http_cache_private_headers(strip_hdrs, unqual));

    // Qualified no-cache counts decoded field names (not whitespace) & handles quoted-pairs.
    const auto qualified_nc = std::string(R"(no-cache="X-Refresh, )") + std::string(300, ' ') + R"(X-\Related")";
    const std::array nc_cc{http_header_view{"Cache-Control", "max-age=60"}, http_header_view{"cache-control", qualified_nc}};
    auto nc_resp = make_resp({{"X-Refresh", "stale"}, {"X-Related", "stale"}, {"X-Keep", "current"}});
    ASSERT_TRUE(ruvia::strip_http_cache_no_cache_headers(nc_resp, ruvia::parse_cache_control(nc_cc)));
    EXPECT_TRUE(!nc_resp.header("X-Refresh") && !nc_resp.header("X-Related") && nc_resp.header("X-Keep") == "current");

    // Qualified no-cache reuse preserves representation and validator.
    auto reused = make_resp({{"Date", kOriginDate}, {"X-Refresh", "initial"}, {"ETag", R"("fr-v1")"}, {"X-Related", "/guide"}, {"Content-Language", "fr"}, {"Cache-Control", R"(max-age=60, no-cache="x-refresh, X-RELATED")"}}, "Bonjour");
    ASSERT_TRUE(ruvia::strip_http_cache_no_cache_headers(reused, ruvia::parse_cache_control(reused)));
    EXPECT_TRUE(!reused.header("X-Refresh") && !reused.header("X-Related") && reused.header("Date") == kOriginDate && reused.header("Content-Language") == "fr" && reused.body() == "Bonjour");
    EXPECT_EQ(match_validators(reused, {{"ETag", R"("fr-v1")"}}), http_cache_validator_match::strong);

    // Private field stripping preserves Date-based expiry & respects protected fields atomically.
    constexpr std::string_view exp = "Sun, 06 Nov 1994 08:50:07 GMT";
    auto dated = make_resp({{"Date", kOriginDate}, {"Expires", exp}, {"Age", "5"}, {"Cache-Control", R"(private="Set-Cookie")"}, {"Set-Cookie", "sid=123"}});
    ASSERT_TRUE(ruvia::strip_http_cache_private_headers(dated, ruvia::parse_cache_control(dated)));
    EXPECT_TRUE(!dated.header("Set-Cookie") && dated.header("Date") == kOriginDate && dated.header("Expires") == exp && dated.header("Age") == "5");
    const auto exp_t = ruvia::parse_http_date(*dated.header("Expires"));
    ASSERT_EQ(exp_t, kOriginTime + 30);
    EXPECT_EQ(ruvia::compute_http_cache_age(dated, kOriginTime + 11, kOriginTime + 14, *exp_t - 1), 29U);
    EXPECT_EQ(ruvia::compute_http_cache_age(dated, kOriginTime + 11, kOriginTime + 14, *exp_t), 30U);

    auto prot = make_resp({{"X-Secret", "secret"}, {"ETag", "\"v1\""}});
    const std::array<std::string_view, 1> protected_fields{"etag"};
    const auto prot_cc = ruvia::parse_cache_control("private=\"X-Secret, ETag\"");
    EXPECT_FALSE(ruvia::strip_http_cache_private_headers(prot, prot_cc, protected_fields));
    EXPECT_TRUE(prot.header("X-Secret").has_value() && prot.header("ETag").has_value());
    EXPECT_TRUE(ruvia::strip_http_cache_private_headers(prot, prot_cc));
    EXPECT_TRUE(!prot.header("X-Secret").has_value() && !prot.header("ETag").has_value());
}

TEST(RuviaHttpPublicApi, generated_cdn_cache_control_maps_response_directives_to_structured_types) {
    EXPECT_FALSE(ruvia::is_valid_http_request_application_field("CDN-Cache-Control", "max-age=60"));
    for (const auto value : {"max-age=0, s-maxage=30;ext, public", "private, no-cache, no-store", R"(private="Set-Cookie", no-cache="ETag, X-Key")", R"(max-age=5, custom=Edge, ratio=0.25, tag="42")"}) {
        EXPECT_TRUE(ruvia::is_valid_http_response_field("cdn-cache-control", value)) << value;
    }
    http_response response;
    response.header("CDN-Cache-Control", "max-age=60");
    for (const auto value : {"", "Max-Age=60", "max-age", "max-age=1.0", R"(s-maxage="60")", "stale-if-error=-1", "public=?1", "no-store=?0", "private=Set-Cookie", R"(no-cache="ETag,,X-Key")", "custom=(one two)", "custom=:YWJj:", "max-age=60,"}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(ruvia::is_valid_http_response_field("CDN-Cache-Control", value));
        EXPECT_THROW(response.header("CDN-Cache-Control", value), std::invalid_argument);
    }
    EXPECT_EQ(response.header("CDN-Cache-Control"), "max-age=60");
    const auto received = ruvia::parse_targeted_cache_control("max-age=1.0, public=?1, no-store=?0");
    ASSERT_TRUE(received);
    EXPECT_TRUE(!received->max_age() && received->is_public() && !received->no_store());
}

TEST(RuviaHttpPublicApi, targeted_cache_strings_span_only_matching_lines) {
    std::array lines{http_header_view{"CDN-Cache-Control", R"(private="X-First-Long-Field)"}, http_header_view{"Cache-Control", "no-store"}, http_header_view{"cdn-cache-control", R"(X-Second", no-cache="ETag)"}, http_header_view{"CDN-Cache-Control", R"(X-Key", private=?0)"}};
    const auto replaced = ruvia::parse_targeted_cache_control(lines);
    ASSERT_TRUE(replaced);
    EXPECT_FALSE(replaced->is_private() || replaced->no_store());
    EXPECT_TRUE(replaced->has_no_cache_field("ETag") && replaced->has_no_cache_field("X-Key"));

    lines.back() = {"CDN-Cache-Control", R"(X-\"Key")"};
    const auto escaped = ruvia::parse_targeted_cache_control(lines);
    ASSERT_TRUE(escaped);
    EXPECT_TRUE(escaped->has_private_field("X-First-Long-Field") && escaped->has_private_field("X-Second"));
    EXPECT_TRUE(escaped->is_unqualified_no_cache());

    const std::string oversized = std::string(256, 'x') + '"';
    lines.back() = {"CDN-Cache-Control", oversized};
    const auto overflow = ruvia::parse_targeted_cache_control(lines);
    ASSERT_TRUE(overflow);
    EXPECT_TRUE(overflow->is_unqualified_no_cache() && !overflow->has_no_cache_field("ETag"));

    lines[2] = {"CDN-Cache-Control", "X-Second\\"};
    EXPECT_FALSE(ruvia::parse_targeted_cache_control(lines));

    lines = {http_header_view{"CDN-Cache-Control", R"(private="A)"}, http_header_view{"cdn-cache-control", ""}, http_header_view{"CDN-Cache-Control", R"(a, B";note="C", no-cache=("D"))"}, http_header_view{"CDN-Cache-Control", "max-age=7"}};
    const auto split = ruvia::parse_targeted_cache_control(lines);
    ASSERT_TRUE(split);
    EXPECT_TRUE(split->has_private_field("A") && split->has_private_field("b") && !split->has_private_field("C"));
    EXPECT_TRUE(!split->no_cache() && split->max_age() == 7U);

    lines[0] = {"CDN-Cache-Control", R"(private="bad name)"};
    lines[2] = {"CDN-Cache-Control", R"(B";note="bad\q")"};
    EXPECT_FALSE(ruvia::parse_targeted_cache_control(lines));
}

TEST(RuviaHttpPublicApi, targeted_cache_control_rfc9213_selection_and_limits) {
    const auto cdn = ruvia::parse_targeted_cache_control("max-age=60, max-age=300, stale-while-revalidate=45; param=1, no-store=?0, must-revalidate=?1");
    ASSERT_TRUE(cdn.has_value());
    EXPECT_TRUE(cdn->max_age() == 300U && cdn->stale_while_revalidate() == 45U && !cdn->no_store() && cdn->must_revalidate());
    for (const std::string_view invalid : {"MAX-AGE=60", "", "\tmax-age=600"}) {
        EXPECT_FALSE(ruvia::parse_targeted_cache_control(invalid).has_value()) << invalid;
    }
    EXPECT_TRUE(ruvia::parse_targeted_cache_control(" max-age=600").has_value());

    // RFC 9213 §2.1 only maps response directives, even when the same
    // spelling has meaning in a request's Cache-Control.
    for (const auto stale : {"max-stale", "max-stale=30"}) {
        const auto policy = ruvia::parse_targeted_cache_control(std::string("max-age=60, only-if-cached, min-fresh=15, ") + stale);
        ASSERT_TRUE(policy);
        EXPECT_EQ(policy->max_age(), 60U);
        EXPECT_FALSE(policy->only_if_cached() || policy->min_fresh() || policy->max_stale() || policy->max_stale_any());
    }

    // RFC 9213 §2.1: field lists are Strings, not Structured Field Tokens.
    const auto qualified = ruvia::parse_targeted_cache_control(R"(private="Set-Cookie", no-cache="ETag, X-Refresh")");
    ASSERT_TRUE(qualified);
    EXPECT_TRUE(qualified->has_private_field("Set-Cookie") && qualified->has_no_cache_field("ETag") && qualified->has_no_cache_field("X-Refresh"));
    const auto tokens = ruvia::parse_targeted_cache_control("max-age=30, private=Set-Cookie, no-cache=ETag");
    ASSERT_TRUE(tokens);
    EXPECT_TRUE(tokens->max_age() == 30U && !tokens->is_private() && !tokens->no_cache());
    const auto escaped = ruvia::parse_targeted_cache_control(R"(private="X\\Key", no-cache="ETag, X\"Key")");
    ASSERT_TRUE(escaped);
    EXPECT_TRUE(escaped->is_unqualified_private() && escaped->is_unqualified_no_cache());
    const auto standard = ruvia::parse_cache_control("private=Set-Cookie, no-cache=ETag");
    EXPECT_TRUE(standard.has_private_field("Set-Cookie") && standard.has_no_cache_field("ETag"));

    // First valid targeted header wins; leading tab falls back to Cache-Control.
    const std::array resp_hdrs{http_header_view{"Cache-Control", "private, no-store"}, http_header_view{"CDN-Cache-Control", "max-age=600, public"}, http_header_view{"Cloudflare-CDN-Cache-Control", "invalid=\"unterminated"}};
    const std::array<ruvia::borrowed_text, 2> targets1{"Cloudflare-CDN-Cache-Control", "CDN-Cache-Control"};
    const auto sel1 = ruvia::resolve_targeted_cache_control(resp_hdrs, targets1);
    EXPECT_TRUE(sel1.targeted_ && sel1.selected_header_ == "CDN-Cache-Control" && sel1.control_.is_public() && !sel1.control_.no_store() && sel1.control_.max_age() == 600U);

    const std::array tab_hdrs{http_header_view{"CDN-Cache-Control", "\tmax-age=600, public"}, http_header_view{"Cache-Control", "private, no-store"}};
    const std::array<ruvia::borrowed_text, 1> cdn_target{"CDN-Cache-Control"};
    const auto tab_res = ruvia::resolve_targeted_cache_control(tab_hdrs, cdn_target);
    EXPECT_TRUE(!tab_res.targeted_ && tab_res.control_.no_store() && tab_res.control_.is_private());

    // Standard fields are fallback only, even when listed before a targeted field.
    const std::array std_hdrs{http_header_view{"CDN-Cache-Control", "max-age=600"}, http_header_view{"cache-control", ""}, http_header_view{"CACHE-CONTROL", "max-age=20, immutable"}, http_header_view{"Expires", "invalid"}};
    const std::array<ruvia::borrowed_text, 3> std_targets{"CaChE-CoNtRoL", "expires", "CDN-Cache-Control"};
    for (std::size_t count = 1; count <= std_hdrs.size(); ++count) {
        const auto selected = ruvia::resolve_targeted_cache_control(std::span(std_hdrs).first(count), std_targets);
        EXPECT_TRUE(selected.targeted_ && selected.selected_header_ == "CDN-Cache-Control" && selected.control_.max_age() == 600U);
    }
    const auto empty_std = ruvia::resolve_targeted_cache_control(std::span(std_hdrs).subspan(1, 1), std_targets);
    EXPECT_TRUE(!empty_std.targeted_ && empty_std.selected_header_ == "Cache-Control" && !empty_std.control_.max_age());
    const auto fb = ruvia::resolve_targeted_cache_control(std_hdrs, {});
    EXPECT_TRUE(!fb.targeted_ && fb.selected_header_ == "Cache-Control" && fb.control_.max_age() == 20U && fb.control_.immutable());

    // Combines only selected multiline fields; nonempty extension-only dict still wins; ignores SF extensions.
    const std::array<ruvia::borrowed_text, 2> partner_targets{"Partner-Cache-Control", "CDN-Cache-Control"};
    std::array multi{http_header_view{"CDN-Cache-Control", "s-maxage=120, proxy-revalidate"}, http_header_view{"Partner-Cache-Control", R"(max-age=60, mode=Edge;profile="a,b")"}, http_header_view{"Cache-Control", "max-age=20, immutable"}, http_header_view{"partner-cache-control", "max-age=45, must-revalidate"}};
    const auto sel2 = ruvia::resolve_targeted_cache_control(multi, partner_targets);
    EXPECT_TRUE(sel2.targeted_ && sel2.selected_header_ == "Partner-Cache-Control" && sel2.control_.max_age() == 45U && sel2.control_.must_revalidate() && !sel2.control_.s_maxage() && !sel2.control_.proxy_revalidate() && !sel2.control_.immutable());

    multi[1] = {"Partner-Cache-Control", R"(mode=Edge;profile="a,b")"};
    multi[3] = {"partner-cache-control", "experimental=?1"};
    const auto ext_only = ruvia::resolve_targeted_cache_control(multi, partner_targets);
    EXPECT_TRUE(ext_only.targeted_ && ext_only.selected_header_ == "Partner-Cache-Control" && !ext_only.control_.max_age() && !ext_only.control_.s_maxage());

    const std::array sf_hdrs{http_header_view{"Cache-Control", "max-age=15, immutable"}, http_header_view{"CDN-Cache-Control", R"sf(profile=(%"caf%c3%a9";tag=:AAE=: @0);deployed, max-age=75;at=@0, must-revalidate;note=%"cache")sf"}, http_header_view{"cdn-cache-control", "stale-if-error=30"}};
    const auto sf_sel = ruvia::resolve_targeted_cache_control(sf_hdrs, cdn_target);
    EXPECT_TRUE(sf_sel.targeted_ && sf_sel.control_.max_age() == 75U && sf_sel.control_.stale_if_error() == 30U && sf_sel.control_.must_revalidate() && !sf_sel.control_.immutable());

    // RFC 9651: each Item and Inner List gets its own parameter budget.
    std::string params, items;
    for (std::size_t i = 0; i < 256; ++i) {
        params.append(";p").append(std::to_string(i)).append("=1");
        items.append(i == 0 ? "x" : " x");
    }
    const auto nested = ruvia::parse_targeted_cache_control("a=(" + items + params + ")" + params + ", b=(" + items + "), no-store" + params);
    ASSERT_TRUE(nested);
    EXPECT_TRUE(nested->no_store());
    EXPECT_FALSE(ruvia::parse_targeted_cache_control("no-store" + params + ";extra"));
    EXPECT_FALSE(ruvia::parse_targeted_cache_control("no-store, a=(" + items + " x)"));

    std::string members;
    for (std::size_t i = 0; i < 1023; ++i) {
        members.append(i == 0 ? "k" : ", k").append(std::to_string(i));
    }
    const std::array lines{http_header_view{"CDN-Cache-Control", members}, http_header_view{"CDN-Cache-Control", "max-age=60"}, http_header_view{"CDN-Cache-Control", "extra"}, http_header_view{"Cache-Control", "no-store"}};
    const auto full = ruvia::parse_targeted_cache_control(std::span(lines).first(2));
    ASSERT_TRUE(full);
    EXPECT_EQ(full->max_age(), 60U);
    const auto overflow = ruvia::resolve_targeted_cache_control(lines, cdn_target);
    EXPECT_TRUE(!overflow.targeted_ && overflow.control_.no_store() && !overflow.control_.max_age());
}

TEST(RuviaHttpPublicApi, vary_parsing_normalization_key_formatting_and_matching) {
    static_assert(!http_vary_allows_rvalue_field_names<ruvia::http_vary_spec>);

    const std::array vary_hdrs{http_header_view{"Vary", "Origin, Accept-Encoding"}, http_header_view{"Vary", "accept-language, ORIGIN"}};
    const auto vary = ruvia::parse_http_vary(vary_hdrs);
    EXPECT_FALSE(vary.is_wildcard());
    EXPECT_EQ((std::vector<std::string_view>(vary.field_names().begin(), vary.field_names().end())), (std::vector<std::string_view>{"accept-encoding", "accept-language", "origin"}));
    const std::array req1{http_header_view{"Origin", "https://example.com"}, http_header_view{"Accept-Encoding", "gzip,  br"}, http_header_view{"Accept-Language", "en-US"}};
    const std::array req2{http_header_view{"Accept-Language", "en-US"}, http_header_view{"Accept-Encoding", "gzip,\tbr"}, http_header_view{"Origin", "https://example.com"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, req1, req2));

    // Repeated/empty/missing key formatting & absent vs empty vs OWS-only distinction.
    const auto v_rep = ruvia::parse_http_vary("Accept, X-Empty, X-Missing");
    const std::array rep_req{http_header_view{"Accept", " \tapplication/vnd.example+json;\t  charset=utf-8 \t"}, http_header_view{"X-Empty", "\t  \t"}, http_header_view{"Accept", "\ttext/plain;  \tcharset=us-ascii\t"}, http_header_view{"Other", "ignored"}};
    EXPECT_EQ(ruvia::format_http_vary_cache_key(v_rep, rep_req), "accept:1:application/vnd.example+json; charset=utf-8, text/plain; charset=us-ascii\nx-empty:1:\nx-missing:0\n");

    const auto v_abs = ruvia::parse_http_vary("Accept-Language, X-Mode");
    const std::array abs_r{http_header_view{"X-Mode", "fast"}};
    const std::array emp_r{http_header_view{"Accept-Language", ""}, http_header_view{"X-Mode", "fast"}};
    const std::array ows_r{http_header_view{"Accept-Language", " \t "}, http_header_view{"X-Mode", "fast"}};
    EXPECT_NE(ruvia::format_http_vary_cache_key(v_abs, abs_r), ruvia::format_http_vary_cache_key(v_abs, emp_r));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(v_abs, emp_r), ruvia::format_http_vary_cache_key(v_abs, ows_r));
    EXPECT_FALSE(ruvia::http_vary_requests_match(v_abs, abs_r, emp_r));
    EXPECT_TRUE(ruvia::http_vary_requests_match(v_abs, emp_r, ows_r));

    // Quoted whitespace preserved; Accept* OWS around separators normalized; order & quote interior preserved.
    const auto v_acc = ruvia::parse_http_vary("Accept");
    const std::array q_req{http_header_view{"Accept", R"(text/plain;profile="a\"  b")"}, http_header_view{"Accept", "text/html"}};
    const std::array q_eq{http_header_view{"Accept", R"(text/plain;profile="a\"  b",   text/html)"}};
    const std::array q_ne{http_header_view{"Accept", R"(text/plain;profile="a\" b", text/html)"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(v_acc, q_req, q_eq) && !ruvia::http_vary_requests_match(v_acc, q_req, q_ne));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(v_acc, q_req), ruvia::format_http_vary_cache_key(v_acc, q_eq));
    EXPECT_NE(ruvia::format_http_vary_cache_key(v_acc, q_req), ruvia::format_http_vary_cache_key(v_acc, q_ne));

    // The same first line opens a quoted-string on both sides. A backslash
    // at a line boundary quotes the inserted comma, not the next line's quote.
    const std::array multiline{http_header_view{"Accept", R"(text/plain;profile="a)"}, http_header_view{"Accept", R"(b   c\";d,\)"}, http_header_view{"accept", R"(" ;q=0.5)"}};
    const std::array same_value{http_header_view{"Accept", R"(text/plain; profile="a, b   c\";d,\, "; q=0.5)"}};
    auto changed = multiline;
    changed[1] = {"Accept", R"(b c\";d,\)"};
    const auto original = ruvia::format_http_vary_cache_key(v_acc, multiline);
    EXPECT_EQ(original, ruvia::format_http_vary_cache_key(v_acc, same_value));
    EXPECT_TRUE(ruvia::http_vary_requests_match(v_acc, multiline, same_value));
    EXPECT_NE(original, ruvia::format_http_vary_cache_key(v_acc, changed));
    EXPECT_FALSE(ruvia::http_vary_requests_match(v_acc, multiline, changed));

    const auto v_all_acc = ruvia::parse_http_vary("Accept, Accept-Charset, Accept-Encoding, Accept-Language");
    const std::array acc_split{http_header_view{"Accept", R"(text/plain;profile="x, ;y")"}, http_header_view{"Accept", "text/html;q=0.5"}, http_header_view{"Accept-Charset", "utf-8, us-ascii"}, http_header_view{"Accept-Encoding", "br;q=0.9, gzip"}, http_header_view{"Accept-Language", "en, de;q=0.4"}};
    std::array acc_join{http_header_view{"Accept", "text/plain \t; \tprofile=\"x, ;y\"\t,text/html \t; q=0.5"}, http_header_view{"Accept-Charset", "utf-8,us-ascii"}, http_header_view{"Accept-Encoding", "br \t; q=0.9 ,gzip"}, http_header_view{"Accept-Language", "en,de \t;q=0.4"}};
    const auto acc_key = ruvia::format_http_vary_cache_key(v_all_acc, acc_split);
    EXPECT_TRUE(ruvia::http_vary_requests_match(v_all_acc, acc_split, acc_join) && acc_key == ruvia::format_http_vary_cache_key(v_all_acc, acc_join));
    for (const auto bad : {R"(text/plain;profile="x,;y",text/html;q=0.5)", R"(text/html;q=0.5,text/plain;profile="x, ;y")"}) {
        acc_join[0] = {"Accept", bad};
        EXPECT_FALSE(ruvia::http_vary_requests_match(v_all_acc, acc_split, acc_join));
        EXPECT_NE(acc_key, ruvia::format_http_vary_cache_key(v_all_acc, acc_join));
    }

    // Extension field preserves internal whitespace; empty & opaque lines compare joined bytes.
    const auto v_ext = ruvia::parse_http_vary("X-Label");
    const std::array ext_orig{http_header_view{"X-Label", "red  rose"}};
    const std::array ext_same{http_header_view{"x-label", "\t red  rose \t"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(v_ext, ext_orig, ext_same) && ruvia::format_http_vary_cache_key(v_ext, ext_orig) == ruvia::format_http_vary_cache_key(v_ext, ext_same));
    for (const auto label : {"red rose", "red\trose"}) {
        const std::array other{http_header_view{"X-Label", label}};
        EXPECT_FALSE(ruvia::http_vary_requests_match(v_ext, ext_orig, other));
        EXPECT_NE(ruvia::format_http_vary_cache_key(v_ext, ext_orig), ruvia::format_http_vary_cache_key(v_ext, other));
    }

    const auto v_join = ruvia::parse_http_vary("X-Label, Accept-Encoding");
    const std::array j_split{http_header_view{"X-Label", "alpha"}, http_header_view{"Accept-Encoding", "gzip"}, http_header_view{"x-label", "\t"}, http_header_view{"Accept-Encoding", ""}, http_header_view{"X-Label", "beta, gamma"}};
    std::array j_comb{http_header_view{"X-Label", "alpha, , beta"}, http_header_view{"X-Label", "gamma"}, http_header_view{"Accept-Encoding", "gzip,"}};
    constexpr std::string_view j_key = "accept-encoding:1:gzip\nx-label:1:alpha, , beta, gamma\n";
    EXPECT_TRUE(ruvia::format_http_vary_cache_key(v_join, j_split) == j_key && ruvia::format_http_vary_cache_key(v_join, j_comb) == j_key && ruvia::http_vary_requests_match(v_join, j_split, j_comb));
    j_comb[1] = {"X-Label", "gamma, delta"};
    EXPECT_FALSE(ruvia::http_vary_requests_match(v_join, j_split, j_comb));
    j_comb[0] = {"X-Label", "alpha, , beta, gamma"};
    j_comb[1] = {"X-Label", ""};
    EXPECT_FALSE(ruvia::http_vary_requests_match(v_join, j_comb, j_split));

    // Split HTTP/2 and HTTP/3 Cookie lines carry the same pairs as a single semicolon-delimited line.
    const auto cookies = ruvia::parse_http_vary("Cookie");
    const std::array split{http_header_view{"cookie", "a=b"}, http_header_view{"Cookie", "c=d"}};
    const std::array joined{http_header_view{"Cookie", "a=b; c=d"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(cookies, split, joined));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(cookies, split), ruvia::format_http_vary_cache_key(cookies, joined));

    // Folded ASCII sort, dedup, self-update, wildcard past unclosed quote, and zero-copy take_field_names().
    ruvia::http_vary_spec spec;
    {
        const std::string s = "X-Cache-Variation-NameZ, x-cache-variation-namea, X-Cache-Variation-Name_, x-cache-variation-name!, X-Cache-Variation-Name";
        spec.update(s);
    }
    spec.update("X-CACHE-VARIATION-NAMEA, x-cache-variation-namez, X-CACHE-VARIATION-NAME_, x-cache-variation-name!, X-CACHE-VARIATION-NAME");
    spec.update(spec.field_names().front());
    EXPECT_EQ((std::vector<std::string_view>(spec.field_names().begin(), spec.field_names().end())), (std::vector<std::string_view>{"x-cache-variation-name", "x-cache-variation-name!", "x-cache-variation-name_", "x-cache-variation-namea", "x-cache-variation-namez"}));
    EXPECT_TRUE(ruvia::parse_http_vary("\"unclosed, Accept-Encoding, *").is_wildcard());

    auto movable = ruvia::parse_http_vary("Accept-Encoding, User-Agent");
    ASSERT_FALSE(movable.empty());
    const auto* const ptr = movable.field_names().data();
    const auto taken = std::move(movable).take_field_names();
    EXPECT_TRUE(taken.data() == ptr && taken.size() == 2U && movable.empty());
}

TEST(RuviaHttpPublicApi, vary_batch_reads_borrowed_names_and_values_before_moving_selectors) {
    auto vary = ruvia::parse_http_vary("Vary, X-Origin, Z");
    const auto names = vary.field_names();
    const std::array fields{http_header_view{"Vary", "Accept"}, http_header_view{names[0], "User-Agent"}, http_header_view{"Vary", std::string_view(names[1]).substr(2)}};
    vary.update_headers(fields);
    const std::array request{http_header_view{"Origin", "example"}, http_header_view{"User-Agent", "client"}};
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, request), "accept:0\norigin:1:example\nuser-agent:1:client\nvary:0\nx-origin:0\nz:0\n");
}

TEST(RuviaHttpPublicApi, vary_never_reuses_a_partial_set_of_selecting_fields) {
    const std::array request{http_header_view{"Origin", "https://example.org"}};
    for (const auto member : {"*", "Bad Name", "\"Accept\"", "X-Mode: value"}) {
        const std::array fields{http_header_view{"Vary", "Origin"}, http_header_view{"vary", member}, http_header_view{"Vary", "Accept"}};
        auto vary = ruvia::parse_http_vary(fields);
        EXPECT_TRUE(vary.is_wildcard());
        EXPECT_TRUE(vary.field_names().empty());
        EXPECT_FALSE(ruvia::format_http_vary_cache_key(vary, request));
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, request, request));

        vary.reset();
        vary.update(", Origin, ,");
        EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, request), "origin:1:https://example.org\n");
    }
}

TEST(RuviaHttpPublicApi, vary_rejects_invalid_selecting_values_even_after_a_matching_prefix) {
    const auto vary = ruvia::parse_http_vary("Accept, X-Label");
    const std::array valid{http_header_view{"Accept", "text/plain"}, http_header_view{"X-Label", "blue"}};
    for (const auto field : {http_header_view{"Accept", "text/plain\nx-label:0"}, http_header_view{"X-Label", "blue\r"}, http_header_view{"X-Label", std::string_view{"a\0b", 3}}}) {
        const std::array invalid{valid[0], valid[1], field};
        EXPECT_FALSE(ruvia::format_http_vary_cache_key(vary, invalid));
        EXPECT_FALSE(ruvia::format_http_vary_cache_key(vary, std::span(invalid).last(1)));
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, invalid, invalid));
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, valid, invalid));
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, invalid, valid));
    }
}

TEST(RuviaHttpPublicApi, vary_ignores_empty_negotiation_members_but_not_quoted_commas_or_field_presence) {
    const auto vary = ruvia::parse_http_vary("Accept, Accept-Encoding");
    const std::array split{http_header_view{"Accept", R"(, text/plain;profile="a,,b", ,)"}, http_header_view{"Accept", ""}, http_header_view{"Accept", ", text/html, , application/json,"}, http_header_view{"Accept-Encoding", ", ,"}};
    std::array compact{http_header_view{"Accept", R"(text/plain;profile="a,,b", text/html, application/json)"}, http_header_view{"Accept-Encoding", ""}};
    const auto key = ruvia::format_http_vary_cache_key(vary, split);
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, compact));
    EXPECT_EQ(key, ruvia::format_http_vary_cache_key(vary, compact));
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, split, std::span(compact).first(1)));
    compact[0] = {"Accept", R"(text/plain;profile="a,b", text/html, application/json)"};
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, split, compact));
    EXPECT_NE(key, ruvia::format_http_vary_cache_key(vary, compact));
}

TEST(RuviaHttpPublicApi, vary_folds_negotiation_tokens_but_preserves_parameter_values) {
    const auto vary = ruvia::parse_http_vary("Accept, Accept-Charset, Accept-Encoding, Accept-Language");
    const std::array original{http_header_view{"Accept", R"(Text/Plain;Profile=Blue;Title="Mixed")"}, http_header_view{"Accept-Charset", "UTF-8"}, http_header_view{"Accept-Encoding", "GZip"}, http_header_view{"Accept-Encoding", "BR;Q=0.5"}, http_header_view{"Accept-Language", "en-US"}};
    std::array other{http_header_view{"Accept", R"(text/plain; profile=Blue; title="Mixed")"}, http_header_view{"Accept-Charset", "utf-8"}, http_header_view{"Accept-Encoding", "gzip, br;q=0.5"}, http_header_view{"Accept-Language", "EN-us"}};
    const auto key = ruvia::format_http_vary_cache_key(vary, original);
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, original, other));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, other), key);
    for (const auto value : {R"(text/plain;profile=blue;title="Mixed")", R"(text/plain;profile=Blue;title="mixed")"}) {
        other[0] = {"Accept", value};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, original, other));
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, other), key);
    }
}

TEST(RuviaHttpPublicApi, vary_folds_format_and_delsp_only_for_plain_text) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array split{http_header_view{"Accept", "image/png"}, http_header_view{"Accept", R"(TEXT/PLAIN ;Format="Fl\owed";DelSp=YES, text/html;format=Blue)"}};
    const std::array joined{http_header_view{"Accept", R"(image/png, text/plain;format=flowed;delsp="yes", text/html;format=Blue)"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split), ruvia::format_http_vary_cache_key(vary, joined));

    for (const auto type : {"text/html", "text/plain+xml", "text/*"}) {
        const auto prefix = std::string("text/plain;format=flowed, ") + type;
        const auto upper = prefix + ";format=Blue;delsp=Yes";
        const auto lower = prefix + ";format=blue;delsp=yes";
        const std::array first{http_header_view{"Accept", upper}};
        const std::array second{http_header_view{"Accept", lower}};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, first, second));
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, first), ruvia::format_http_vary_cache_key(vary, second));
    }
}

TEST(RuviaHttpPublicApi, vary_accept_folds_registered_parameters_only_for_their_media_range) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array split{
        http_header_view{"Accept", R"(application/atom+xml;type="En\try", TEXT/CALENDAR;note="a)"},
        http_header_view{"Accept", R"(b";method=REQUEST;component="VEVENT")"},
        http_header_view{"Accept", R"(multipart/related;type="Text/HTML";boundary=Blue, multipart/signed;protocol="Application/PGP-Signature")"},
        http_header_view{"Accept", "multipart/report;report-type=Delivery-Status, message/external-body;access-type=FTP;mode=IMAGE;permission=Read-Only"}
    };
    const std::array joined{http_header_view{"Accept", R"(application/atom+xml;type=entry, text/calendar;note="a, b";method=request;component=vevent, multipart/related;type="text/html";boundary=Blue, multipart/signed;protocol="application/pgp-signature", multipart/report;report-type=delivery-status, message/external-body;access-type=ftp;mode=image;permission=read-only)"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split), ruvia::format_http_vary_cache_key(vary, joined));

    const std::array markdown{http_header_view{"Accept", R"(Text/Markdown;Variant="CommonMark")"}};
    const std::array normalized{http_header_view{"Accept", "text/markdown;variant=commonmark"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, markdown, normalized));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, markdown), ruvia::format_http_vary_cache_key(vary, normalized));

    for (const auto prefix : {"text/calendar;method=request, text/*;method=", "text/*;variant=", "application/*;type=", "multipart/related;boundary=", "multipart/mixed;type=", "message/external-body;name="}) {
        const auto upper = std::string(prefix) + "Blue";
        const auto lower = std::string(prefix) + "blue";
        const std::array first{http_header_view{"Accept", upper}};
        const std::array second{http_header_view{"Accept", lower}};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, first, second)) << prefix;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, first), ruvia::format_http_vary_cache_key(vary, second)) << prefix;
    }
}

TEST(RuviaHttpPublicApi, vary_external_body_scopes_site_and_mode_to_the_selected_transfer) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array split{http_header_view{"Accept", R"(text/plain, message/external-body;site=FILES.Example;mode=IMAGE;name="A)"}, http_header_view{"Accept", R"(B";access-type="Anon\-FTP")"}};
    const std::array joined{http_header_view{"Accept", R"(text/plain, message/external-body;site=files.example;mode=image;name="A, B";access-type=anon-ftp)"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split), ruvia::format_http_vary_cache_key(vary, joined));

    for (const auto suffix : {"", ";access-type=x-custom", ";access-type=ftp;access-type=tftp", ", message/external-body;access-type=ftp"}) {
        for (const auto name : {"mode", "site"}) {
            const auto prefix = std::string("message/external-body;") + name + "=";
            const auto upper = prefix + "Blue.example" + suffix;
            const auto lower = prefix + "blue.example" + suffix;
            const std::array a{http_header_view{"Accept", upper}};
            const std::array b{http_header_view{"Accept", lower}};
            EXPECT_FALSE(ruvia::http_vary_requests_match(vary, a, b)) << upper;
            EXPECT_NE(ruvia::format_http_vary_cache_key(vary, a), ruvia::format_http_vary_cache_key(vary, b)) << upper;
        }
    }
}

TEST(RuviaHttpPublicApi, vary_preserves_spaced_accept_parameter_semantics) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array original{http_header_view{"Accept", "text/plain;Profile = \tBlue;Charset = UTF-8"}};
    const std::array equivalent{http_header_view{"Accept", "text/plain;profile = \t\"Blue\";charset = utf-8"}};
    const auto key = ruvia::format_http_vary_cache_key(vary, original);
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, original, equivalent));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, equivalent), key);

    for (const auto& [left, right] : {std::pair{"text/plain;profile= Blue", "text/plain;profile= blue"}, {"text/plain;q =0.5", "text/plain;q =0.5;q=1"}}) {
        const std::array first{http_header_view{"Accept", left}};
        const std::array second{http_header_view{"Accept", right}};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, first, second));
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, first), ruvia::format_http_vary_cache_key(vary, second));
    }
}

TEST(RuviaHttpPublicApi, vary_accept_matches_equivalent_media_type_parameters) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array original{http_header_view{"Accept", R"(text/html;charset=utf-8;profile=Blue;title="a, b\"c\\d")"}};
    const auto key = ruvia::format_http_vary_cache_key(vary, original);
    for (const auto value : {R"(Text/HTML; Charset="UTF-8"; Profile="Blue"; Title="a, b\"c\\d")", R"(text/html;CHARSET=UTF-8;profile="Bl\ue";title="a\,\ b\"c\\d")", R"(text/html ; charset="U\TF-8";profile=Blue;title="a, b\"c\\d")"}) {
        const std::array equivalent{http_header_view{"Accept", value}};
        EXPECT_TRUE(ruvia::http_vary_requests_match(vary, original, equivalent)) << value;
        EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, equivalent), key) << value;
    }
    for (const auto value : {R"(text/html;charset=utf-8;profile="blue";title="a, b\"c\\d")", R"(text/html;charset=utf-8;profile=Blue;title="a, b\"cd")", R"(text/html;charset=us-ascii;profile=Blue;title="a, b\"c\\d")"}) {
        const std::array different{http_header_view{"Accept", value}};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, original, different)) << value;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, different), key) << value;
    }
}

TEST(RuviaHttpPublicApi, vary_accept_compares_message_counts_without_narrowing) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array split{http_header_view{"Accept", R"(Message/Partial;Number="\0\2";total=0018446744073709551617)"}, http_header_view{"Accept", R"(message/external-body;size="00\0")"}};
    const std::array joined{http_header_view{"Accept", "message/partial;number=2;total=18446744073709551617, message/external-body;size=0"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    const auto key = ruvia::format_http_vary_cache_key(vary, split);
    EXPECT_EQ(key, "accept:1:message/partial; number=2; total=18446744073709551617, message/external-body; size=0\n");
    EXPECT_EQ(key, ruvia::format_http_vary_cache_key(vary, joined));
    const std::array different{http_header_view{"Accept", "message/partial;number=2;total=18446744073709551616, message/external-body;size=0"}};
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, split, different));

    for (const auto prefix : {"message/partial;id=", "message/*;number=", "message/partial;number=", "application/example;size="}) {
        const auto padded = std::string(prefix) + "00";
        const auto plain = std::string(prefix) + "0";
        const std::array first{http_header_view{"Accept", padded}};
        const std::array second{http_header_view{"Accept", plain}};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, first, second)) << prefix;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, first), ruvia::format_http_vary_cache_key(vary, second)) << prefix;
    }
}

TEST(RuviaHttpPublicApi, vary_accept_ignores_empty_parameter_slots_only_outside_quoted_values) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array split{http_header_view{"Accept", R"(text/html; ;profile="a;;b";;)"}, http_header_view{"Accept", "text/plain; , image/*;;q=0.5"}};
    const std::array joined{http_header_view{"Accept", R"(text/html;profile="a;;b", text/plain, image/*;q=0.5)"}};
    const std::array different{http_header_view{"Accept", R"(text/html;profile="a;b", text/plain, image/*;q=0.5)"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split), ruvia::format_http_vary_cache_key(vary, joined));
    EXPECT_FALSE(ruvia::http_vary_requests_match(vary, split, different));
}

TEST(RuviaHttpPublicApi, vary_accept_ignores_empty_slots_after_weights_without_losing_constraints) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array split{http_header_view{"Accept", "text/plain;q=1.00; ;"}, http_header_view{"Accept", "text/html;q=0.5;;profile=Blue; ;, image/png;q=1;;"}};
    const std::array joined{http_header_view{"Accept", "text/plain, text/html;q=0.50;profile=Blue, image/png"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split), ruvia::format_http_vary_cache_key(vary, joined));

    const std::array plain{http_header_view{"Accept", "text/plain"}};
    for (const auto value : {"text/plain;q=1;;q=1", "text/plain;q=1;;profile=Blue", "text/plain;q=1.0000;;"}) {
        const std::array other{http_header_view{"Accept", value}};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, plain, other)) << value;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, plain), ruvia::format_http_vary_cache_key(vary, other)) << value;
    }
}

TEST(RuviaHttpPublicApi, vary_accept_preserves_constraints_after_a_default_weight) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array original{http_header_view{"Accept", R"(text/plain;Q=1.00;;CHARSET="UTF-8";profile="Blue, q=0", text/html;q=0)"}};
    const std::array equivalent{http_header_view{"Accept", R"(text/plain;charset=utf-8;profile="Blue, q=0")"}, http_header_view{"Accept", "text/html;q=0"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, original, equivalent));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, original), ruvia::format_http_vary_cache_key(vary, equivalent));

    for (const auto suffix : {";profile=Blue;q=0", ";profile=Blue;Q=1", ";profile"}) {
        const std::string weighted = std::string("text/plain;q=1") + suffix;
        const std::string plain = std::string("text/plain") + suffix;
        const std::array first{http_header_view{"Accept", weighted}};
        const std::array second{http_header_view{"Accept", plain}};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, first, second)) << suffix;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, first), ruvia::format_http_vary_cache_key(vary, second)) << suffix;
    }
}

TEST(RuviaHttpPublicApi, vary_accept_checks_the_entire_quoted_member_before_omitting_a_weight) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array split{http_header_view{"Accept", R"(text/plain;q=1;profile="a)"}, http_header_view{"Other", "ignored"}, http_header_view{"accept", R"(q=0)"}, http_header_view{"Accept", R"(b";charset=UTF-8, image/png;q=0)"}};
    const std::array joined{http_header_view{"Accept", R"(text/plain;profile="a, q=0, b";charset=utf-8, image/png;q=0)"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split), ruvia::format_http_vary_cache_key(vary, joined));

    for (const auto tail : {R"(b";q=0)", R"(b";bad)"}) {
        const std::array weighted{split.front(), http_header_view{"Accept", tail}};
        const std::array plain{http_header_view{"Accept", R"(text/plain;profile="a)"}, weighted.back()};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, weighted, plain)) << tail;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, weighted), ruvia::format_http_vary_cache_key(vary, plain)) << tail;
    }
}

TEST(RuviaHttpPublicApi, vary_requires_a_closing_quote_in_the_combined_negotiation_field) {
    const auto vary = ruvia::parse_http_vary("Accept");
    for (const auto prefix : {"text/plain;profile=\"open", "text/plain;q=1;profile=\"open", "text/plain;profile=\"open\\"}) {
        const std::array split{http_header_view{"Accept", prefix}, http_header_view{"Accept", "continued"}};
        for (const auto fields : {std::span(split).first(1), std::span(split).first(2)}) {
            EXPECT_FALSE(ruvia::format_http_vary_cache_key(vary, fields));
            EXPECT_FALSE(ruvia::http_vary_requests_match(vary, fields, fields));
        }
        const std::array closed{split.front(), http_header_view{"Accept", "continued\""}};
        EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, closed), "accept:1:text/plain; profile=\"open, continued\"\n");
    }
}

TEST(RuviaHttpPublicApi, vary_only_omits_default_weight_within_the_media_parameter_limit) {
    const auto vary = ruvia::parse_http_vary("Accept");
    std::string range = R"(text/plain;profile="a; b, c")";
    for (int i = 1; i < 63; ++i) {
        range += ";p" + std::to_string(i) + "=v";
    }
    for (const bool fits : {true, false}) {
        if (!fits) {
            range += ";last=v";
        }
        const auto joined = range + ";;q=1.00, text/html;q=1";
        const std::array split{http_header_view{"Accept", range}, http_header_view{"Accept", "text/html"}};
        const std::array combined{http_header_view{"Accept", joined}};
        EXPECT_EQ(ruvia::http_vary_requests_match(vary, split, combined), fits);
        EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split) == ruvia::format_http_vary_cache_key(vary, combined), fits);
        const auto early = "text/plain;q=1" + range.substr(range.find(';'));
        const std::array weighted{http_header_view{"Accept", early}, split[1]};
        EXPECT_EQ(ruvia::http_vary_requests_match(vary, split, weighted), fits);
        EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split) == ruvia::format_http_vary_cache_key(vary, weighted), fits);

        const auto continuation = std::string_view(range).substr(range.find(", ") + 2);
        const std::array continued{http_header_view{"Accept", R"(text/plain;q=1;profile="a; b)"}, http_header_view{"Accept", continuation}, split[1]};
        EXPECT_EQ(ruvia::http_vary_requests_match(vary, split, continued), fits);
        EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split) == ruvia::format_http_vary_cache_key(vary, continued), fits);
    }
}

TEST(RuviaHttpPublicApi, vary_matches_equivalent_explicit_negotiation_weights) {
    const auto vary = ruvia::parse_http_vary("Accept, Accept-Charset, Accept-Encoding, Accept-Language");
    const std::array original{http_header_view{"Accept", "text/plain;level=0.50;q=0.50"}, http_header_view{"Accept-Charset", "utf-8; q=1."}, http_header_view{"Accept-Encoding", "gzip; Q=0.000"}, http_header_view{"Accept-Encoding", "br;q=1.00"}, http_header_view{"Accept-Language", "en;q=0.010"}};
    std::array equivalent{http_header_view{"Accept", "text/plain;level=0.50;q=0.5"}, http_header_view{"Accept-Charset", "utf-8;q=1"}, http_header_view{"Accept-Encoding", "gzip;q=0, br; q=1"}, http_header_view{"Accept-Language", "en;q=0.01"}};
    const auto key = ruvia::format_http_vary_cache_key(vary, original);
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, original, equivalent));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, equivalent), key);

    for (const auto value : {"text/plain;level=0.5;q=0.5", "text/plain;level=0.50;q=0.501", "text/plain;level=0.50;q=0.5000", R"(text/plain;level=0.50;q="0.5")"}) {
        equivalent[0] = {"Accept", value};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, original, equivalent)) << value;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, equivalent), key) << value;
    }
}

TEST(RuviaHttpPublicApi, vary_matches_implicit_quality_and_legacy_content_codings) {
    const auto vary = ruvia::parse_http_vary("Accept, Accept-Charset, Accept-Encoding, Accept-Language");
    const std::array baseline{http_header_view{"Accept", "text/plain;level=1"}, http_header_view{"Accept-Charset", "UTF-8"}, http_header_view{"Accept-Encoding", "br, gzip;q=0.5, compress"}, http_header_view{"Accept-Language", "en, fr"}};
    const auto key = ruvia::format_http_vary_cache_key(vary, baseline);
    std::array equivalent{http_header_view{"Accept", "text/plain;level=1;Q=1.0"}, http_header_view{"Accept-Charset", "utf-8; q=1."}, http_header_view{"Accept-Encoding", "br, X-GZip;q=0.50"}, http_header_view{"Accept-Encoding", "x-compress ; q=1"}, http_header_view{"Accept-Language", "en;q=1.000 , fr;Q=1"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, baseline, equivalent));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, equivalent), key);

    for (const auto value : {"x-compress2", "x-compress;q=0", "compress;q=1.0000", "compress;q=1;q=1", R"(compress;q="1")"}) {
        equivalent[3] = {"Accept-Encoding", value};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, baseline, equivalent)) << value;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, equivalent), key) << value;
    }
}

TEST(RuviaHttpPublicApi, vary_preserves_escapes_in_quoted_negotiation_weights) {
    for (const auto& [name, member] : {std::pair{"Accept", "text/plain"}, {"Accept-Encoding", "gzip"}, {"Accept-Language", "en"}, {"Accept-Charset", "utf-8"}}) {
        const auto vary = ruvia::parse_http_vary(name);
        const std::string prefix = std::string(member) + ";Q=\"";
        const auto plain = prefix + "0.5\"";
        const std::array original{http_header_view{name, plain}};
        const auto key = ruvia::format_http_vary_cache_key(vary, original);
        for (const auto suffix : {R"(\0.5")", R"(0\.5")", R"(0.\5")"}) {
            const auto escaped = prefix + suffix;
            const std::array other{http_header_view{name, escaped}};
            EXPECT_FALSE(ruvia::http_vary_requests_match(vary, original, other)) << escaped;
            EXPECT_NE(key, ruvia::format_http_vary_cache_key(vary, other)) << escaped;
        }
    }
    const auto vary = ruvia::parse_http_vary("Accept-Encoding");
    const std::array split{http_header_view{"Accept-Encoding", "gzip;q=\"0\\"}, http_header_view{"Accept-Encoding", "5\", br"}};
    const std::array joined{http_header_view{"Accept-Encoding", R"(gzip;q="0\, 5", br)"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split), ruvia::format_http_vary_cache_key(vary, joined));
}

TEST(RuviaHttpPublicApi, vary_matches_registered_charset_aliases_but_not_local_extensions) {
    const auto vary = ruvia::parse_http_vary("Accept, Accept-Charset");
    const std::array baseline{http_header_view{"Accept", "text/plain;charset=iso-8859-1;q=0.5, text/csv;charset=utf-8"}, http_header_view{"Accept-Charset", "utf-8, latin1;q=0"}};
    const auto key = ruvia::format_http_vary_cache_key(vary, baseline);
    ASSERT_TRUE(key);
    std::array aliases{http_header_view{"Accept", R"(text/plain;charset="ISO_8859-1\:1987";q=0.50)"}, http_header_view{"Accept", R"(text/csv;Charset="csUT\F8")"}, http_header_view{"Accept-Charset", "csUTF8, CP819;q=0"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, baseline, aliases));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, aliases), key);
    for (const auto value : {"cp65001, latin1;q=0", "utf-8, windows-1252;q=0", "utf-8, latin1;q=1", "utf-8, iso_8859-1:1987;q=0"}) {
        aliases.back() = {"Accept-Charset", value};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, baseline, aliases)) << value;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, aliases), key) << value;
    }
}

TEST(RuviaHttpPublicApi, vary_accept_distinguishes_quoted_weights_and_folds_quoted_charsets) {
    const auto vary = ruvia::parse_http_vary("Accept");
    const std::array split{http_header_view{"Accept", R"(text/plain;CHARSET="ISO_8859-1:1987";Q=1)"}, http_header_view{"Accept", R"(text/html;profile="Blue")"}};
    const std::array joined{http_header_view{"accept", R"(TEXT/PLAIN;charset="iso_8859-1\:1987";q=1, text/html;profile=Blue)"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(vary, split, joined));
    EXPECT_EQ(ruvia::format_http_vary_cache_key(vary, split), ruvia::format_http_vary_cache_key(vary, joined));

    for (const auto value : {R"(text/plain;charset="iso_8859-1:1987";Q="1", text/html;profile=Blue)", R"(text/plain;charset="iso_8859-1:1987";q=1, text/html;profile=blue)"}) {
        const std::array different{http_header_view{"Accept", value}};
        EXPECT_FALSE(ruvia::http_vary_requests_match(vary, split, different)) << value;
        EXPECT_NE(ruvia::format_http_vary_cache_key(vary, split), ruvia::format_http_vary_cache_key(vary, different)) << value;
    }
}

TEST(RuviaHttpPublicApi, rewritten_cache_control_preserves_received_policy_in_sender_form) {
    std::vector<http_header> fields{{"Cache-Control", R"(Private=Set-Cookie, no-cache=ETag, s-maxage="1\20", max-age="10")"}, {"Cache-Control", R"(stale-if-error="45", stale-while-revalidate="30", ext="private=X, s-maxage=5")"}};
    ruvia::rewrite_http_response_cache_max_age(fields, 60);
    ASSERT_EQ(fields.size(), 1U);
    const auto value = fields.front().value();
    EXPECT_TRUE(ruvia::is_valid_http_response_field("Cache-Control", value));
    EXPECT_EQ(value, R"(Private="Set-Cookie", no-cache="ETag", s-maxage=120, stale-if-error=45, stale-while-revalidate=30, ext="private=X, s-maxage=5", max-age=60)");
}

TEST(RuviaHttpPublicApi, cache_rewrite_preserves_decimal_digits_beyond_the_arithmetic_limit) {
    const auto value = ruvia::rewrite_http_cache_control_max_age(R"(s-maxage="1844674407370955161\6", stale-if-error="00\7", stale-while-revalidate="\9")", 5);
    EXPECT_EQ(value, "s-maxage=18446744073709551616, stale-if-error=007, stale-while-revalidate=9, max-age=5");
    EXPECT_EQ(ruvia::parse_cache_control(value).s_maxage(), kMaxU64);
}

TEST(RuviaHttpPublicApi, cache_rewrite_rejects_unsendable_policy_before_replacing_headers) {
    for (const auto value : {R"(public, ext="unfinished)", "s-maxage=invalid", "ext=bad value", R"(s-maxage="")", R"(s-maxage="1, public")", R"(s-maxage="1\\2")", R"(stale-if-error="3"x)"}) {
        EXPECT_THROW((void)ruvia::rewrite_http_cache_control_max_age(value, 60), std::invalid_argument) << value;
    }
    std::vector<http_header> fields{{"Cache-Control", R"(private, ext="start)"}, {"Expires", kOriginDate}, {"Cache-Control", "max-age=900"}};
    EXPECT_THROW((void)ruvia::rewrite_http_cache_control_max_age(fields, std::nullopt), std::invalid_argument);
    EXPECT_THROW(ruvia::rewrite_http_response_cache_max_age(fields, 60), std::invalid_argument);
    ASSERT_EQ(fields.size(), 3U);
    EXPECT_EQ(fields[0].value(), R"(private, ext="start)");
    EXPECT_EQ(fields[1].value(), kOriginDate);
    EXPECT_EQ(fields[2].value(), "max-age=900");
}

TEST(RuviaHttpPublicApi, cache_rewrite_removes_empty_qualified_list_members_across_lines) {
    const std::array received{http_header_view{"Cache-Control", R"(private=", Set-Cookie, ,)"}, http_header_view{"Cache-Control", R"(X-\Key,", no-cache="ETag\, , X-Refresh", max-age=5)"}};
    http_response cached;
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, received));
    ruvia::rewrite_http_response_cache_max_age(cached, 60);
    const auto value = cached.header("Cache-Control");
    ASSERT_TRUE(value);
    EXPECT_TRUE(ruvia::is_valid_http_response_field("Cache-Control", *value));
    const auto policy = ruvia::parse_cache_control(cached);
    EXPECT_TRUE(policy.has_private_field("Set-Cookie") && policy.has_private_field("X-Key"));
    EXPECT_TRUE(policy.has_no_cache_field("ETag") && policy.has_no_cache_field("X-Refresh"));
    EXPECT_EQ(*value, R"(private="Set-Cookie, X-Key", no-cache="ETag, X-Refresh", max-age=60)");
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(R"(private="\X-\K\e\y", no-cache="\E\Tag")", std::nullopt), R"(private="X-Key", no-cache="ETag")");
    EXPECT_EQ(policy.max_age(), 60U);

    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(R"(private="X, Bad Name", no-cache=", ,")", 15), "private, no-cache, max-age=15");
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(R"(private="X, Y)", 15), "private, max-age=15");
}

TEST(RuviaHttpPublicApi, cache_restrictions_with_whitespace_before_equals_apply_in_full) {
    const std::array received{http_header_view{"Cache-Control", "Private =\"X, public\""}, http_header_view{"Cache-Control", "no-cache\t=ETag, no-store =1, max-age =900"}};
    for (const auto value : {"Private =\"X\"", "no-cache\t=ETag", "no-store =1"}) {
        EXPECT_FALSE(ruvia::is_valid_http_response_field("Cache-Control", value));
    }
    const auto policy = ruvia::parse_cache_control(received);
    EXPECT_TRUE(policy.is_unqualified_private() && policy.is_unqualified_no_cache() && policy.no_store());
    EXPECT_FALSE(policy.max_age());
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(received, 60), "Private, no-cache, no-store, max-age=60");
}

TEST(RuviaHttpPublicApi, cache_rewrite_preserves_no_store_without_regenerating_its_argument) {
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age("No-Store=1, max-age=10", std::nullopt), "No-Store");
    const std::array received{http_header_view{"Cache-Control", R"(no-store="ignored)"}, http_header_view{"Cache-Control", R"(public, max-age=900", s-maxage=120)"}};
    http_response cached;
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, received));
    ruvia::rewrite_http_response_cache_max_age(cached, 60);
    EXPECT_EQ(cached.header("Cache-Control"), "no-store, s-maxage=120, max-age=60");
    const auto policy = ruvia::parse_cache_control(cached);
    EXPECT_TRUE(policy.no_store());
    EXPECT_FALSE(policy.is_public());
}

TEST(RuviaHttpPublicApi, immutable_requires_one_complete_argument_across_cache_lines) {
    for (const auto& lines : {
             std::array{R"(immutable="a"junk"b)", "c", R"(d", no-store)"},
             std::array{R"(immutable="a)", R"(b"junk"c)", R"(d", no-store)"},
             std::array{R"(immutable="a)", "b", R"(c"junk"d", no-store)"}
         }) {
        const std::array fields{http_header_view{"Cache-Control", lines[0]}, http_header_view{"Cache-Control", lines[1]}, http_header_view{"Cache-Control", lines[2]}};
        const auto policy = ruvia::parse_cache_control(fields);
        EXPECT_FALSE(policy.immutable());
        EXPECT_TRUE(policy.no_store());
        EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(fields, 5), "no-store, max-age=5");
    }
    const std::array escaped{http_header_view{"Cache-Control", R"(immutable="a\)"}, http_header_view{"Cache-Control", R"(b\"c", no-cache)"}};
    EXPECT_TRUE(ruvia::parse_cache_control(escaped).immutable());
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(escaped, std::nullopt), "immutable, no-cache");
}

TEST(RuviaHttpPublicApi, cache_rewrite_ignores_immutable_arguments_without_exposing_quoted_directives) {
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age("public, Immutable=1, max-age=10", 60), "public, Immutable, max-age=60");
    const std::array received{http_header_view{"Cache-Control", R"(immutable="ignored)"}, http_header_view{"Cache-Control", R"(no-store, max-age=900", s-maxage=120)"}};
    http_response cached;
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, received));
    ruvia::rewrite_http_response_cache_max_age(cached, 60);
    EXPECT_EQ(cached.header("Cache-Control"), "immutable, s-maxage=120, max-age=60");
    const auto policy = ruvia::parse_cache_control(cached);
    EXPECT_TRUE(policy.immutable());
    EXPECT_FALSE(policy.no_store());
}

TEST(RuviaHttpPublicApi, revalidation_compares_actual_coding_layers_even_with_received_identity) {
    auto cached = make_resp({{"ETag", "\"v1\""}, {"Content-Encoding", "gzip, br"}});
    ASSERT_TRUE(merge_304(cached, {{"ETag", "\"v1\""}, {"Content-Encoding", "identity, x-gzip"}, {"Content-Encoding", "IDENTITY, br"}, {"Cache-Control", "max-age=60"}}));
    EXPECT_EQ(cached.header("Content-Encoding"), "gzip, br");
    EXPECT_EQ(ruvia::parse_cache_control(cached).max_age(), 60U);
    EXPECT_FALSE(merge_304(cached, {{"ETag", "\"v1\""}, {"Content-Encoding", "identity"}}));

    auto plain = make_resp({{"ETag", "\"plain\""}});
    EXPECT_TRUE(merge_304(plain, {{"ETag", "\"plain\""}, {"Content-Encoding", "identity"}}));
    EXPECT_FALSE(plain.header("Content-Encoding"));
}

TEST(RuviaHttpPublicApi, browser_ttl_max_age_rewriting_removal_and_304_sanitization) {
    std::vector<http_header> vec{{"Cache-Control", "public, s-maxage=300, max-age=120, must-revalidate"}, {"Expires", "Wed, 21 Oct 2015 07:28:00 GMT"}};
    ruvia::rewrite_http_response_cache_max_age(vec, 45);
    ASSERT_EQ(vec.size(), 1U);
    EXPECT_EQ(std::pair(vec[0].name(), vec[0].value()), std::pair(std::string_view("Cache-Control"), std::string_view("public, s-maxage=300, must-revalidate, max-age=45")));

    // Removal preserves shared policy, Expires, Date, and zero s-maxage.
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age("public, max-age=30, s-maxage=900, immutable", std::nullopt), "public, s-maxage=900, immutable");
    auto rem1 = make_resp({{"Cache-Control", "max-age=30"}, {"Expires", "Wed, 21 Oct 2015 07:28:00 GMT"}});
    ruvia::rewrite_http_response_cache_max_age(rem1, std::nullopt);
    EXPECT_TRUE(!rem1.header("Cache-Control") && rem1.header("Expires").has_value());

    constexpr std::string_view wed = "Wed, 21 Oct 2015 07:28:00 GMT";
    constexpr std::string_view wed_exp = "Wed, 21 Oct 2015 07:29:30 GMT";
    auto rem2 = make_resp({{"Date", wed}, {"Cache-Control", "max-age=60, s-maxage=0"}, {"Expires", wed_exp}});
    EXPECT_TRUE(ruvia::parse_cache_control(rem2).max_age() == 60U && ruvia::parse_cache_control(rem2).s_maxage() == 0U);
    ruvia::rewrite_http_response_cache_max_age(rem2, std::nullopt);
    EXPECT_TRUE(!ruvia::parse_cache_control(rem2).max_age() && ruvia::parse_cache_control(rem2).s_maxage() == 0U && rem2.header("Date") == wed && rem2.header("Expires") == wed_exp);

    // Multiline Cache-Control with quoted extension, Age preservation, and spill-buffer ordering.
    constexpr std::string_view replaced = R"(public, extension="a\", max-age=999; b=c,  d", s-maxage=900, Immutable, max-age=0)";
    auto ml = make_resp({{"Cache-Control", R"(public, extension="a\", max-age=999; b=c,  d")"}, {"Age", "60"}, {"cache-control", "MAX-AGE=120, s-maxage=900, Immutable"}, {"Expires", wed}});
    auto ml_rem = ml.headers().clone();
    ruvia::rewrite_http_response_cache_max_age(ml_rem, std::nullopt);
    EXPECT_TRUE(ml_rem.header("Cache-Control") == R"(public, extension="a\", max-age=999; b=c,  d", s-maxage=900, Immutable)" && ml_rem.header("Expires") == wed && ml_rem.header("Age") == "60" && ml_rem.size() == 3U);
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(ml.headers(), 0), replaced);
    ruvia::rewrite_http_response_cache_max_age(ml, 0);
    EXPECT_TRUE(ml.header("Cache-Control") == replaced && !ml.header("Expires") && ml.header("Age") == "60" && ml.headers().size() == 2U);
    EXPECT_TRUE(ruvia::parse_cache_control(ml).max_age() == 0U && ruvia::parse_cache_control(ml).s_maxage() == 900U && ruvia::parse_cache_control(ml).immutable());

    const std::string big_ext = "extension=\"" + std::string(512, 'x') + ", max-age=9\"";
    const std::string big_field = "public, max-age=60, " + big_ext;
    const std::string big_exp = "public, " + big_ext + ", immutable, max-age=18446744073709551615";
    auto spill = make_resp({{"Cache-Control", big_field}, {"cache-control", "immutable"}});
    EXPECT_EQ(ruvia::rewrite_http_cache_control_max_age(spill.headers(), kMaxU64), big_exp);
    ruvia::rewrite_http_response_cache_max_age(spill, kMaxU64);
    EXPECT_EQ(spill.header("Cache-Control"), big_exp);

    // Preserves private/immutable/must-revalidate and Age/stale windows.
    auto priv_ml = make_resp({{"Cache-Control", "private, max-age=300, Immutable"}, {"cache-control", "Must-Revalidate"}});
    ruvia::rewrite_http_response_cache_max_age(priv_ml, 0);
    const auto priv_cc = ruvia::parse_cache_control(priv_ml);
    EXPECT_TRUE(priv_cc.is_unqualified_private() && priv_cc.immutable() && priv_cc.must_revalidate() && !priv_cc.no_cache() && priv_cc.max_age() == 0U);

    auto stale_ml = make_resp({{"Date", kOriginDate}, {"Cache-Control", "public, max-age=60, stale-while-revalidate=25"}, {"Age", "17"}, {"cache-control", "s-maxage=240, stale-if-error=300"}});
    ruvia::rewrite_http_response_cache_max_age(stale_ml, 22);
    const auto stale_cc = ruvia::parse_cache_control(stale_ml);
    EXPECT_TRUE(stale_cc.max_age() == 22U && stale_cc.s_maxage() == 240U && stale_cc.stale_while_revalidate() == 25U && stale_cc.stale_if_error() == 300U && stale_ml.header("Age") == "17");
    EXPECT_EQ(ruvia::compute_http_cache_age(stale_ml, kOriginTime + 5, kOriginTime + 7, kOriginTime + 10), 22U);

    // In-place response & cloned header-block rewrites + 304 forbidden-header sanitization.
    for (const auto name : {"Content-Length", "Content-Type", "content-MD5", "Digest", "CONTENT-DIGEST", "Repr-Digest", "Content-Disposition"}) {
        EXPECT_TRUE(ruvia::is_http_304_forbidden_header(name)) << name;
    }
    for (const auto name : {"ETag", "Cache-Control", "Want-Content-Digest", "Want-Repr-Digest", "X-Digest"}) {
        EXPECT_FALSE(ruvia::is_http_304_forbidden_header(name)) << name;
    }
    auto resp = make_resp({{"Cache-Control", "public, s-maxage=300, max-age=120"}, {"Expires", wed}, {"Content-Type", "text/plain"}, {"Content-Encoding", "gzip"}, {"X-User-Secret", "top-secret"}, {"ETag", "\"v2\""}, {"content-encoding", "br"}, {"Content-Language", "fr"}});
    ruvia::rewrite_http_response_cache_max_age(resp, 45);
    EXPECT_TRUE(resp.header("Cache-Control") == "public, s-maxage=300, max-age=45" && !resp.header("Expires"));
    EXPECT_TRUE(ruvia::strip_http_cache_private_headers(resp, ruvia::parse_cache_control("private=\"X-User-Secret\"")) && !resp.header("X-User-Secret"));

    auto staged = resp.headers().clone();
    ruvia::sanitize_http_304_response_headers(staged);
    EXPECT_TRUE(!staged.header("Content-Type") && !staged.header("Content-Encoding") && !staged.header("Content-Language") && staged.header("Cache-Control") && staged.header("ETag") == "\"v2\"" && resp.header("Content-Type"));

    EXPECT_TRUE(merge_304(resp, {{"ETag", "\"v2\""}, {"Content-Type", "text/html"}}));
    EXPECT_TRUE(resp.header("ETag") == "\"v2\"" && resp.header("Content-Type") == "text/plain");
    ruvia::sanitize_http_304_response_headers(resp);
    EXPECT_TRUE(!resp.header("Content-Type") && !resp.header("Content-Encoding") && !resp.header("Content-Language") && resp.header("ETag") == "\"v2\"");
}

TEST(RuviaHttpPublicApi, cache_304_omitted_encoding_preserves_only_well_formed_stored_stacks) {
    const std::array update{http_header_view{"ETag", R"("v1")"}, http_header_view{"Cache-Control", "max-age=600"}};
    std::vector<http_header> cached{{"Content-Encoding", "gzip"}, {"Content-Encoding", "br, bad token"}, {"ETag", R"("v1")"}, {"Cache-Control", "max-age=30"}, {"Age", "12"}};
    EXPECT_EQ(ruvia::match_http_cache_validators(cached, update), http_cache_validator_match::none);
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, update));
    EXPECT_EQ(ruvia::find_unique_http_header(cached, "Cache-Control").value_, "max-age=30");
    EXPECT_EQ(ruvia::find_unique_http_header(cached, "Age").value_, "12");

    cached[1] = {"Content-Encoding", "br, custom"};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, update));
    ASSERT_GE(cached.size(), 2U);
    EXPECT_EQ(cached[0].value(), "gzip");
    EXPECT_EQ(cached[1].value(), "br, custom");
}

TEST(RuviaHttpPublicApi, cache_304_rejects_connection_specific_validation_metadata_before_refresh) {
    auto cached = make_resp({{"ETag", R"("v1")"}, {"Date", "Sun, 06 Nov 1994 08:50:37 GMT"}, {"Last-Modified", kOriginDate}, {"Content-Encoding", "gzip"}, {"Cache-Control", "max-age=30"}, {"Age", "12"}});
    for (const auto option : {"eTaG", "LAST-modified", "date", "Content-Encoding", "Age", "Expires", "Cache-Control", "CDN-Cache-Control", "Vary", "bad option"}) {
        const std::array update{http_header_view{"Connection", "keep-alive"}, http_header_view{"ETag", R"("v1")"}, http_header_view{"Date", "Sun, 06 Nov 1994 08:50:37 GMT"}, http_header_view{"Last-Modified", kOriginDate}, http_header_view{"Content-Encoding", "gzip"}, http_header_view{"Cache-Control", "max-age=600"}, http_header_view{"connection", option}};
        EXPECT_EQ(ruvia::match_http_cache_validators(cached, update), http_cache_validator_match::none) << option;
        EXPECT_EQ(ruvia::match_http_cache_validators(update, cached.headers()), http_cache_validator_match::none) << option;
        EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, update)) << option;
        EXPECT_EQ(cached.header("Cache-Control"), "max-age=30");
        EXPECT_EQ(cached.header("Age"), "12");
    }
    std::vector<http_header> stored{{"Connection", "keep-alive, VaRy"}, {"ETag", R"("v1")"}, {"Age", "12"}};
    const std::array update{http_header_view{"ETag", R"("v1")"}, http_header_view{"Vary", "Accept-Language"}};
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(stored, update));
    EXPECT_EQ(ruvia::find_unique_http_header(stored, "Age").value_, "12");
    EXPECT_EQ(ruvia::find_unique_http_header(stored, "Vary").status_, ruvia::unique_lookup_status::absent);
    ASSERT_TRUE(merge_304(cached, {{"ETag", R"("v1")"}, {"X-Hop", "local"}, {"Connection", "close, X-Hop"}, {"Cache-Control", "max-age=60"}}));
    EXPECT_FALSE(cached.header("X-Hop"));
    EXPECT_EQ(cached.header("Cache-Control"), "max-age=60");
}

TEST(RuviaHttpPublicApi, cache_304_non_gmt_abbreviations_cannot_establish_a_strong_date) {
    auto cached = make_resp({{"Last-Modified", kOriginDate}, {"Date", "Sun, 06 Nov 1994 08:50:37 GMT"}, {"Age", "40"}});
    for (const auto field : {"Sun, 06 Nov 1994 08:50:37 UTC", "Sun, 06 Nov 1994 08:50:37 ut"}) {
        EXPECT_FALSE(merge_304(cached, {{"Last-Modified", kOriginDate}, {"Date", field}, {"ETag", R"("new")"}}));
        EXPECT_EQ(cached.header("Age"), "40");
        EXPECT_FALSE(cached.header("ETag"));
    }
    EXPECT_EQ(match_validators(cached, {{"Last-Modified", "Sun, 06 Nov 1994 08:49:37 UT"}}), http_cache_validator_match::none);
    EXPECT_EQ(match_validators(cached, {{"Last-Modified", kOriginDate}, {"Date", "Sun, 06 Nov 1994 08:50:37 gMt"}}), http_cache_validator_match::strong);
}

TEST(RuviaHttpPublicApi, cache_304_rejects_ambiguous_metadata_even_with_a_matching_strong_tag) {
    constexpr http_header_view tag{"ETag", R"("v1")"};
    constexpr std::array unique{tag};
    for (const auto name : {"Date", "Last-Modified"}) {
        const std::array repeated{tag, http_header_view{name, kOriginDate}, http_header_view{"Content-Encoding", "identity"}, http_header_view{name, "Sun, 06 Nov 1994 08:51:37 GMT"}};
        EXPECT_EQ(ruvia::match_http_cache_validators(repeated, unique), http_cache_validator_match::none);
        EXPECT_EQ(ruvia::match_http_cache_validators(unique, repeated), http_cache_validator_match::none);
    }

    auto cached = make_resp({tag, {"Age", "40"}, {"Cache-Control", "max-age=30"}});
    std::vector<http_header> raw{{"ETag", tag.value()}, {"Age", "40"}, {"Cache-Control", "max-age=30"}};
    for (const auto& pair : {std::array{http_header_view{"Date", kOriginDate}, http_header_view{"date", kOriginDate}}, std::array{http_header_view{"Last-Modified", kOriginDate}, http_header_view{"last-modified", "Sun, 06 Nov 1994 08:51:37 GMT"}}, std::array{http_header_view{"Content-Location", "/old"}, http_header_view{"content-location", "/new"}}, std::array{http_header_view{"Content-Disposition", "inline"}, http_header_view{"content-disposition", "attachment"}}, std::array{http_header_view{"Server", "edge-a"}, http_header_view{"server", "edge-b"}}, std::array{http_header_view{"Location", "/a"}, http_header_view{"location", "/b"}}, std::array{http_header_view{"Retry-After", "1"}, http_header_view{"retry-after", "2"}}}) {
        SCOPED_TRACE(pair[0].name());
        const std::array update{tag, pair[0], http_header_view{"Cache-Control", "max-age=90"}, pair[1]};
        for (auto target : {ruvia::editable_http_headers(raw), ruvia::editable_http_headers(cached)}) {
            EXPECT_FALSE(ruvia::merge_http_304_response_headers(target, update));
            const auto headers = target.headers();
            ASSERT_EQ(headers.size(), 3U);
            EXPECT_EQ(headers[0].value(), tag.value());
            EXPECT_EQ(headers[1].value(), "40");
            EXPECT_EQ(headers[2].value(), "max-age=30");
        }
    }
}

TEST(RuviaHttpPublicApi, cache_304_rejects_malformed_field_lines_before_filtering_or_selecting_first_values) {
    constexpr http_header_view tag{"ETag", R"("v1")"};
    auto cached = make_resp({tag, {"Age", "40"}, {"Cache-Control", "max-age=30"}});
    for (const auto field : {http_header_view{"Bad Name", "x"}, http_header_view{"Age", "1\r2"}, http_header_view{"Expires", "0\n"}, http_header_view{"Content-Type", std::string_view{"a\0b", 3}}}) {
        SCOPED_TRACE(field.name());
        EXPECT_FALSE(merge_304(cached, {tag, {"Cache-Control", "max-age=90"}, field, {"age", "1"}, {"expires", kOriginDate}}));
        EXPECT_EQ(cached.header("Cache-Control"), "max-age=30");
        EXPECT_EQ(cached.header("Age"), "40");
        EXPECT_FALSE(cached.header("Expires"));
    }
    ASSERT_TRUE(merge_304(cached, {tag, {"Age", " 10\t"}, {"age", "1"}, {"X-Label", "\tblue "}}));
    EXPECT_EQ(cached.header("Age"), "10");
    EXPECT_EQ(cached.header("X-Label"), "blue");
}

TEST(RuviaHttpPublicApi, cache_304_freshening_header_merge_aliasing_and_atomicity) {
    // Explicit zero ages stay distinct from validation directives after 304 merge.
    auto z = make_resp({{"ETag", "\"v1\""}, {"Cache-Control", "public, must-revalidate"}});
    const auto z_before = ruvia::parse_cache_control(z);
    EXPECT_TRUE(z_before.is_public() && z_before.must_revalidate() && !z_before.max_age() && !z_before.s_maxage() && ruvia::strip_http_cache_no_cache_headers(z, z_before));
    ASSERT_TRUE(merge_304(z, {{"ETag", "\"v1\""}, {"Cache-Control", "public, no-cache, max-age=0, s-maxage=0"}}));
    const auto z_after = ruvia::parse_cache_control(z);
    EXPECT_TRUE(z_after.max_age() == 0U && z_after.s_maxage() == 0U && !z_after.must_revalidate() && z_after.is_unqualified_no_cache() && !ruvia::strip_http_cache_no_cache_headers(z, z_after) && z.header("ETag") == "\"v1\"");

    // 304 merge into raw vector ignores forbidden headers & preserves Content-Type / Content-Length.
    std::vector<http_header> raw_cached{{"Content-Type", "text/plain"}, {"Content-Length", "1024"}, {"ETag", "\"v1\""}, {"Cache-Control", "max-age=60"}};
    const std::array nm{http_header_view{"ETag", "\"v1\""}, http_header_view{"Cache-Control", "max-age=300"}, http_header_view{"Content-Length", "0"}, http_header_view{"Connection", "keep-alive"}, http_header_view{"Proxy-Authentication-Info", "nextnonce=\"abc\""}, http_header_view{"forwarded", "for=192.0.2.1"}, http_header_view{"Early-Data", "1"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(raw_cached, nm));
    EXPECT_EQ(ruvia::find_unique_http_header(raw_cached, "Proxy-Authentication-Info").status_, ruvia::unique_lookup_status::absent);
    EXPECT_EQ(ruvia::find_unique_http_header(raw_cached, "Forwarded").status_, ruvia::unique_lookup_status::absent);
    EXPECT_EQ(ruvia::find_unique_http_header(raw_cached, "Early-Data").status_, ruvia::unique_lookup_status::absent);
    EXPECT_TRUE(ruvia::parse_cache_control(raw_cached).max_age() == 300U && ruvia::find_unique_http_header(raw_cached, "Content-Type").value_ == "text/plain" && ruvia::find_unique_http_header(raw_cached, "Content-Length").value_ == "1024" && ruvia::find_unique_http_header(raw_cached, "ETag").value_ == "\"v1\"");

    // Received metadata updates the stored response without changing its body.
    auto cl = make_resp({{"ETag", R"("menu-v1")"}, {"Content-Language", "en"}, {"Content-Disposition", "attachment; filename=old.txt"}}, "Menu");
    ASSERT_TRUE(merge_304(cl, {{"ETag", R"("menu-v1")"}, {"content-language", "en, fr"}, {"content-disposition", "attachment; filename=menu.txt"}}));
    EXPECT_TRUE(cl.header("Content-Language") == "en, fr" && cl.body() == "Menu");
    EXPECT_EQ(cl.header("Content-Disposition"), "attachment; filename=menu.txt");
    auto cl_out = cl.headers().clone();
    ruvia::sanitize_http_304_response_headers(cl_out);
    EXPECT_TRUE(!cl_out.header("Content-Language") && !cl_out.header("Content-Disposition") && cl_out.header("ETag") == R"("menu-v1")");

    // Self-aliasing: partial view into cached vector, and full self-merge of http_response_headers.
    std::vector<http_header> aliased{{"X-First", "1"}, {"ETag", "\"v1\""}, {"Cache-Control", "max-age=60"}, {"X-Refresh", "old-value-borrowed-from-the-cached-header"}};
    const std::array aliased_val{http_header_view{aliased[1].name(), aliased[1].value()}, http_header_view{aliased[2].name(), aliased[2].value()}, http_header_view{"x-refresh", aliased[3].value().substr(4)}, http_header_view{"X-Refresh", "external-value"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(aliased, aliased_val));
    ASSERT_EQ(aliased.size(), 5U);
    EXPECT_TRUE(ruvia::find_unique_http_header(aliased, "X-First").value_ == "1" && aliased[3].value() == "value-borrowed-from-the-cached-header" && aliased[4].value() == "external-value");

    ruvia::http_response_headers self_hdrs;
    self_hdrs.header("ETag", R"("v1")");
    self_hdrs.header("Content-Type", "text/plain");
    self_hdrs.header("Age", "42, 75");
    for (unsigned i = 0; i < 20; ++i) {
        self_hdrs.header("X-Update", std::to_string(i), http_response_header_mode::append);
    }
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(self_hdrs, self_hdrs));
    EXPECT_TRUE(self_hdrs.header("Content-Type") == "text/plain" && self_hdrs.header("Age") == "42" && self_hdrs.header("ETag") == R"("v1")");
    unsigned next = 0;
    for (const auto& f : self_hdrs) {
        if (ruvia::http_ascii_equals_ignore_case(f.name(), "X-Update")) {
            EXPECT_EQ(f.value(), std::to_string(next++));
        }
    }
    EXPECT_EQ(next, 20U);

    // Singleton positions, Set-Cookie target rules, invalid Age discard, and failed-write atomicity.
    constexpr std::array pos_val{http_header_view{"Date", "Sun, 06 Nov 1994 08:51:37 GMT"}, http_header_view{"X-List", "first"}, http_header_view{"Content-Location", "/current"}, http_header_view{"Set-Cookie", "sid=first; Path=/"}, http_header_view{"x-list", "second"}, http_header_view{"set-cookie", "sid=other; Path=/other"}, http_header_view{"SET-COOKIE", "sid=last; Path=/"}};
    std::vector<http_header> raw_t;
    ruvia::http_response_headers resp_t;
    for (auto target : {ruvia::editable_http_headers(raw_t), ruvia::editable_http_headers(resp_t)}) {
        target.set("X-List", "obsolete");
        target.set("X-Keep", "preserved");
        target.append("x-list", "also obsolete");
        target.set("Age", "56");
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(target, pos_val));
        const auto res = target.headers();
        ASSERT_EQ(res.size(), 8U);
        EXPECT_TRUE(res[0].value() == "preserved" && res[1].value() == "Sun, 06 Nov 1994 08:51:37 GMT" && res[2].value() == "first" && res[3].value() == "/current" && res[5].value() == "second");
        EXPECT_TRUE(res[4].value() == "sid=first; Path=/" && res[6].value() == "sid=other; Path=/other" && res[7].value() == "sid=last; Path=/");
    }
    resp_t.header("x-list", "collapsed");
    EXPECT_EQ(ruvia::find_unique_http_header(resp_t, "X-List").value_, "collapsed");

    constexpr std::array bad_age_val{http_header_view{"Age", "invalid"}, http_header_view{"age", "10"}, http_header_view{"Content-Type", "text/html"}};
    std::vector<http_header> raw_a{{"AGE", "80"}, {"aGe", "90"}};
    ruvia::http_response_headers resp_a;
    resp_a.header("Age", "80");
    for (auto target : {ruvia::editable_http_headers(raw_a), ruvia::editable_http_headers(resp_a)}) {
        target.set("Content-Type", "text/plain");
        target.set("X-Keep", "preserved");
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(target, bad_age_val));
        const auto res = target.headers();
        EXPECT_TRUE(res.size() == 2U && res[0].value() == "text/plain" && res[1].value() == "preserved");
    }

    // Replaces multiline Cache-Control, Allow, Accept-Ranges; preserves omitted Date/Expires/CC/Vary; uses first Expires & Age.
    auto cc_rep = make_resp({{"Content-Type", "text/plain"}, {"ETag", "\"v1\""}, {"Cache-Control", "max-age=30, must-revalidate"}, {"cache-control", "stale-if-error=15"}}, "cached representation");
    ASSERT_TRUE(merge_304(cc_rep, {{"ETag", "\"v1\""}, {"Date", "Sun, 06 Nov 1994 08:51:37 GMT"}, {"Cache-Control", R"(public, max-age=90, policy="stable, no-transform")"}, {"cache-control", "MAX-AGE=900, s-maxage=240, proxy-revalidate"}}));
    const auto rep_cc = ruvia::parse_cache_control(cc_rep);
    EXPECT_TRUE(rep_cc.max_age() == 90U && rep_cc.s_maxage() == 240U && rep_cc.is_public() && rep_cc.proxy_revalidate() && !rep_cc.no_transform() && !rep_cc.must_revalidate() && !rep_cc.stale_if_error());
    EXPECT_TRUE(cc_rep.status() == ruvia::http_status::ok && cc_rep.header("Content-Type") == "text/plain" && cc_rep.body() == "cached representation");

    auto omit = make_resp({{"ETag", "\"v1\""}, {"Date", kOriginDate}, {"Expires", "Sun, 06 Nov 1994 08:50:37 GMT"}, {"Cache-Control", "max-age=60"}, {"Age", "40"}});
    ASSERT_TRUE(merge_304(omit, {{"ETag", "\"v1\""}}));
    EXPECT_TRUE(omit.header("Date") == kOriginDate && omit.header("Expires") == "Sun, 06 Nov 1994 08:50:37 GMT" && ruvia::parse_cache_control(omit).max_age() == 60U && !omit.header("Age"));

    auto first_ea = make_resp({{"ETag", "\"v1\""}, {"Date", kOriginDate}, {"Expires", "Sun, 06 Nov 1994 08:50:37 GMT"}, {"Age", "70"}});
    std::array ea_val{http_header_view{"ETag", "\"v1\""}, http_header_view{"Date", "Sun, 06 Nov 1994 08:51:37 GMT"}, http_header_view{"Expires", "Sun, 06 Nov 1994 08:55:37 GMT"}, http_header_view{"Age", "0010 \t, 100"}, http_header_view{"expires", "Sun, 06 Nov 1994 09:55:37 GMT"}, http_header_view{"age", "200"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(first_ea, ea_val));
    EXPECT_TRUE(first_ea.header("Date") == "Sun, 06 Nov 1994 08:51:37 GMT" && first_ea.header("Expires") == "Sun, 06 Nov 1994 08:55:37 GMT" && ruvia::find_unique_http_header(first_ea, "Age").value_ == "0010");
    EXPECT_EQ(ruvia::compute_http_cache_age(first_ea, 784111896, 784111898, 784111900), 14U);
    ea_val[3] = {"Age", "invalid, 100"};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(first_ea, ea_val));
    EXPECT_FALSE(first_ea.header("Age").has_value());

    auto ml_ar = make_resp({{"ETag", "\"v1\""}, {"Allow", "GET, HEAD, PUT"}, {"Accept-Ranges", "none"}});
    ASSERT_TRUE(merge_304(ml_ar, {{"ETag", "\"v1\""}, {"Allow", "GET, HEAD"}, {"Accept-Ranges", "bytes"}, {"allow", "OPTIONS"}, {"accept-ranges", "example-units"}}));
    EXPECT_EQ(collect_values(ml_ar, "Allow"), (std::vector<std::string_view>{"GET, HEAD", "OPTIONS"}));
    EXPECT_EQ(collect_values(ml_ar, "Accept-Ranges"), (std::vector<std::string_view>{"bytes", "example-units"}));

    // Multiline Vary & Content-Location under weak match; omitted Vary preserved when ETag weakens.
    auto wv = make_resp({{"ETag", R"(W/"guide-en-v1")"}, {"Date", kOriginDate}, {"Vary", "Accept"}, {"Vary", "Accept-Language"}, {"Content-Location", "/guides/en/previous.txt"}}, "Guide");
    const std::initializer_list<http_header_view> wv_val{{"ETag", R"(W/"guide-en-v1")"}, {"Date", "Sun, 06 Nov 1994 08:51:37 GMT"}, {"Vary", "Accept"}, {"vary", "Accept-Language"}, {"content-location", "/guides/en/current.txt"}};
    EXPECT_EQ(match_validators(wv, wv_val), http_cache_validator_match::weak);
    ASSERT_TRUE(merge_304(wv, wv_val));
    EXPECT_EQ(collect_values(wv, "Vary"), (std::vector<std::string_view>{"Accept", "Accept-Language"}));
    EXPECT_TRUE(ruvia::find_unique_http_header(wv, "Content-Location").value_ == "/guides/en/current.txt" && wv.body() == "Guide");

    auto ov = make_resp({{"Date", "Wed, 21 Oct 2015 07:27:00 GMT"}, {"ETag", R"("guide-v1")"}, {"Vary", "Accept-Language"}}, "Guide");
    ASSERT_TRUE(merge_304(ov, {{"Date", "Wed, 21 Oct 2015 07:29:00 GMT"}, {"ETag", R"(W/"guide-v1")"}}));
    EXPECT_TRUE(ruvia::find_unique_http_header(ov, "Date").value_ == "Wed, 21 Oct 2015 07:29:00 GMT" && ruvia::find_unique_http_header(ov, "ETag").value_ == R"(W/"guide-v1")" && ov.body() == "Guide");
    const auto ov_vary = ruvia::parse_http_vary(ov.headers());
    const std::array en_req{http_header_view{"Accept-Language", "en"}}, fr_req{http_header_view{"Accept-Language", "fr"}};
    EXPECT_TRUE(ruvia::http_vary_requests_match(ov_vary, en_req, en_req) && !ruvia::http_vary_requests_match(ov_vary, en_req, fr_req));
}

TEST(RuviaHttpPublicApi, cache_304_freshening_uses_the_same_rfc850_window_for_both_responses) {
    constexpr std::string_view modified = "Sunday, 06-Nov-94 08:49:37 GMT";
    constexpr std::string_view date = "Sunday, 06-Nov-94 08:50:37 GMT";
    constexpr std::string_view imf_date = "Sun, 06 Nov 1994 08:50:37 GMT";
    auto cached = make_resp({{"Last-Modified", kOriginDate}, {"Date", imf_date}, {"Cache-Control", "max-age=30"}, {"Age", "20"}});
    constexpr std::array update{http_header_view{"Last-Modified", modified}, http_header_view{"Date", date}, http_header_view{"Cache-Control", "max-age=90"}};
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, update));
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(cached, update, std::time_t{4'102'444'800}));  // 2100
    EXPECT_TRUE(cached.header("Cache-Control") == "max-age=30" && cached.header("Age") == "20");
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, update, kOriginTime));
    EXPECT_TRUE(cached.header("Cache-Control") == "max-age=90" && !cached.header("Age"));

    // A new ETag requires matching strong dates, including the stored RFC 850 Date.
    constexpr std::array tagged{http_header_view{"Last-Modified", kOriginDate}, http_header_view{"Date", imf_date}, http_header_view{"ETag", R"("v1")"}};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(cached, tagged, kOriginTime));
    EXPECT_EQ(cached.header("ETag"), R"("v1")");
}

TEST(RuviaHttpPublicApi, cache_304_freshening_age_epoch_and_saturation) {
    constexpr std::time_t val_t{784111897};
    for (const bool has_age : {false, true}) {
        auto c = make_resp({{"ETag", "\"v1\""}, {"Date", kOriginDate}, {"Expires", "Sun, 06 Nov 1994 08:50:37 GMT"}, {"Age", "70"}, {"Cache-Control", "max-age=30, s-maxage=60"}});
        const std::array nm{http_header_view{"ETag", "\"v1\""}, http_header_view{"Date", "Sun, 06 Nov 1994 08:51:37 GMT"}, http_header_view{"Expires", "Sun, 06 Nov 1994 08:55:37 GMT"}, http_header_view{"Cache-Control", "max-age=90"}, http_header_view{"Cache-Control", "s-maxage=240"}, http_header_view{"aGe", "10"}};
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(c, std::span(nm).first(nm.size() - (has_age ? 0U : 1U))));
        EXPECT_EQ(c.header("Age"), has_age ? std::optional<std::string_view>("10") : std::nullopt);
        EXPECT_TRUE(c.header("Expires") == "Sun, 06 Nov 1994 08:55:37 GMT" && ruvia::parse_cache_control(c).max_age() == 90U && ruvia::parse_cache_control(c).s_maxage() == 240U);
        EXPECT_EQ(ruvia::compute_http_cache_age(c, val_t - 1, val_t + 1, val_t + 3), has_age ? 14U : 4U);
    }

    // Epoch Date is a genuine Date (apparent age 3 beats delay 2); stored policy kept.
    constexpr std::string_view epoch = "Thu, 01 Jan 1970 00:00:00 GMT";
    constexpr std::string_view ep_exp = "Thu, 01 Jan 1970 00:01:00 GMT";
    for (const bool has_age : {false, true}) {
        auto c = make_resp({{"ETag", "W/\"v1\""}, {"Date", "Wed, 31 Dec 1969 23:58:00 GMT"}, {"Age", "100"}, {"Cache-Control", "public, s-maxage=120"}, {"Expires", ep_exp}});
        const std::array nm{http_header_view{"ETag", "W/\"v1\""}, http_header_view{"Date", epoch}, http_header_view{"Age", "0"}};
        ASSERT_TRUE(ruvia::merge_http_304_response_headers(c, std::span(nm).first(nm.size() - (has_age ? 0U : 1U))));
        const auto cc = ruvia::parse_cache_control(c);
        EXPECT_TRUE(c.header("Date") == epoch && c.header("Expires") == ep_exp && cc.is_public() && !cc.max_age() && cc.s_maxage() == 120U);
        EXPECT_EQ(c.header("Age"), has_age ? std::optional<std::string_view>("0") : std::nullopt);
        EXPECT_TRUE(ruvia::compute_http_cache_age(c, 1, 3, 3) == 3U && ruvia::compute_http_cache_age(c, 1, 3, 60) == 60U);
    }

    // Large validation Age saturates cleanly across the epoch.
    auto sat = make_resp({{"ETag", "\"v1\""}, {"Age", "70"}});
    ASSERT_TRUE(merge_304(sat, {{"ETag", "\"v1\""}, {"Date", "Wed, 31 Dec 1969 23:59:59 GMT"}, {"Age", "18446744073709551608"}}));
    for (const auto& [r, n, exp] : std::array<std::tuple<std::time_t, std::time_t, std::uint64_t>, 5>{{{1, 1, kMaxU64 - 4U}, {1, 4, kMaxU64 - 1U}, {1, 5, kMaxU64}, {1, 6, kMaxU64}, {6, 6, kMaxU64}}}) {
        EXPECT_EQ(ruvia::compute_http_cache_age(sat, -2, r, n), exp);
    }
}

TEST(RuviaHttpPublicApi, cache_validators_etags_content_encoding_and_dates) {
    // ETag & Content-Encoding matching before mutation + ETag weakening.
    auto cached = make_resp({{"ETag", "\"v1\""}, {"Content-Encoding", "gzip"}, {"Cache-Control", "max-age=30"}});
    EXPECT_FALSE(merge_304(cached, {{"ETag", "\"v2\""}, {"Cache-Control", "max-age=900"}}));
    EXPECT_EQ(cached.header("Cache-Control"), "max-age=30");
    EXPECT_EQ(match_validators(cached, {{"ETag", "\"v1\""}, {"Content-Encoding", "br"}}), http_cache_validator_match::none);
    EXPECT_FALSE(merge_304(cached, {{"ETag", "\"v1\""}, {"Content-Encoding", "br"}}));
    EXPECT_EQ(match_validators(cached, {{"ETag", "W/\"v1\""}, {"Content-Encoding", "GZip"}, {"Cache-Control", "max-age=60"}}), http_cache_validator_match::weak);
    EXPECT_TRUE(merge_304(cached, {{"ETag", "W/\"v1\""}, {"Content-Encoding", "GZip"}, {"Cache-Control", "max-age=60"}}));
    EXPECT_TRUE(cached.header("Cache-Control") == "max-age=60" && cached.header("Content-Encoding") == "gzip");
    cached.header("ETag", "\"v1\"");
    EXPECT_TRUE(ruvia::weaken_http_cache_etag(cached) && cached.header("ETag") == "W/\"v1\"");
    EXPECT_TRUE(ruvia::weaken_http_cache_etag(cached) && cached.header("ETag") == "W/\"v1\"");
    EXPECT_EQ(match_validators(cached, {{"ETag", "\"v1\""}}), http_cache_validator_match::none);

    // Boundary OWS on weakening; repeated ETag refuses weakening and matches none.
    std::vector<http_header> ws_etag{{"ETag", "\t\"v1\"\t "}};
    const std::array strong_v1{http_header_view{"ETag", "\"v1\""}};
    EXPECT_EQ(ruvia::match_http_cache_validators(ws_etag, strong_v1), http_cache_validator_match::strong);
    ASSERT_TRUE(ruvia::weaken_http_cache_etag(ws_etag));
    EXPECT_EQ(ruvia::find_unique_http_header(ws_etag, "ETag").value_, "W/\"v1\"");
    EXPECT_EQ(ruvia::match_http_cache_validators(ws_etag, strong_v1), http_cache_validator_match::none);

    std::vector<http_header> dup_etag{{"ETag", "\"v1\""}, {"ETag", "\"v1\""}};
    EXPECT_FALSE(ruvia::weaken_http_cache_etag(dup_etag));
    EXPECT_TRUE(dup_etag[0].value() == "\"v1\"" && dup_etag[1].value() == "\"v1\"");
    EXPECT_EQ(ruvia::match_http_cache_validators(dup_etag, strong_v1), http_cache_validator_match::none);

    // Multiline Content-Encoding stacks (aliases, order sensitivity, trailing validators/bad tokens/empty lines).
    const std::array ce_cached{http_header_view{"ETag", "\"v1\""}, http_header_view{"Content-Encoding", "gzip"}, http_header_view{"Content-Encoding", "br"}};
    const std::array ce_same{http_header_view{"ETag", "\"v1\""}, http_header_view{"Content-Encoding", "x-gzip, BR"}};
    const std::array ce_reord{http_header_view{"ETag", "\"v1\""}, http_header_view{"Content-Encoding", "br, gzip"}};
    EXPECT_EQ(ruvia::match_http_cache_validators(ce_cached, ce_same), http_cache_validator_match::strong);
    EXPECT_EQ(ruvia::match_http_cache_validators(ce_cached, ce_reord), http_cache_validator_match::none);

    const std::array ce_stored{http_header_view{"Content-Encoding", "gzip, br"}, http_header_view{"ETag", R"("stored")"}};
    std::array ce_val{http_header_view{"ETag", R"("stored")"}, http_header_view{"Content-Encoding", " , x-gzip,"}, http_header_view{"Content-Encoding", "br"}, http_header_view{"etag", R"("other")"}};
    EXPECT_EQ(ruvia::match_http_cache_validators(ce_stored, std::span(ce_val).first(1)), http_cache_validator_match::strong);
    EXPECT_EQ(ruvia::match_http_cache_validators(ce_stored, std::span(ce_val).first(3)), http_cache_validator_match::strong);
    EXPECT_EQ(ruvia::match_http_cache_validators(ce_stored, ce_val), http_cache_validator_match::none);
    ce_val[3] = {"Content-Encoding", "bad token"};
    EXPECT_EQ(ruvia::match_http_cache_validators(ce_stored, ce_val), http_cache_validator_match::none);
    ce_val[1] = {"Content-Encoding", ""};
    EXPECT_EQ(ruvia::match_http_cache_validators(ce_stored, std::span(ce_val).first(2)), http_cache_validator_match::none);

    // Legacy compress / x-compress aliases without reordering.
    auto lc = make_resp({{"ETag", "\"legacy-v1\""}, {"Content-Encoding", "compress, br"}, {"Cache-Control", "max-age=30"}});
    const std::initializer_list<http_header_view> legacy{{"ETag", "\"legacy-v1\""}, {"Content-Encoding", "X-Compress, br"}, {"Cache-Control", "max-age=120"}};
    EXPECT_EQ(match_validators(lc, legacy), http_cache_validator_match::strong);
    EXPECT_EQ(ruvia::match_http_cache_validators(std::span(legacy), lc.headers()), http_cache_validator_match::strong);
    EXPECT_TRUE(merge_304(lc, legacy));
    EXPECT_TRUE(ruvia::parse_cache_control(lc).max_age() == 120U && lc.header("Content-Encoding") == "compress, br");
    EXPECT_FALSE(merge_304(lc, {{"ETag", "\"legacy-v1\""}, {"Content-Encoding", "br, x-compress"}}));

    // Last-Modified 60s strength threshold, unvalidated merge, and adding ETag only on strong Last-Modified.
    auto lm = make_resp({{"Last-Modified", "Wed, 21 Oct 2015 07:28:00 GMT"}, {"Date", "Wed, 21 Oct 2015 07:28:59 GMT"}});
    EXPECT_EQ(match_validators(lm, {{"Last-Modified", "Wed, 21 Oct 2015 07:28:00 GMT"}}), http_cache_validator_match::weak);
    const std::initializer_list<http_header_view> strong_date{{"Last-Modified", "Wed, 21 Oct 2015 07:28:00 GMT"}, {"Date", "Wed, 21 Oct 2015 07:29:00 GMT"}, {"Cache-Control", "max-age=120"}};
    EXPECT_FALSE(merge_304(lm, strong_date));
    EXPECT_EQ(lm.header("Date"), "Wed, 21 Oct 2015 07:28:59 GMT");
    EXPECT_FALSE(lm.header("Cache-Control"));
    lm.header("Date", "Wed, 21 Oct 2015 07:29:00 GMT");
    EXPECT_TRUE(merge_304(lm, strong_date));
    EXPECT_EQ(lm.header("Cache-Control"), "max-age=120");
    // A strong stored date cannot promote a weak 304 to a multi-entry update.
    EXPECT_EQ(match_validators(lm, {{"Last-Modified", "Wed, 21 Oct 2015 07:28:00 GMT"}}), http_cache_validator_match::weak);
    EXPECT_EQ(match_validators(lm, {{"Last-Modified", "Wed, 21 Oct 2015 07:28:00 GMT"}, {"Date", "Wed, 21 Oct 2015 07:28:59 GMT"}}), http_cache_validator_match::weak);
    EXPECT_EQ(match_validators(lm, strong_date), http_cache_validator_match::strong);
    EXPECT_EQ(match_validators(lm, {{"Last-Modified", "Wed, 21 Oct 2015 07:27:59 GMT"}}), http_cache_validator_match::none);
    EXPECT_FALSE(merge_304(lm, {}));
    http_response unvalidated;
    EXPECT_TRUE(merge_304(unvalidated, {}));

    for (const std::string_view etag : {"\"v1\"", "W/\"v1\""}) {
        auto c = make_resp({{"Date", "Wed, 21 Oct 2015 07:26:59 GMT"}, {"Last-Modified", "Wed, 21 Oct 2015 07:26:00 GMT"}, {"Cache-Control", "max-age=60"}});
        EXPECT_FALSE(merge_304(c, {{"Date", "Wed, 21 Oct 2015 07:27:00 GMT"}, {"Last-Modified", "Wed, 21 Oct 2015 07:26:00 GMT"}, {"ETag", etag}, {"Cache-Control", "max-age=300"}}));
        EXPECT_TRUE(!c.header("ETag") && c.header("Cache-Control") == "max-age=60");
        c.header("Date", "Wed, 21 Oct 2015 07:27:00 GMT");
        EXPECT_FALSE(merge_304(c, {{"Date", "Wed, 21 Oct 2015 07:26:59 GMT"}, {"Last-Modified", "Wed, 21 Oct 2015 07:26:00 GMT"}, {"ETag", etag}, {"Cache-Control", "max-age=300"}}));
        EXPECT_EQ(match_validators(c, {{"Date", "Wed, 21 Oct 2015 07:27:00 GMT"}, {"Last-Modified", "Wed, 21 Oct 2015 07:26:00 GMT"}, {"ETag", etag}, {"Cache-Control", "max-age=300"}}), http_cache_validator_match::strong);
        ASSERT_TRUE(merge_304(c, {{"Date", "Wed, 21 Oct 2015 07:27:00 GMT"}, {"Last-Modified", "Wed, 21 Oct 2015 07:26:00 GMT"}, {"ETag", etag}, {"Cache-Control", "max-age=300"}}));
        EXPECT_TRUE(c.header("ETag") == etag && c.header("Cache-Control") == "max-age=300");
        // Each strong validator identifies the response independently (RFC 9111 §4.3.4).
        EXPECT_FALSE(merge_304(c, {{"Date", "Wed, 21 Oct 2015 07:26:59 GMT"}, {"Last-Modified", "Wed, 21 Oct 2015 07:26:00 GMT"}, {"ETag", "\"v2\""}, {"Cache-Control", "max-age=900"}}));
        EXPECT_TRUE(c.header("ETag") == etag && c.header("Cache-Control") == "max-age=300");
        ASSERT_TRUE(merge_304(c, {{"Date", "Wed, 21 Oct 2015 07:27:00 GMT"}, {"Last-Modified", "Wed, 21 Oct 2015 07:26:00 GMT"}, {"ETag", "\"v2\""}, {"Cache-Control", "max-age=900"}}));
        EXPECT_TRUE(c.header("ETag") == "\"v2\"" && c.header("Cache-Control") == "max-age=900");
    }

    // A weak ETag match cannot override a conflicting strong Last-Modified in a 304.
    auto tagged = make_resp({{"ETag", R"(W/"v1")"}, {"Last-Modified", kOriginDate}, {"Date", "Sun, 06 Nov 1994 08:50:37 GMT"}});
    std::array validation{http_header_view{"ETag", R"(W/"v1")"}, http_header_view{"Last-Modified", "Sun, 06 Nov 1994 08:49:38 GMT"}, http_header_view{"Date", "Sun, 06 Nov 1994 08:50:38 GMT"}};
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(tagged, validation));
    EXPECT_EQ(tagged.header("Last-Modified"), kOriginDate);
    validation[2] = {"Date", "Sun, 06 Nov 1994 08:50:37 GMT"};
    EXPECT_EQ(ruvia::match_http_cache_validators(tagged, validation), http_cache_validator_match::weak);
    validation[1] = {"Last-Modified", kOriginDate};
    EXPECT_EQ(ruvia::match_http_cache_validators(tagged, validation), http_cache_validator_match::strong);

    // A weak stored tag cannot establish a strong match, but an independent
    // shared strong Last-Modified can identify the representation for update.
    validation[0] = {"ETag", R"("v1")"};
    validation[2] = {"Date", "Sun, 06 Nov 1994 08:50:36 GMT"};
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(tagged, validation));
    EXPECT_EQ(tagged.header("ETag"), R"(W/"v1")");
    validation[2] = {"Date", "Sun, 06 Nov 1994 08:50:37 GMT"};
    ASSERT_TRUE(ruvia::merge_http_304_response_headers(tagged, validation));
    EXPECT_EQ(tagged.header("ETag"), R"("v1")");

    validation[0] = {"ETag", R"(W/"new")"};
    EXPECT_EQ(ruvia::match_http_cache_validators(tagged, validation), http_cache_validator_match::strong);
    const auto changed = validation;
    validation[0] = {"ETag", "unquoted"};
    EXPECT_FALSE(ruvia::merge_http_304_response_headers(tagged, validation));
    EXPECT_EQ(ruvia::match_http_cache_validators(validation, changed), http_cache_validator_match::none);
    EXPECT_FALSE(merge_304(tagged, {changed[0], changed[1], changed[2], {"ETag", R"("v1")"}}));
    EXPECT_FALSE(merge_304(tagged, {changed[0], changed[1], changed[2], {"Content-Encoding", "br"}}));
    EXPECT_EQ(tagged.header("ETag"), R"("v1")");
    ASSERT_TRUE(merge_304(tagged, {{"ETag", R"("v1")"}, {"Last-Modified", "Sun, 06 Nov 1994 08:49:36 GMT"}, validation[2]}));
    EXPECT_EQ(tagged.header("Last-Modified"), "Sun, 06 Nov 1994 08:49:36 GMT");

    // Leap second stays distinct from midnight and counts as 1s toward 60s validator strength.
    constexpr std::string_view leap = "Sat, 31 Dec 2016 23:59:60 GMT";
    constexpr std::string_view mid = "Sun, 01 Jan 2017 00:00:00 GMT";
    for (const auto& [stored, diff, same] : std::array<std::array<std::string_view, 3>, 2>{{{leap, mid, "sat dec 31 23:59:60 2016"}, {mid, leap, "sun jan  1 00:00:00 2017"}}}) {
        auto c = make_resp({{"Last-Modified", stored}, {"Date", "Sun, 01 Jan 2017 00:01:00 GMT"}, {"Cache-Control", "max-age=30"}});
        EXPECT_FALSE(merge_304(c, {{"Last-Modified", diff}, {"Cache-Control", "max-age=120"}}));
        EXPECT_TRUE(ruvia::parse_cache_control(c).max_age() == 30U && c.header("Last-Modified") == stored);
        EXPECT_EQ(match_validators(c, {{"Last-Modified", same}, {"Date", "Sun, 01 Jan 2017 00:01:00 GMT"}}), http_cache_validator_match::strong);
        ASSERT_TRUE(merge_304(c, {{"Last-Modified", same}, {"Cache-Control", "max-age=120"}}));
        EXPECT_EQ(ruvia::parse_cache_control(c).max_age(), 120U);
    }
    // The leap second can also lie strictly between the two timestamps.
    constexpr std::string_view before = "Sat, 31 Dec 2016 23:59:01 GMT";
    auto crossing = make_resp({{"Last-Modified", before}, {"Date", leap}});
    EXPECT_EQ(match_validators(crossing, {{"Last-Modified", before}}), http_cache_validator_match::weak);
    crossing.header("Date", mid);
    EXPECT_EQ(match_validators(crossing, {{"Last-Modified", before}, {"Date", mid}}), http_cache_validator_match::strong);
    ASSERT_TRUE(merge_304(crossing, {{"Last-Modified", before}, {"Date", mid}, {"ETag", "\"after\""}}));
    EXPECT_EQ(crossing.header("ETag"), "\"after\"");

    auto ls = make_resp({{"Last-Modified", leap}, {"Date", "Sun, 01 Jan 2017 00:00:58 GMT"}});
    EXPECT_EQ(match_validators(ls, {{"Last-Modified", "Sat Dec 31 23:59:60 2016"}}), http_cache_validator_match::weak);
    ls.header("Date", "Sun, 01 Jan 2017 00:00:59 GMT");
    EXPECT_EQ(match_validators(ls, {{"Last-Modified", "Sat Dec 31 23:59:60 2016"}, {"Date", "Sun, 01 Jan 2017 00:00:59 GMT"}}), http_cache_validator_match::strong);
    EXPECT_EQ(match_validators(ls, {{"Last-Modified", mid}}), http_cache_validator_match::none);
    ls.header("Last-Modified", mid);
    EXPECT_EQ(match_validators(ls, {{"Last-Modified", mid}}), http_cache_validator_match::weak);
    ls.header("Date", "Sun, 01 Jan 2017 00:01:00 GMT");
    EXPECT_EQ(match_validators(ls, {{"Last-Modified", mid}, {"Date", "Sun, 01 Jan 2017 00:01:00 GMT"}}), http_cache_validator_match::strong);
}
