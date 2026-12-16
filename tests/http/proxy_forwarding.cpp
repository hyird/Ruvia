#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client_ip.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

#if defined(RUVIA_ENABLE_HTTP2)
#include "content_decoding_fixture.h"
#include "ruvia/http2_connection.h"
#endif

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

std::vector<std::string_view> via_lines(const ruvia::http_header_range_view& headers) {
    std::vector<std::string_view> result;
    for (const auto field : headers) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Via")) {
            result.push_back(field.value());
        }
    }
    return result;
}
}  // namespace

TEST(RuviaHttpPublicApi, hop_by_hop_fields_and_connection_nomination) {
    const std::array<ruvia::http_header_view, 2> headers{{
        {"Connection", "keep-alive, X-Custom-Hop, Upgrade"},
        {"Connection", "close, X-Second-Hop, x-custom-hop"},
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
    EXPECT_TRUE(ruvia::is_http_hop_by_hop_or_nominated_field("Upgrade", nominated, ruvia::http_upgrade_field_policy::strip));
    EXPECT_FALSE(ruvia::is_http_hop_by_hop_or_nominated_field("Upgrade", nominated, ruvia::http_upgrade_field_policy::retain));
    EXPECT_TRUE(ruvia::is_http_hop_by_hop_trailer_field("Upgrade", nominated));
    EXPECT_TRUE(ruvia::is_http_hop_by_hop_trailer_field("x-second-hop", nominated));
    EXPECT_FALSE(ruvia::is_http_hop_by_hop_trailer_field("X-End-To-End", nominated));

    EXPECT_EQ(nominated.rebuild_connection_field({.upgrade_ = ruvia::http_upgrade_field_policy::retain, .include_non_standard_ = true}), "Upgrade, x-custom-hop, x-second-hop");
    EXPECT_EQ(nominated.rebuild_connection_field({.upgrade_ = ruvia::http_upgrade_field_policy::retain, .include_non_standard_ = false}), "Upgrade");
    EXPECT_EQ(nominated.rebuild_connection_field({.upgrade_ = ruvia::http_upgrade_field_policy::strip, .include_non_standard_ = true}), "x-custom-hop, x-second-hop");
    EXPECT_EQ(nominated.non_standard_options(), (std::vector<std::string>{"x-custom-hop", "x-second-hop"}));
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
        {"mAx-fOrWaRdS", "4"},
    }};
    EXPECT_TRUE(ruvia::parse_http_max_forwards(mf_dup).is_invalid());
    const std::array unrelated{ruvia::http_header_view{"X-Other", "5"}};
    EXPECT_TRUE(ruvia::parse_http_max_forwards(unrelated).is_absent());
    EXPECT_TRUE(ruvia::parse_http_max_forwards("5, 4").is_invalid());
}

TEST(RuviaHttpPublicApi, max_forwards_decrements_before_capping_the_forwarded_count) {
    constexpr auto max = (std::numeric_limits<std::uint64_t>::max)();
    struct hop_case final {
        std::string_view received_{};
        std::uint64_t limit_{};
        std::uint64_t current_{};
        std::optional<std::uint64_t> forwarded_{};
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
    EXPECT_TRUE(ruvia::parse_http_max_forwards("18446744073709551616suffix", max).is_invalid());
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
        const auto request = ruvia::make_http_request("OPTIONS", target).value();
        EXPECT_EQ(ruvia::normalize_http_proxy_request_target(request), expected);
    }
}

TEST(RuviaHttpPublicApi, proxy_asterisk_form_applies_only_to_options_with_no_path_or_query) {
    struct target_case final {
        std::string_view method_;
        std::string_view absolute_;
        std::string_view forwarded_;
    };
    constexpr target_case cases[]{
        {"OPTIONS", "http://example.test:8080", "*"},
        {"OPTIONS", "http://example.test:8080/", "/"},
        {"OPTIONS", "http://example.test:8080?", "/?"},
        {"OPTIONS", "http://example.test:8080/?mode=status", "/?mode=status"},
        {"options", "http://example.test:8080", "/"},
    };
    for (const auto& [method, absolute, forwarded] : cases) {
        SCOPED_TRACE(absolute);
        EXPECT_EQ(ruvia::normalize_http_proxy_request_target(method, absolute), forwarded);
        const auto request = ruvia::make_http_request(method, absolute).value();
        EXPECT_EQ(ruvia::normalize_http_proxy_request_target(request), forwarded);
    }
}

