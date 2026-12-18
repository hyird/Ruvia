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
}

TEST(Ruvia, client_ip_extractor_rejects_invalid_kind_and_malformed_forwarded_nodes) {
    ruvia::http_client_ip_options invalid_config;
    invalid_config.enabled_ = true;
    invalid_config.forwarding_headers_.emplace_back("X-Real-IP", static_cast<ruvia::http_forwarded_header_kind>(99));
    EXPECT_THROW((void)ruvia::http_client_ip_extractor(invalid_config), std::invalid_argument);

    ruvia::http_client_ip_options config;
    config.trusted_proxies_.emplace_back("127.0.0.1");
    const ruvia::http_client_ip_extractor extractor(config);
    for (const std::string_view bad : {R"(for="192.0.2.1:garbage")", R"(for="[2001:db8::1]:notaport")", R"(for="[192.0.2.1]")", R"(for="[fe80::1%1]")", R"(for=2001:db8::1)", R"(for=192.0.2.1:8080)"}) {
        const std::array<ruvia::http_header_view, 1> headers{{{"Forwarded", bad}}};
        const auto resolved = extractor.resolve("127.0.0.1", headers);
        ASSERT_TRUE(resolved.has_value()) << bad;
        EXPECT_FALSE(resolved->from_forwarded_header());
        EXPECT_EQ(resolved->address().to_string(), "127.0.0.1");
    }
}
