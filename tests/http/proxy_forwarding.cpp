#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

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

using namespace ruvia;

template <typename source_type>
concept parses_connection_fields = requires(source_type&& source) {
    parse_http_connection_nominated_fields(std::forward<source_type>(source));
};
static_assert(parses_connection_fields<std::string&> && !parses_connection_fields<std::string>);
static_assert(parses_connection_fields<std::vector<http_header>&> && !parses_connection_fields<std::vector<http_header>>);
static_assert(!parses_connection_fields<std::initializer_list<http_header_view>>);

std::vector<std::string_view> via_lines(const http_header_range_view& headers) {
    std::vector<std::string_view> result;
    for (const auto field : headers) {
        if (http_ascii_equals_ignore_case(field.name(), "Via")) {
            result.push_back(field.value());
        }
    }
    return result;
}

std::vector<http_header_view> with_via(const http_header_range_view& headers, std::string_view added) {
    std::vector<http_header_view> fields;
    for (const auto line : via_lines(headers)) {
        fields.emplace_back("Via", line);
    }
    fields.emplace_back("Via", added);
    return fields;
}

void forward_h1(http_origin_view origin, http_request_head_view head, std::array<char, 1024>& output, http1_server_request_parser& out, std::string_view expected_substr = {}) {
    head.field_source_ = http_request_field_source::forwarded;
    const auto forwarded = prepare_http1_client_request(origin, head, output);
    const auto* prepared = std::get_if<prepared_http1_client_request>(&forwarded);
    ASSERT_NE(prepared, nullptr);
    if (!expected_substr.empty()) {
        EXPECT_NE(prepared->head().find(expected_substr), std::string_view::npos);
    }
    ASSERT_TRUE(out.parse(prepared->head()).holds<decode_complete>());
}

http1_client_response_parser make_client_response_parser(http_origin_view peer) {
    std::array<char, 256> output;
    auto req = prepare_http1_client_request(peer, {}, output);
    return http1_client_response_parser(std::move(std::get<prepared_http1_client_request>(req)).take_exchange_state());
}

}  // namespace

