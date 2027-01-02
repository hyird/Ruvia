#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio.hpp>
#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_response.h"
#include "ruvia/middleware.h"
#include "ruvia/model_json.h"
#include "ruvia/routes.h"
#include "ruvia/session.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"
#include "worker_task_fixture.h"

namespace context_request_lookups_tests {

using ruvia::default_error_code;
using ruvia::http_error_value;
using ruvia::http_header_view;

template <typename offer_type>
concept negotiates_braced_offer = requires(const ruvia::context_request& request, offer_type&& offer) {
    request.negotiate(ruvia::context_request::negotiable_field::media_type, {std::forward<offer_type>(offer)});
};

template <typename offers_type>
concept negotiates_offer_range = requires(const ruvia::context_request& request, offers_type&& offers) {
    request.negotiate(ruvia::context_request::negotiable_field::media_type, std::forward<offers_type>(offers));
};

static_assert(negotiates_braced_offer<const char (&)[10]>);
static_assert(negotiates_braced_offer<std::string&>);
static_assert(negotiates_braced_offer<const std::string&>);
static_assert(negotiates_offer_range<std::vector<std::string_view>&>);
static_assert(negotiates_offer_range<const std::vector<std::string_view>&>);
static_assert(negotiates_offer_range<std::array<std::string_view, 1>&>);
static_assert(negotiates_offer_range<const std::array<std::string_view, 1>&>);
static_assert(negotiates_offer_range<std::array<std::string_view, 1>>);
static_assert(negotiates_offer_range<std::span<const std::string_view>>);
static_assert(negotiates_offer_range<std::initializer_list<std::string_view>&>);
static_assert(negotiates_offer_range<std::initializer_list<std::string_view>>);
static_assert(!negotiates_offer_range<std::vector<std::string>&>);
static_assert(!negotiates_offer_range<std::vector<std::string>>);
static_assert(!negotiates_offer_range<std::array<std::string, 1>&>);
static_assert(!negotiates_offer_range<std::array<std::string, 1>>);

static_assert(std::is_copy_constructible_v<ruvia::http_error_value>);
static_assert(std::is_nothrow_move_constructible_v<ruvia::http_error_value>);
static_assert(std::is_copy_assignable_v<ruvia::http_error_value>);
static_assert(std::is_nothrow_move_assignable_v<ruvia::http_error_value>);
static_assert(std::is_copy_constructible_v<ruvia::http_client_failure>);
static_assert(std::is_nothrow_move_constructible_v<ruvia::http_client_failure>);
static_assert(std::is_copy_assignable_v<ruvia::http_client_failure>);
static_assert(std::is_nothrow_move_assignable_v<ruvia::http_client_failure>);

ruvia::test_request make_request(std::string_view target, std::initializer_list<http_header_view> headers = {}, std::string_view method = "GET") {
    auto request = ruvia::test_request::method(method, target);
    for (const auto& h : headers) {
        request.append_header(h.name(), h.value());
    }
    return request;
}

template <typename resp_t>
std::size_t count_header(const resp_t& resp, std::string_view name) {
    std::size_t n = 0;
    for (const auto& h : resp.headers()) {
        if (h.name() == name) {
            ++n;
        }
    }
    return n;
}

TEST(Ruvia, context_request_negotiation_priority_headers_and_conditional_delegation) {
    using field = ruvia::context_request::negotiable_field;
    const std::string offer = "application/problem+json";
    const std::vector<std::string_view> vec_offers{"text/html", offer};
    const std::array<std::string_view, 2> arr_offers{"text/html", offer};
    std::optional<std::string_view> sel, vec_sel, arr_sel;
    const auto neg_resp = ruvia::test::with_context(make_request("/", {{"Accept", offer}}), [&](ruvia::context& c) -> ruvia::task<void> {
        EXPECT_FALSE(c.request().negotiate(field::media_type, {}).has_value());
        sel = c.request().negotiate(field::media_type, {"text/html", offer});
        vec_sel = c.request().negotiate(field::media_type, vec_offers);
        arr_sel = c.request().negotiate(field::media_type, arr_offers);
        c.response().set(ruvia::response::body({.status_ = ruvia::http_status::no_content}));
        co_return;
    });
    EXPECT_EQ(neg_resp.status(), ruvia::http_status::no_content);
    for (const auto& s : {sel, vec_sel, arr_sel}) {
        ASSERT_TRUE(s.has_value());
        EXPECT_TRUE(*s == offer && s->data() == offer.data());
    }

    // All four Accept* fields + Priority combination + header_fields + conditional header delegation.
    auto req = make_request("/", {
                                     {"Accept", "text/*;q=0.9"},
                                     {"aCcEpT", "text/plain;q=0;format=flowed"},
                                     {"Accept", R"(application/json;q=0.6, application/json;profile="compact)"},
                                     {"Accept", "image/png"},
                                     {"aCcEpT", R"(v2";q=0.8)"},
                                     {"Accept-Encoding", "*;q=0.9, br;q=0.4, zstd;q=0.8"},
                                     {"Accept-Encoding", "x-gzip;q=0, compress;q=0, identity;q=0"},
                                     {"Accept-Language", "en;q=0.9, fr;q=0.7"},
                                     {"Accept-Language", "en-GB;q=0"},
                                     {"Accept-Charset", "*;q=0.8"},
                                     {"Accept-Charset", "latin1;q=0, csUTF8;q=0.5"},
                                     {"Priority", "extra=\"alpha"},
                                     {"X-Trace", "a"},
                                     {"priority", "beta\", u=1, i"},
                                     {"X-Trace", "b"},
                                     {"X-Other", "c"},
                                     {"If-None-Match", R"("v1")"},
                                     {"If-None-Match", R"("v2")"},
                                     {"If-Modified-Since", "Sun, 06 Nov 1994 08:49:37 GMT"},
                                     {"Range", "bytes=0-15"},
                                 });
    (void)ruvia::test::with_context(req, [](ruvia::context& c) -> ruvia::task<void> {
        const auto v = c.request();
        EXPECT_EQ(v.negotiate(field::media_type, {"text/plain;format=flowed", "application/json", "text/plain"}), "text/plain");
        EXPECT_FALSE(v.negotiate(field::media_type, {"text/plain;format=flowed"}).has_value());
        constexpr std::string_view profile = R"(application/json;profile="compact, image/png, v2")";
        EXPECT_EQ(v.negotiate(field::media_type, {"image/png", "application/json", "image/gif", "image/jpeg", "image/webp", "image/avif", "application/xml", "image/svg+xml", R"(application/json;profile="other")", profile}), profile);
        EXPECT_EQ(v.negotiate(field::encoding, {"GZIP", "br", "x-compress", "identity", "x-gzip", "compress", "gzip", "BR", "ZSTD"}), "ZSTD");
        EXPECT_EQ(v.negotiate(field::language, {"en-GB", "en-GB-x-local", "it", "nl", "zh", "pl", "sv", "fr-CA", "en-US"}), "en-US");
        EXPECT_EQ(v.negotiate(field::charset, {"ISO-8859-1", "UTF-8", "US-ASCII"}), "US-ASCII");
        EXPECT_FALSE(v.negotiate(field::charset, {"ISO-8859-1"}).has_value());
        EXPECT_TRUE(v.priority().urgency_ == 1 && v.priority().incremental_);

        const auto& hf = v.header_fields();
        EXPECT_TRUE(hf.count("x-trace") == 2U && hf.count("X-Trace") == 2U);
        EXPECT_TRUE(hf.get("x-trace") == "a" && v.header("X-Trace") == "a" && hf.get("x-other") == "c");

        const auto cond = ruvia::get_http_conditional_headers(hf);
        EXPECT_TRUE(cond.if_modified_since_ == "Sun, 06 Nov 1994 08:49:37 GMT" && cond.range_ == "bytes=0-15" && !cond.has_if_range_);
        const auto etags = ruvia::get_http_etag_preconditions(hf, R"("v2")");
        EXPECT_TRUE(etags.if_none_match_.present_ && etags.if_none_match_.matches() && !etags.if_match_.present_);
        co_return;
    });

    (void)ruvia::test::with_context(make_request("/"), [](ruvia::context& c) -> ruvia::task<void> {
        EXPECT_EQ(c.request().negotiate(field::media_type, {"application/json", "text/html"}), "application/json");
        EXPECT_THROW((void)ruvia::session(c), std::logic_error);
        co_return;
    });
}

TEST(Ruvia, context_request_cookies_set_cookie_and_signed_cookies) {
    // 1. Literal cookie syntax, case-sensitivity, repeated/empty/no-pairs, and 130-entry growth.
    auto req = make_request("/", {{"Cookie", "x=first; ignored; = unnamed; q=\"a;b\""}, {"X-Other", "unrelated=value"}, {"cOoKiE", "X=upper; x = last ; empty=; token = a=b=c ;"}});
    (void)ruvia::test::with_context(req, [](ruvia::context& c) -> ruvia::task<void> {
        const auto r = c.request();
        EXPECT_TRUE(r.cookie("x") == "first" && r.cookie("X") == "upper" && r.cookie("q") == "\"a" && r.cookie("empty") == "" && r.cookie("token") == "a=b=c");
        const auto dup = r.unique_cookie("x");
        EXPECT_TRUE(dup.status_ == ruvia::unique_lookup_status::repeated && dup.value_.empty());
        EXPECT_TRUE(r.unique_cookie("X").value_ == "upper" && r.unique_cookie("empty").status_ == ruvia::unique_lookup_status::found);
        const auto& f = r.cookie_fields();
        const http_header_view exp[] = {{"x", "first"}, {"", "unnamed"}, {"q", "\"a"}, {"X", "upper"}, {"x", "last"}, {"empty", ""}, {"token", "a=b=c"}};
        EXPECT_EQ(f.size(), std::size(exp));
        if (f.size() == std::size(exp)) {
            for (std::size_t i = 0; i != f.size(); ++i) {
                EXPECT_TRUE(f[i].name() == exp[i].name() && f[i].value() == exp[i].value());
            }
        }
        EXPECT_TRUE(f.count("x") == 2U && f.get("x") == "first" && f.get("") == "unnamed");
        co_return;
    });

    std::string many;
    for (std::size_t i = 0; i != 128; ++i) {
        if (!many.empty()) {
            many.append("; ");
        }
        many.append("c").append(std::to_string(i)).append("=v").append(std::to_string(i));
    }
    (void)ruvia::test::with_context(make_request("/", {{"Cookie", many}, {"Cookie", "c0=latest; tail=end"}}), [](ruvia::context& c) -> ruvia::task<void> {
        const auto before = c.request().cookie("c0");
        const auto& f = c.request().cookie_fields();
        EXPECT_EQ(f.size(), 130U);
        if (f.size() == 130U) {
            EXPECT_TRUE(f[0].name() == "c0" && f[0].value() == "v0" && f[127].name() == "c127" && f[127].value() == "v127" && f[128].value() == "latest" && f[129].name() == "tail");
        }
        EXPECT_TRUE(c.request().cookie("c0") == before && f.count("c0") == 2U && f.get("tail") == "end");
        co_return;
    });

    for (const bool with_hdr : {false, true}) {
        auto r = ruvia::test_request::get("/");
        if (with_hdr) {
            r.set_header("Cookie", "; ignored ; flag ;");
        }
        (void)ruvia::test::with_context(r, [](ruvia::context& c) -> ruvia::task<void> {
            EXPECT_TRUE(c.request().cookie_fields().empty() && !c.request().cookie("missing").has_value() && !c.request().cookie_fields().get("flag").has_value());
            co_return;
        });
    }

    // 2. Set-Cookie serialization (__Host- and __Secure- with all attributes).
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [](ruvia::context&) -> ruvia::task<void> {
        const ruvia::cookie_options host{.path_ = "/", .same_site_ = ruvia::cookie_same_site::strict, .priority_ = ruvia::cookie_priority::high, .max_age_ = std::chrono::seconds(3600), .prefix_ = ruvia::cookie_prefix::host, .http_only_ = ruvia::cookie_attribute_policy::emit, .secure_ = ruvia::cookie_attribute_policy::emit, .partitioned_ = ruvia::cookie_attribute_policy::emit};
        const std::array hc{ruvia::set_cookie_options{.name_ = "id", .value_ = "abc", .attributes_ = host}};
        const auto hr = ruvia::response::text("ok", {.cookies_ = hc});
        EXPECT_EQ(hr.header("Set-Cookie"), "__Host-id=abc; Path=/; Max-Age=3600; HttpOnly; Secure; SameSite=Strict; Priority=High; Partitioned");

        const ruvia::cookie_options sec{.path_ = "/app", .domain_ = "example.com", .same_site_ = ruvia::cookie_same_site::none, .expires_ = std::chrono::system_clock::time_point(std::chrono::seconds(1234567890)), .prefix_ = ruvia::cookie_prefix::secure, .secure_ = ruvia::cookie_attribute_policy::emit};
        const std::array sc{ruvia::set_cookie_options{.name_ = "sess", .value_ = "xyz", .attributes_ = sec}};
        const auto sr = ruvia::response::text("ok", {.cookies_ = sc});
        EXPECT_EQ(sr.header("Set-Cookie"), "__Secure-sess=xyz; Path=/app; Domain=example.com; Expires=Fri, 13 Feb 2009 23:31:30 GMT; Secure; SameSite=None");
        co_return;
    });

