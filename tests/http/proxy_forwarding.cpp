#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/http1_client_request.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client_ip.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_header.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_request.h"

namespace {
template <typename source_type>
concept parses_connection_fields = requires(source_type&& source) {
    ruvia::parse_http_connection_nominated_fields(std::forward<source_type>(source));
};
static_assert(parses_connection_fields<std::string&>);
static_assert(!parses_connection_fields<std::string>);
static_assert(parses_connection_fields<std::vector<ruvia::http_header>&>);
static_assert(!parses_connection_fields<std::vector<ruvia::http_header>>);
static_assert(!parses_connection_fields<std::initializer_list<ruvia::http_header_view>>);
}  // namespace

TEST(RuviaHttpPublicApi, hop_by_hop_fields_and_connection_nomination) {
    const std::array<ruvia::http_header_view, 2> headers{{
        {"Connection", "keep-alive, X-Custom-Hop, Upgrade"},
        {"Connection", "close, X-Second-Hop"},
    }};
    const auto nominated = ruvia::parse_http_connection_nominated_fields(headers);
    EXPECT_TRUE(nominated.has_keep_alive());
    EXPECT_TRUE(nominated.has_close());
    EXPECT_TRUE(nominated.has_upgrade());
    EXPECT_TRUE(nominated.contains("x-custom-hop"));
    EXPECT_TRUE(nominated.contains("X-SECOND-HOP"));

    EXPECT_TRUE(ruvia::is_http_hop_by_hop_field_name("Proxy-Authorization"));
    EXPECT_TRUE(ruvia::is_http_hop_by_hop_field_name("Transfer-Encoding"));
    EXPECT_TRUE(ruvia::is_http_hop_by_hop_or_nominated_field("X-Custom-Hop", nominated));
    EXPECT_TRUE(ruvia::is_http_hop_by_hop_or_nominated_field("Upgrade", nominated, false));
    EXPECT_FALSE(ruvia::is_http_hop_by_hop_or_nominated_field("Upgrade", nominated, true));

    EXPECT_EQ(nominated.rebuild_connection_field(true, true), "Upgrade, x-custom-hop, x-second-hop");
    EXPECT_EQ(nominated.rebuild_connection_field(true, false), "Upgrade");
}

TEST(RuviaHttpPublicApi, proxy_target_and_max_forwards) {
    EXPECT_EQ(ruvia::normalize_http_proxy_request_target("GET", "http://example.com:8080/a/b?x=1"), "/a/b?x=1");
    EXPECT_EQ(ruvia::normalize_http_proxy_request_target("GET", "https://example.com"), "/");
    EXPECT_EQ(ruvia::normalize_http_proxy_request_target("GET", "https://example.com?foo=bar"), "/?foo=bar");
    EXPECT_EQ(ruvia::normalize_http_proxy_request_target("OPTIONS", "http://example.com"), "*");
    EXPECT_EQ(ruvia::normalize_http_proxy_request_target("OPTIONS", "http://example.com?query"), "/?query");
    EXPECT_EQ(ruvia::normalize_http_proxy_request_target("GET", "/already/origin"), "/already/origin");

    const std::array<ruvia::http_header_view, 1> mf_five{{{"Max-Forwards", "5"}}};
    const auto parsed_mf = ruvia::parse_http_max_forwards(mf_five);
    EXPECT_TRUE(parsed_mf.is_valid());
    EXPECT_EQ(parsed_mf.current(), std::optional<std::uint64_t>(5));
    EXPECT_EQ(parsed_mf.decremented(), std::optional<std::uint64_t>(4));
    EXPECT_EQ(parsed_mf.format_decremented(), "4");

    const auto mf_zero = ruvia::parse_http_max_forwards("0");
    EXPECT_TRUE(mf_zero.exhausted());
    EXPECT_EQ(mf_zero.decremented(), std::nullopt);

    const std::array<ruvia::http_header_view, 2> mf_dup{{
        {"Max-Forwards", "5"},
        {"Max-Forwards", "4"},
    }};
    EXPECT_TRUE(ruvia::parse_http_max_forwards(mf_dup).is_invalid());
    EXPECT_TRUE(ruvia::parse_http_max_forwards("5, 4").is_invalid());
}