TEST(RuviaHttpPublicApi, hop_by_hop_fields_and_connection_nomination) {
    const std::array<http_header_view, 2> headers{{{"Connection", "keep-alive, X-Custom-Hop, Upgrade"}, {"Connection", "close, X-Second-Hop, x-custom-hop"}}};
    const auto nominated = parse_http_connection_nominated_fields(headers);
    EXPECT_TRUE(nominated.has_keep_alive() && nominated.has_close() && nominated.has_upgrade());
    EXPECT_TRUE(nominated.contains("x-custom-hop") && nominated.contains("X-SECOND-HOP"));
    EXPECT_TRUE(is_http_hop_by_hop_field_name("Proxy-Authorization") && is_http_hop_by_hop_field_name("Transfer-Encoding"));
    EXPECT_TRUE(is_http_hop_by_hop_field_name("pRoXy-Authentication-Info"));
    EXPECT_FALSE(is_http_hop_by_hop_field_name("Authentication-Info"));
    EXPECT_TRUE(is_http_hop_by_hop_or_nominated_field("X-Custom-Hop", nominated) && is_http_hop_by_hop_or_nominated_field("Upgrade", nominated, http_upgrade_field_policy::strip));
    EXPECT_FALSE(is_http_hop_by_hop_or_nominated_field("Upgrade", nominated, http_upgrade_field_policy::retain));
    EXPECT_TRUE(is_http_hop_by_hop_trailer_field("Upgrade", nominated) && is_http_hop_by_hop_trailer_field("x-second-hop", nominated) && !is_http_hop_by_hop_trailer_field("X-End-To-End", nominated));
    EXPECT_EQ(nominated.rebuild_connection_field({.upgrade_ = http_upgrade_field_policy::retain, .include_non_standard_ = true}), "Upgrade, x-custom-hop, x-second-hop");
    EXPECT_EQ(nominated.rebuild_connection_field({.upgrade_ = http_upgrade_field_policy::retain, .include_non_standard_ = false}), "Upgrade");
    EXPECT_EQ(nominated.rebuild_connection_field({.upgrade_ = http_upgrade_field_policy::strip, .include_non_standard_ = true}), "x-custom-hop, x-second-hop");
    EXPECT_EQ(nominated.non_standard_options(), (std::vector<std::string>{"x-custom-hop", "x-second-hop"}));

    // Borrowed bytes, terminal invalid state, and token/byte/empty-member budgets.
    std::string input = "X-Mixed-Case, x-mixed-case, close";
    auto borrowed = parse_http_connection_nominated_fields(input);
    ASSERT_TRUE(borrowed.status() == http_connection_fields_status::valid && borrowed.size() == 2U);
    EXPECT_TRUE(borrowed.tokens()[0] == "X-Mixed-Case" && borrowed.tokens()[0].data() == input.data() && borrowed.contains("X-MIXED-CASE"));
    borrowed.update("bad token");
    EXPECT_EQ(borrowed.status(), http_connection_fields_status::invalid);
    borrowed.update("X-Later");
    EXPECT_FALSE(borrowed.contains("X-Later"));

    std::string many;
    for (std::size_t i = 0; i <= http_connection_nominated_fields::capacity; ++i) {
        many.append(i ? "," : "").append("x-").append(std::to_string(i));
    }
    const std::string oversized(http_connection_nominated_fields::max_input_bytes + 1, 'x');
    const std::string padded = std::string(31, ',') + " close,\t ";
    const std::string over_padded = ',' + padded;
    EXPECT_EQ(parse_http_connection_nominated_fields(many).status(), http_connection_fields_status::budget_exceeded);
    EXPECT_EQ(parse_http_connection_nominated_fields(oversized).status(), http_connection_fields_status::budget_exceeded);
    EXPECT_EQ(parse_http_connection_nominated_fields("\"unclosed, close, X-Custom-Hop").status(), http_connection_fields_status::invalid);
    const auto accepted = parse_http_connection_nominated_fields(padded);
    EXPECT_TRUE(accepted.status() == http_connection_fields_status::valid && accepted.has_close());
    EXPECT_EQ(parse_http_connection_nominated_fields(over_padded).status(), http_connection_fields_status::budget_exceeded);
}

TEST(RuviaHttpPublicApi, proxy_rebuild_omits_prohibited_connection_options_but_still_strips_nominated_fields) {
    const auto received = parse_http_connection_nominated_fields("Cache-Control, X-Hop, aUtHoRiZaTiOn, Upgrade, Content-Length, Host, Forwarded");
    ASSERT_EQ(received.status(), http_connection_fields_status::valid);
    for (const auto name : {"cache-control", "Authorization", "Content-Length", "Host", "Forwarded", "X-Hop"}) {
        EXPECT_TRUE(is_http_hop_by_hop_or_nominated_field(name, received)) << name;
    }
    EXPECT_EQ(received.rebuild_connection_field(), "x-hop");
    EXPECT_EQ(received.rebuild_connection_field({.upgrade_ = http_upgrade_field_policy::retain}), "Upgrade, x-hop");
    EXPECT_TRUE(parse_http_connection_nominated_fields("Cache-Control, Content-Type").rebuild_connection_field().empty());
    EXPECT_EQ(parse_http_connection_nominated_fields("via, content-digest, X-Hop, REPR-DIGEST, Want-Content-Digest, Want-Repr-Digest, pRiOrItY, Early-Data, Accept-Patch, Accept-Query").rebuild_connection_field(), "x-hop");
}