    // 3. Signed cookies: large 2KiB round-trip, __Host- prefix, unprefixed, repeated-name rejection, config validation.
    const auto mint_cookie = [](const ruvia::set_cookie_options& opt) {
        std::string pair;
        (void)ruvia::test::with_context(ruvia::test_request::get("/"), [&](ruvia::context&) -> ruvia::task<void> {
            const std::array cs{opt};
            const auto resp = ruvia::response::text("ok", {.cookies_ = cs});
            const auto line = resp.header("Set-Cookie").value_or("");
            pair.assign(line.substr(0, line.find(';')));
            co_return;
        });
        return pair;
    };
    constexpr std::string_view cookie_secret = "0123456789abcdef0123456789abcdef";
    const std::string large_val(2048, 'v');
    const auto large_pair = mint_cookie({.name_ = "session", .value_ = large_val, .secret_ = cookie_secret});
    const auto host_pair = mint_cookie({.name_ = "session", .value_ = "user-1", .secret_ = cookie_secret, .attributes_ = {.path_ = "/", .prefix_ = ruvia::cookie_prefix::host, .secure_ = ruvia::cookie_attribute_policy::emit}});
    const auto plain_pair = mint_cookie({.name_ = "plain", .value_ = "user-2", .secret_ = cookie_secret});
    EXPECT_TRUE(host_pair.starts_with("__Host-session="));
    (void)ruvia::test::with_context(ruvia::test_request::get("/").set_header("Host", "localhost:8080"), [](ruvia::context& c) -> ruvia::task<void> {
        EXPECT_EQ(c.request().host(), "localhost:8080");
        const std::array empty_secret{ruvia::set_cookie_options{.name_ = "session", .value_ = "user-1", .secret_ = ""}};
        const std::array short_secret{ruvia::set_cookie_options{.name_ = "session", .value_ = "user-1", .secret_ = "short"}};
        EXPECT_THROW((void)ruvia::response::text("ok", {.cookies_ = empty_secret}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::response::text("ok", {.cookies_ = short_secret}), std::invalid_argument);
        co_return;
    });
    (void)ruvia::test::with_context(ruvia::test_request::get("https://api.example.com:8443/v1").set_header("Host", "ignored.example.com"), [](ruvia::context& c) -> ruvia::task<void> {
        EXPECT_EQ(c.request().host(), "api.example.com:8443");
        co_return;
    });

    const auto check_signed = [cookie_secret](const ruvia::test_request& r, std::string_view name, std::optional<std::string_view> expected) {
        (void)ruvia::test::with_context(r, [&](ruvia::context& c) -> ruvia::task<void> {
            EXPECT_EQ(c.request().signed_cookie({.name_ = name, .secret_ = cookie_secret}), expected);
            co_return;
        });
    };
    check_signed(ruvia::test_request::get("/").set_header("Cookie", large_pair), "session", large_val);
    check_signed(ruvia::test_request::get("/").set_header("Cookie", host_pair), "__Host-session", "user-1");
    check_signed(ruvia::test_request::get("/").set_header("Cookie", plain_pair), "plain", "user-2");
    check_signed(ruvia::test_request::get("/").set_header("Cookie", plain_pair + "; " + plain_pair), "plain", std::nullopt);
    check_signed(ruvia::test_request::get("/").append_header("Cookie", "plain=forged").append_header("Cookie", plain_pair), "plain", std::nullopt);

    for (const auto& r : {ruvia::test_request::get("/"), ruvia::test_request::get("/").set_header("Cookie", "session=one; session=two")}) {
        (void)ruvia::test::with_context(r, [cookie_secret](ruvia::context& c) -> ruvia::task<void> {
            EXPECT_FALSE(c.request().signed_cookie({.name_ = "session", .secret_ = cookie_secret}));
            EXPECT_THROW((void)c.request().signed_cookie({.name_ = "session", .secret_ = ""}), std::invalid_argument);
            EXPECT_THROW((void)c.request().signed_cookie({.name_ = "session", .secret_ = "short"}), std::invalid_argument);
            EXPECT_THROW((void)c.request().signed_cookie({.name_ = "bad name", .secret_ = cookie_secret}), std::invalid_argument);
            co_return;
        });
    }
}

TEST(Ruvia, context_request_query_decoding_wire_order_caching_and_growth) {
    // 1. Multivalue, decoded names/values, wire order, unique/repeated/absent, empty vs missing, NUL byte.
    (void)ruvia::test::with_context(make_request("/?z=first&%61=one+two&z=last&a=three&empty=&flag&=unnamed&%7A=z3"), [](ruvia::context& c) -> ruvia::task<void> {
        const auto q = c.request();
        const auto scalar = q.query("a");
        const auto& fields = q.query_fields();
        const auto z = q.queries("z"), a = q.queries("a"), emp = q.queries("empty"), flg = q.queries("flag"), unn = q.queries("");
        EXPECT_TRUE(scalar == "one two" && fields.size() == 8U && fields[0].name() == "z" && fields[1].name() == "a" && fields[1].value() == "one two" && fields.get("a") == "one two");
        EXPECT_TRUE(z.size() == 3U && z[0] == "first" && z[1] == "last" && z[2] == "z3");
        EXPECT_TRUE(a.size() == 2U && a[0] == "one two" && a[1] == "three");
        EXPECT_TRUE(emp.size() == 1U && emp[0].empty() && flg.size() == 1U && flg[0].empty() && unn.size() == 1U && unn[0] == "unnamed" && q.queries("missing").empty());
        co_return;
    });

    (void)ruvia::test::with_context(make_request("/?a+b=first&plain=raw&%61%20b=second&a%2Bb=plus&%2520=percent&%00=nul&encoded=v+1"), [](ruvia::context& c) -> ruvia::task<void> {
        const auto q = c.request();
        EXPECT_TRUE(q.query("plain") == "raw" && q.query("a b") == "first" && q.unique_query("a b").status_ == ruvia::unique_lookup_status::repeated && q.unique_query("a+b").value_ == "plus");
        EXPECT_TRUE(q.query("%20") == "percent" && !q.query(" ").has_value() && q.query(std::string_view("\0", 1)) == "nul" && q.query("encoded") == "v 1");
        co_return;
    });

    // 2. Singleton wire-name borrowing (not lookup arg), middle/sorted/interleaved groups, expansion across short & long decoded buffers.
    (void)ruvia::test::with_context(make_request("/?%61+b=plain&other=one+two&third=%2B"), [](ruvia::context& c) -> ruvia::task<void> {
        const auto q = c.request();
        std::string key = "a b";
        const auto first = q.queries(key);
        key[0] = 'x';
        EXPECT_TRUE(q.query("other") == "one two" && q.query("third") == "+" && q.queries(key).empty() && first.size() == 1U && first[0] == "plain" && q.queries("a b")[0] == "plain");
        co_return;
    });

    for (const std::size_t len : {3U, 96U}) {
        const std::string pfx(len, 'x');
        const auto req = make_request("/?a=plain&%62=" + pfx + "%2520%2B%00&&z=one+two&%61=after%26two&b=%00&y=only&%7A=last&%74ag=t1&tag=%252B&%74%61g&");
        (void)ruvia::test::with_context(req, [&pfx](ruvia::context& c) -> ruvia::task<void> {
            const auto q = c.request();
            const auto sb = q.query("b");
            const auto a = q.queries("a");
            std::string k = "b";
            const auto b = q.queries(k);
            k.assign("z");
            EXPECT_TRUE(q.unique_query("b").status_ == ruvia::unique_lookup_status::repeated && q.unique_query("y").value_ == "only" && q.unique_query("absent").status_ == ruvia::unique_lookup_status::absent);
            EXPECT_TRUE(q.queries("absent").empty() && q.queries("zz").empty());
            const auto z = q.queries(k);
            const auto tags = q.queries("tag");
            const auto& fields = q.query_fields();
            const auto exp_b0 = pfx + std::string("%20+\0", 5);
            EXPECT_TRUE(sb == exp_b0 && a.size() == 2U && a[0] == "plain" && a[1] == "after&two");
            EXPECT_TRUE(b.size() == 2U && b[0] == exp_b0 && b[1] == std::string_view("\0", 1));
            EXPECT_TRUE(z.size() == 2U && z[0] == "one two" && z[1] == "last");
            EXPECT_TRUE(tags.size() == 3U && tags[0] == "t1" && tags[1] == "%2B" && tags[2].empty());
            EXPECT_TRUE(fields.size() == 10U && fields[1].value() == exp_b0);
            co_return;
        });
    }

    // 3. Scale & growth: 257 repeated encoded entries, 255 interleaved keys, and 128 valueless keys + miss-first lookup.
    std::string target = "/?";
    for (std::size_t i = 0; i < 257; ++i) {
        if (i != 0) {
            target.push_back('&');
        }
        target.append("%74ag=v+").append(std::to_string(i));
    }
    for (const bool enum_first : {false, true}) {
        (void)ruvia::test::with_context(make_request(target), [enum_first](ruvia::context& c) -> ruvia::task<void> {
            const auto q = c.request();
            if (enum_first) {
                (void)q.query_fields();
            }
            const auto vals = q.queries("tag");
            EXPECT_TRUE(q.queries("other").empty());
            const auto& f = q.query_fields();
            EXPECT_TRUE(f.size() == 257U && vals.size() == 257U);
            if (f.size() == 257U && vals.size() == 257U) {
                EXPECT_TRUE(f[0].name() == "tag" && f[0].value() == "v 0" && vals[256] == "v 256" && f[256].value() == "v 256");
            }
            co_return;
        });
    }

    std::string interleaved = "/?z=start&tag=first&mid=x&%74ag=second";
    for (unsigned i = 0; i < 255; ++i) {
        interleaved.append("&key").append(std::to_string(i)).append("=x");
    }
    interleaved.append("&%74ag=third&tag=last&a=end&=unnamed");
    (void)ruvia::test::with_context(make_request(interleaved), [](ruvia::context& c) -> ruvia::task<void> {
        const auto q = c.request();
        EXPECT_TRUE(q.queries("unknown").empty());
        const auto tags = q.queries("tag"), a = q.queries("a"), z = q.queries("z"), u = q.queries("");
        EXPECT_TRUE(tags.size() == 4U && tags[0] == "first" && tags[1] == "second" && tags[2] == "third" && tags[3] == "last");
        EXPECT_TRUE(a.size() == 1U && a[0] == "end" && z.size() == 1U && z[0] == "start" && u.size() == 1U && u[0] == "unnamed" && q.query_fields()[0].name() == "z");
        co_return;
    });

    std::string valueless = "/?";
    for (unsigned i = 0; i < 128; ++i) {
        valueless.append("a&");
    }
    valueless.append("a+=first&+b=second&=unnamed");
    (void)ruvia::test::with_context(make_request(valueless), [](ruvia::context& c) -> ruvia::task<void> {
        const auto q = c.request();
        EXPECT_TRUE(!q.query("away") && q.unique_query("missing").status_ == ruvia::unique_lookup_status::absent && q.query("a ") == "first" && q.unique_query(" b").value_ == "second" && q.query("") == "unnamed" && q.queries("a").size() == 128U);
        co_return;
    });
}

RUVIA_MODEL(context_json_response, RUVIA_REQUIRED_FIELD(number, std::int64_t), RUVIA_REQUIRED_FIELD(boolean, bool), RUVIA_REQUIRED_FIELD(real, double));

TEST(Ruvia, context_redirect_statuses_encoding_and_injection_guards) {
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [](ruvia::context&) -> ruvia::task<void> {
        for (const auto st : {ruvia::http_status::moved_permanently, ruvia::http_status::found, ruvia::http_status::see_other, ruvia::http_status::temporary_redirect, ruvia::http_status::permanent_redirect}) {
            EXPECT_EQ(ruvia::response::redirect({.location_ = "/next", .status_ = st}).status(), st);
        }
        for (const auto bad_st : {ruvia::http_status::ok, ruvia::http_status::not_modified, ruvia::http_status::not_found}) {
            EXPECT_THROW((void)ruvia::response::redirect({.location_ = "/next", .status_ = bad_st}), std::invalid_argument);
        }

        constexpr std::pair<std::string_view, std::string_view> cases[]{
            {"https://example.com/path?q=1", "https://example.com/path?q=1"},
            {"https://example.com/caf\xC3\xA9", "https://example.com/caf%C3%A9"},
            {"/a b/100%off?q=\"x y\"\\z", "/a%20b/100%25off?q=%22x%20y%22%5Cz"},
            {"https://example.com/a%20b/caf\xC3\xA9?x=%2F", "https://example.com/a%20b/caf%C3%A9?x=%2F"},
            {"https://example.com/100%off/caf\xC3\xA9", "https://example.com/100%25off/caf%C3%A9"},
            {"https://[2001:db8::1]/caf\xC3\xA9", "https://[2001:db8::1]/caf%C3%A9"},
            {"/items[0]?filter=[x]#section[1]", "/items%5B0%5D?filter=%5Bx%5D#section%5B1%5D"},
            {"https://[2001:db8::1]/items[0]?filter=[x]", "https://[2001:db8::1]/items%5B0%5D?filter=%5Bx%5D"},
            {"/page#part#nested", "/page#part%23nested"},
            {"/page?x=1#part##nested", "/page?x=1#part%23%23nested"},
            {"https://[::1]/x%20y#part#nested", "https://[::1]/x%20y#part%23nested"},
            {"/\xE7\x9B\xAE\xE6\xA0\x87#\xE7\x89\x87#\xE6\xAE\xB5", "/%E7%9B%AE%E6%A0%87#%E7%89%87%23%E6%AE%B5"},
            {"#part/nested?x=1", "#part/nested?x=1"},
            {"/page#part%23nested", "/page#part%23nested"},
            {"/page%23part?x=%23#part", "/page%23part?x=%23#part"},
            {"/page#", "/page#"},
            {"1foo:bar", "1foo%3Abar"},
            {"a b:c/d:e", "a%20b%3Ac/d:e"},
            {"page:1?q=a:b#x:y", "page:1?q=a:b#x:y"},
            {"mailto:user@example.com", "mailto:user@example.com"},
            {"./a:b", "./a:b"},
            {"/a:b", "/a:b"},
            {"?a:b", "?a:b"},
            {"https://host.example/p@q?email=a@b", "https://host.example/p@q?email=a@b"},
            {"ftp://user@name@host.example/", "ftp://user%40name@host.example/"},
            {"/\\evil.example", "/%5Cevil.example"},
            {"https://good.example/a\\b", "https://good.example/a%5Cb"},
        };
        for (const auto& [loc, exp] : cases) {
            const auto r = ruvia::response::redirect({.location_ = loc});
            EXPECT_TRUE(r.status() == ruvia::http_status::found && r.header("Location") == exp) << loc;
        }
        for (const std::string_view bad : {"https://example.com/\r\nX-Injected: y", "https://example.com/caf\xC3\xA9\r\nX-Injected: y", "http://good.example\\@evil.example/", "//good.example\\@evil.example/", "http://user@name@host.example/p@q", "//a@b@[::1]/", "http://user@host.example/", "HtTpS://@host.example/", "https:///missing-host", "http://[bad]/"}) {
            EXPECT_THROW((void)ruvia::response::redirect({.location_ = bad}), std::invalid_argument) << bad;
        }
        co_return;
    });
}

