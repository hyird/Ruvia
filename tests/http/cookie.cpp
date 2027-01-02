#include <algorithm>
#include <array>
#include <chrono>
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
#include <variant>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_cookie_jar.h"
#include "ruvia/http_date.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace {

using namespace std::chrono;
using ruvia::cookie_attribute_policy;
using ruvia::cookie_options;
using ruvia::cookie_prefix;
using ruvia::cookie_same_site;
using ruvia::http_cookie_jar;
using ruvia::http_header_view;
using ruvia::http_scheme;
using ruvia::set_cookie_plan;

template <typename target_type>
concept accepts_request_path_target = requires(target_type&& target) { http_cookie_jar::request_path_only(std::forward<target_type>(target)); };

template <typename target_type>
concept accepts_default_cookie_path_target = requires(target_type&& target) { http_cookie_jar::default_cookie_path(std::forward<target_type>(target)); };

static_assert(accepts_request_path_target<const std::string&> && accepts_default_cookie_path_target<const std::string&>);
static_assert(accepts_request_path_target<std::string_view> && accepts_default_cookie_path_target<std::string_view>);
static_assert(!accepts_request_path_target<std::string> && !accepts_default_cookie_path_target<std::string>);
static_assert(!accepts_request_path_target<const std::string> && !accepts_default_cookie_path_target<const std::string>);
static_assert(!accepts_request_path_target<std::initializer_list<char>> && !accepts_default_cookie_path_target<std::initializer_list<char>>);

std::string format_plan(std::string_view name, std::string_view value, const cookie_options& opts = {}) {
    const set_cookie_plan plan(name, value, opts);
    std::string wire(plan.size(), '\0');
    (void)plan.write(wire);
    return wire;
}

void apply_batch(http_cookie_jar& jar, std::string_view target, std::initializer_list<http_header_view> fields, system_clock::time_point now) {
    jar.apply_response_cookies(target, std::span<const http_header_view>(fields.begin(), fields.size()), now);
}

std::string_view borrowed_value(http_cookie_jar& jar, system_clock::time_point now, std::string_view key) {
    std::string_view found;
    jar.visit_matching_cookies("/", true, now, [&](std::string_view n, std::string_view v) {
        if (n == key) {
            found = v;
        }
    });
    return found;
}

std::optional<std::time_t> parse_cookie_expires(std::string_view date_expr) {
    const std::string input = "sid=abc; Expires=" + std::string(date_expr);
    const auto parsed = ruvia::parse_set_cookie(input);
    EXPECT_TRUE(parsed.has_value()) << date_expr;
    if (!parsed || !parsed->expires()) {
        return std::nullopt;
    }
    return system_clock::to_time_t(*parsed->expires());
}

bool has_header_value(const ruvia::http_response& resp, std::string_view value) {
    return std::ranges::any_of(resp.headers(), [value](const auto& f) {
        return f.value() == value;
    });
}

template <typename fn_type>
void with_wire_response_head(const ruvia::http_response& response, std::string_view target, fn_type&& fn) {
    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    const auto conn = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    ruvia::http_response_head_buffer wire;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, wire, ruvia::plan_http1_buffered_response_head(write_plan, conn)).has_value());
    std::array<char, 256> req_buf;
    auto prepared = ruvia::prepare_http1_client_request(ruvia::http_origin_view(ruvia::http_scheme::http, {.host_ = "shop.example.test"}), {.target_ = target}, req_buf);
    auto* req = std::get_if<ruvia::prepared_http1_client_request>(&prepared);
    ASSERT_NE(req, nullptr);
    ruvia::http1_client_response_parser parser(std::move(*req).take_exchange_state());
    const auto parsed = parser.parse(wire.view());
    const auto* received = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(received, nullptr);
    fn(*received);
}

}  // namespace

TEST(Ruvia, cookie_validation_prefixes_domains_and_options) {
    for (const auto& [val, ok] : std::array<std::pair<std::string_view, bool>, 7>{{{"session-token", true}, {"invalid;value", false}, {"\"abc\"", true}, {"\"\"", true}, {"\"abc", false}, {"\"a\"b\"", false}, {"\"", false}}}) {
        EXPECT_EQ(ruvia::is_valid_cookie_value(val), ok) << val;
    }
    EXPECT_EQ(format_plan("sid", "\"abc\"", {.path_ = ""}), "sid=\"abc\"");
    EXPECT_TRUE(ruvia::cookie_name_prefix("__secure-id") == cookie_prefix::secure && ruvia::cookie_name_prefix("__HOST-id") == cookie_prefix::host && !ruvia::cookie_name_prefix("id").has_value());
    EXPECT_TRUE(ruvia::cookie_prefix_requirements_met(cookie_prefix::secure, true, "/a", "example.com") && !ruvia::cookie_prefix_requirements_met(cookie_prefix::secure, false, "/", ""));
    EXPECT_TRUE(ruvia::cookie_prefix_requirements_met(cookie_prefix::host, true, "/", "") && !ruvia::cookie_prefix_requirements_met(cookie_prefix::host, true, "", "") && !ruvia::cookie_prefix_requirements_met(cookie_prefix::host, true, "/", "example.com"));
    EXPECT_EQ(ruvia::http_cookie_prefix_text(cookie_prefix::host), std::string_view("__Host-"));

    // Borrowed text accepts stable std::string owners; parsed views point into wire buffer.
    const std::string path = "/account", domain = "example.com", value = "value";
    std::string name = "sid";
    const auto wire = format_plan(name, value, {.path_ = path, .domain_ = domain});
    name.assign("changed");
    EXPECT_EQ(wire, "sid=value; Path=/account; Domain=example.com");
    const auto parsed = ruvia::parse_set_cookie(wire);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->name() == "sid" && parsed->path() == "/account" && parsed->domain() == "example.com");
    EXPECT_TRUE(parsed->name().data() == wire.data() && parsed->path().data() == wire.data() + wire.find("/account") && parsed->domain().data() == wire.data() + wire.find("example.com"));

    // Domain= enforces DNS subdomain syntax.
    const std::string label64 = std::string(64, 'a') + ".example";
    for (const std::string_view ok_dom : {"example.com", "EXAMPLE.com", "localhost", "3.example", "xn--bcher-kva.example"}) {
        EXPECT_NO_THROW((void)set_cookie_plan("sid", "value", {.domain_ = ok_dom})) << ok_dom;
    }
    for (const std::string_view bad_dom : std::initializer_list<std::string_view>{".example.com", "example.com.", "bad domain.example", "bad_domain.example", "-bad.example", "bad-.example", "bad..example", "[::1]", "caf\xc3\xa9.example", label64}) {
        EXPECT_THROW((void)set_cookie_plan("sid", "value", {.domain_ = bad_dom}), std::invalid_argument) << bad_dom;
    }

    // Valid & invalid options, injection, enum bounds, size caps, typed & literal prefixes, and lifetime caps.
    const std::string long_path(1025, 'p'), long_val(4093, 'v');
    const cookie_options sec_ok{.secure_ = cookie_attribute_policy::emit}, host_bad{.domain_ = "example.com", .secure_ = cookie_attribute_policy::emit};
    for (const auto& [n, v, opts] : std::array<std::tuple<std::string_view, std::string_view, cookie_options>, 14>{{{"sid", "value", {.same_site_ = cookie_same_site::none, .secure_ = cookie_attribute_policy::emit}}, {"sid", "value", {.path_ = std::string_view(long_path).substr(1)}}, {"sid", long_val, {}}, {"sid", "value", {.prefix_ = cookie_prefix::secure, .secure_ = cookie_attribute_policy::emit}}, {"sid", "value", {.prefix_ = cookie_prefix::host, .secure_ = cookie_attribute_policy::emit}}, {"sid", "value", {.max_age_ = seconds{34560001}}}, {"sid", "value", {.expires_ = system_clock::now() + hours{24 * 500}}}, {"sid", "value", {.max_age_ = seconds{0}}}, {"__Secure-tok", "value", sec_ok}, {"__sEcUrE-tok", "value", sec_ok}, {"__Host-sid", "value", sec_ok}, {"__hOsT-sid", "value", sec_ok}, {"__Secured", "value", {}}, {"__Hostname", "value", {}}}}) {
        EXPECT_NO_THROW((void)set_cookie_plan(n, v, opts)) << n;
    }
    for (const auto& [n, v, opts] : std::array<std::tuple<std::string_view, std::string_view, cookie_options>, 28>{{{"bad name", "value", {}}, {"sid", "a;b", {}}, {"sid", "value", {.path_ = "a;b"}}, {"sid", "value", {.path_ = " /"}}, {"sid", "value", {.path_ = "/ "}}, {"sid", "value", {.path_ = " "}}, {"sid", "value", {.path_ = long_path}}, {"sidx", long_val, {}}, {"sid", long_val, {.prefix_ = cookie_prefix::secure, .secure_ = cookie_attribute_policy::emit}}, {"sid", "value", {.same_site_ = cookie_same_site::none, .secure_ = cookie_attribute_policy::omit}}, {"sid", "value", {.partitioned_ = cookie_attribute_policy::emit}}, {"sid", "value", {.priority_ = static_cast<ruvia::cookie_priority>(255)}}, {"sid", "value", {.same_site_ = static_cast<cookie_same_site>(255)}}, {"sid", "value", {.prefix_ = static_cast<cookie_prefix>(255)}}, {"sid", "value", {.http_only_ = static_cast<cookie_attribute_policy>(255)}}, {"sid", "value", {.secure_ = static_cast<cookie_attribute_policy>(255)}}, {"sid", "value", {.partitioned_ = static_cast<cookie_attribute_policy>(255)}}, {"sid", "value", {.max_age_ = seconds{-1}}}, {"sid", "value", {.prefix_ = cookie_prefix::secure, .secure_ = cookie_attribute_policy::omit}}, {"sid", "value", {.prefix_ = cookie_prefix::host, .secure_ = cookie_attribute_policy::omit}}, {"sid", "value", {.path_ = "/sub", .prefix_ = cookie_prefix::host, .secure_ = cookie_attribute_policy::emit}}, {"sid", "value", {.domain_ = "example.com", .prefix_ = cookie_prefix::host, .secure_ = cookie_attribute_policy::emit}}, {"__Secure-tok", "value", {}}, {"__secure-tok", "value", {}}, {"__SeCuRe-tok", "value", {}}, {"__Host-sid", "value", host_bad}, {"__HOST-sid", "value", host_bad}, {"__hOsT-sid", "value", host_bad}}}) {
        EXPECT_THROW((void)set_cookie_plan(n, v, opts), std::invalid_argument) << n;
    }
}