TEST(RuviaHttpPublicApi, proxy_preserves_path_and_query_delimiters_when_forwarding_absolute_targets) {
    struct target_case final {
        std::string_view received_;
        std::string_view expected_;
        bool adds_path_;
    };
    constexpr target_case cases[]{
        {"http://example.test:8080?next=/status?brief", "/?next=/status?brief", true},
        {"http://example.test:8080/report%3Ffinal?next=%2Fsummary", "/report%3Ffinal?next=%2Fsummary", false},
        {"http://example.test:8080/report?", "/report?", false},
    };
    for (const auto& [received, expected, adds_path] : cases) {
        SCOPED_TRACE(received);
        std::string in_place(received);
        EXPECT_EQ(ruvia::normalize_http_proxy_request_target("GET", in_place, in_place), expected);
        std::string wire("GET ");
        wire.append(received).append(" HTTP/1.1\r\nHost: example.test:8080\r\n\r\n");
        ruvia::http1_server_request_parser proxy;
        ASSERT_TRUE(proxy.parse(wire).holds<ruvia::decode_complete>());
        std::string storage = "unchanged";
        const auto target = ruvia::normalize_http_proxy_request_target(proxy.request(), storage);
        if (adds_path) {
            EXPECT_EQ(target.data(), storage.data());
        } else {
            EXPECT_EQ(target.data(), proxy.request().path().data());
            EXPECT_EQ(storage, "unchanged");
        }
        std::array<char, 512> output;
        const auto forwarded = ruvia::prepare_http1_client_request(ruvia::http_origin_view::http({.host_ = "example.test", .port_ = 8080}),
            {.method_ = proxy.request().method(), .target_ = target, .field_source_ = ruvia::http_request_field_source::forwarded}, output);
        const auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&forwarded);
        ASSERT_NE(prepared, nullptr);
        ruvia::http1_server_request_parser origin;
        ASSERT_TRUE(origin.parse(prepared->head()).holds<ruvia::decode_complete>());
        EXPECT_EQ(origin.request().target(), expected);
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
    EXPECT_EQ(ruvia::parse_http_connection_nominated_fields("\"unclosed, close, X-Custom-Hop").status(), ruvia::http_connection_fields_status::invalid);
}

