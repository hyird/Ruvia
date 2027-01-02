#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_request.h"
#include "ruvia/http_uri.h"

namespace {

template <typename text_type>
concept http_url_input = requires(text_type&& text) { ruvia::parse_http_url(std::forward<text_type>(text)); };

template <typename text_type>
concept uri_host_port_input = requires(text_type&& text, std::string_view& host, std::string_view& port, bool& has_port) { ruvia::split_uri_host_port(std::forward<text_type>(text), host, port, has_port); };

template <typename target_type, typename... value_types>
constexpr bool checked_scalar_rejects = ((!std::is_constructible_v<target_type, value_types> && !requires(value_types value) { target_type::try_from_value(value); }) && ...);

static_assert(http_url_input<std::string&> && http_url_input<std::string_view> && !http_url_input<std::string>);
static_assert(uri_host_port_input<std::string&> && !uri_host_port_input<std::string>);
static_assert(noexcept(ruvia::port_number::try_from_value(443)) && !std::is_convertible_v<ruvia::port_number, std::uint16_t> && !std::is_convertible_v<ruvia::port_number, int>);
static_assert(requires { ruvia::port_number::try_from_value(std::uint16_t{0}); ruvia::port_number::try_from_value(0); ruvia::http_content_length::try_from_value(std::uint64_t{0}); ruvia::http_content_length::try_from_value(0); });
static_assert(checked_scalar_rejects<ruvia::port_number, bool, char, wchar_t, char8_t, char16_t, char32_t, float, double>);
static_assert(checked_scalar_rejects<ruvia::http_content_length, bool, char, wchar_t, char8_t, char16_t, char32_t>);

}  // namespace