TEST(RuviaHttpPublicApi, proxy_target_normalization_does_not_repair_invalid_absolute_form) {
    for (const std::string_view target : {"http://:8080/a", "HTTPS://:443?x", "https://user@example.test/ok", "http://[::1/ok", "http://example.test:bad/", "https://example.test#part", "http://example.test/p?#", "http://example.test/%zz"}) {
        EXPECT_EQ(normalize_http_proxy_request_target("OPTIONS", target), target) << target;
    }
    EXPECT_EQ(normalize_http_proxy_request_target("GET", "https://[::1]:00443/a/../[raw]?q=%23"), "/a/../[raw]?q=%23");
    for (const std::string_view target : {"ws://user@example.test/chat", "WSS://user:pw@example.test/", "ws://:80/", "ftp://user@/file", "FtP://:21/file"}) {
        EXPECT_EQ(normalize_http_proxy_request_target("GET", target), target) << target;
    }
    EXPECT_EQ(normalize_http_proxy_request_target("GET", "wss://[::1]:443/chat?room=1"), "/chat?room=1");
    EXPECT_EQ(normalize_http_proxy_request_target("GET", "ftp://user@[::1]:21/file"), "/file");
    EXPECT_EQ(normalize_http_proxy_request_target("GET", "custom://user@example.test/a?"), "/a?");
    EXPECT_EQ(normalize_http_proxy_request_target("GET", "file:///Shared/Report%20A"), "/Shared/Report%20A");
    EXPECT_EQ(normalize_http_proxy_request_target("GET", "file:/Shared/Report%20A"), "/Shared/Report%20A");
    EXPECT_EQ(normalize_http_proxy_request_target("GET", "custom:/a/../b?x=/z?"), "/a/../b?x=/z?");
    EXPECT_EQ(normalize_http_proxy_request_target("OPTIONS", "custom:?"), "/?");
    EXPECT_EQ(normalize_http_proxy_request_target("OPTIONS", "custom:"), "*");
    for (const std::string_view target : {"file://host:80/path", "http:/path", "ftp:/file", "mailto:user@example.test", "custom:/path#", "custom:/a%00/../b"}) {
        EXPECT_EQ(normalize_http_proxy_request_target("GET", target), target) << target;
    }
    EXPECT_EQ(normalize_http_proxy_request_target("OPTIONS", "custom://?"), "/?");
    EXPECT_EQ(normalize_http_proxy_request_target("OPTIONS", "custom://"), "*");
    EXPECT_EQ(normalize_http_proxy_request_target("GET", "https:///path"), "https:///path");
}