TEST(RuviaHttpPublicApi, max_forwards_decrements_before_capping_the_forwarded_count) {
    constexpr auto max = (std::numeric_limits<std::uint64_t>::max)();
    struct hop_case {
        std::string_view received;
        std::uint64_t limit;
        std::uint64_t current;
        std::optional<std::uint64_t> forwarded;
    };
    constexpr hop_case cases[]{
        {"8", 3, 3, 3},
        {"3", 3, 3, 2},
        {"002", 3, 2, 1},
        {"1", 0, 0, 0},
        {"000", 0, 0, std::nullopt},
        {"18446744073709551616", max, max, max},
        {"18446744073709551615", max, max, max - 1},
    };
    for (const auto& [received, limit, current, forwarded] : cases) {
        SCOPED_TRACE(received);
        const std::array fields{ruvia::http_header_view{"Max-Forwards", received}};
        const auto result = ruvia::parse_http_max_forwards(fields, limit);
        ASSERT_TRUE(result.is_valid());
        EXPECT_EQ(result.current(), current);
        EXPECT_EQ(result.exhausted(), !forwarded.has_value());
        EXPECT_EQ(result.decremented(), forwarded);
        EXPECT_EQ(result.format_decremented(), forwarded ? std::to_string(*forwarded) : std::string{});
    }
}

TEST(RuviaHttpPublicApi, proxy_target_from_request_preserves_empty_query) {
    for (const auto& [target, expected] : std::array<std::pair<std::string_view, std::string_view>, 5>{{
             {"/path?", "/path?"},
             {"http://example.com/path?", "/path?"},
             {"http://example.com?", "/?"},
             {"http://example.com/path", "/path"},
             {"http://example.com", "*"},
         }}) {
        SCOPED_TRACE(target);
        const auto request = ruvia::make_http_request("OPTIONS", target);
        EXPECT_EQ(ruvia::normalize_http_proxy_request_target(request), expected);
    }
}

TEST(RuviaHttpPublicApi, connection_nominations_borrow_original_bytes_and_report_terminal_failures) {
    std::string input = "X-Mixed-Case, x-mixed-case, close";
    auto nominated = ruvia::parse_http_connection_nominated_fields(input);
    ASSERT_EQ(nominated.status(), ruvia::http_connection_fields_status::valid);
    ASSERT_EQ(nominated.size(), 2U);
    EXPECT_EQ(nominated.tokens()[0], "X-Mixed-Case");
    EXPECT_EQ(nominated.tokens()[0].data(), input.data());
    EXPECT_TRUE(nominated.contains("X-MIXED-CASE"));
    nominated.update("bad token");
    EXPECT_EQ(nominated.status(), ruvia::http_connection_fields_status::invalid);
    nominated.update("X-Later");
    EXPECT_FALSE(nominated.contains("X-Later"));

    ruvia::http_connection_nominated_fields bounded;
    std::string many;
    for (std::size_t index = 0; index <= ruvia::http_connection_nominated_fields::capacity; ++index) {
        if (!many.empty()) {
            many += ',';
        }
        many += "x-" + std::to_string(index);
    }
    bounded.update(many);
    EXPECT_EQ(bounded.status(), ruvia::http_connection_fields_status::budget_exceeded);
    const std::string oversized(ruvia::http_connection_nominated_fields::max_input_bytes + 1, 'x');
    EXPECT_EQ(ruvia::parse_http_connection_nominated_fields(oversized).status(), ruvia::http_connection_fields_status::budget_exceeded);
}