TEST(Ruvia, context_response_builders_headers_overrides_and_owned_fields) {
    // 1. static_text, char[], bytes, empty, json, nosniff default/override, status/header validation, repeated Link lines.
    (void)ruvia::test::with_context(ruvia::test_request::get("/"), [](ruvia::context& c) -> ruvia::task<void> {
        static constexpr std::string_view page = "<b>html</b>";
        constexpr ruvia::static_text body_text("bo\0dy");
        const auto br = ruvia::response::body(body_text);
        const auto hr = ruvia::response::html(ruvia::static_text(page));
        EXPECT_TRUE(br.body() == std::string_view("bo\0dy", 5) && br.body().data() == body_text.view().data());
        EXPECT_TRUE(hr.body() == page && hr.body().data() == page.data() && hr.header("Content-Type") == "text/html; charset=UTF-8");

        char buf[64]{};
        EXPECT_GT(std::snprintf(buf, sizeof(buf), "count=%d", 7), 0);
        const auto tr = ruvia::response::text(buf);
        const auto hr2 = ruvia::response::html(buf);
        std::string owned = "abc";
        const auto or2 = ruvia::response::body(owned);
        owned[0] = 'Z';
        buf[0] = 'X';
        EXPECT_TRUE(tr.body() == "count=7" && tr.body().data() != buf && hr2.body() == "count=7" && or2.body() == "abc" && or2.body().data() != owned.data());

        const std::byte raw[] = {std::byte{0x00}, std::byte{0x41}, std::byte{0xff}};
        const auto raw_r = ruvia::response::body(std::span<const std::byte>(raw));
        EXPECT_TRUE(raw_r.body().size() == 3U && raw_r.body()[0] == '\0' && raw_r.body()[1] == 'A' && static_cast<unsigned char>(raw_r.body()[2]) == 0xff);
        const auto empty_r = ruvia::response::body({.status_ = ruvia::http_status::no_content});
        EXPECT_TRUE(empty_r.status() == ruvia::http_status::no_content && empty_r.body().empty());

        context_json_response model;
        model.set<"number">(42).set<"boolean">(true).set<"real">(3.5);
        const auto jr = ruvia::response::json(model);
        EXPECT_TRUE(jr.status() == ruvia::http_status::ok && jr.header("Content-Type") == "application/json" && jr.body() == R"({"number":42,"boolean":true,"real":3.5})");

        EXPECT_THROW((void)ruvia::response::text("hint", {.status_ = ruvia::http_status::early_hints}), std::invalid_argument);
        EXPECT_EQ(ruvia::response::error({.status_ = ruvia::http_status::ok, .code_ = "bad", .message_ = "x"}).status(), ruvia::http_status::internal_server_error);
        EXPECT_EQ(ruvia::response::error({.status_ = ruvia::http_status::temporary_redirect, .code_ = "bad", .message_ = "x"}).status(), ruvia::http_status::internal_server_error);
        const std::array bad_conn{http_header_view{"Connection", "close,"}};
        EXPECT_THROW((void)ruvia::response::body("rej", {.headers_ = bad_conn}), std::invalid_argument);
        const auto ok_r = ruvia::response::body("ok");
        EXPECT_FALSE(ok_r.header("Connection").has_value());

        const std::array prior{http_header_view{"Priority", "u=1"}};
        const auto cleared = ruvia::response::text("ok", {.headers_ = prior, .priority_ = ruvia::http_priority_fields{}});
        EXPECT_FALSE(cleared.header("Priority").has_value());
        const auto incremental = ruvia::response::text("ok", {.headers_ = prior, .priority_ = ruvia::http_priority_fields{.incremental_ = false}});
        EXPECT_EQ(incremental.header("Priority"), "i=?0");

        const auto plain = ruvia::response::text("plain");
        EXPECT_TRUE(plain.header("Content-Type") == "text/plain; charset=UTF-8" && plain.header("X-Content-Type-Options") == "nosniff");
        const auto owned_plain = ruvia::response::text(std::string("plain"));
        EXPECT_EQ(owned_plain.header("X-Content-Type-Options"), "nosniff");
        const std::array nosniff_ov{http_header_view{"X-Content-Type-Options", "custom"}};
        const auto cfg_ns = ruvia::response::text("plain", {.headers_ = nosniff_ov});
        EXPECT_TRUE(cfg_ns.header("X-Content-Type-Options") == "custom" && cfg_ns.header("Content-Type") == "text/plain; charset=UTF-8");
        const std::array csv{http_header_view{"Content-Type", "text/csv"}};
        const auto cfg_csv = ruvia::response::text("a,b", {.headers_ = csv});
        EXPECT_TRUE(cfg_csv.header("Content-Type") == "text/csv" && cfg_csv.header("X-Content-Type-Options") == "nosniff");

        const std::array links{http_header_view{"Link", "<a>; rel=prev"}, http_header_view{"Link", "<b>; rel=next"}};
        for (const bool is_err : {false, true}) {
            const auto r = is_err ? ruvia::response::error({.status_ = ruvia::http_status::conflict}, {.headers_ = links}) : ruvia::response::text("x", {.headers_ = links});
            std::vector<std::string_view> seen;
            for (const auto& h : r.headers()) {
                if (h.name() == "Link") {
                    seen.push_back(h.value());
                }
            }
            EXPECT_EQ(seen, (std::vector<std::string_view>{"<a>; rel=prev", "<b>; rel=next"}));
        }

        // Builders reject options for fields they own, accept unrelated headers.
        const std::array ct{http_header_view{"Content-Type", "text/plain"}};
        const std::array loc{http_header_view{"Location", "/elsewhere"}};
        const std::array trc{http_header_view{"X-Trace", "allowed"}};
        using fn_t = ruvia::http_response (*)(ruvia::context&, ruvia::response_options);
        const std::array<std::pair<fn_t, ruvia::response_options>, 6> owned_rules{{
            {[](ruvia::context&, ruvia::response_options o) {
            return ruvia::response::error({.status_ = ruvia::http_status::conflict}, o);
        }, {.status_ = ruvia::http_status::accepted}},
            {[](ruvia::context&, ruvia::response_options o) {
            return ruvia::response::error({.status_ = ruvia::http_status::conflict}, o);
        }, {.headers_ = ct}},
            {[](ruvia::context&, ruvia::response_options o) {
            return ruvia::response::redirect({.location_ = "/next"}, o);
        }, {.status_ = ruvia::http_status::see_other}},
            {[](ruvia::context&, ruvia::response_options o) {
            return ruvia::response::redirect({.location_ = "/next"}, o);
        }, {.headers_ = loc}},
            {[](ruvia::context&, ruvia::response_options o) {
            return ruvia::response::health(o);
        }, {.status_ = ruvia::http_status::accepted}},
            {[](ruvia::context&, ruvia::response_options o) {
            return ruvia::response::readiness({}, o);
        }, {.status_ = ruvia::http_status::accepted}},
        }};
        for (const auto& [fn, rej] : owned_rules) {
            EXPECT_THROW((void)fn(c, rej), std::invalid_argument);
            const auto ok_fn = fn(c, {.headers_ = trc});
            EXPECT_EQ(ok_fn.header("X-Trace"), "allowed");
        }
        co_return;
    });

    // 2. edit_response vs response_overrides, spilled headers, replacement & respond_error.
    const auto spilled = ruvia::test::with_context(ruvia::test_request::get("/"), [](ruvia::context& c) -> ruvia::task<void> {
        EXPECT_THROW(c.response().edit().header("X-Invalid", "v"), std::logic_error);
        c.response().overrides().header("Set-Cookie", "session=new; Path=/");
        c.response().overrides().header("Cache-Control", "no-store");
        ruvia::http_response r;
        r.header("Set-Cookie", "session=old; Path=/");
        r.header("Set-Cookie", "other=kept; Path=/", ruvia::http_response_header_mode::append);
        r.header("Content-Type", "application/octet-stream");
        r.header("Cache-Control", "private");
        for (int i = 0; i < 12; ++i) {
            r.header("X-Field-" + std::to_string(i), "value");
        }
        r.body(std::string(4096, 'x'));
        c.response().set(std::move(r));
        c.response().edit().header("X-Added", "context");
        EXPECT_TRUE(c.response().current()->body().size() == 4096U && count_header(*c.response().current(), "Set-Cookie") == 2U && c.response().current()->header("Cache-Control") == "private");
        co_return;
    });
    EXPECT_TRUE(spilled.header("Cache-Control") == "no-store" && spilled.header("X-Field-11") == "value" && spilled.header("X-Added") == "context");

    for (const bool after : {false, true}) {
        const auto d = ruvia::test::with_context(ruvia::test_request::get("/"), [after](ruvia::context& c) -> ruvia::task<void> {
            if (!after) {
                c.response().overrides().header("X-Policy", "retained");
                c.response().overrides().set_cookie({.name_ = "session", .value_ = "policy"});
            }
            c.response().set(ruvia::response::text("first"));
            if (after) {
                c.response().overrides().header("X-Policy", "retained");
                c.response().overrides().set_cookie({.name_ = "session", .value_ = "policy"});
            }
            c.response().edit().header("X-Discarded", "first-only");
            c.response().edit().set_cookie({.name_ = "edited", .value_ = "first"});
            c.response().set(ruvia::response::error({.status_ = ruvia::http_status::conflict}));
            EXPECT_FALSE(c.response().current()->header("X-Policy").has_value());
            EXPECT_FALSE(c.response().current()->header("X-Discarded").has_value());
            co_return;
        });
        EXPECT_TRUE(d.status() == ruvia::http_status::conflict && d.header("X-Policy") == "retained" && !d.header("X-Discarded").has_value() && d.header("Set-Cookie").value_or("").starts_with("session=policy") && count_header(d, "Set-Cookie") == 1U);
    }
    const auto re = ruvia::test::with_context(ruvia::test_request::get("/"), [](ruvia::context& c) -> ruvia::task<void> {
        c.response().overrides().header("X-Policy", "kept");
        co_await c.response().respond_error({.status_ = ruvia::http_status::conflict});
    });
    EXPECT_TRUE(re.status() == ruvia::http_status::conflict && re.header("X-Policy") == "kept");

    // 3. Health/readiness responses, interleaved field ownership & repeated singleton rejection.
    auto owned_resp = [] {
        const std::string nm = "X-Custom", val = "borrowed application value";
        const std::array h{http_header_view{nm, val}, http_header_view::forward("Set-Cookie", "sid=old; Path=/"), http_header_view{"Cache-Control", "no-store"}, http_header_view{"Vary", "Origin"}, http_header_view{"X-Empty", ""}, http_header_view{"set-cookie", "Sid=other; Path=/other"}, http_header_view{"x-CUSTOM", "second"}, http_header_view{"SET-COOKIE", "sid=new; Path=/"}, http_header_view{"vary", "X-Region"}, http_header_view{"X-Last", val}};
        return ruvia::response::health({.headers_ = h});
    }();
    std::vector<std::string_view> cookies;
    for (const auto& field : owned_resp.headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Set-Cookie")) {
            cookies.push_back(field.value());
        }
    }
    EXPECT_EQ(cookies, (std::vector<std::string_view>{"sid=old; Path=/", "Sid=other; Path=/other", "sid=new; Path=/"}));
    const std::array duplicate_cookies{http_header_view{"Set-Cookie", "sid=one; Path=/"}, http_header_view::forward("Set-Cookie", "other=upstream"), http_header_view{"set-cookie", "sid=two; Path=/other"}};
    EXPECT_THROW((void)ruvia::response::health({.headers_ = duplicate_cookies}), std::invalid_argument);
    owned_resp.header("X-CUSTOM", "updated");
    owned_resp.header("Vary", "Accept");
    EXPECT_TRUE(owned_resp.header("x-custom") == "updated" && owned_resp.header("vary") == "Accept" && owned_resp.header("X-Last") == "borrowed application value");

    const std::array dup_ct{http_header_view{"Content-Type", "application/json"}, http_header_view{"X-R", "1"}, http_header_view{"content-TYPE", "text/plain"}};
    EXPECT_THROW((void)ruvia::response::health({.headers_ = dup_ct}), std::invalid_argument);

    const std::array h_tr{http_header_view{"X-Trace", "health"}};
    const std::array h_ck{ruvia::set_cookie_options{.name_ = "probe", .value_ = "ok"}};
    const auto hr = ruvia::response::health({.headers_ = h_tr, .cookies_ = h_ck});
    EXPECT_TRUE(hr.status() == ruvia::http_status::ok && hr.header("X-Trace") == "health" && hr.header("Set-Cookie").value_or("").starts_with("probe=ok;") && hr.body() == R"({"status":"ok"})");
    const auto rd = ruvia::response::readiness();
    EXPECT_TRUE(rd.status() == ruvia::http_status::ok && rd.body() == R"({"status":"ready"})");
    const ruvia::readiness_response_options unavail{.state_ = ruvia::readiness_state::unavailable, .unavailable_reason_ = "database is unavailable"};
    EXPECT_THROW((void)ruvia::response::readiness(unavail, {.status_ = ruvia::http_status::created}), std::invalid_argument);
    const auto ur = ruvia::response::readiness(unavail);
    EXPECT_TRUE(ur.status() == ruvia::http_status::service_unavailable && ur.body() == R"({"status":"not_ready","reason":"database is unavailable"})");
    EXPECT_THROW((void)ruvia::response::readiness({.state_ = static_cast<ruvia::readiness_state>(std::uint8_t{0xFF})}), std::invalid_argument);
}