TEST(RuviaHttpPublicApi, connection_nomination_counts_trailing_empty_members_toward_the_budget) {
    const std::string field = std::string(31, ',') + " close,\t ";
    const auto accepted = ruvia::parse_http_connection_nominated_fields(field);
    EXPECT_EQ(accepted.status(), ruvia::http_connection_fields_status::valid);
    EXPECT_TRUE(accepted.has_close());

    const auto over_budget = ',' + field;
    const auto rejected = ruvia::parse_http_connection_nominated_fields(over_budget);
    EXPECT_EQ(rejected.status(), ruvia::http_connection_fields_status::budget_exceeded);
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

TEST(RuviaHttpPublicApi, proxy_appends_via_in_received_protocol_order_across_hops) {
    ruvia::http1_server_request_parser incoming;
    const auto received = incoming.parse(
        "GET / HTTP/1.0\r\n"
        "Host: example.test\r\n"
        "Via: example+relay/v1-beta\tedge.test:8080\t(edge, east (build \\) 7)), 2 regional\r\n"
        "via: 1.1 ingress.test\r\n"
        "\r\n");
    ASSERT_TRUE(received.holds<ruvia::decode_complete>());
    ASSERT_EQ(incoming.request().protocol_version(), ruvia::http_protocol_version::http10);

    // The caller knows the receiving intermediary's pseudonym and appends a
    // field using the inbound protocol, not the next leg's HTTP/1.1 version.
    std::vector<ruvia::http_header_view> fields;
    for (const auto field : incoming.request().headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Via")) {
            fields.push_back(field);
        }
    }
    fields.emplace_back("Via", "1.0 relay_a");

    std::array<char, 1024> output;
    const auto forwarded = ruvia::prepare_http1_client_request(ruvia::http_origin_view::http({.host_ = "example.test"}),
        {.headers_ = fields, .field_source_ = ruvia::http_request_field_source::forwarded}, output);
    const auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&forwarded);
    ASSERT_NE(prepared, nullptr);
    ruvia::http1_server_request_parser next_hop;
    ASSERT_TRUE(next_hop.parse(prepared->head()).holds<ruvia::decode_complete>());
    ASSERT_EQ(next_hop.request().protocol_version(), ruvia::http_protocol_version::http11);
    const auto received_via = via_lines(next_hop.request().headers());
    EXPECT_EQ(received_via,
        (std::vector<std::string_view>{"example+relay/v1-beta\tedge.test:8080\t(edge, east (build \\) 7)), 2 regional", "1.1 ingress.test", "1.0 relay_a"}));

    // Combine field lines, not list members: the commas inside comments
    // belong to the original entry and the two new hops remain distinct.
    std::string combined;
    for (const auto line : received_via) {
        combined.append(line).append(", ");
    }
    combined.append("1.1 relay_b");
    const std::array combined_fields{ruvia::http_header_view{"Via", combined}};
    std::array<char, 1024> next_output;
    const auto next_forwarded = ruvia::prepare_http1_client_request(ruvia::http_origin_view::http({.host_ = "example.test"}),
        {.headers_ = combined_fields, .field_source_ = ruvia::http_request_field_source::forwarded}, next_output);
    const auto* next_prepared = std::get_if<ruvia::prepared_http1_client_request>(&next_forwarded);
    ASSERT_NE(next_prepared, nullptr);
    ruvia::http1_server_request_parser origin;
    ASSERT_TRUE(origin.parse(next_prepared->head()).holds<ruvia::decode_complete>());
    EXPECT_EQ(via_lines(origin.request().headers()),
        (std::vector<std::string_view>{"example+relay/v1-beta\tedge.test:8080\t(edge, east (build \\) 7)), 2 regional, 1.1 ingress.test, 1.0 relay_a, 1.1 relay_b"}));
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(RuviaHttpPublicApi, proxy_records_received_http2_in_via_on_an_http1_forward) {
    constexpr std::array upstream_fields{
        ruvia::http_header_view{"via", "1.0 legacy, 1.1 edge"},
        ruvia::http_header_view{"via", "1.1 regional:8080"},
    };
    ruvia::test::output_relay relay;
    auto upstream = ruvia::http2_connection::client({});
    auto proxy = ruvia::http2_connection::server({});
    relay.transfer(upstream, proxy);
    relay.transfer(proxy, upstream);
    relay.transfer(upstream, proxy);
    const auto submitted = upstream.submit_request_head({.authority_ = "example.test", .headers_ = upstream_fields});
    ASSERT_TRUE(submitted.has_value());
    relay.transfer(upstream, proxy);

    const auto event = proxy.next_event();
    ASSERT_TRUE(event && event->request_head());
    const auto request = event->request_head()->build_request();
    ASSERT_EQ(request.protocol_version(), ruvia::http_protocol_version::http2);

    std::vector<ruvia::http_header_view> fields;
    for (const auto field : request.headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Via")) {
            fields.push_back(field);
        }
    }
    // The forwarding caller records the received version, not the outbound one.
    fields.emplace_back("Via", "2 relay");
    std::array<char, 512> output;
    const auto forwarded = ruvia::prepare_http1_client_request(ruvia::http_origin_view::http({.host_ = "example.test"}),
        {.headers_ = fields, .field_source_ = ruvia::http_request_field_source::forwarded}, output);
    const auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&forwarded);
    ASSERT_NE(prepared, nullptr);
    ruvia::http1_server_request_parser origin;
    ASSERT_TRUE(origin.parse(prepared->head()).holds<ruvia::decode_complete>());
    EXPECT_EQ(origin.request().protocol_version(), ruvia::http_protocol_version::http11);

    std::string combined;
    for (const auto line : via_lines(origin.request().headers())) {
        if (!combined.empty()) {
            combined.append(", ");
        }
        combined.append(line);
    }
    EXPECT_EQ(combined, "1.0 legacy, 1.1 edge, 1.1 regional:8080, 2 relay");
}
#endif

