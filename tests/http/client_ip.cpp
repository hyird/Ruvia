#include <array>
#include <span>
#include <stdexcept>
#include <string_view>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_client_ip.h"
#include "ruvia/http_header.h"

TEST(RuviaHttpPublicApi, trusted_proxy_client_ip_extractor) {
    ruvia::http_client_ip_options config;
    config.enabled_ = true;
    for (const auto cidr : {"127.0.0.0/8", "10.0.0.0/8", "2001:db8:1::/48"}) {
        config.trusted_proxies_.emplace_back(cidr);
    }
    config.forwarding_headers_.emplace_back("X-Forwarded-For");
    config.forwarding_headers_.emplace_back("Forwarded");
    config.forwarding_headers_.emplace_back("X-Real-IP", ruvia::http_forwarded_header_kind::single_ip);
    const ruvia::http_client_ip_extractor extractor(config);

    const std::array<ruvia::http_header_view, 2> xff{{{"X-Forwarded-For", "198.51.100.7, ::ffff:203.0.113.9, 10.1.2.3"}, {"X-Real-IP", "192.0.2.55"}}};
    const std::array<ruvia::http_header_view, 1> fwd{{{"Forwarded", R"(for="[2001:db8:2::42]:8443";proto=https, for="[2001:db8:1::1]")"}}};
    const auto expect_resolved = [&](std::string_view peer, std::span<const ruvia::http_header_view> headers, bool forwarded, ruvia::ip_address_family family, std::string_view expected) {
        const auto resolved = extractor.resolve(peer, headers);
        ASSERT_TRUE(resolved.has_value()) << peer;
        EXPECT_EQ(resolved->from_forwarded_header(), forwarded);
        EXPECT_EQ(resolved->address().family(), family);
        EXPECT_EQ(resolved->address().to_string(), expected);
    };
    // Untrusted peer ignores headers; trusted mapped IPv6 strips trusted hops and normalizes IPv4; Forwarded acts as fallback.
    expect_resolved("192.0.2.1", xff, false, ruvia::ip_address_family::ipv4, "192.0.2.1");
    expect_resolved("::ffff:127.0.0.1", xff, true, ruvia::ip_address_family::ipv4, "203.0.113.9");
    expect_resolved("127.0.0.1", fwd, true, ruvia::ip_address_family::ipv6, "2001:db8:2::42");

    // X-Forwarded-Proto: single edge value resists client-injected XFF downgrade; multi-hop right-aligns; single_ip extracts proto.
    config.trust_x_forwarded_proto_ = true;
    const ruvia::http_client_ip_extractor proto_extractor(config);
    const std::array<ruvia::http_header_view, 2> spoofed_xff{{{"X-Forwarded-For", "1.1.1.1, 203.0.113.9"}, {"X-Forwarded-Proto", "https"}}};
    const auto single_proto = proto_extractor.resolve("127.0.0.1", spoofed_xff);
    ASSERT_TRUE(single_proto.has_value());
    EXPECT_EQ(single_proto->address().to_string(), "203.0.113.9");
    EXPECT_EQ(single_proto->scheme(), ruvia::http_scheme::https);

    const std::array<ruvia::http_header_view, 2> multi_hop{{{"X-Forwarded-For", "1.1.1.1, 203.0.113.9, 10.1.2.3"}, {"X-Forwarded-Proto", "http, https, http"}}};
    const auto right_aligned = proto_extractor.resolve("127.0.0.1", multi_hop);
    ASSERT_TRUE(right_aligned.has_value());
    EXPECT_EQ(right_aligned->address().to_string(), "203.0.113.9");
    EXPECT_EQ(right_aligned->scheme(), ruvia::http_scheme::https);

    const std::array split{multi_hop[0], ruvia::http_header_view{"X-Forwarded-Proto", ", https,"}, ruvia::http_header_view{"X-Forwarded-Proto", "http"}};
    EXPECT_EQ(proto_extractor.resolve(ruvia::ip_address("127.0.0.1"), split).scheme(), ruvia::http_scheme::https);
    const std::array edge{spoofed_xff[0], split[1], split[2]};
    EXPECT_EQ(proto_extractor.resolve(ruvia::ip_address("127.0.0.1"), edge).scheme(), ruvia::http_scheme::http);

    const std::array<ruvia::http_header_view, 2> real_ip_proto{{{"X-Real-IP", "203.0.113.9"}, {"X-Forwarded-Proto", "https"}}};
    const auto single_ip_res = proto_extractor.resolve("127.0.0.1", real_ip_proto);
    ASSERT_TRUE(single_ip_res.has_value());
    EXPECT_EQ(single_ip_res->address().to_string(), "203.0.113.9");
    EXPECT_EQ(single_ip_res->scheme(), ruvia::http_scheme::https);
}