TEST(Ruvia, context_error_overlay_distinguishes_omitted_and_empty_priority) {
    ruvia::test_app app;
    app.on_error([](ruvia::context&, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::text("handled", {.status_ = error.status(), .priority_ = ruvia::http_priority_fields{.urgency_ = 1}});
    });
    struct keep_controller final {
        static void routes(ruvia::routes& routes) {
            routes.get("/keep", &keep_controller::keep);
            routes.get("/clear", &keep_controller::clear);
        }

    private:
        ruvia::task<ruvia::http_response> keep(ruvia::buffered_context& c) {
            return c.response().invoke_error(ruvia::http_status::conflict);
        }
        ruvia::task<ruvia::http_response> clear(ruvia::buffered_context& c) {
            return c.response().invoke_error(ruvia::http_status::conflict, {.priority_ = ruvia::http_priority_fields{}});
        }
    };
    app.controller<keep_controller>();
    const auto kept = app.dispatch(ruvia::test_request::get("/keep"));
    EXPECT_EQ(kept.header("Priority"), "u=1");
    const auto cleared = app.dispatch(ruvia::test_request::get("/clear"));
    EXPECT_EQ(cleared.status(), ruvia::http_status::conflict);
    EXPECT_EQ(cleared.body(), "handled");
    EXPECT_FALSE(cleared.header("Priority"));
}