TEST(RuviaHttpPublicApi, proxy_target_normalization_and_max_forwards) {
    for (const auto& [method, input, expected] : std::array<std::tuple<std::string_view, std::string_view, std::string_view>, 11>{{{"GET", "http://example.com:8080/a/b?x=1", "/a/b?x=1"}, {"GET", "https://example.com", "/"}, {"GET", "https://example.com?foo=bar", "/?foo=bar"}, {"GET", "/already/origin", "/already/origin"}, {"OPTIONS", "/path?", "/path?"}, {"OPTIONS", "http://example.com/path?", "/path?"}, {"OPTIONS", "http://example.test:8080", "*"}, {"OPTIONS", "http://example.test:8080/", "/"}, {"OPTIONS", "http://example.test:8080?", "/?"}, {"OPTIONS", "http://example.test:8080/?mode=status", "/?mode=status"}, {"options", "http://example.test:8080", "/"}}}) {
        EXPECT_EQ(normalize_http_proxy_request_target(method, input), expected);
        const auto request = make_http_request(method, input);
        ASSERT_TRUE(request) << method << ' ' << input;
        EXPECT_EQ(normalize_http_proxy_request_target(*request), expected);
    }

    for (const auto& [received, expected, adds_path] : std::array<std::tuple<std::string_view, std::string_view, bool>, 3>{{{"http://example.test:8080?next=/status?brief", "/?next=/status?brief", true}, {"http://example.test:8080/report%3Ffinal?next=%2Fsummary", "/report%3Ffinal?next=%2Fsummary", false}, {"http://example.test:8080/report?", "/report?", false}}}) {
        std::string in_place(received);
        EXPECT_EQ(normalize_http_proxy_request_target("GET", in_place, in_place), expected);
        const std::string wire = "GET " + std::string(received) + " HTTP/1.1\r\nHost: example.test:8080\r\n\r\n";
        http1_server_request_parser proxy, origin;
        ASSERT_TRUE(proxy.parse(wire).holds<decode_complete>());
        std::string storage = "unchanged";
        const auto target = normalize_http_proxy_request_target(proxy.request(), storage);
        EXPECT_EQ(target.data(), adds_path ? storage.data() : proxy.request().path().data());
        if (!adds_path) {
            EXPECT_EQ(storage, "unchanged");
        }
        std::array<char, 1024> fwd_buf{};
        forward_h1(http_origin_view(http_scheme::http, {.host_ = "example.test", .port_ = 8080}), {.method_ = proxy.request().method(), .target_ = target}, fwd_buf, origin);
        EXPECT_EQ(origin.request().target(), expected);
    }

    // Max-Forwards parsing, decrement-before-cap, absence, and invalid inputs.
    constexpr auto max = (std::numeric_limits<std::uint64_t>::max)();
    for (const auto& [received, limit, current, forwarded] : std::array<std::tuple<std::string_view, std::uint64_t, std::uint64_t, std::optional<std::uint64_t>>, 9>{{{"5", max, 5, 4}, {"0", max, 0, std::nullopt}, {"8", 3, 3, 3}, {"3", 3, 3, 2}, {"002", 3, 2, 1}, {"1", 0, 0, 0}, {"000", 0, 0, std::nullopt}, {"18446744073709551616", max, max, max}, {"18446744073709551615", max, max, max - 1}}}) {
        const std::array fields{http_header_view{"Max-Forwards", received}};
        const auto res = parse_http_max_forwards(fields, limit);
        ASSERT_TRUE(res.is_valid());
        EXPECT_TRUE(res.current() == current && res.exhausted() == !forwarded.has_value() && res.decremented() == forwarded);
        EXPECT_EQ(res.format_decremented(), forwarded ? std::to_string(*forwarded) : std::string{});
    }
    EXPECT_TRUE(parse_http_max_forwards("0").exhausted() && parse_http_max_forwards(std::array{http_header_view{"X-Other", "5"}}).is_absent());
    EXPECT_TRUE(parse_http_max_forwards(std::array{http_header_view{"Max-Forwards", "5"}, http_header_view{"mAx-fOrWaRdS", "4"}}).is_invalid());
    EXPECT_TRUE(parse_http_max_forwards("5, 4").is_invalid() && parse_http_max_forwards("18446744073709551616suffix", max).is_invalid());
}