TEST(Ruvia, checked_integer_scalars_and_origin_authority_port_rules) {
    const auto authority = ruvia::parse_http_authority("example.test");
    ASSERT_TRUE(authority.has_value());
    const auto check_rejected_port = [&](auto input) {
        EXPECT_FALSE(ruvia::port_number::try_from_value(input).has_value());
        EXPECT_THROW((void)ruvia::http_origin_view(ruvia::http_scheme::https, {.host_ = "example.test", .port_ = input}), std::invalid_argument);
        ruvia::http_origin_options options{.host_ = "example.test", .port_ = 8443};
        EXPECT_THROW(options.port_ = input, std::invalid_argument);
        EXPECT_EQ(ruvia::format_http_origin_authority(ruvia::http_origin_view(ruvia::http_scheme::https, options)), "example.test:8443");
        EXPECT_THROW((void)authority->effective_port(input), std::invalid_argument);
        EXPECT_THROW((void)ruvia::http_authorities_equal("example.test", "example.test:443", input), std::invalid_argument);
    };
    for (const auto input : std::array<std::int64_t, 7>{std::numeric_limits<std::int64_t>::min(), -65093, -1, 65536, 65979, 131071, std::numeric_limits<std::int64_t>::max()}) {
        check_rejected_port(input);
    }
    check_rejected_port(std::numeric_limits<std::uint64_t>::max());

    EXPECT_TRUE(ruvia::port_number::try_from_value(0).value().value() == 0U && ruvia::port_number::try_from_value(443).value().value() == 443U);
    EXPECT_TRUE(!ruvia::http_content_length::try_from_value(-1).has_value() && ruvia::http_content_length::try_from_value(std::uint64_t{42}).value().value() == 42U);
    EXPECT_THROW((void)ruvia::http_origin_view(static_cast<ruvia::http_scheme>(0xff), {.host_ = "example.test", .port_ = 8443}), std::invalid_argument);
    EXPECT_FALSE(ruvia::parse_http_authority("example.test", static_cast<ruvia::http_authority_policy>(99)).has_value());
    EXPECT_FALSE(ruvia::parse_http_url("http://example.test/", static_cast<ruvia::http_authority_policy>(99)).has_value());

    for (const auto& [port, expected] : std::array<std::pair<std::uint64_t, std::string_view>, 3>{{{0, "[::1]:0"}, {443, "[::1]"}, {65535, "[::1]:65535"}}}) {
        EXPECT_EQ(ruvia::format_http_origin_authority(ruvia::http_origin_view(ruvia::http_scheme::https, {.host_ = "[::1]", .port_ = port})), expected);
    }
    EXPECT_EQ(ruvia::format_http_origin_authority(ruvia::http_origin_view(ruvia::http_scheme::http, {.host_ = "example.test"})), "example.test");
    EXPECT_EQ(ruvia::format_http_origin_authority(ruvia::http_origin_view(ruvia::http_scheme::http, {.host_ = "example.test", .port_ = 0})), "example.test:0");
    EXPECT_EQ(ruvia::format_http_origin(ruvia::http_origin_view("https://example.test:8443")), "https://example.test:8443");
    EXPECT_EQ(ruvia::format_http_origin(ruvia::http_origin_view("https://example.test:443")), "https://example.test");
    EXPECT_EQ(ruvia::http_origin_view("HTTP://EXAMPLE.TEST:80"), ruvia::http_origin_view(ruvia::http_scheme::http, {.host_ = "example.test"}));
    EXPECT_FALSE(ruvia::http_origin_view::try_parse("https://example.test/path").has_value());
    EXPECT_EQ(ruvia::http_origin_view::try_parse("http://example.test:"), ruvia::http_origin_view("http://example.test:80"));
    EXPECT_EQ(ruvia::http_origin_view::try_parse("https://[::1]:"), ruvia::http_origin_view("https://[::1]:443"));

    const auto absent = ruvia::parse_http_authority("[::1]");
    const auto empty = ruvia::parse_http_authority("[::1]:");
    const auto explicit_port = ruvia::parse_http_authority("[::1]:8443");
    ASSERT_TRUE(absent && empty && explicit_port);
    for (const auto source : std::array<std::uint64_t, 5>{0, 1, 80, 443, 65535}) {
        EXPECT_TRUE(absent->effective_port(source) == source && empty->effective_port(source) == source && explicit_port->effective_port(source) == 8443U);
        EXPECT_TRUE(ruvia::http_authorities_equal("[::1]", "[::1]:", source));
    }
    for (const auto& [lhs, rhs, def, eq] : std::array<std::tuple<std::string_view, std::string_view, std::optional<std::uint16_t>, bool>, 6>{{{"example.test", "EXAMPLE.test:443", 443, true}, {"example.test", "example.test:443", 80, false}, {"[::1]", "[::1]:0", std::nullopt, false}, {"[::1]", "[::1]:", std::nullopt, true}, {"[::1]:", "[::1]:65535", 65535, true}, {"[::1]:8443", "[::1]:443", 443, false}}}) {
        EXPECT_EQ(ruvia::http_authorities_equal(lhs, rhs, def), eq) << lhs << " vs " << rhs;
    }
}

TEST(RuviaHttp, public_dns_primitives_enforce_labels_and_proper_subdomains) {
    for (const std::string_view name : {"localhost", "example.test", "XN--bcher-kva.example", "0.example", "a-b.example"}) {
        EXPECT_TRUE(ruvia::is_valid_dns_domain_name(name)) << name;
    }
    for (const std::string_view name : {"", ".", ".example", "example.", "a..example", "-a.example", "a-.example", "a_b.example", "%61.example", "bücher.example"}) {
        EXPECT_FALSE(ruvia::is_valid_dns_domain_name(name)) << name;
    }
    const std::string maximum = std::string(63, 'a') + "." + std::string(63, 'b') + "." + std::string(63, 'c') + "." + std::string(61, 'd');
    EXPECT_TRUE(ruvia::is_valid_dns_domain_name(std::string(63, 'a') + ".test") && !ruvia::is_valid_dns_domain_name(std::string(64, 'a') + ".test"));
    EXPECT_TRUE(ruvia::is_valid_dns_domain_name(maximum) && !ruvia::is_valid_dns_domain_name(maximum + "e"));
    EXPECT_TRUE(ruvia::is_dns_subdomain_of("a.EXAMPLE.test", "example.TEST"));
    for (const std::string_view non_sub : {"example.test", "notexample.test", "example.test.attacker"}) {
        EXPECT_FALSE(ruvia::is_dns_subdomain_of(non_sub, "example.test")) << non_sub;
    }
}