TEST(Ruvia, proxy_address_headers_validate_whole_nodes_and_preserve_hop_boundaries) {
    ruvia::http_client_ip_options config;
    config.trusted_proxies_.emplace_back("127.0.0.0/8");
    config.forwarding_headers_.emplace_back("X-Forwarded-For");
    config.forwarding_headers_.emplace_back("X-Real-IP");
    const ruvia::http_client_ip_extractor extractor(config);
    const ruvia::ip_address peer("127.0.0.1");
    for (const std::string_view name : {"X-Forwarded-For", "X-Real-IP"}) {
        const auto resolve = [&](std::string_view value) {
            const std::array fields{ruvia::http_header_view{name, value}};
            return extractor.resolve(peer, fields);
        };
        for (const std::string_view bad : {"192.0.2.1:", "192.0.2.1:bad", "192.0.2.1:65536", "[192.0.2.1]", "[2001:db8::1]:443:80", "[2001:db8::1]:", "fe80::1%2"}) {
            EXPECT_FALSE(resolve(bad).from_forwarded_header()) << name << ": " << bad;
        }
        EXPECT_EQ(resolve("192.0.2.1:65535").address().to_string(), "192.0.2.1");
        EXPECT_EQ(resolve(R"("[::ffff:192.0.2.1]:443")").address().to_string(), "192.0.2.1");
        EXPECT_EQ(resolve("[2001:db8::1]").address().to_string(), "2001:db8::1");
        EXPECT_EQ(resolve("2001:db8::1:443").address().to_string(), "2001:db8::1:443");
    }
    const std::array chain{ruvia::http_header_view{"X-Forwarded-For", "192.0.2.1, 192.0.2.2:bad, 127.0.0.2, 127.0.0.3"}};
    EXPECT_EQ(extractor.resolve(peer, chain).address().to_string(), "127.0.0.2");
    const std::array trusted{ruvia::http_header_view{"X-Forwarded-For", "127.0.0.2, 127.0.0.3"}};
    EXPECT_EQ(extractor.resolve(peer, trusted).address().to_string(), "127.0.0.2");
}

TEST(Ruvia, forwarded_tolerates_whitespace_only_around_separators) {
    ruvia::http_client_ip_options config;
    config.trusted_proxies_.emplace_back("127.0.0.0/8");
    const ruvia::http_client_ip_extractor extractor(config);
    const ruvia::ip_address peer("127.0.0.1");
    const auto resolve = [&](std::string_view value) {
        const std::array fields{ruvia::http_header_view{"Forwarded", value}};
        return extractor.resolve(peer, fields);
    };

    const auto spaced = resolve("for=192.0.2.1; proto=https \t; ext=\"a; b\" ;\tby=_edge, for=127.0.0.2");
    EXPECT_EQ(spaced.address().to_string(), "192.0.2.1");
    EXPECT_EQ(spaced.scheme(), ruvia::http_scheme::https);
    for (const std::string_view bad : {"for =192.0.2.1", "proto=\thttps", "for=192.0.2.1 ; For=unknown", "for=192.0.2.1 proto=https", "for=192.0.2.1;flag", "for=192.0.2.1;ext=", R"(proto=https;ext="x"tail)"}) {
        const auto result = resolve(bad);
        EXPECT_FALSE(result.from_forwarded_header()) << bad;
    }
    for (const std::string_view bad : {R"(for=192.0.2.1;host="user@example.test";proto=https)", R"(for=192.0.2.1;HoSt="example.test\:bad")", R"(for=192.0.2.1;by="[2001:db8::1]:123456")", "for=192.0.2.1;BY=proxy"}) {
        EXPECT_FALSE(resolve(bad).from_forwarded_header()) << bad;
    }
    const auto metadata = resolve(R"(for=192.0.2.1;by="_edge:\_tls";host="\[2001:db8::1\]:443";proto=https)");
    EXPECT_EQ(metadata.address().to_string(), "192.0.2.1");
    EXPECT_EQ(metadata.scheme(), ruvia::http_scheme::https);
    // A malformed hop still stops the chain; it must not uncover an earlier address.
    const auto malformed = resolve("for=192.0.2.1, for= 192.0.2.2, for=127.0.0.2");
    EXPECT_EQ(malformed.address().to_string(), "127.0.0.2");
    const auto bad_host = resolve(R"(for=192.0.2.1, for=192.0.2.2;host="bad host";proto=http, for=127.0.0.2)");
    EXPECT_EQ(bad_host.address().to_string(), "127.0.0.2");
    EXPECT_FALSE(bad_host.scheme().has_value());
    const auto hidden = resolve(R"(for=192.0.2.1, for="_hidden:\_edge";proto=https,, for=127.0.0.2)");
    EXPECT_EQ(hidden.address().to_string(), "127.0.0.2");
    EXPECT_EQ(hidden.scheme(), ruvia::http_scheme::https);
    const auto bad_node = resolve(R"(for=192.0.2.1, for="unknown:";proto=https, for=127.0.0.2)");
    EXPECT_EQ(bad_node.address().to_string(), "127.0.0.2");
    EXPECT_FALSE(bad_node.scheme().has_value());
    EXPECT_FALSE(resolve(R"(for=192.0.2.1;proto="1http")").from_forwarded_header());
    EXPECT_EQ(resolve("for=192.0.2.1;proto=coap+tcp").address().to_string(), "192.0.2.1");
    for (const std::string_view duplicate : {"for=192.0.2.1;proto=https;PROTO=http", "for=192.0.2.1;For=unknown;proto=https", "for=192.0.2.1;by=_a;BY=_b", "for=192.0.2.1;host=a;Host=a", R"(ext="a;b";for=192.0.2.1;EXT=x)"}) {
        EXPECT_FALSE(resolve(duplicate).from_forwarded_header()) << duplicate;
    }
    const auto duplicate_hop = resolve("for=192.0.2.1, for=127.0.0.3;by=_a;BY=_b;proto=http, for=127.0.0.2");
    EXPECT_EQ(duplicate_hop.address().to_string(), "127.0.0.2");
    EXPECT_FALSE(duplicate_hop.scheme().has_value());
    const auto valid = resolve(R"(;for=192.0.2.1;;ext="a;b";proto=https;,  for=127.0.0.1)");
    EXPECT_EQ(valid.address().to_string(), "192.0.2.1");
    EXPECT_EQ(valid.scheme(), ruvia::http_scheme::https);
}