TEST(Ruvia, cookie_serialization_expires_max_age_and_response_replacement) {
    EXPECT_EQ(format_plan("sid", "value", {.expires_ = system_clock::time_point{seconds{-315619200}}}), "sid=value; Path=/; Expires=Fri, 01 Jan 1960 00:00:00 GMT");
    EXPECT_EQ(format_plan("sid", "value", {.expires_ = system_clock::time_point{} - system_clock::duration{1}}), "sid=value; Path=/; Expires=Wed, 31 Dec 1969 23:59:59 GMT");

    constexpr auto cutoff = duration_cast<seconds>(sys_days{year{1900} / January / 1}.time_since_epoch());
    if constexpr (ceil<seconds>(system_clock::duration::min()) < cutoff) {
        cookie_options opts{.expires_ = system_clock::time_point{duration_cast<system_clock::duration>(cutoff)}};
        EXPECT_EQ(format_plan("sid", "value", opts), "sid=value; Path=/; Expires=Mon, 01 Jan 1900 00:00:00 GMT");
        opts.expires_ = *opts.expires_ - system_clock::duration{1};
        EXPECT_THROW((void)set_cookie_plan("sid", "value", opts), std::invalid_argument);
        opts.max_age_ = seconds{0};
        EXPECT_EQ(format_plan("sid", "", opts), "sid=; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT");
    }

    for (const auto& [val, wire_exp] : std::array<std::pair<std::string_view, std::string_view>, 4>{{{"value", "sid=value"}, {"", "sid="}, {"\"\"", "sid=\"\""}, {"\"abc==\"", "sid=\"abc==\""}}}) {
        const auto wire = format_plan("sid", val, {.path_ = ""});
        EXPECT_EQ(wire, wire_exp);
        const auto p = ruvia::parse_set_cookie(wire);
        ASSERT_TRUE(p.has_value());
        EXPECT_TRUE(p->name() == "sid" && p->value() == val && p->name().data() == wire.data() && p->path().empty() && p->domain().empty());
    }
    for (const std::int64_t age : {std::int64_t{9}, std::int64_t{10}, ruvia::max_cookie_age_seconds}) {
        const auto wire = format_plan("sid", "value", {.path_ = "/", .max_age_ = seconds{age}, .prefix_ = cookie_prefix::host, .secure_ = cookie_attribute_policy::emit});
        EXPECT_EQ(wire, "__Host-sid=value; Path=/; Max-Age=" + std::to_string(age) + "; Secure");
        const auto p = ruvia::parse_set_cookie(wire);
        ASSERT_TRUE(p.has_value());
        EXPECT_TRUE(p->name() == "__Host-sid" && p->path() == "/" && p->max_age_seconds() == age && p->domain().empty() && p->name().data() == wire.data() && p->path().data() == wire.data() + wire.find('/'));
    }
    EXPECT_EQ(format_plan("sid", "", {.path_ = "/", .expires_ = system_clock::time_point{hours{24 * 365 * 40}}, .max_age_ = seconds{0}}), "sid=; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT");

    // A producer may emit a wire name only once, independent of storage scope.
    ruvia::http_response resp;
    const cookie_options rel{.path_ = "Account", .domain_ = "MiXeD.Example"};
    resp.set_cookie(set_cookie_plan("sid", "first", rel));
    resp.set_cookie(set_cookie_plan("sid", "\"second==\"", rel));
    EXPECT_TRUE(resp.headers().size() == 1U && resp.header("Set-Cookie") == "sid=\"second==\"; Path=Account; Domain=MiXeD.Example");
    resp.set_cookie(set_cookie_plan("sid", "upper", {.path_ = "/Account", .domain_ = "mixed.example"}));
    resp.set_cookie(set_cookie_plan("sid", "lower", {.path_ = "/account", .domain_ = "mixed.example"}));
    resp.set_cookie(set_cookie_plan("sid", "", {.path_ = "", .domain_ = "mixed.example"}));
    EXPECT_EQ(resp.unique_header("Set-Cookie").value_, "sid=; Domain=mixed.example");
    resp.set_cookie(set_cookie_plan("sid", "typed", {.prefix_ = cookie_prefix::secure, .secure_ = cookie_attribute_policy::emit}));
    resp.set_cookie(set_cookie_plan("__Secure-sid", "literal", {.path_ = "/app", .secure_ = cookie_attribute_policy::emit}));
    ASSERT_EQ(resp.headers().size(), 2U);
    EXPECT_EQ(resp.headers().begin()[1].value(), "__Secure-sid=literal; Path=/app; Secure");
}

TEST(Ruvia, cookie_request_pair_serialization_aliasing_and_visitor) {
    const auto pair = [](std::string_view n, std::string_view v) {
        std::string w(ruvia::cookie_request_pair_size(n, v), '\0');
        EXPECT_EQ(ruvia::write_cookie_request_pair(w, n, v).data() + w.size(), w.data() + w.size());
        return w;
    };
    EXPECT_TRUE(pair("sid", "abc") == "sid=abc" && pair("", "a=b") == "a=b" && pair("", "sid") == "sid" && pair("sid", "") == "sid=");
    std::string bare = "_value";
    EXPECT_EQ(ruvia::write_cookie_request_pair(bare, "", std::string_view(bare).substr(1)), "value");
    EXPECT_THROW((void)ruvia::write_cookie_request_pair(std::span(bare).first(4), "", "value"), std::invalid_argument);
    bare.resize(5);
    ruvia::append_cookie_request_pair(bare, "", bare);
    ruvia::append_cookie_request_pair(bare, "", "");
    EXPECT_EQ(bare, "value; value");
    EXPECT_EQ(pair(std::string_view("\0", 1), std::string_view("\0", 1)), std::string("\0=\0", 3));

    std::string buf("valuename");
    buf.resize(16, '#');
    const auto wr = ruvia::write_cookie_request_pair(buf, std::string_view(buf.data() + 5, 4), std::string_view(buf.data(), 5));
    EXPECT_TRUE(wr.data() + wr.size() == buf.data() + 10 && std::string_view(buf.data(), 10) == "name=value");

    std::string header = "a", empty, growing = "sid=abc";
    header.reserve(16);
    ruvia::append_cookie_request_pair(header, "b", std::string_view(header.data() + header.size(), 1));
    EXPECT_EQ(header, std::string("a; b=\0", 6));
    const std::string_view empty_nul(empty.data(), 1);
    ruvia::append_cookie_request_pair(empty, empty_nul, empty_nul);
    EXPECT_EQ(std::string_view(empty), std::string_view("\0=\0", 3));
    growing.resize(growing.capacity(), 'x');
    const auto orig = growing;
    ruvia::append_cookie_request_pair(growing, std::string_view(growing.data(), 3), std::string_view(growing.data() + 4, growing.size() - 3));
    EXPECT_EQ(growing, orig + "; sid=" + orig.substr(4) + '\0');

    for (const bool alias_name : {false, true}) {
        for (const auto sz : {3U, 300U}) {
            const std::string aliased(sz, alias_name ? 'n' : 'v'), indep(300, alias_name ? 'v' : 'n');
            const auto expected = alias_name ? aliased + "=" + indep : indep + "=" + aliased;
            std::string out = aliased;
            out.resize(expected.size());
            const std::string_view borrowed(out.data(), aliased.size());
            (void)ruvia::write_cookie_request_pair(out, alias_name ? borrowed : indep, alias_name ? indep : borrowed);
            EXPECT_EQ(out, expected);
        }
    }

    std::size_t visited = 0;
    ruvia::http_visit_cookie_pairs(";;;ignored;;\t sid = v=1\t;;; = ;;;sid=last", [&](std::string_view n, std::string_view v) {
        EXPECT_TRUE(visited == 0 ? (n == "sid" && v == "v=1") : (n.empty() && v.empty()));
        return ++visited < 2;
    });
    EXPECT_EQ(visited, 2U);
}

TEST(RuviaHttpPublicApi, cookie_wire_round_trips_quotes_paths_and_expiry_precedence) {
    const auto jan1 = sys_days{year{2024} / 1 / 1};
    const cookie_options acct{.path_ = "/account"};
    ruvia::http_response r1;
    r1.set_cookie(set_cookie_plan("ID", R"("=Ab%2F==")", acct));
    r1.set_cookie(set_cookie_plan("empty", "", acct));
    r1.set_cookie(set_cookie_plan("id", R"("")", acct));
    http_cookie_jar jar1(http_scheme::https, "shop.example.test");
    jar1.apply_response_cookies("/account/checkout", r1, jan1);
    const auto hdr = jar1.format_cookie_header("/account/receipt", true, jan1);
    EXPECT_EQ(hdr, R"(ID="=Ab%2F=="; empty=; id="")");
    const std::array req_h{http_header_view{"Cookie", hdr}};
    const auto req = ruvia::make_http_request("GET", "/account/receipt", req_h);
    ASSERT_TRUE(req);
    EXPECT_TRUE(req->cookie("ID") == R"("=Ab%2F==")" && req->cookie("empty") == std::string_view{} && req->cookie("id") == R"("")" && !req->cookie("Id"));

    // HTTP/1 wire round-trip preserving empty/quoted values across nested paths.
    ruvia::http_response r2;
    r2.set_cookie(set_cookie_plan("base", R"("")", {.path_ = "/"}));
    r2.set_cookie(set_cookie_plan("theme", "light", {.path_ = "/shop"}));
    r2.set_cookie(set_cookie_plan("layout", "grid", {.path_ = "/shop"}));
    r2.set_cookie(set_cookie_plan("tint", R"("blue==")", {.path_ = "/shop/cart"}));
    r2.set_cookie(set_cookie_plan("theme", "", {.path_ = "/shop"}));
    with_wire_response_head(r2, "/shop/checkout", [&](const auto& received) {
        constexpr std::array<std::string_view, 4> expected{R"(base=""; Path=/)", "theme=; Path=/shop", "layout=grid; Path=/shop", R"(tint="blue=="; Path=/shop/cart)"};
        std::size_t idx = 0;
        for (const auto& f : received.head().headers()) {
            if (ruvia::http_ascii_equals_ignore_case(f.name(), "Set-Cookie")) {
                ASSERT_LT(idx, expected.size());
                EXPECT_EQ(f.value(), expected[idx++]);
            }
        }
        EXPECT_EQ(idx, expected.size());
        http_cookie_jar jar(http_scheme::http, "shop.example.test");
        jar.apply_response_cookies("/shop/checkout", received.head(), jan1);
        EXPECT_TRUE(jar.format_cookie_header("/shop/cart/item", true, jan1) == R"(tint="blue=="; theme=; layout=grid; base="")" && jar.format_cookie_header("/shop/receipt", true, jan1) == R"(theme=; layout=grid; base="")" && jar.format_cookie_header("/home", true, jan1) == R"(base="")");
    });

    // Leap-day expiry vs Max-Age=0 deletion, and positive Max-Age beating past Expires over HTTP/1 wire.
    const auto leap_exp = sys_days{year{2024} / February / 29} + hours{23} + minutes{59} + seconds{58};
    const auto recv_leap = leap_exp - seconds{2};
    http_cookie_jar jar_leap(http_scheme::http, "shop.example.test");
    ASSERT_TRUE(jar_leap.apply_set_cookie("/", "layout=grid; Path=/", recv_leap - seconds{1}));
    ruvia::http_response r3;
    r3.set_cookie(set_cookie_plan("theme", "dark", {.expires_ = leap_exp}));
    r3.set_cookie(set_cookie_plan("layout", "", {.expires_ = leap_exp, .max_age_ = seconds{0}}));
    EXPECT_TRUE(r3.headers().size() == 2U && has_header_value(r3, "theme=dark; Path=/; Expires=Thu, 29 Feb 2024 23:59:58 GMT") && has_header_value(r3, "layout=; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT"));
    jar_leap.apply_response_cookies("/", r3, recv_leap);
    EXPECT_TRUE(jar_leap.format_cookie_header("/", true, recv_leap) == "theme=dark" && jar_leap.format_cookie_header("/", true, leap_exp - milliseconds{1}) == "theme=dark" && jar_leap.format_cookie_header("/", true, leap_exp).empty());

    const auto past = jan1 - seconds{1};
    const auto recv_ma = past + milliseconds{1250};
    ruvia::http_response r4;
    r4.set_cookie(set_cookie_plan("theme", "dark", {.expires_ = past, .max_age_ = seconds{2}}));
    with_wire_response_head(r4, "/preferences", [&](const auto& received) {
        EXPECT_TRUE(std::ranges::any_of(received.head().headers(), [](const auto& f) {
            return ruvia::http_ascii_equals_ignore_case(f.name(), "Set-Cookie") && f.value().find("; Max-Age=2") != std::string_view::npos && f.value().find("; Expires=Sun, 31 Dec 2023 23:59:59 GMT") != std::string_view::npos;
        }));
        http_cookie_jar jar(http_scheme::http, "shop.example.test");
        jar.apply_response_cookies("/preferences", received.head(), recv_ma);
        EXPECT_TRUE(jar.format_cookie_header("/preferences", true, recv_ma) == "theme=dark" && jar.format_cookie_header("/preferences", true, recv_ma + seconds{2} - milliseconds{1}) == "theme=dark" && jar.format_cookie_header("/preferences", true, recv_ma + seconds{2}).empty());
    });
}