TEST(RuviaHttp, host_port_split_and_authority_syntax) {
    std::string_view host;
    std::string_view port;
    bool has_port = false;
    for (const auto& [input, exp_host, exp_port, exp_has] : std::array<std::tuple<std::string_view, std::string_view, std::string_view, bool>, 4>{{{"[2001:db8::1]:00443", "[2001:db8::1]", "00443", true}, {"host:", "host", "", true}, {"host", "host", "", false}, {":nonnumeric", "", "nonnumeric", true}}}) {
        ASSERT_TRUE(ruvia::split_uri_host_port(input, host, port, has_port)) << input;
        EXPECT_TRUE(host == exp_host && host.data() == input.data() && port == exp_port && has_port == exp_has);
    }
    for (const std::string_view invalid : {"[::1", "[::1]suffix", "[::1]:80:90", "host:80:90", "[[::1]", "host[", "host]", "[::1]:8]"}) {
        EXPECT_FALSE(ruvia::split_uri_host_port(invalid, host, port, has_port)) << invalid;
    }
    for (const auto& [text, kind] : std::array<std::pair<std::string_view, ruvia::http_host_kind>, 5>{{{"example.test", ruvia::http_host_kind::reg_name}, {"exa%6dple.test", ruvia::http_host_kind::reg_name}, {"192.0.2.1", ruvia::http_host_kind::ipv4}, {"[2001:db8::1]", ruvia::http_host_kind::ipv6}, {"[v1.a:b]", ruvia::http_host_kind::ipv_future}}}) {
        const auto parsed = ruvia::parse_http_authority(text);
        EXPECT_TRUE(parsed && parsed->host_kind() == kind) << text;
    }
    constexpr std::string_view raw_input = "[::1]:00443";
    const auto authority = ruvia::parse_http_authority(raw_input);
    ASSERT_TRUE(authority);
    EXPECT_TRUE(authority->port_text() == "00443" && authority->port_text().data() == raw_input.data() + 6 && authority->port() == 443U);
    for (const std::string_view text : {"example.test:0", "example.test:00080", "example.test:", "[v1.a:b]:80"}) {
        EXPECT_TRUE(ruvia::parse_http_authority(text) && !ruvia::parse_http_authority(text, ruvia::http_authority_policy::endpoint)) << text;
    }
    for (const std::string_view text : {"example.test", "example.test:1", "example.test:65535", "[::1]:443"}) {
        EXPECT_TRUE(ruvia::parse_http_authority(text, ruvia::http_authority_policy::endpoint)) << text;
    }
    for (const std::string_view text : {"example.test:65536", "example.test:+80", "[fe80::1%0]:80", "[::1%2]:80", "[::1%252]:80", "user@example.test", "[]", "[v.a]", "[::1]:80:90"}) {
        EXPECT_FALSE(ruvia::parse_http_authority(text)) << text;
    }
}

TEST(RuviaHttp, url_normalization_folds_unreserved_host_escapes_before_removing_root_dot) {
    EXPECT_EQ(ruvia::normalize_http_url("HTTPS://%45XAMPLE%2etest%2E:00443/P%41th?q=%2f#%61"), "https://example.test/P%41th?q=%2f#%61");
    EXPECT_EQ(ruvia::normalize_http_url("http://A%2fb%21%2E", {.strip_trailing_host_dot_ = false}), "http://a%2Fb%21./");
    EXPECT_EQ(ruvia::normalize_http_url("http://A%2fb%21%2E"), "http://a%2Fb%21./");
    EXPECT_EQ(ruvia::normalize_http_url("https://127.0.0.1%2e:443"), "https://127.0.0.1./");
    EXPECT_EQ(ruvia::normalize_http_url("https://Example.test%2e./"), "https://example.test../");
    EXPECT_EQ(ruvia::normalize_http_url("https://Example.test./", {.strip_trailing_host_dot_ = false}), "https://example.test./");
    EXPECT_FALSE(ruvia::normalize_http_url("https://%2e/"));
}