TEST(RuviaHttpPublicApi, proxy_appends_via_for_the_received_response_protocol) {
    const auto peer = ruvia::http_origin_view::http({.host_ = "example.test"});
    std::array<char, 256> output;
    auto request = ruvia::prepare_http1_client_request(peer, {}, output);
    auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&request);
    ASSERT_NE(prepared, nullptr);
    ruvia::http1_client_response_parser upstream(std::move(*prepared).take_exchange_state());
    const auto incoming = upstream.parse(
        "HTTP/1.0 204 No Content\r\n"
        // Preserve the bracketed IPv6 form allowed by RFC 7230's Via grammar.
        "Via: 1.1 [2001:db8::7]:8080 (build, 7)\r\n"
        "via: 1.0 ingress.test\r\n"
        "\r\n");
    const auto* parsed = incoming.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(parsed, nullptr);
    ASSERT_EQ(parsed->head().protocol_version(), ruvia::http_protocol_version::http10);

    ruvia::http_response response;
    response.status(parsed->head().status());
    ruvia::editable_http_headers fields(response);
    for (const auto& field : parsed->head().headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "Via")) {
            fields.append(field.name(), field.value());
        }
    }
    fields.append("Via", "1.0 relay");
    const auto connection = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    const auto plan = ruvia::plan_http1_buffered_response_head(ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response), connection);
    ruvia::http_response_head_buffer head;
    ASSERT_TRUE(ruvia::append_http1_response_head(response, head, plan).has_value());

    auto client_request = ruvia::prepare_http1_client_request(peer, {}, output);
    auto* client_prepared = std::get_if<ruvia::prepared_http1_client_request>(&client_request);
    ASSERT_NE(client_prepared, nullptr);
    ruvia::http1_client_response_parser client(std::move(*client_prepared).take_exchange_state());
    const auto forwarded = client.parse(head.view());
    const auto* accepted = forwarded.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(accepted, nullptr);
    EXPECT_EQ(accepted->head().protocol_version(), ruvia::http_protocol_version::http11);
    EXPECT_EQ(via_lines(accepted->head().headers()),
        (std::vector<std::string_view>{"1.1 [2001:db8::7]:8080 (build, 7)", "1.0 ingress.test", "1.0 relay"}));
}

TEST(RuviaHttpPublicApi, proxy_can_combine_regular_end_to_end_list_fields) {
    constexpr std::array split{
        ruvia::http_header_view{"Accept-Encoding", "gzip;q=0.4, identity;q=0.2"},
        ruvia::http_header_view{"Cache-Control", "max-age=60"},
        ruvia::http_header_view{"accept-encoding", "br;q=0.9"},
        ruvia::http_header_view{"cache-control", "min-fresh=15, no-transform"},
    };
    constexpr std::array combined{
        ruvia::http_header_view{"Accept-Encoding", "gzip;q=0.4, identity;q=0.2, br;q=0.9"},
        ruvia::http_header_view{"Cache-Control", "max-age=60, min-fresh=15, no-transform"},
    };
    for (const auto fields : {std::span<const ruvia::http_header_view>(split), std::span<const ruvia::http_header_view>(combined)}) {
        SCOPED_TRACE(fields.size());
        std::array<char, 1024> output;
        const auto forwarded = ruvia::prepare_http1_client_request(ruvia::http_origin_view::http({.host_ = "example.test"}),
            {.headers_ = fields, .field_source_ = ruvia::http_request_field_source::forwarded}, output);
        const auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&forwarded);
        ASSERT_NE(prepared, nullptr);
        ruvia::http1_server_request_parser origin;
        ASSERT_TRUE(origin.parse(prepared->head()).holds<ruvia::decode_complete>());
        const auto coding = ruvia::http_response_coding_selection_for(origin.request());
        ASSERT_TRUE(coding.acceptable());
        EXPECT_EQ(coding.coding(), ruvia::http_content_coding::brotli);
        EXPECT_TRUE(coding.select(ruvia::http_response_coding_candidates::identity_only()).acceptable());
        const auto cache = ruvia::parse_cache_control(origin.request().headers());
        EXPECT_EQ(cache.max_age(), 60U);
        EXPECT_EQ(cache.min_fresh(), 15U);
        EXPECT_TRUE(cache.no_transform());
    }
}