TEST(Ruvia, set_cookie_parser_grammar_attributes_dates_and_fuzz) {
    using attr = ruvia::http_set_cookie_attribute;
    const auto combined_mask = static_cast<attr>(static_cast<std::uint8_t>(attr::secure) | static_cast<std::uint8_t>(attr::partitioned));

    // Deterministic arbitrary-bytes & valid-cookie borrow/mask check.
    std::uint64_t rng = 0x5345'5443'4F4F'4B49ULL;
    const auto next_val = [&rng]() {
        rng ^= rng << 7U;
        rng ^= rng >> 9U;
        return rng;
    };
    const auto check_borrowed = [&](std::string_view in, const ruvia::http_set_cookie_view& p) {
        const auto in_src = [in](std::string_view s) {
            return s.empty() || in.find(s) != std::string_view::npos;
        };
        EXPECT_TRUE(in_src(p.name()) && in_src(p.value()) && in_src(p.path()) && in_src(p.domain()) && !p.has(static_cast<attr>(0)) && !p.has(combined_mask));
    };
    constexpr std::string_view octets = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_`|~";
    for (std::size_t i = 0; i < 4096; ++i) {
        std::string raw(static_cast<std::size_t>(next_val() % 1025U), '\0');
        for (char& ch : raw) {
            ch = static_cast<char>(next_val());
        }
        if (const auto p = ruvia::parse_set_cookie(raw)) {
            check_borrowed(raw, *p);
        }
        std::string valid("sid=");
        for (std::size_t j = 0, n = next_val() % 129U; j < n; ++j) {
            valid.push_back(octets[next_val() % octets.size()]);
        }
        valid.append("; Path=/api; Domain=.example.test; Secure; SameSite=None");
        const auto acc = ruvia::parse_set_cookie(valid);
        ASSERT_TRUE(acc.has_value());
        check_borrowed(valid, *acc);
    }

    // Client storage fields, UA grammar, equals preservation, and rejection rules.
    const auto full = ruvia::parse_set_cookie("sid=abc; pAtH=/Api/%2f; dOmAiN=.MiXeD.Example; mAx-aGe=120; eXpIrEs=Thu, 29 fEb 2024 12:00:03 GMT; sEcUrE; hTtPoNlY");
    ASSERT_TRUE(full.has_value());
    EXPECT_TRUE(full->name() == "sid" && full->value() == "abc" && full->path() == "/Api/%2f" && full->domain() == "MiXeD.Example" && full->max_age_seconds() == 120 && full->expires() == sys_seconds{seconds{1'709'208'003}} && full->has(attr::secure) && full->secure() && !full->partitioned() && full->has(attr::http_only) && full->http_only() && !full->same_site() && !full->same_site_none() && !full->has(combined_mask));
    const auto spaced_name = ruvia::parse_set_cookie("bad name=value");
    const auto spaced_value = ruvia::parse_set_cookie("name=bad value");
    ASSERT_TRUE(spaced_name);
    ASSERT_TRUE(spaced_value);
    EXPECT_EQ(spaced_name->name(), "bad name");
    EXPECT_EQ(spaced_value->value(), "bad value");
    const auto eq_p = ruvia::parse_set_cookie(" \tsid = part=one \t;; Path = /v=a ; Secure;");
    EXPECT_TRUE(eq_p && eq_p->name() == "sid" && eq_p->value() == "part=one" && eq_p->path() == "/v=a" && eq_p->has(attr::secure));

    const std::string oversized(4097, 'v');
    for (const std::string_view bad : std::initializer_list<std::string_view>{"", " \t; Path=/", "=", "name=bad\x01value", "sid=value; Unknown=x\x7f", oversized}) {
        EXPECT_FALSE(ruvia::parse_set_cookie(bad).has_value()) << bad.size();
    }

    // UA Domain, Path, oversized Path, SameSite, and Max-Age saturation/overflow rules.
    for (const auto& [in, dom, pth] : std::array<std::tuple<std::string_view, std::string_view, std::string_view>, 7>{{{"a=b; Domain=.", "", ""}, {"a=b; Domain=example.com; Domain=", "", ""}, {"a=b; Domain=example.com; Domain=.", "", ""}, {"a=b; Domain=my_host.example", "my_host.example", ""}, {"a=b; Path=/a\tb", "", "/a\tb"}, {"a=b; Path=/caf\xc3\xa9", "", "/caf\xc3\xa9"}, {"a=b; Path=/api; Path=relative", "", ""}}}) {
        const auto p = ruvia::parse_set_cookie(in);
        EXPECT_TRUE(p && p->domain() == dom && p->path() == pth) << in;
    }
    const std::string over_path = "sid=abc; Path=" + std::string(1025, 'p');
    const auto over_p = ruvia::parse_set_cookie(over_path);
    EXPECT_TRUE(over_p && !over_p->has(attr::path));

    const auto ss_none = ruvia::parse_set_cookie("sid=abc; Path=/rel; SameSite=None"), ss_lax = ruvia::parse_set_cookie("sid=abc; SameSite=None; SameSite=Lax"), ss_strict = ruvia::parse_set_cookie("sid=abc; samesite=STRICT"), ss_unk = ruvia::parse_set_cookie("sid=abc; SameSite=Strict; SameSite=Unknown");
    EXPECT_TRUE(ss_none && ss_none->path() == "/rel" && ss_none->same_site_none() && ss_none->same_site() == cookie_same_site::none && ss_lax && !ss_lax->same_site_none() && ss_lax->same_site() == cookie_same_site::lax && ss_strict && ss_strict->same_site() == cookie_same_site::strict && ss_unk && !ss_unk->same_site() && !ss_unk->same_site_none());

    for (const auto& [hdr, exp_ma] : std::array<std::pair<std::string_view, std::int64_t>, 4>{{{"sid=abc; Max-Age=999999999999999999999999999999999999", duration_cast<seconds>(days(400)).count()}, {"sid=abc; Max-Age=-999999999999999999999999999999999999", (std::numeric_limits<std::int64_t>::min)()}, {"sid=abc; Max-Age=-9223372036854775808", (std::numeric_limits<std::int64_t>::min)()}, {"sid=abc; Max-Age=-9223372036854775807", -(std::numeric_limits<std::int64_t>::max)()}}}) {
        const auto parsed = ruvia::parse_set_cookie(hdr);
        ASSERT_TRUE(parsed) << hdr;
        EXPECT_EQ(parsed->max_age_seconds(), exp_ma) << hdr;
    }
    const auto ma_trail = ruvia::parse_set_cookie("sid=abc; Max-Age=60; Max-Age=999999999999999999999999suffix; Path=/api");
    EXPECT_TRUE(ma_trail && ma_trail->max_age_seconds() == 60 && ma_trail->path() == "/api");

    // Cookie date parsing: mixed case, 2-digit pivot, suffixes, and invalid bounds/widths.
    for (const auto& [d, exp_sec] : std::array<std::pair<std::string_view, sys_seconds>, 3>{{{"Wed, 09-jUn-2021 10:18:14 GMT", sys_days{year{2021} / June / 9} + hours{10} + minutes{18} + seconds{14}}, {"Wednesday, 01-MaY-69 00:00:00 GMT", sys_days{year{2069} / May / 1}}, {"Thursday, 01-JAN-70 00:00:00 GMT", sys_days{year{1970} / January / 1}}}}) {
        EXPECT_EQ(parse_cookie_expires(d), exp_sec.time_since_epoch().count()) << d;
    }
    const auto jun9 = system_clock::to_time_t(sys_days{year{2021} / 6 / 9} + hours{10} + minutes{18} + seconds{14});
    for (const std::string_view d : {"Wed, 09th Jun 2021 10:18:14 GMT", "Wed, 09 June 2021 10:18:14 GMT", "Wed, 09 jUn123 2021 10:18:14 GMT", "Wed, 09 Jun 2021year123 10:18:14 GMT", "Wed, 09 Jun 2021 10:18:14clock123 GMT", "Wed, 09 Jun 2021 10:18:14:GMT", "10:18:14clock 09th June123 2021year", "2021year June123 09th 10:18:14clock"}) {
        EXPECT_EQ(parse_cookie_expires(d), jun9) << d;
    }
    for (const auto& [d, y] : std::array<std::pair<std::string_view, int>, 3>{{{"01 January 70year 0:0:0clock", 1970}, {"01 January 69year 0:0:0clock", 2069}, {"01 January 00year 0:0:0clock", 2000}}}) {
        EXPECT_EQ(parse_cookie_expires(d), system_clock::to_time_t(sys_days{year{y} / 1 / 1}));
    }
    EXPECT_FALSE(ruvia::parse_http_date("Wed, 09th June 2021year 10:18:14clock GMT").has_value());
    for (const std::string_view bad_d : {"Wed, 009th Jun 2021 10:18:14clock", "Wed, 09 Jun 02021year 10:18:14clock", "Wed, 09 Jun 1year 10:18:14clock", "Wed, 09 Jun 2021 010:18:14clock", "Wed, 09 Jun 2021 10:018:14clock", "Wed, 09 Jun 2021 10:18:014clock", "Wed, 09 Jun 2021 10x:18:14clock", "Wed, 09 Jun 2021 10:18x:14clock", "Wed, 09 Jux 2021 10:18:14clock", "Wed, 32nd June 2021year 10:18:14clock", "Wed, 29th February 2021year 10:18:14clock", "Wed, 09th June 1600year 10:18:14clock", "Wed, 09th June 2021year 24:18:14clock", "Wed, 09th June 2021year 10:60:14clock", "Wed, 09th June 2021year 10:18:60clock", "32nd 09 June 2021year 10:18:14clock", "09th June 2021year 24:00:00clock 10:18:14clock"}) {
        EXPECT_EQ(parse_cookie_expires(bad_d), std::nullopt) << bad_d;
    }
}

TEST(RuviaHttpPublicApi, cookie_rewrite_normalizes_receiver_syntax_without_changing_scope_or_lifetime) {
    const auto parsed = ruvia::parse_set_cookie(" sid = \"ab==\" ; Path=/old; Priority=High; Domain=.Shop.Example; Max-Age=0040000000; Secure; Expires=Sunday, 06-Nov-94 08:49:37 GMT; SameSite=none; X-Flag=a=b; HttpOnly; Partitioned");
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->max_age_seconds(), ruvia::max_cookie_age_seconds);
    const auto wire = parsed->rewrite({.path_ = "/new"});
    ASSERT_TRUE(wire);
    EXPECT_EQ(*wire, "sid=\"ab==\"; Path=/new; Domain=Shop.Example; Max-Age=40000000; Expires=Sun, 06 Nov 1994 08:49:37 GMT; HttpOnly; Secure; SameSite=None; Partitioned; Priority=High; X-Flag=a=b");

    const auto session = parsed->rewrite({.value_ = "fresh", .domain_ = "", .same_site_ = cookie_same_site::lax, .expires_ = std::optional<system_clock::time_point>{}, .max_age_ = std::optional<seconds>{}, .http_only_ = cookie_attribute_policy::omit});
    ASSERT_TRUE(session);
    EXPECT_EQ(*session, "sid=fresh; Path=/old; Secure; SameSite=Lax; Partitioned; Priority=High; X-Flag=a=b");

    const auto fallback = ruvia::parse_set_cookie("sid=x; Path=/old; path=relative; SameSite=Strict; SameSite=unknown; Domain=shop.example; Domain=; Max-Age=7; Max-Age=invalid");
    ASSERT_TRUE(fallback);
    const auto normalized = fallback->rewrite();
    ASSERT_TRUE(normalized);
    EXPECT_EQ(*normalized, "sid=x; Max-Age=7");
}

TEST(RuviaHttpPublicApi, cookie_rewrite_deletes_instead_of_reviving_an_older_expires) {
    for (const auto input : {"sid=; Max-Age=0; Expires=01 Jan 2069 00:00:00 GMT", "sid=; Max-Age=12; Max-Age=-999999999999999999999; Max-Age=bad", "sid=; Expires=01 Jan 1601 00:00:00 GMT; Max-Age=-0"}) {
        const auto parsed = ruvia::parse_set_cookie(input);
        ASSERT_TRUE(parsed);
        const auto wire = parsed->rewrite({.secure_ = cookie_attribute_policy::emit});
        ASSERT_TRUE(wire);
        EXPECT_EQ(*wire, "sid=; Expires=Thu, 01 Jan 1970 00:00:00 GMT; Secure");
        const auto now = sys_days{year{2024} / January / 1};
        http_cookie_jar jar(http_scheme::https, "shop.example");
        ASSERT_TRUE(jar.apply_set_cookie("/shop/cart", "sid=old; Secure", now));
        ASSERT_TRUE(jar.apply_set_cookie("/shop/cart", *wire, now));
        EXPECT_TRUE(jar.empty());
    }
}

TEST(RuviaHttpPublicApi, cookie_rewrite_preserves_wire_dates_beyond_native_clock_range) {
    const auto distant = ruvia::parse_set_cookie("sid=x; Expires=31 Dec 9999 23:59:59 GMT");
    ASSERT_TRUE(distant);
    if constexpr (floor<seconds>((system_clock::time_point::max)()) < sys_days{year{9999} / January / 1}) {
        EXPECT_EQ(distant->expires(), (system_clock::time_point::max)());
    }
    const auto wire = distant->rewrite({.path_ = "/shop"});
    ASSERT_TRUE(wire);
    EXPECT_EQ(*wire, "sid=x; Path=/shop; Expires=Fri, 31 Dec 9999 23:59:59 GMT");
    const auto replaced = distant->rewrite({.expires_ = system_clock::time_point{} - milliseconds{1}});
    ASSERT_TRUE(replaced);
    EXPECT_EQ(*replaced, "sid=x; Expires=Wed, 31 Dec 1969 23:59:59 GMT");
    const auto removed = distant->rewrite({.expires_ = std::optional<system_clock::time_point>{}});
    ASSERT_TRUE(removed);
    EXPECT_EQ(*removed, "sid=x");
}

TEST(RuviaHttpPublicApi, cookie_rewrite_refuses_lossy_or_invalid_generation) {
    using error = ruvia::set_cookie_rewrite_error;
    for (const auto input : {"nameless", "bad name=x", "sid=bad value", "sid=x; Domain=bad_domain", "sid=x; Path=/a\tb", "__Host-id=x; Secure", "sid=x; SameSite=None", "sid=x; Partitioned"}) {
        const auto parsed = ruvia::parse_set_cookie(input);
        ASSERT_TRUE(parsed);
        const auto wire = parsed->rewrite();
        ASSERT_FALSE(wire) << input;
        EXPECT_EQ(wire.error(), error::invalid_cookie);
    }
    for (const auto input : {"sid=x; X=A; Path=/; x=B", "sid=x; X=a\tb", "sid=x; Priority=High; Priority=Low"}) {
        const auto parsed = ruvia::parse_set_cookie(input);
        ASSERT_TRUE(parsed);
        const auto wire = parsed->rewrite({.path_ = "/shop"});
        ASSERT_FALSE(wire);
        EXPECT_EQ(wire.error(), error::invalid_extension);
    }
    const auto huge = ruvia::parse_set_cookie("sid=x; Max-Age=9223372036854775808; Max-Age=bad");
    ASSERT_TRUE(huge);
    const auto unchanged = huge->rewrite();
    ASSERT_FALSE(unchanged);
    EXPECT_EQ(unchanged.error(), error::unrepresentable_lifetime);
    const auto corrected = huge->rewrite({.max_age_ = seconds{60}});
    ASSERT_TRUE(corrected);
    EXPECT_EQ(*corrected, "sid=x; Max-Age=60");
    EXPECT_FALSE(huge->rewrite({.max_age_ = seconds{-1}}));
    EXPECT_FALSE(huge->rewrite({.path_ = "/; Secure", .max_age_ = seconds{60}}));
}

TEST(RuviaHttpPublicApi, cookie_attributes_ignore_only_values_above_1024_trimmed_octets) {
    const auto now = system_clock::time_point{};
    const std::string limit(1024, 'x');
    const auto path = "/" + limit.substr(1);
    const auto extensions = "id=long; X=" + limit + "x; Flag; Y=" + limit + "x; X=" + limit;
    const auto received = ruvia::parse_set_cookie(extensions);
    ASSERT_TRUE(received);
    const auto rewritten = received->rewrite();
    ASSERT_TRUE(rewritten);
    EXPECT_EQ(*rewritten, "id=long; Flag; X=" + limit);
    const auto field = "id=long; Path=\t" + path + " \t; Path=" + path + "x; Secure=" + limit + "y; HttpOnly=" + limit + "; SameSite=Lax; SameSite=" + limit + "x; Max-Age=60; Max-Age=" + std::string(1025, '0');
    const auto parsed = ruvia::parse_set_cookie(field);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->path(), path);
    EXPECT_TRUE(!parsed->secure() && parsed->http_only() && parsed->same_site() == cookie_same_site::lax);
    EXPECT_EQ(parsed->max_age_seconds(), 60);
    const auto invalid = field + "\x7f";
    EXPECT_FALSE(ruvia::parse_set_cookie(invalid));

    http_cookie_jar jar(http_scheme::http, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", field, now));
    EXPECT_TRUE(jar.format_cookie_header("/", true, now).empty());
    EXPECT_EQ(jar.format_cookie_header(path, true, now), "id=long");
    EXPECT_TRUE(jar.apply_set_cookie("/", "other=1; Domain=" + limit + ".test; Path=/other", now));
    EXPECT_EQ(jar.format_cookie_header("/other", true, now), "other=1");
    EXPECT_TRUE(jar.format_cookie_header(path, true, now + seconds{60}).empty());
}

TEST(RuviaHttpPublicApi, cookie_jar_nameless_values_and_explicit_default_paths) {
    const auto now = system_clock::time_point{};
    http_cookie_jar jar(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "  bare \t; Path=/", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=1", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", " = a=b ; Path=/shop", now));
    EXPECT_EQ(jar.format_cookie_header("/shop", true, now), "a=b; bare; sid=1");
    for (const auto invalid : {"=__hOsT-id=x; Secure; Path=/", "__SECURE-id; Secure", "__Host-id=x; Secure"}) {
        EXPECT_FALSE(jar.apply_set_cookie("/", invalid, now)) << invalid;
    }
    EXPECT_FALSE(jar.apply_set_cookie("/shop/item", "__Host-id=x; Secure; Path=relative", now));
    ASSERT_TRUE(jar.apply_set_cookie("/item", "__Host-id=x; Secure; Path=relative; Domain=other.test; Domain=", now));
    EXPECT_EQ(jar.format_cookie_header("/", true, now), "bare; sid=1; __Host-id=x");
    ASSERT_TRUE(jar.apply_set_cookie("/", "gone; Max-Age=0", now));
    EXPECT_EQ(jar.format_cookie_header("/shop", true, now), "a=b; sid=1; __Host-id=x");
    const std::string maximum(4096, 'n');
    ASSERT_TRUE(jar.apply_set_cookie("/", maximum, now));
    EXPECT_EQ(borrowed_value(jar, now, ""), maximum);
}

TEST(RuviaHttpPublicApi, cookie_jar_moves_origin_quota_and_expiry_with_entries) {
    const auto now = system_clock::time_point{};
    http_cookie_jar source(http_scheme::https, "::1", {.max_cookies_ = 1, .max_cookie_bytes_ = 4});
    ASSERT_TRUE(source.apply_set_cookie("/", "id=x; Secure; Max-Age=1", now));
    http_cookie_jar intermediate(std::move(source));
    EXPECT_TRUE(source.empty());
    EXPECT_EQ(source.storage_bytes(), 0U);

    http_cookie_jar destination(http_scheme::http, "old.example");
    destination.set_cookie("previous", "value");
    destination = std::move(intermediate);
    EXPECT_TRUE(intermediate.empty());
    EXPECT_EQ(intermediate.storage_bytes(), 0U);
    auto& self = destination;
    destination = std::move(self);
    EXPECT_EQ(destination.storage_bytes(), 4U);
    EXPECT_EQ(destination.format_cookie_header("https://[0:0:0:0:0:0:0:1]/", true, now), "id=x");
    EXPECT_FALSE(destination.apply_set_cookie("/", "id=xx", now));
    EXPECT_TRUE(destination.format_cookie_header("/", true, now + seconds{1}).empty());
    EXPECT_EQ(destination.storage_bytes(), 0U);
}

TEST(RuviaHttpPublicApi, cookie_jar_absolute_targets_respect_fixed_scheme_and_host) {
    const auto now = system_clock::time_point{};
    http_cookie_jar jar(http_scheme::https, "shop.example.test");
    jar.set_cookie("fixed", "1");
    ASSERT_TRUE(jar.apply_set_cookie("HTTPS://SHOP.example.test:8443/cart/item?next=/", "id=local; Secure", now));
    for (const std::string_view target : {"http://shop.example.test/cart", "https://other.example.test/cart", "https://sub.shop.example.test/cart"}) {
        EXPECT_TRUE(jar.format_cookie_header(target, true, now).empty()) << target;
        EXPECT_FALSE(jar.apply_set_cookie(target, "id=other; Path=/cart", now)) << target;
        apply_batch(jar, target, {{"Set-Cookie", "id=; Path=/cart; Max-Age=0"}, {"Set-Cookie", "theme=other"}}, now);
    }
    EXPECT_EQ(jar.format_cookie_header("/cart", true, now), "id=local; fixed=1");
    EXPECT_EQ(jar.format_cookie_header("https://shop.example.test/", true, now), "fixed=1");

    http_cookie_jar ipv6(http_scheme::https, "::1");
    ASSERT_TRUE(ipv6.apply_set_cookie("https://[0:0:0:0:0:0:0:1]/", "local=1", now));
    EXPECT_EQ(ipv6.format_cookie_header("https://[::1]:8443/", true, now), "local=1");
}

TEST(RuviaHttpPublicApi, cookie_jar_normalizes_uri_hosts_but_not_cookie_attributes_or_paths) {
    const auto now = system_clock::time_point{};
    http_cookie_jar jar(ruvia::http_origin_view("https://sh%6Fp%2Eexample.test"));
    ASSERT_TRUE(jar.apply_set_cookie("/cart/item", "id=old", now));
    ASSERT_TRUE(jar.apply_set_cookie("https://shop.example.test/cart/item", "id=new; Domain=SHOP.EXAMPLE.TEST", now));
    ASSERT_TRUE(jar.apply_set_cookie("https://%53hop.example.test:8443/cart/item", "lang=en; Domain=example.test", now));
    EXPECT_EQ(jar.format_cookie_header("https://shop%2eexample.test/cart", true, now), "id=old; id=new; lang=en");
    ASSERT_TRUE(jar.apply_set_cookie("/cart/item", "id=; Max-Age=0", now));
    EXPECT_EQ(jar.format_cookie_header("/cart", true, now), "id=new; lang=en");
    EXPECT_TRUE(jar.format_cookie_header("/%63art", true, now).empty());
    EXPECT_FALSE(jar.apply_set_cookie("/", "id=bad; Domain=shop%2Eexample.test", now));

    http_cookie_jar reserved(http_scheme::https, "shop%21.example.test");
    ASSERT_TRUE(reserved.apply_set_cookie("/", "id=local", now));
    EXPECT_TRUE(reserved.format_cookie_header("https://shop!.example.test/", true, now).empty());
    EXPECT_FALSE(reserved.apply_set_cookie("/", "id=parent; Domain=example.test", now));
    EXPECT_EQ(reserved.format_cookie_header("https://shop%21.example.test/", true, now), "id=local");
}

TEST(RuviaHttpPublicApi, cookie_jar_domain_suffixes_require_a_host_name) {
    const auto now = system_clock::time_point{};
    const auto boundary = std::string(63, 'a') + ".example.test";
    const auto oversized = "x" + boundary;
    for (const auto host : std::initializer_list<std::string_view>{"shop..example.test", "shop!local.example.test", oversized}) {
        http_cookie_jar jar(http_scheme::https, host);
        ASSERT_TRUE(jar.apply_set_cookie("/", "theme=local", now));
        ASSERT_TRUE(jar.apply_set_cookie("/", "theme=exact; Domain=" + std::string(host), now));
        EXPECT_FALSE(jar.apply_set_cookie("/", "theme=parent; Domain=example.test", now)) << host;
        EXPECT_EQ(jar.format_cookie_header("/", true, now), "theme=local; theme=exact") << host;
    }
    EXPECT_TRUE(http_cookie_jar::cookie_domain_matches(boundary, "EXAMPLE.TEST"));
    EXPECT_TRUE(http_cookie_jar::cookie_domain_matches("shop.example.test.", "example.test."));
    EXPECT_FALSE(http_cookie_jar::cookie_domain_matches("shop.example.test.", "example.test"));
    EXPECT_FALSE(http_cookie_jar::cookie_domain_matches("shop.example.test", "example.test."));
}

TEST(RuviaHttpPublicApi, cookie_jar_origins_ip_literals_prefixes_and_partitioning) {
    const auto origin = ruvia::http_origin_view(ruvia::http_scheme::https, {.host_ = "example.test"});
    for (const auto& [scheme, host] : std::array<std::pair<http_scheme, std::string_view>, 5>{{{static_cast<http_scheme>(2), "example.test"}, {http_scheme::http, ""}, {http_scheme::http, "example.test:443"}, {http_scheme::https, "[not-an-ip]"}, {http_scheme::https, std::string_view("example.test\0", 13)}}}) {
        EXPECT_THROW((http_cookie_jar(scheme, host)), std::invalid_argument);
    }
    EXPECT_THROW((http_cookie_jar(http_scheme::https, std::string{"[not-an-ip]"})), std::invalid_argument);
    EXPECT_THROW((void)http_cookie_jar(origin, {.max_cookies_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)http_cookie_jar(origin, {.max_cookie_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)http_cookie_jar(http_scheme::https, std::string_view("example.test"), {.max_cookies_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)http_cookie_jar(http_scheme::https, std::string("example.test"), {.max_cookie_bytes_ = 0}), std::invalid_argument);

    // IP literals vs DNS names, equivalent IPv6 domains, and domain spelling storage bytes.
    const auto t0 = system_clock::time_point{};
    http_cookie_jar future(http_scheme::https, "[v1.example.test]");
    EXPECT_TRUE(!future.apply_set_cookie("/", "sid=domain; Domain=example.test", t0) && future.apply_set_cookie("/", "sid=host-only; Secure", t0) && future.format_cookie_header("/", true, t0) == "sid=host-only");
    for (std::string_view host : {"[::1]", "::1"}) {
        http_cookie_jar v6(http_scheme::https, host);
        EXPECT_TRUE(v6.apply_set_cookie("/", "sid=v6; Secure", t0) && v6.format_cookie_header("/", true, t0) == "sid=v6");
    }
    http_cookie_jar v6m(ruvia::http_origin_view(ruvia::http_scheme::https, {.host_ = "[::ffff:192.0.2.1]"}));
    ASSERT_TRUE(v6m.apply_set_cookie("/", "sid=first; Secure", t0) && v6m.apply_set_cookie("/", "sid=second; Domain=0:0:0:0:0:FFFF:C000:0201; Secure", t0));
    EXPECT_EQ(v6m.format_cookie_header("/", true, t0), "sid=first; sid=second");
    EXPECT_EQ(v6m.storage_bytes(), std::string_view("sidfirst/sidsecond/0:0:0:0:0:FFFF:C000:0201").size());
    EXPECT_TRUE(!v6m.apply_set_cookie("/", "sid=wrong; Domain=[::ffff:192.0.2.2]; Secure", t0) && !v6m.apply_set_cookie("/", "sid=wrong; Domain=0.2.1; Secure", t0));
    ASSERT_TRUE(v6m.apply_set_cookie("/", "sid=; Domain=[::FFFF:C000:201]; Max-Age=0; Secure", t0));
    EXPECT_EQ(v6m.format_cookie_header("/", true, t0), "sid=first");

    http_cookie_jar dom_bytes(http_scheme::https, "sub.example.test", {.max_cookie_bytes_ = 19});
    ASSERT_TRUE(dom_bytes.apply_set_cookie("/", "id=a", t0));
    EXPECT_TRUE(!dom_bytes.apply_set_cookie("/", "id=b; Domain=sub.example.test", t0) && dom_bytes.format_cookie_header("/", true, t0) == "id=a");
    EXPECT_FALSE(dom_bytes.apply_set_cookie("/", "id=; Domain=.SUB.EXAMPLE.TEST", t0));
    ASSERT_TRUE(dom_bytes.apply_set_cookie("/", "id=; Max-Age=0", t0));
    ASSERT_TRUE(dom_bytes.apply_set_cookie("/", "id=; Domain=.SUB.EXAMPLE.TEST", t0));
    EXPECT_TRUE(dom_bytes.storage_bytes() == 19U && !dom_bytes.apply_set_cookie("/", "id=c; Domain=example.test", t0));
    ASSERT_TRUE(dom_bytes.apply_set_cookie("/", "id=; Domain=sub.example.test; Max-Age=0", t0));
    ASSERT_TRUE(dom_bytes.apply_set_cookie("/", "id=d", t0) && dom_bytes.apply_set_cookie("/", "id=; Domain=example.test", t0));
    EXPECT_TRUE(dom_bytes.format_cookie_header("/", true, t0) == "id=d; id=" && dom_bytes.storage_bytes() == 19U);

    // Prefix enforcement, scoping, Max-Age=0 deletion, partitioning, and UA algorithm on IPv4.
    const auto now = system_clock::from_time_t(1'700'000'000);
    http_cookie_jar scoped(http_scheme::https, "sub.example.com", {.max_cookies_ = 8, .max_cookie_bytes_ = 1024});
    scoped.set_cookie("static", "1");
    EXPECT_TRUE(scoped.apply_set_cookie("/app/login", "sid=abc; Path=/app; Secure; HttpOnly", now) && scoped.apply_set_cookie("/app/login", "__Host-token=xyz; Path=/; Secure", now) && !scoped.apply_set_cookie("/app/login", "__Host-bad=1; Domain=example.com; Path=/; Secure", now));
    EXPECT_TRUE(scoped.format_cookie_header("/app/dashboard", true, now) == "sid=abc; static=1; __Host-token=xyz" && scoped.format_cookie_header("/other", true, now) == "static=1; __Host-token=xyz");
    EXPECT_TRUE(scoped.apply_set_cookie("/app/logout", "sid=deleted; Path=/app; Max-Age=0", now) && scoped.format_cookie_header("/app/dashboard", true, now) == "static=1; __Host-token=xyz");

    http_cookie_jar part(http_scheme::https, "example.test");
    EXPECT_TRUE(part.apply_set_cookie("/", "sid=part1; Path=/; Secure; Partitioned", now) && part.apply_set_cookie("/", "sid=unpart1; Path=/; Secure", now) && part.size() == 2U && part.apply_set_cookie("/", "sid=unpart2; Path=/; Secure", now) && part.size() == 2U);
    const auto both = part.format_cookie_header("/", true, now);
    EXPECT_TRUE(both.find("sid=part1") != std::string::npos && both.find("sid=unpart2") != std::string::npos);
    EXPECT_TRUE(part.apply_set_cookie("/", "sid=; Path=/; Max-Age=0; Secure; Partitioned", now) && part.size() == 1U && part.format_cookie_header("/", true, now) == "sid=unpart2");

    http_cookie_jar ua(http_scheme::http, "127.0.0.1");
    for (const std::string_view f : {"nameless", "=emptyname", "f=hello world", "h=1; Domain=.", "p=2; Path=/caf\xc3\xa9", "q=3; Path=relative", "d=4; Domain=127.0.0.1; Domain=", "part=insecure; Path=/; Partitioned"}) {
        (void)ua.apply_set_cookie("/set", f, now);
    }
    const auto chk = ua.format_cookie_header("/check", true, now);
    EXPECT_EQ(chk, "emptyname; f=hello world; h=1; q=3; d=4");

    http_cookie_jar rep_host(http_scheme::http, "127.0.0.1");
    EXPECT_TRUE(rep_host.apply_set_cookie("/host", "sid=host; Path=/", now) && rep_host.format_cookie_header("/domain", true, now) == "sid=host");
    EXPECT_TRUE(rep_host.apply_set_cookie("/domain", "sid=domain; Domain=127.0.0.1; Path=/", now) && rep_host.format_cookie_header("/check", true, now) == "sid=host; sid=domain");
}

TEST(RuviaHttpPublicApi, cookie_jar_aliasing_eviction_and_quotas) {
    const auto t0 = system_clock::time_point{};
    const auto now = system_clock::from_time_t(1'700'000'000);

    // Aliasing: shared name/value storage, borrowed evicted value, borrowed field/target/path/batch views.
    http_cookie_jar alias1(http_scheme::https, "shop.example.test");
    std::string theme_name = "dark-theme", locale = "locale";
    const auto theme = std::string_view(theme_name).substr(0, 4);
    alias1.set_cookie(std::move(theme_name), theme);
    alias1.set_cookie(std::move(locale), std::move(locale));
    EXPECT_EQ(alias1.format_cookie_header("/shop/checkout", false, now), "dark-theme=dark; locale=locale");

    http_cookie_jar alias2(http_scheme::https, "example.test", {.max_cookie_bytes_ = 11});
    ASSERT_TRUE(alias2.apply_set_cookie("/", "r=borrow", t0));
    alias2.set_cookie("c", "x");
    const auto borrowed = borrowed_value(alias2, t0, "r");
    ASSERT_EQ(borrowed, "borrow");
    alias2.set_cookie("c", borrowed);
    EXPECT_TRUE(alias2.format_cookie_header("/", true, t0) == "c=borrow" && alias2.storage_bytes() == 8U);

    http_cookie_jar alias3(http_scheme::https, "example.test");
    ASSERT_TRUE(alias3.apply_set_cookie("/", "field=id=fresh; Max-Age=1", t0) && alias3.apply_set_cookie("/", "target=/shop/item; Max-Age=1", t0) && alias3.apply_set_cookie("/", "keep=x", t0));
    ASSERT_TRUE(alias3.apply_set_cookie(borrowed_value(alias3, t0, "target"), borrowed_value(alias3, t0, "field"), t0 + seconds{1}));
    EXPECT_TRUE(alias3.format_cookie_header("/shop/item", true, t0 + seconds{1}) == "id=fresh; keep=x" && alias3.format_cookie_header("/", true, t0 + seconds{1}) == "keep=x");

    http_cookie_jar alias4(http_scheme::https, "example.test");
    ASSERT_TRUE(alias4.apply_set_cookie("/", "target=/shop/item; Max-Age=1", t0) && alias4.apply_set_cookie("/", "keep=/news/item", t0) && alias4.apply_set_cookie("/", "id=x; Path=/shop", t0));
    EXPECT_EQ(alias4.format_cookie_header(borrowed_value(alias4, t0, "target"), true, t0 + seconds{1}), "id=x; keep=/news/item");

    http_cookie_jar alias5(http_scheme::https, "example.test");
    ASSERT_TRUE(alias5.apply_set_cookie("/", "target=/shop/item", t0) && alias5.apply_set_cookie("/", "key=Set-Cookie", t0) && alias5.apply_set_cookie("/", "field=next=value", t0));
    apply_batch(alias5, borrowed_value(alias5, t0, "target"), {{"Set-Cookie", "target=/news/item; Path=/"}, {"Set-Cookie", "key=overwritten; Path=/"}, {"Set-Cookie", "field=replaced; Path=/"}, {borrowed_value(alias5, t0, "key"), "other=1"}, {"Set-Cookie", borrowed_value(alias5, t0, "field")}}, t0);
    EXPECT_TRUE(alias5.format_cookie_header("/shop/item", true, t0) == "other=1; next=value; target=/news/item; key=overwritten; field=replaced" && alias5.format_cookie_header("/news/item", true, t0) == "target=/news/item; key=overwritten; field=replaced");

    // Eviction by receipt order across paths, equal-time tie breaking, max time_point capacity, and quotas.
    http_cookie_jar ev1(http_scheme::https, "example.test", {.max_cookie_bytes_ = 24});
    ASSERT_TRUE(ev1.apply_set_cookie("/", "a=1; Path=/p; Max-Age=5", t0 + seconds{2}) && ev1.apply_set_cookie("/", "b=2", t0) && ev1.apply_set_cookie("/", "c=3; Path=/p/", t0 + seconds{1}));
    ev1.set_cookie("z", "x");
    ASSERT_TRUE(ev1.apply_set_cookie("/", "d=4", t0 + seconds{3}));
    ev1.set_cookie("z", "123456789012345");
    EXPECT_TRUE(ev1.storage_bytes() == 24U && ev1.format_cookie_header("/p/file", true, t0 + seconds{3}) == "a=1; z=123456789012345; d=4" && ev1.format_cookie_header("/p/file", true, t0 + seconds{7}) == "z=123456789012345; d=4");

    http_cookie_jar ev2(http_scheme::https, "example.test", {.max_cookies_ = 3});
    apply_batch(ev2, "/", {{"Set-Cookie", "a=1"}, {"Set-Cookie", "b=2; Path=/shop"}, {"Set-Cookie", "c=3; Path=/shop/item"}, {"Set-Cookie", "a=updated"}}, t0);
    ev2.set_cookie("fixed", "1");
    EXPECT_EQ(ev2.format_cookie_header("/shop/item", true, t0), "c=3; b=2; fixed=1");
    ev2.set_cookie("other", "2");
    EXPECT_EQ(ev2.format_cookie_header("/shop/item", true, t0), "c=3; fixed=1; other=2");

    const auto tmax = (system_clock::time_point::max)();
    for (const std::string_view exp : {"sid=value; Max-Age=1", "sid=value; Expires=Fri, 31 Dec 9999 23:59:59 GMT"}) {
        http_cookie_jar j(http_scheme::https, "shop.example.test", {.max_cookies_ = 1});
        apply_batch(j, "/", {{"Set-Cookie", exp}, {"Set-Cookie", "theme=light"}}, tmax);
        EXPECT_EQ(j.format_cookie_header("/", true, tmax), "theme=light");
    }

    const auto start = sys_days{year{2024} / 1 / 1};
    http_cookie_jar cap(http_scheme::https, "shop.example.test", {.max_cookies_ = 3});
    ASSERT_TRUE(cap.apply_set_cookie("/", "first=old; Max-Age=2", start) && cap.apply_set_cookie("/", "second=old; Max-Age=4", start) && cap.apply_set_cookie("/", "third=old; Max-Age=6", start));
    apply_batch(cap, "/", {{"Set-Cookie", "first=; Max-Age=0"}, {"Set-Cookie", "second=new; Max-Age=9"}, {"Set-Cookie", "fourth=keep"}}, start + seconds{1});
    EXPECT_FALSE(cap.apply_set_cookie("/", "fifth=keep", start + seconds{5}));
    apply_batch(cap, "/", {{"Set-Cookie", "=; Path=/"}, {"Set-Cookie", "fifth=keep"}}, start + seconds{6});
    EXPECT_TRUE(cap.format_cookie_header("/", true, start + seconds{6}) == "second=new; fourth=keep; fifth=keep" && cap.format_cookie_header("/", true, start + seconds{10}) == "fourth=keep; fifth=keep");

    // A response without Set-Cookie still advances the jar's expiry check.
    http_cookie_jar idle(http_scheme::https, "example.test", {.max_cookies_ = 2});
    apply_batch(idle, "/", {{"Set-Cookie", "live=1"}, {"Set-Cookie", "short=2; Max-Age=1"}}, t0);
    apply_batch(idle, "/", {{"Content-Length", "0"}}, t0 + seconds{2});
    idle.set_cookie("fixed", "3");
    EXPECT_EQ(idle.format_cookie_header("/", true, t0 + seconds{2}), "live=1; fixed=3");

    http_cookie_jar quota(http_scheme::https, "example.test", {.max_cookies_ = 2, .max_cookie_bytes_ = 16});
    ASSERT_TRUE(quota.apply_set_cookie("/", "r1=1111", now) && quota.apply_set_cookie("/", "r2=2222", now + seconds{1}) && quota.size() == 2U);
    quota.set_cookie("c1", "aaaa");
    EXPECT_TRUE(quota.size() == 2U && quota.format_cookie_header("/", true, now + seconds{2}) == "r2=2222; c1=aaaa");
    EXPECT_THROW(quota.set_cookie("c2", "0123456789abcdef"), std::invalid_argument);
    EXPECT_EQ(quota.format_cookie_header("/", true, now + seconds{2}), "r2=2222; c1=aaaa");
    quota.set_cookie("c2", "bbbb");
    EXPECT_EQ(quota.format_cookie_header("/", true, now + seconds{2}), "c1=aaaa; c2=bbbb");
    EXPECT_THROW(quota.set_cookie("c3", "c"), std::invalid_argument);
    quota.set_cookie("c1", "zzzz");
    EXPECT_EQ(quota.format_cookie_header("/", true, now + seconds{2}), "c1=zzzz; c2=bbbb");
}

TEST(RuviaHttpPublicApi, cookie_jar_evicts_by_last_access_without_changing_send_order) {
    const auto now = system_clock::time_point{};
    http_cookie_jar sent(http_scheme::https, "example.test", {.max_cookies_ = 2});
    ASSERT_TRUE(sent.apply_set_cookie("/", "a=1; Path=/a", now));
    ASSERT_TRUE(sent.apply_set_cookie("/", "b=2; Path=/b", now + seconds{1}));
    EXPECT_EQ(sent.format_cookie_header("/a", true, now + seconds{2}), "a=1");
    EXPECT_TRUE(sent.format_cookie_header("/b", false, now + seconds{3}).empty());
    sent.set_cookie("fixed", "x");
    EXPECT_EQ(sent.format_cookie_header("/a", true, now + seconds{4}), "a=1; fixed=x");

    http_cookie_jar replaced(http_scheme::https, "example.test", {.max_cookies_ = 3});
    ASSERT_TRUE(replaced.apply_set_cookie("/", "a=1", now));
    apply_batch(replaced, "/", {{"Set-Cookie", "b=2"}, {"Set-Cookie", "c=3"}}, now + seconds{1});
    ASSERT_TRUE(replaced.apply_set_cookie("/", "a=new", now + seconds{2}));
    replaced.set_cookie("fixed", "x");
    // b and c tie on access and creation time; a retains its earlier creation time.
    EXPECT_EQ(replaced.format_cookie_header("/", true, now + seconds{3}), "a=new; c=3; fixed=x");

    http_cookie_jar visited(http_scheme::https, "example.test", {.max_cookie_bytes_ = 12});
    apply_batch(visited, "/", {{"Set-Cookie", "a=1; Path=/a"}, {"Set-Cookie", "b=2; Path=/b"}, {"Set-Cookie", "c=3; Path=/c"}}, now);
    visited.visit_matching_cookies("/a", true, now + seconds{1}, [](std::string_view name, std::string_view) {
        EXPECT_EQ(name, "a");
    });
    visited.set_cookie("fixed", "12");
    EXPECT_EQ(visited.format_cookie_header("/a", true, now + seconds{2}), "a=1; fixed=12");
}

TEST(RuviaHttpPublicApi, cookie_jar_expiry_precision_and_precedence) {
    constexpr auto epoch = system_clock::time_point{}, maximum = (system_clock::time_point::max)();
    const auto tick = system_clock::duration{1};

    // Exact pre-epoch Max-Age, saturation near time_point::max(), and subsecond Expires / 400-day cap.
    http_cookie_jar pre(http_scheme::https, "example.test");
    ASSERT_TRUE(pre.apply_set_cookie("/", "sid=value; Max-Age=1", epoch - seconds{2}));
    EXPECT_TRUE(pre.format_cookie_header("/", true, epoch - seconds{2}) == "sid=value" && pre.format_cookie_header("/", true, epoch - seconds{1}).empty());

    http_cookie_jar sat(http_scheme::https, "example.test");
    ASSERT_TRUE(sat.apply_set_cookie("/", "sid=value; Max-Age=1", maximum - seconds{1} - tick) && sat.format_cookie_header("/", true, maximum - tick).empty());
    ASSERT_TRUE(sat.apply_set_cookie("/", "sid=value; Max-Age=3", maximum - seconds{2}) && sat.format_cookie_header("/", true, maximum - tick) == "sid=value" && sat.format_cookie_header("/", true, maximum).empty());

    http_cookie_jar sub(http_scheme::https, "example.test");
    ASSERT_TRUE(sub.apply_set_cookie("/", "sid=value; Expires=Thu, 01 Jan 1970 00:00:00 GMT", epoch - tick) && sub.format_cookie_header("/", true, epoch - tick) == "sid=value" && sub.format_cookie_header("/", true, epoch).empty());
    const auto lim = epoch + tick + seconds{ruvia::max_cookie_age_seconds};
    ASSERT_TRUE(sub.apply_set_cookie("/", "sid=value; Expires=Tue, 01 Jan 2030 00:00:00 GMT", epoch + tick) && sub.format_cookie_header("/", true, lim - tick) == "sid=value" && sub.format_cookie_header("/", true, lim).empty());

    // Valid cookie dates may exceed the range of a nanosecond system_clock.
    constexpr std::string_view distant = "sid=value; Expires=Fri, 31 Dec 9999 23:59:59 GMT";
    ASSERT_TRUE(sub.apply_set_cookie("/", distant, epoch + tick));
    EXPECT_EQ(sub.format_cookie_header("/", true, lim - tick), "sid=value");
    EXPECT_TRUE(sub.format_cookie_header("/", true, lim).empty());
    ASSERT_TRUE(sub.apply_set_cookie("/", "sid=value; Expires=Mon, 01 Jan 1601 00:00:00 GMT", lim));
    EXPECT_TRUE(sub.empty());
    if constexpr (floor<seconds>(maximum) < sys_days{year{9999} / December / 31}) {
        ASSERT_TRUE(sub.apply_set_cookie("/", distant, maximum - tick));
        EXPECT_EQ(sub.format_cookie_header("/", true, maximum - tick), "sid=value");
        EXPECT_TRUE(sub.format_cookie_header("/", true, maximum).empty());
    }

    // Last valid expiry regardless of case; fallback when Max-Age invalid; Max-Age over Expires on update.
    const auto t_jun = sys_days{year{2024} / 6 / 9} + hours{10} + minutes{18} + seconds{12} + milliseconds{250};
    http_cookie_jar last_exp(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(last_exp.apply_set_cookie("/", "dated=1; Expires=Sun, 09 Jun 2024 10:18:13 GMT; eXpIrEs=Sunday, 09-jUn-24 10:18:14 GMT; EXPIRES=invalid", t_jun));
    ASSERT_TRUE(last_exp.apply_set_cookie("/", "aged=1; eXPiReS=Thu, 01 Jan 1970 00:00:00 GMT; Max-Age=1; mAx-aGe=3; MAX-AGE=+2", t_jun));
    const auto d_dl = floor<seconds>(t_jun) + seconds{2};
    const auto a_dl = t_jun + seconds{3};
    EXPECT_TRUE(last_exp.format_cookie_header("/", true, d_dl - milliseconds{1}) == "dated=1; aged=1" && last_exp.format_cookie_header("/", true, d_dl) == "aged=1" && last_exp.format_cookie_header("/", true, a_dl - milliseconds{1}) == "aged=1" && last_exp.format_cookie_header("/", true, a_dl).empty());

    const auto fb_dl = sys_days{year{2024} / June / 9} + hours{10} + minutes{18} + seconds{14};
    http_cookie_jar fb(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(fb.apply_set_cookie("/", "sid=value; Max-Age=+1; Expires=10:18:14clock [09th]/jUnE/2024year GMT", fb_dl - milliseconds{1750}));
    EXPECT_TRUE(fb.format_cookie_header("/", true, fb_dl - milliseconds{1}) == "sid=value" && fb.format_cookie_header("/", true, fb_dl).empty());

    const auto jan1 = sys_days{year{2024} / January / 1};
    const auto u_start = jan1 + milliseconds{250}, u_recv = u_start + seconds{3};
    http_cookie_jar upd(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(upd.apply_set_cookie("/", "sid=original; Expires=Mon, 01 Jan 2024 00:01:00 GMT", u_start) && upd.apply_set_cookie("/", "lang=en", u_start) && upd.apply_set_cookie("/", "theme=light", u_start));
    apply_batch(upd, "/", {{"Set-Cookie", "sid=renewed; Max-Age=002; Expires=Mon, 01 Jan 2024 00:01:00 GMT"}, {"Set-Cookie", "lang=; Expires=Mon, 01 Jan 2024 00:01:00 GMT; Max-Age=0"}, {"Set-Cookie", "theme=; Max-Age=-1; Expires=Mon, 01 Jan 2024 00:01:00 GMT"}}, u_recv);
    EXPECT_TRUE(upd.format_cookie_header("/", true, u_recv + seconds{2} - milliseconds{1}) == "sid=renewed" && upd.format_cookie_header("/", true, u_recv + seconds{2}).empty());

    // Replacing live vs expired with session cookies; preserving creation order; empty session until explicit delete.
    http_cookie_jar sess(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(sess.apply_set_cookie("/", "sid=persistent; Expires=Mon, 01 Jan 2024 00:00:02 GMT", jan1) && sess.apply_set_cookie("/", "lang=en; Expires=Mon, 01 Jan 2024 00:00:04 GMT", jan1) && sess.apply_set_cookie("/", "theme=light", jan1 + seconds{1}));
    apply_batch(sess, "/", {{"Set-Cookie", "sid=session"}, {"Set-Cookie", "lang=fr; Expires=Fri, 30 Feb 2024 00:00:00 GMT; Max-Age=-"}}, jan1 + seconds{2});
    EXPECT_TRUE(sess.format_cookie_header("/", true, jan1 + seconds{2}) == "lang=fr; theme=light; sid=session" && sess.format_cookie_header("/", true, jan1 + seconds{4}) == "lang=fr; theme=light; sid=session");

    http_cookie_jar ord(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(ord.apply_set_cookie("/", "sid=persistent; Max-Age=2", jan1) && ord.apply_set_cookie("/", "theme=light", jan1 + seconds{1}) && ord.apply_set_cookie("/", "sid=session", jan1 + seconds{1}));
    EXPECT_EQ(ord.format_cookie_header("/", true, jan1 + seconds{2}), "sid=session; theme=light");
    ASSERT_TRUE(ord.apply_set_cookie("/", "sid=persistent-again; Max-Age=2", jan1 + seconds{2}));
    EXPECT_TRUE(ord.format_cookie_header("/", true, jan1 + seconds{3}) == "sid=persistent-again; theme=light" && ord.format_cookie_header("/", true, jan1 + seconds{4}) == "theme=light");

    http_cookie_jar emp(http_scheme::https, "shop.example.test", {.max_cookies_ = 1});
    ASSERT_TRUE(emp.apply_set_cookie("/account", "sid=original; Max-Age=2", jan1));
    ruvia::http_response resp;
    resp.set_cookie(set_cookie_plan("sid", "", {}));
    emp.apply_response_cookies("/account", resp, jan1 + seconds{1});
    EXPECT_EQ(emp.format_cookie_header("/account", true, jan1 + seconds{2}), "sid=");
    resp.set_cookie(set_cookie_plan("sid", "", {.expires_ = jan1 + days{1}, .max_age_ = seconds{0}}));
    emp.apply_response_cookies("/account", resp, jan1 + seconds{3});
    EXPECT_TRUE(emp.format_cookie_header("/account", true, jan1 + seconds{3}).empty() && emp.apply_set_cookie("/account", "theme=light", jan1 + seconds{3}));
}

TEST(RuviaHttpPublicApi, cookie_jar_paths_targets_and_ordering) {
    EXPECT_TRUE(http_cookie_jar::cookie_path_matches("", ""));
    EXPECT_TRUE(http_cookie_jar::cookie_path_matches("/cart", ""));
    EXPECT_FALSE(http_cookie_jar::cookie_path_matches("", "/"));
    EXPECT_FALSE(http_cookie_jar::cookie_path_matches("cart", ""));

    const auto jan1 = sys_days{year{2024} / 1 / 1};

    // Absolute request target path extraction (including query-only target).
    http_cookie_jar abs(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(abs.apply_set_cookie("https://shop.example.test/cart/checkout?next=/orders/view", "sid=cart; Path=/; Path=relative", jan1));
    EXPECT_TRUE(abs.format_cookie_header("/cart?next=/orders/view", true, jan1) == "sid=cart" && abs.format_cookie_header("https://shop.example.test/cart/receipt", true, jan1) == "sid=cart" && abs.format_cookie_header("/cartoon", true, jan1).empty() && abs.format_cookie_header("/orders/view", true, jan1).empty());
    apply_batch(abs, "https://shop.example.test/cart/checkout?next=/orders/view", {{"Set-Cookie", "mode=explicit; Path=/orders"}, {"Set-Cookie", "sid=batch; Path=/; Path=relative"}, {"Set-Cookie", "screen=compact"}}, jan1);
    EXPECT_TRUE(abs.format_cookie_header("/cart", true, jan1) == "sid=batch; screen=compact" && abs.format_cookie_header("/orders/view", true, jan1) == "mode=explicit" && abs.format_cookie_header("/cartoon", true, jan1).empty());
    ASSERT_TRUE(abs.apply_set_cookie("https://shop.example.test?next=/cart/checkout", "theme=light", jan1));
    EXPECT_TRUE(abs.format_cookie_header("https://shop.example.test?next=/cart/checkout", true, jan1) == "theme=light" && abs.format_cookie_header("/orders/view", true, jan1) == "mode=explicit; theme=light");

    // Backward wall clock, stable equal-time ties, replacement preserving creation time, configured cookies.
    const auto start = jan1 + milliseconds{250};
    http_cookie_jar srt(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(srt.apply_set_cookie("/shop/item", "later=1", start + seconds{2}));
    ruvia::http_response resp;
    resp.set_cookie(set_cookie_plan("earlier", "first", {.path_ = "", .max_age_ = seconds{8}}));
    resp.set_cookie(set_cookie_plan("peer", "2", {.path_ = ""}));
    srt.apply_response_cookies("/shop/item", resp, start + seconds{1});
    ASSERT_TRUE(srt.apply_set_cookie("/shop/item", "single=3", start + seconds{1}));
    EXPECT_EQ(srt.format_cookie_header("/shop/item", true, start + seconds{2}), "earlier=first; peer=2; single=3; later=1");
    ASSERT_TRUE(srt.apply_set_cookie("/shop/item", "earlier=updated; Max-Age=2", start + seconds{3}));
    EXPECT_TRUE(srt.format_cookie_header("/shop/item", true, start + seconds{5} - milliseconds{1}) == "earlier=updated; peer=2; single=3; later=1" && srt.format_cookie_header("/shop/item", true, start + seconds{5}) == "peer=2; single=3; later=1");
    ASSERT_TRUE(srt.apply_set_cookie("/shop/item", "earlier=fresh", start + seconds{5}));
    EXPECT_EQ(srt.format_cookie_header("/shop/item", true, start + seconds{5}), "peer=2; single=3; later=1; earlier=fresh");

    ASSERT_TRUE(srt.apply_set_cookie("/", "region=received", start));
    srt.set_cookie("region", "configured");
    ASSERT_TRUE(srt.apply_set_cookie("/", "other=late", start + seconds{2}) && srt.apply_set_cookie("/", "peer=between", start + seconds{1}) && srt.apply_set_cookie("/", "region=updated", start + seconds{3}));
    EXPECT_TRUE(srt.format_cookie_header("/", true, start + seconds{5}) == "region=updated; region=configured; peer=between; other=late" && srt.format_cookie_header("/", false, start + seconds{5}) == "region=configured");

    // Case-sensitive paths, domain-specific replacement/deletion, and // default path ordering.
    http_cookie_jar cs(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(cs.apply_set_cookie("/checkout?continue=/Cart/confirm", "sid=root", jan1) && cs.apply_set_cookie("/Cart/checkout?continue=/Other/next", "sid=local", jan1 + seconds{1}) && cs.apply_set_cookie("/Cart/checkout", "sid=parent; Path=/Cart; Domain=example.test", jan1 + seconds{2}) && cs.apply_set_cookie("/Cart/checkout", "sid=slash; Path=/Cart/", jan1 + seconds{3}) && cs.apply_set_cookie("/cart/checkout", "sid=lower; Path=/cart", jan1 + seconds{4}));
    const auto t5 = jan1 + seconds{5};
    ASSERT_TRUE(cs.apply_set_cookie("/Cart/checkout", "sid=updated; Path=/Cart; Domain=SHOP.EXAMPLE.TEST", t5));
    for (const auto& [p, exp] : std::array<std::pair<std::string_view, std::string_view>, 7>{{{"/Cart?continue=/Other/next", "sid=local; sid=parent; sid=updated; sid=root"}, {"/Cart/", "sid=slash; sid=local; sid=parent; sid=updated; sid=root"}, {"/Cart/lines", "sid=slash; sid=local; sid=parent; sid=updated; sid=root"}, {"/Cartoon", "sid=root"}, {"/Cart%2Flines", "sid=root"}, {"/cart/lines", "sid=lower; sid=root"}, {"/Other/next", "sid=root"}}}) {
        EXPECT_EQ(cs.format_cookie_header(p, true, t5), exp) << p;
    }
    ASSERT_TRUE(cs.apply_set_cookie("/Cart/checkout", "sid=; Path=/Cart; Domain=EXAMPLE.TEST; Expires=Thu, 01 Jan 1970 00:00:00 GMT", t5));
    EXPECT_EQ(cs.format_cookie_header("/Cart/lines", true, t5), "sid=slash; sid=local; sid=updated; sid=root");

    http_cookie_jar eqp(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(eqp.apply_set_cookie("/Account/checkout", "theme=dark", jan1 + seconds{1}) && eqp.apply_set_cookie("/Account/checkout", "sid=original", jan1) && eqp.apply_set_cookie("/Account/checkout", "layout=grid", jan1 + seconds{1}) && eqp.apply_set_cookie("/Account//checkout?next=/Other/view", "view=detail; Path=", jan1 + seconds{2}) && eqp.apply_set_cookie("/Account/checkout", "sid=updated; Path=/Account", jan1 + seconds{3}));
    EXPECT_TRUE(eqp.format_cookie_header("/Account?next=/Other/view", true, jan1 + seconds{3}) == "sid=updated; theme=dark; layout=grid" && eqp.format_cookie_header("/Account/receipt", true, jan1 + seconds{3}) == "view=detail; sid=updated; theme=dark; layout=grid");

    // Same-name cookies across multiple paths: ordering, expiration, and fresh creation time on recreation.
    http_cookie_jar same(http_scheme::https, "shop.example.test");
    ASSERT_TRUE(same.apply_set_cookie("/shop/item", "color=blue; Path=/; Max-Age=12", jan1) && same.apply_set_cookie("/shop/?from=/home", "color=green; Max-Age=10", jan1 + seconds{1}) && same.apply_set_cookie("/shop/item", "layout=grid", jan1 + seconds{2}) && same.apply_set_cookie("/shop/item", "color=gold; Path=/shop/item; Max-Age=3", jan1 + seconds{3}));
    EXPECT_EQ(same.format_cookie_header("/shop", true, jan1 + seconds{3}), "color=green; layout=grid; color=blue");
    const auto t4 = jan1 + seconds{4};
    ASSERT_TRUE(same.apply_set_cookie("/shop/item", "color=red; Path=/shop; Max-Age=4", t4));
    EXPECT_TRUE(same.format_cookie_header("/shop/item", true, t4) == "color=gold; color=red; layout=grid; color=blue" && same.format_cookie_header("/shop/items", true, t4) == "color=red; layout=grid; color=blue" && same.format_cookie_header("/shops", true, t4) == "color=blue" && same.format_cookie_header("/home", true, t4) == "color=blue");
    EXPECT_TRUE(same.format_cookie_header("/shop/item", true, jan1 + seconds{6}) == "color=red; layout=grid; color=blue" && same.format_cookie_header("/shop/item", true, jan1 + seconds{8}) == "layout=grid; color=blue");
    ASSERT_TRUE(same.apply_set_cookie("/shop/item", "color=purple", jan1 + seconds{9}));
    EXPECT_TRUE(same.format_cookie_header("/shop/item", true, jan1 + seconds{9}) == "layout=grid; color=purple; color=blue" && same.format_cookie_header("/shop/item", true, jan1 + seconds{12}) == "layout=grid; color=purple");
}