TEST(RuviaHttp, generated_origins_normalize_hosts_without_changing_authority_spelling) {
    const ruvia::http_origin_view mixed("HtTpS://%45XAMPLE.TeST:00443");
    EXPECT_EQ(ruvia::format_http_origin(mixed), "https://example.test");
    EXPECT_EQ(ruvia::format_http_origin_authority(mixed), "%45XAMPLE.TeST");
    EXPECT_EQ(ruvia::format_http_origin(ruvia::http_origin_view("http://A%2fb.Example.:8080")), "http://a%2Fb.example.:8080");
    EXPECT_EQ(ruvia::format_http_origin(ruvia::http_origin_view("http://[V1.Example:00]")), "http://[v1.example:00]");
    constexpr std::string_view input = "https://[2001:0DB8:0:0:0001:0:0:1]:8443";
    const ruvia::http_origin_view origin(input);
    EXPECT_EQ(ruvia::format_http_origin(origin), "https://[2001:db8::1:0:0:1]:8443");
    EXPECT_EQ(ruvia::format_http_origin_authority(origin), "[2001:0DB8:0:0:0001:0:0:1]:8443");
    EXPECT_EQ(ruvia::normalize_http_url(input), "https://[2001:db8::1:0:0:1]:8443/");
    EXPECT_EQ(ruvia::normalize_http_url("http://[2001:db8::1:2:3:4:5]:80/?"), "http://[2001:db8:0:1:2:3:4:5]/?");
    EXPECT_EQ(ruvia::normalize_http_url("WSS://[::FFFF:C000:0201]:443/chat"), "wss://[::ffff:192.0.2.1]/chat");
    EXPECT_EQ(ruvia::normalize_http_url("http://[V1.Example:00]/"), "http://[v1.example:00]/");
}

TEST(RuviaHttp, url_normalization_removes_only_complete_literal_path_dot_segments) {
    EXPECT_EQ(ruvia::normalize_http_url("https://example.test/a/b/c/./../../g?x=/../#y/./"), "https://example.test/a/g?x=/../#y/./");
    EXPECT_EQ(ruvia::normalize_http_url("http://[::1]:8080/../../a//b/.."), "http://[::1]:8080/a//");
    EXPECT_EQ(ruvia::normalize_http_url("wss://example.test/.hidden/./%2e/%2E%2E/.../.?"), "wss://example.test/.hidden/%2e/%2E%2E/.../?");
}