TEST(Ruvia, web_error_codes_exception_text_and_large_validation_issue_lists) {
    EXPECT_EQ(default_error_code(ruvia::http_status::bad_request), "bad_request");
    EXPECT_EQ(default_error_code(ruvia::http_status::not_found), "not_found");
    EXPECT_EQ(default_error_code(ruvia::http_status::method_not_allowed), "method_not_allowed");
    EXPECT_EQ(default_error_code(ruvia::http_status::content_too_large), "content_too_large");

    EXPECT_TRUE(ruvia::exception_text(nullptr).empty());
    EXPECT_EQ(ruvia::exception_text(std::make_exception_ptr(std::runtime_error("plain failure"))), "plain failure");
    EXPECT_EQ(ruvia::exception_text(std::make_exception_ptr(42)), "non-standard exception");
    const std::system_error gen(std::make_error_code(std::errc::timed_out), "upstream");
    EXPECT_EQ(ruvia::exception_text(std::make_exception_ptr(gen)), gen.what());
    const std::system_error sys(std::error_code(1, std::system_category()), "bind");
    const auto txt = ruvia::exception_text(std::make_exception_ptr(sys));
    EXPECT_TRUE(txt.starts_with("bind: ") && txt.size() > 6U);

    ruvia::validator v;
    for (std::size_t i = 0; i < 80; ++i) {
        v.add("field_" + std::to_string(i), "invalid", "msg_" + std::to_string(i));
    }
    const http_error_value err({.status_ = ruvia::http_status::bad_request, .code_ = "validation_failed", .message_ = "failed", .validation_issues_ = v.issues()});
    ASSERT_TRUE(err.validation_issues().size() == 80U && err.view().validation_issues().size() == 80U);
    EXPECT_TRUE(err.validation_issues().front().field() == "field_0" && err.validation_issues().back().field() == "field_79");

    const http_error_value empty_err({.status_ = ruvia::http_status::internal_server_error, .message_ = ""});
    const http_error_value copied(http_error_value({.status_ = ruvia::http_status::bad_request, .message_ = "invalid input"}));
    EXPECT_TRUE(empty_err.message().empty() && copied.status() == ruvia::http_status::bad_request && copied.message() == "invalid input");
}

}  // namespace context_request_lookups_tests