TEST(RuviaHttpPublicApi, forwarded_preserves_wire_values_and_decodes_quoted_pairs) {
    http_client_ip_options config;
    config.trusted_proxies_.emplace_back("127.0.0.1");
    config.trusted_proxies_.emplace_back("2001:db8:1::/48");
    const http_client_ip_extractor extractor(config);
    constexpr std::string_view trailing = R"(for="[2001:db8:1::1]:443";by=unknown)";
    for (const auto& [value, address] : std::array<std::pair<std::string_view, std::string_view>, 4>{{{R"(for=192.0.2.43;by=_ingress;proto="ht\tps")", "192.0.2.43"}, {R"(for="[2001:db8::42]:8443";by="192.0.2.1:80";proto=https)", "2001:db8::42"}, {R"(FoR="\[2001:db8::\42\]\:8\443";BY="_ingress:_tls";trace="a,b;c\"d";proto="htt\ps")", "2001:db8::42"}, {R"(for="192.0.2.\43:\_public-proxy_port.abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";by="[2001:db8:1::1]:443";proto=https)", "192.0.2.43"}}}) {
        const std::array fields{http_header_view{"Forwarded", value}, http_header_view{"forwarded", trailing}};
        std::array<char, 1024> wire_buf{};
        http1_server_request_parser upstream;
        forward_h1(http_origin_view(http_scheme::https, {.host_ = "example.test"}), {.headers_ = fields}, wire_buf, upstream, "\r\nForwarded: " + std::string(value) + "\r\nforwarded: " + std::string(trailing) + "\r\n");
        const auto resolved = extractor.resolve("127.0.0.1", upstream.request().headers());
        ASSERT_TRUE(resolved);
        EXPECT_EQ(resolved->address().to_string(), address);
        EXPECT_EQ(resolved->scheme(), http_scheme::https);
    }
}

TEST(RuviaHttpPublicApi, proxy_via_forwarding_and_list_field_combination) {
    const auto peer = http_origin_view(http_scheme::http, {.host_ = "example.test"});
    http1_server_request_parser incoming, next_hop, origin;
    ASSERT_TRUE(incoming.parse("GET / HTTP/1.0\r\nHost: example.test\r\nVia: example+relay/v1-beta\tedge.test:8080\t(edge, east (build \\) 7)), 2 regional\r\nvia: 1.1 ingress.test\r\n\r\n").holds<decode_complete>());
    ASSERT_EQ(incoming.request().protocol_version(), http_protocol_version::http10);
    std::array<char, 1024> next_buf{}, origin_buf{};
    const auto fields = with_via(incoming.request().headers(), "1.0 relay_a");
    forward_h1(peer, {.headers_ = fields}, next_buf, next_hop);
    ASSERT_EQ(next_hop.request().protocol_version(), http_protocol_version::http11);
    const auto received_via = via_lines(next_hop.request().headers());
    EXPECT_EQ(received_via, (std::vector<std::string_view>{"example+relay/v1-beta\tedge.test:8080\t(edge, east (build \\) 7)), 2 regional", "1.1 ingress.test", "1.0 relay_a"}));

    std::string combined;
    for (const auto line : received_via) {
        combined.append(line).append(", ");
    }
    combined.append("1.1 relay_b");
    const std::array combined_via{http_header_view{"Via", combined}};
    forward_h1(peer, {.headers_ = combined_via}, origin_buf, origin);
    EXPECT_EQ(via_lines(origin.request().headers()), (std::vector<std::string_view>{"example+relay/v1-beta\tedge.test:8080\t(edge, east (build \\) 7)), 2 regional, 1.1 ingress.test, 1.0 relay_a, 1.1 relay_b"}));

    // A forwarded Via can retain a legacy IP literal; newly generated
    // response fields use the current token grammar.
    const std::array legacy{http_header_view{"Via", "1.1 [2001:db8::7]:8080 (build\\, 7)"}};
    origin.reset();
    forward_h1(peer, {.headers_ = legacy}, origin_buf, origin, "\r\nVia: 1.1 [2001:db8::7]:8080 (build\\, 7)\r\n");
    auto upstream = make_client_response_parser(peer), client = make_client_response_parser(peer);
    const auto res_in = upstream.parse("HTTP/1.0 204 No Content\r\nVia: 1.1 edge:8080 (build, 7)\r\nvia: 1.0 ingress.test\r\n\r\n");
    const auto* parsed = res_in.get_if<http1_parsed_client_response_head>();
    ASSERT_TRUE(parsed != nullptr && parsed->head().protocol_version() == http_protocol_version::http10);
    http_response response;
    response.status(parsed->head().status());
    editable_http_headers res_fields(response);
    for (const auto field : with_via(parsed->head().headers(), "1.0 relay")) {
        res_fields.append(field.name(), field.value());
    }
    const auto plan = plan_http1_buffered_response_head(plan_buffered_http_response_write(http_known_method::get, response), plan_http1_request_connection(http_protocol_version::http11, {.close_ = false, .keep_alive_ = false}));
    http_response_head_buffer head;
    ASSERT_TRUE(append_http1_response_head(response, head, plan).has_value());
    const auto accepted = client.parse(head.view());
    const auto* client_head = accepted.get_if<http1_parsed_client_response_head>();
    ASSERT_TRUE(client_head != nullptr && client_head->head().protocol_version() == http_protocol_version::http11);
    EXPECT_EQ(via_lines(client_head->head().headers()), (std::vector<std::string_view>{"1.1 edge:8080 (build, 7)", "1.0 ingress.test", "1.0 relay"}));

    // Split vs combined regular end-to-end list fields yield identical semantics.
    constexpr std::array split{http_header_view{"Accept-Encoding", "gzip;q=0.4, identity;q=0.2"}, http_header_view{"Cache-Control", "max-age=60"}, http_header_view{"accept-encoding", "br;q=0.9"}, http_header_view{"cache-control", "min-fresh=15, no-transform"}};
    constexpr std::array merged{http_header_view{"Accept-Encoding", "gzip;q=0.4, identity;q=0.2, br;q=0.9"}, http_header_view{"Cache-Control", "max-age=60, min-fresh=15, no-transform"}};
    for (const auto list : {std::span<const http_header_view>(split), std::span<const http_header_view>(merged)}) {
        std::array<char, 1024> list_buf{};
        http1_server_request_parser list_origin;
        forward_h1(peer, {.headers_ = list}, list_buf, list_origin);
        const auto coding = http_response_coding_selection_for(list_origin.request());
        const auto cache = parse_cache_control(list_origin.request().headers());
        EXPECT_TRUE(coding.acceptable() && coding.coding() == http_content_coding::brotli && coding.select(http_response_coding_candidates::identity_only()).acceptable());
        EXPECT_TRUE(cache.max_age() == 60U && cache.min_fresh() == 15U && cache.no_transform());
    }
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(RuviaHttpPublicApi, proxy_projects_empty_http2_paths_to_http1_request_targets) {
    for (const auto& [method, path, expected] : std::array<std::tuple<std::string_view, std::string_view, std::string_view>, 4>{{{"GET", "", "/"}, {"OPTIONS", "", "*"}, {"OPTIONS", "?", "/?"}, {"GET", "?next=/a?b=%2F", "/?next=/a?b=%2F"}}}) {
        SCOPED_TRACE(method);
        SCOPED_TRACE(path);
        test::output_relay relay;
        auto upstream = http2_connection::client({}), proxy = http2_connection::server({});
        relay.transfer(upstream, proxy);
        relay.transfer(proxy, upstream);
        relay.transfer(upstream, proxy);
        ASSERT_TRUE(upstream.submit_request_head({.method_ = method, .scheme_ = "custom", .authority_ = "example.test", .target_ = path}).has_value());
        relay.transfer(upstream, proxy);
        const auto event = proxy.next_event();
        ASSERT_TRUE(event && event->request_head());
        const auto request = event->request_head()->build_request();
        std::string storage;
        const auto target = normalize_http_proxy_request_target(request, storage);
        std::array<char, 1024> buffer{};
        http1_server_request_parser origin;
        forward_h1(http_origin_view("http://example.test"), {.method_ = method, .target_ = target}, buffer, origin);
        EXPECT_EQ(origin.request().target(), expected);
    }
}

TEST(RuviaHttpPublicApi, proxy_records_received_http2_in_via_on_an_http1_forward) {
    constexpr std::array upstream_fields{http_header_view{"via", "1.0 legacy, 1.1 edge"}, http_header_view{"via", "1.1 regional:8080"}};
    test::output_relay relay;
    auto upstream = http2_connection::client({}), proxy = http2_connection::server({});
    relay.transfer(upstream, proxy);
    relay.transfer(proxy, upstream);
    relay.transfer(upstream, proxy);
    ASSERT_TRUE(upstream.submit_request_head({.authority_ = "example.test", .headers_ = upstream_fields}).has_value());
    relay.transfer(upstream, proxy);
    const auto event = proxy.next_event();
    ASSERT_TRUE(event && event->request_head());
    const auto request = event->request_head()->build_request();
    ASSERT_EQ(request.protocol_version(), http_protocol_version::http2);
    const auto fields = with_via(request.headers(), "2 relay");
    std::array<char, 1024> h2_buf{};
    http1_server_request_parser origin;
    forward_h1(http_origin_view(http_scheme::http, {.host_ = "example.test"}), {.headers_ = fields}, h2_buf, origin);
    EXPECT_TRUE(origin.request().protocol_version() == http_protocol_version::http11 && via_lines(origin.request().headers()) == (std::vector<std::string_view>{"1.0 legacy, 1.1 edge", "1.1 regional:8080", "2 relay"}));
}
#endif