TEST(RuviaHttp, full_url_decomposition_and_target_policies) {
    constexpr std::string_view input = "HtTpS://[2001:db8::1]:00443/a%20b?x=%2f#section";
    const auto url = ruvia::parse_http_url(input);
    ASSERT_TRUE(url);
    EXPECT_TRUE(url->scheme() == "HtTpS" && url->scheme().data() == input.data());
    EXPECT_TRUE(url->authority_text() == "[2001:db8::1]:00443" && url->authority_text().data() == input.data() + 8);
    EXPECT_TRUE(url->authority().host_kind() == ruvia::http_host_kind::ipv6 && url->authority().port_text() == "00443");
    EXPECT_TRUE(url->path() == "/a%20b" && url->query() == "x=%2f" && url->fragment() == "section");
    EXPECT_TRUE(url->target()[0] == "/a%20b?x=%2f" && url->target()[1].empty() && url->target()[0].data() == url->path().data());
    EXPECT_FALSE(ruvia::parse_http_url(input, ruvia::http_authority_policy::endpoint));

    for (const std::string_view scheme : {"http", "https", "ws", "wss", "WS", "WSS"}) {
        const std::string text = std::string(scheme) + "://example.test";
        const auto bare = ruvia::parse_http_url(text);
        ASSERT_TRUE(bare) << scheme;
        EXPECT_TRUE(!bare->has_path() && bare->path() == "/" && !bare->query() && !bare->fragment() && bare->target()[0] == "/" && bare->target()[1].empty());
    }
    const auto query_only = ruvia::parse_http_url("https://example.test?x=1#");
    ASSERT_TRUE(query_only && query_only->fragment());
    EXPECT_TRUE(!query_only->has_path() && query_only->path() == "/" && query_only->query() == "x=1" && query_only->fragment()->empty() && query_only->target()[0] == "/" && query_only->target()[1] == "?x=1");
    const auto empty_query = ruvia::parse_http_url("http://example.test/?");
    ASSERT_TRUE(empty_query && empty_query->query());
    EXPECT_TRUE(empty_query->query()->empty() && empty_query->target()[0] == "/?");
    EXPECT_TRUE(ruvia::parse_http_url("http://[v1.a]:0/?q=%00") && !ruvia::parse_http_url("http://[v1.a]:0/", ruvia::http_authority_policy::endpoint));

    for (const std::string_view bad : {"", "ftp://example.test/", "//example.test/", "http:/example.test/", "http:///path", "http://user@example.test/", "http://example.test:65536/", "http://[::1%2]/", "http://example.test/a b", "http://example.test/a\\b", "http://example.test/%", "http://example.test/%00", "http://example.test/?q=%gg", "http://example.test/a[", "http://example.test/?q=[", "http://example.test/#bad%", "http://example.test/#a#b"}) {
        EXPECT_FALSE(ruvia::parse_http_url(bad)) << bad;
    }
    EXPECT_FALSE(ruvia::parse_http_url(std::string_view("http://example.test/a\0b", 23)));

    constexpr ruvia::http_url_parse_options proxy_options{.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8};
    for (const std::string_view invalid : {"ws://example.test/chat#room", "WsS://example.test?x=1#"}) {
        EXPECT_FALSE(ruvia::parse_http_url(invalid)) << invalid;
        EXPECT_FALSE(ruvia::normalize_http_url(invalid, {.preserve_fragment_ = false}, proxy_options)) << invalid;
    }
    EXPECT_EQ(ruvia::normalize_http_url("WSS://example.test/chat%23room?tag=%23"), "wss://example.test/chat%23room?tag=%23");
    constexpr std::string_view utf8_url = "https://example.test/\xE4\xB8\xAD\xE6\x96\x87/[v1]|{x}?k=\xE5\x80\xBC&a=<b>#\xE8\x8A\x82^[1]";
    EXPECT_FALSE(ruvia::parse_http_url(utf8_url));
    const auto parsed = ruvia::parse_http_url(utf8_url, proxy_options);
    ASSERT_TRUE(parsed);
    EXPECT_TRUE(parsed->path() == "/\xE4\xB8\xAD\xE6\x96\x87/[v1]|{x}" && parsed->query() == "k=\xE5\x80\xBC&a=<b>" && parsed->fragment() == "\xE8\x8A\x82^[1]");
    for (const std::string_view bad : std::array<std::string_view, 16>{"https://example.test/a b", "https://example.test/a\tb", "https://example.test/a\\b", "https://example.test/%ZZ", "https://example.test/%00", "https://example.test/?q=a\\b", "https://example.test/?q=%2", "https://example.test/#a#b", "https://example.test/#a\\b", "https://example.test/\x80", "https://example.test/\xE2\x82", "https://example.test/\xED\xA0\x80", "https://example.test/?q=\xFF", "https://example.test/#\xC0\xAF", "https://example.test/a\001b", "https://example.test/a\177b"}) {
        EXPECT_FALSE(ruvia::parse_http_url(bad, proxy_options)) << bad;
    }
    EXPECT_FALSE(ruvia::parse_http_url("https://example.test/ok", ruvia::http_url_parse_options{.request_target_policy_ = static_cast<ruvia::http_request_target_policy>(99)}));
}