TEST(Ruvia, forwarded_combines_quoted_values_across_field_lines_before_selecting_hops) {
    ruvia::http_client_ip_options config;
    config.trusted_proxies_.emplace_back("127.0.0.0/8");
    const ruvia::http_client_ip_extractor extractor(config);
    const ruvia::ip_address peer("127.0.0.1");

    // The first boundary is a quoted-pair; neither embedded comma starts a hop.
    const std::array split{
        ruvia::http_header_view{"Forwarded", R"(for=192.0.2.1, for=192.0.2.2;ext="edge\)"},
        ruvia::http_header_view{"X-Other", "ignored"},
        ruvia::http_header_view{"forwarded", "for=192.0.2.3"},
        ruvia::http_header_view{"Forwarded", R"(end";proto=https, for=127.0.0.2)"}
    };
    const auto resolved = extractor.resolve(peer, split);
    EXPECT_EQ(resolved.address().to_string(), "192.0.2.2");
    EXPECT_EQ(resolved.scheme(), ruvia::http_scheme::https);

    const std::array host{ruvia::http_header_view{"Forwarded", R"(for=192.0.2.4;host="a)"}, ruvia::http_header_view{"Forwarded", R"(b:123456";proto=http)"}};
    EXPECT_EQ(extractor.resolve(peer, host).address().to_string(), "192.0.2.4");

    // An unterminated last element remains an unknown hop, not an empty slot.
    const std::array incomplete{ruvia::http_header_view{"Forwarded", R"(for=192.0.2.1, ext="edge)"}, ruvia::http_header_view{"Forwarded", "for=192.0.2.3;proto=http"}};
    EXPECT_FALSE(extractor.resolve(peer, incomplete).from_forwarded_header());
}

TEST(Ruvia, client_ip_extractor_rejects_invalid_kind_and_malformed_forwarded_nodes) {
    ruvia::http_client_ip_options invalid_config;
    invalid_config.enabled_ = true;
    invalid_config.forwarding_headers_.emplace_back("X-Real-IP", static_cast<ruvia::http_forwarded_header_kind>(99));
    EXPECT_THROW((void)ruvia::http_client_ip_extractor(invalid_config), std::invalid_argument);

    ruvia::http_client_ip_options config;
    config.trusted_proxies_.emplace_back("127.0.0.1");
    const ruvia::http_client_ip_extractor extractor(config);
    for (const std::string_view bad : {R"(for="192.0.2.1:garbage")", R"(for="[2001:db8::1]:notaport")", R"(for="[192.0.2.1]")", R"(for="[fe80::1%0]")", R"(for="[fe80::1%1]")", R"(for=2001:db8::1)", R"(for=192.0.2.1:8080)"}) {
        const std::array<ruvia::http_header_view, 1> headers{{{"Forwarded", bad}}};
        const auto resolved = extractor.resolve("127.0.0.1", headers);
        ASSERT_TRUE(resolved.has_value()) << bad;
        EXPECT_FALSE(resolved->from_forwarded_header());
        EXPECT_EQ(resolved->address().to_string(), "127.0.0.1");
    }
}