TEST(RuviaHttpPublicApi, public_quality_and_media_range_parsers_preserve_wildcards) {
    EXPECT_EQ(ruvia::parse_http_quality_value("0"), 0);
    EXPECT_EQ(ruvia::parse_http_quality_value("0."), 0);
    EXPECT_EQ(ruvia::parse_http_quality_value("0.125"), 125);
    EXPECT_EQ(ruvia::parse_http_quality_value("1.000"), 1000);
    for (const auto invalid : {" 0.5", "0.5 ", ".5", "1.001", "0.1234", "-1", "\"0.5\""}) {
        EXPECT_FALSE(ruvia::parse_http_quality_value(invalid).has_value()) << invalid;
    }
    const auto wildcard = ruvia::parse_http_media_range("*/*;q=0.25");
    ASSERT_TRUE(wildcard.has_value());
    EXPECT_EQ(wildcard->type_, "*");
    EXPECT_EQ(wildcard->subtype_, "*");
    EXPECT_EQ(wildcard->quality_, 250);
    const auto type = ruvia::parse_http_media_range("Text/*;charset=utf-8;q=0");
    ASSERT_TRUE(type.has_value());
    EXPECT_EQ(type->type_, "Text");
    EXPECT_EQ(type->subtype_, "*");
    EXPECT_EQ(type->quality_, 0);
    EXPECT_EQ(type->parameter_count_, 1U);
    EXPECT_FALSE(ruvia::parse_http_media_range("*/json"));
    EXPECT_FALSE(ruvia::parse_http_media_range("text/*;q=bad"));
    EXPECT_FALSE(ruvia::parse_http_media_range("text/*;q=0.5;q=1"));
}

TEST(RuviaHttpPublicApi, forwarded_preserves_wire_values_and_decodes_quoted_pairs) {
    ruvia::http_client_ip_options config;
    config.trusted_proxies_.emplace_back("127.0.0.1");
    config.trusted_proxies_.emplace_back("2001:db8:1::/48");
    const ruvia::http_client_ip_extractor extractor(config);
    constexpr std::string_view trailing_hop = R"(for="[2001:db8:1::1]:443";by=unknown)";
    constexpr std::array cases{
        std::pair{R"(for=192.0.2.43;by=_ingress;proto="ht\tps")", "192.0.2.43"},
        std::pair{R"(for="[2001:db8::42]:8443";by="192.0.2.1:80";proto=https)", "2001:db8::42"},
        std::pair{R"(FoR="\[2001:db8::\42\]\:8\443";BY="_ingress:_tls";trace="a,b;c\"d";proto="htt\ps")", "2001:db8::42"},
        std::pair{R"(for="192.0.2.\43:\_public-proxy_port.abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";by="[2001:db8:1::1]:443";proto=https)", "192.0.2.43"},
    };
    for (const auto& [value, address] : cases) {
        SCOPED_TRACE(value);
        const std::array fields{
            ruvia::http_header_view{"Forwarded", value},
            ruvia::http_header_view{"forwarded", trailing_hop},
        };
        std::array<char, 1024> output;
        const auto outbound = ruvia::prepare_http1_client_request(ruvia::http_origin_view::https({.host_ = "example.test"}),
            {.headers_ = fields, .field_source_ = ruvia::http_request_field_source::forwarded}, output);
        const auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&outbound);
        ASSERT_NE(prepared, nullptr);
        std::string expected_fields = "\r\nForwarded: ";
        expected_fields.append(value).append("\r\nforwarded: ").append(trailing_hop).append("\r\n");
        EXPECT_NE(prepared->head().find(expected_fields), std::string_view::npos);

        ruvia::http1_server_request_parser upstream;
        ASSERT_TRUE(upstream.parse(prepared->head()).holds<ruvia::decode_complete>());
        const auto resolved = extractor.resolve("127.0.0.1", upstream.request().headers());
        ASSERT_TRUE(resolved);
        EXPECT_EQ(resolved->address().to_string(), address);
        EXPECT_EQ(resolved->scheme(), ruvia::http_scheme::https);
    }
}