namespace final_response_commit_test {

class invalid_final_response_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/server-upgrade-required-without-upgrade", &invalid_final_response_controller::upgrade_required);
    }

private:
    ruvia::task<ruvia::http_response> upgrade_required(ruvia::buffered_context&) {
        co_return ruvia::response::text("upgrade", {.status_ = ruvia::http_status::upgrade_required});
    }
};

}  // namespace final_response_commit_test

namespace context_request_lookups_tests {

TEST(Ruvia, server_answers_an_uncommittable_route_response_with_a_closing_error) {
    ruvia::test::standalone_server_runner server([](ruvia::router& router) {
        router.controller<final_response_commit_test::invalid_final_response_controller>();
    });
    asio::io_context io;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    asio::write(client, asio::buffer(std::string_view("GET /server-upgrade-required-without-upgrade HTTP/1.1\r\nHost: localhost\r\n\r\n")));
    std::string response;
    bool closed = false;
    asio::async_read(client, asio::dynamic_buffer(response), [&closed](const std::error_code&, std::size_t) {
        closed = true;
    });
    io.run_for(std::chrono::seconds(5));
    server.finish();
    ASSERT_TRUE(closed);
    EXPECT_TRUE(response.starts_with("HTTP/1.1 500 ") && response.find("\r\nConnection: close\r\n") != std::string::npos);
}

}  // namespace context_request_lookups_tests
