#include "ruvia/ip_address.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <type_traits>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"

namespace {

using ruvia::ip_address;
using ruvia::ip_address_family;
using ruvia::ip_cidr;
using ruvia::ip_endpoint;
using ruvia::ip_prefix;

template <typename value_type>
concept ip_prefix_length_accepted = std::is_constructible_v<ip_prefix, const ip_address&, value_type> && requires(const ip_address& address, value_type value) { ip_prefix::try_from_value(address, value); };

template <typename... value_types>
constexpr bool ip_prefix_lengths_rejected = ((!std::is_constructible_v<ip_prefix, const ip_address&, value_types> && !requires(const ip_address& address, value_types value) { ip_prefix::try_from_value(address, value); }) && ...);

static_assert(ip_address{}.family() == ip_address_family::ipv4 && ip_endpoint(ip_address{}, 443).port() == 443);
static_assert(ip_prefix_length_accepted<std::uint8_t> && ip_prefix_length_accepted<int> && ip_prefix_length_accepted<std::size_t>);
static_assert(ip_prefix_lengths_rejected<bool, char, wchar_t, char8_t, char16_t, char32_t, float, double>);

}  // namespace

TEST(RuviaHttp, ip_address_value_semantics_formatting_and_endpoints) {
    std::array<std::uint8_t, 4> v4_bytes{192, 0, 2, 1};
    const auto v4 = ip_address::ipv4(v4_bytes);
    v4_bytes[0] = 127;
    EXPECT_EQ(v4.family(), ip_address_family::ipv4);
    ASSERT_EQ(v4.bytes().size(), 4U);
    EXPECT_TRUE(v4.bytes()[0] == 192 && v4.bytes()[3] == 1 && v4.scope_id() == 0U);
    EXPECT_EQ(v4.to_string(), "192.0.2.1");

    std::array<char, ip_address::max_text_size> storage{};
    const auto formatted = v4.format_to(storage);
    EXPECT_TRUE(formatted == "192.0.2.1" && formatted.data() == storage.data());

    const ip_endpoint endpoint(v4, 65535);
    EXPECT_TRUE(endpoint.address() == v4 && endpoint.port() == 65535 && endpoint == ip_endpoint(v4, 65535));
    EXPECT_NE(endpoint, ip_endpoint(v4, 0));
    EXPECT_TRUE(ip_endpoint{}.port() == 0 && ip_address{}.to_string() == "0.0.0.0");
    EXPECT_EQ(ip_endpoint("192.0.2.1:8080").to_string(), "192.0.2.1:8080");
    EXPECT_EQ(ip_endpoint("[2001:db8::1]:443").to_string(), "[2001:db8::1]:443");
    EXPECT_EQ(ip_endpoint("[fe80::1%12]:8443").to_string(), "[fe80::1%12]:8443");
    constexpr std::string_view longest = "[ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff%4294967295]:65535";
    std::array<char, ip_endpoint::max_text_size> endpoint_text;
    EXPECT_EQ(ip_endpoint(longest).format_to(endpoint_text), longest);
    EXPECT_FALSE(ip_endpoint::try_parse("192.0.2.1").has_value());
    EXPECT_FALSE(ip_endpoint::try_parse("[192.0.2.1]:80").has_value());
    EXPECT_FALSE(ip_endpoint::try_parse("2001:db8::1:80").has_value());

    constexpr std::array<std::uint8_t, 16> v6_bytes{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    const auto v6 = ip_address::ipv6(v6_bytes, 12);
    EXPECT_TRUE(v6.family() == ip_address_family::ipv6 && v6.bytes().size() == 16U && v6.scope_id() == 12U);
    EXPECT_EQ(v6.to_string(), "fe80::1%12");
    EXPECT_NE(v6, ip_address::ipv6(v6_bytes, 13));
    EXPECT_NE(ip_address::try_parse("192.0.2.1"), ip_address::try_parse("::ffff:192.0.2.1"));
}

TEST(RuviaHttp, ip_address_parsing_rfc5952_roundtrip_and_rejection) {
    for (const auto& [input, canonical] : std::array<std::pair<std::string_view, std::string_view>, 10>{{{"0.0.0.0", "0.0.0.0"}, {"255.255.255.255", "255.255.255.255"}, {"0:0:0:0:0:0:0:0", "::"}, {"0:0:0:0:0:0:0:1", "::1"}, {"2001:0DB8:0000:0000:0001:0000:0000:0001", "2001:db8::1:0:0:1"}, {"2001:db8:1:2:3:4:0:0", "2001:db8:1:2:3:4::"}, {"2001:db8:0:1:2:3:4:5", "2001:db8:0:1:2:3:4:5"}, {"ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff%4294967295", "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff%4294967295"}, {"::ffff:c000:201", "::ffff:192.0.2.1"}, {"fe80::1%12", "fe80::1%12"}}}) {
        const auto address = ip_address::try_parse(input);
        ASSERT_TRUE(address.has_value()) << input;
        EXPECT_EQ(address->to_string(), canonical);
        EXPECT_EQ(ip_address::try_parse(address->to_string()), address);
    }
    for (const std::string_view bad : {"", "localhost", "1", "192.0.2", "01.2.3.4", "192.0.2.256", "192.0.2.1:80", "192.0.2.1%1", "[::1]", "[::1]:80", " ::1", "::1 ", "1::2::3", "1:2:3:4:5:6:7:8:9", "::ffff:01.2.3.4", "fe80::1%", "fe80::1%eth0", "fe80::1%-1", "fe80::1%+1", "fe80::1%4294967296", "fe80::1%1%2"}) {
        EXPECT_FALSE(ip_address::try_parse(bad).has_value()) << bad;
    }
    EXPECT_FALSE(ip_address::try_parse(std::string_view("::1\0suffix", 10)).has_value());
    constexpr std::string_view bounded = "192.0.2.1suffix";
    EXPECT_TRUE(ip_address::try_parse(bounded.substr(0, 9)).has_value() && !ip_address::try_parse(bounded).has_value());
}

TEST(RuviaHttp, nat64_mixed_notation_requires_the_full_well_known_prefix) {
    const ip_address translated("64:FF9B::C000:221");
    EXPECT_EQ(translated.to_string(), "64:ff9b::192.0.2.33");
    EXPECT_EQ(ip_address("64:ff9b::192.0.2.33"), translated);
    EXPECT_NE(translated.normalized_ipv4(), ip_address("192.0.2.33"));
    EXPECT_EQ(ip_address("64:ff9b::1:192.0.2.33").to_string(), "64:ff9b::1:c000:221");
}

TEST(RuviaHttp, ipv6_default_zone_can_be_explicit_or_omitted) {
    EXPECT_EQ(ip_address("fe80::1%0"), ip_address("fe80::1"));
    EXPECT_EQ(ip_endpoint("[fe80::1%0]:443").to_string(), "[fe80::1]:443");
    EXPECT_FALSE(ip_address::try_parse("fe80::1%01"));
}

TEST(RuviaHttp, ip_address_classification_and_special_purpose_space) {
    const auto v4 = ip_address::try_parse("192.0.2.1");
    const auto mapped = ip_address::try_parse("::ffff:192.0.2.1");
    ASSERT_TRUE(v4 && mapped);
    EXPECT_EQ(v4->ipv4_uint32(), 0xc0000201U);
    EXPECT_FALSE(mapped->ipv4_uint32().has_value());
    EXPECT_EQ(mapped->normalized_ipv4().ipv4_uint32(), v4->ipv4_uint32());

    // Flags: 1=loopback, 2=multicast, 4=link_local, 8=public_unicast.
    for (const auto& [text, flags] : std::array<std::pair<std::string_view, unsigned>, 15>{{{"127.255.255.255", 1}, {"::ffff:127.0.0.1", 1}, {"::1", 1}, {"224.0.0.1", 2}, {"::ffff:239.255.255.255", 2}, {"ff02::1%2", 2}, {"169.254.0.1", 4}, {"::ffff:169.254.1.1", 4}, {"febf::1%2", 4}, {"fec0::1", 0}, {"8.8.8.8", 8}, {"::ffff:8.8.8.8", 8}, {"::ffff:8.8.8.8%2", 0}, {"2001:4860:4860::8888", 8}, {"2001:4860::1%2", 0}}}) {
        const auto a = ip_address::try_parse(text);
        ASSERT_TRUE(a) << text;
        const unsigned got = (a->is_loopback() ? 1U : 0U) | (a->is_multicast() ? 2U : 0U) | (a->is_link_local() ? 4U : 0U) | (a->is_public_unicast() ? 8U : 0U);
        EXPECT_EQ(got, flags) << text;
    }
    for (const std::string_view text : {"0.0.0.0", "0.255.255.255", "10.255.255.255", "100.64.0.0", "100.127.255.255", "127.0.0.1", "169.254.0.0", "172.16.0.0", "172.31.255.255", "192.0.0.8", "192.0.0.11", "192.0.2.1", "192.88.99.1", "192.168.255.255", "198.18.0.0", "198.19.255.255", "198.51.100.1", "203.0.113.1", "224.0.0.0", "240.0.0.1", "255.255.255.255", "::", "::1", "::192.0.2.1", "64:ff9b::808:808", "100::1", "2001::1", "2001:1ff:ffff::1", "2001:db8::1", "2002:808:808::1", "3ffe::1", "3fff:fff::1", "4000::1", "fc00::1", "fe80::1", "fec0::1", "ff00::1"}) {
        const auto a = ip_address::try_parse(text);
        EXPECT_TRUE(a && !a->is_public_unicast()) << text;
    }
    for (const std::string_view text : {"1.0.0.1", "100.63.255.255", "100.128.0.0", "172.15.255.255", "172.32.0.0", "192.0.0.9", "192.0.0.10", "198.17.255.255", "198.20.0.0", "2001:200::1", "2606:4700::1111"}) {
        const auto a = ip_address::try_parse(text);
        EXPECT_TRUE(a && a->is_public_unicast()) << text;
    }
}

TEST(RuviaHttp, ip_cidr_default_matches_its_own_network_and_unscoped_mapping) {
    const ip_cidr block;
    EXPECT_EQ(block, ip_cidr("0.0.0.0/32"));
    EXPECT_TRUE(block.contains(block.network_address()));
    EXPECT_TRUE(block.contains("::ffff:0.0.0.0"));
    EXPECT_FALSE(block.contains("::"));
    EXPECT_FALSE(block.contains("0.0.0.1"));
    EXPECT_FALSE(block.contains("::ffff:0.0.0.0%1"));
}

TEST(RuviaHttp, ip_cidr_compares_native_ipv4_across_the_mapped_prefix_boundary) {
    EXPECT_TRUE(ip_cidr("::/0").contains("192.0.2.1"));
    EXPECT_FALSE(ip_cidr("::/81").contains("192.0.2.1"));
    EXPECT_TRUE(ip_cidr("::ffff:0.0.0.0/96").contains("192.0.2.1"));
    const ip_cidr block("::ffff:192.0.2.128/121");
    EXPECT_TRUE(block.contains("192.0.2.255"));
    EXPECT_FALSE(block.contains("192.0.2.127"));
}

TEST(RuviaHttp, ip_cidr_parsing_endpoints_containment_and_rejection) {
    for (const auto& [text, first, last, bits] : std::array<std::tuple<std::string_view, std::string_view, std::string_view, unsigned>, 11>{{{"0.0.0.0/0", "0.0.0.0", "255.255.255.255", 0}, {"128.0.0.0/1", "128.0.0.0", "255.255.255.255", 1}, {"10.128.0.0/9", "10.128.0.0", "10.255.255.255", 9}, {"192.0.2.0/31", "192.0.2.0", "192.0.2.1", 31}, {"192.0.2.1", "192.0.2.1", "192.0.2.1", 32}, {"::/0", "::", "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", 0}, {"8000::/1", "8000::", "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", 1}, {"2001:db8:0:0:8000::/65", "2001:db8::8000:0:0:0", "2001:db8::ffff:ffff:ffff:ffff", 65}, {"2001:db8::/127", "2001:db8::", "2001:db8::1", 127}, {"::1/128", "::1", "::1", 128}, {"::ffff:192.0.2.0/120", "::ffff:192.0.2.0", "::ffff:192.0.2.255", 120}}}) {
        const auto cidr = ip_cidr::try_parse(text);
        ASSERT_TRUE(cidr) << text;
        EXPECT_EQ(cidr->prefix_length(), bits);
        EXPECT_TRUE(cidr->network_address() == ip_address(first) && cidr->first_address() == ip_address(first) && cidr->last_address() == ip_address(last));
        EXPECT_TRUE(cidr->contains(cidr->first_address()) && cidr->contains(cidr->last_address()));
    }
    const ip_cidr ipv4("192.0.2.0/24");
    std::array<char, ip_cidr::max_text_size> buf{};
    const auto formatted = ipv4.format_to(buf);
    EXPECT_TRUE(formatted == "192.0.2.0/24" && formatted.data() == buf.data() && ipv4.to_string() == "192.0.2.0/24");
    EXPECT_EQ(ip_cidr("2001:db8::/64").to_string(), "2001:db8::/64");
    EXPECT_TRUE(ipv4.contains("::ffff:192.0.2.1") && !ipv4.contains("::ffff:192.0.2.1%2") && !ipv4.contains("192.0.3.0"));
    EXPECT_NE(ipv4, ip_cidr("::ffff:192.0.2.0/120"));
    EXPECT_TRUE(ip_cidr("fe80::/10").contains("fe80::1%2"));

    for (const std::string_view bad : {"", "192.0.2.1/24", "10.127.0.0/8", "0.0.0.1/0", "192.0.2.0/33", "192.0.2.0/", "192.0.2.0/-1", "192.0.2.0/+1", "192.0.2.0/24/1", "0.0.0.0/00", "::1/0", "2001:db8::1/64", "2001:db8:0:0:8000::1/65", "::/129", "::/128 ", "2001:db8::/064", "fe80::%0/10", "fe80::%2/10", "fe80::1%2", "::ffff:192.0.2.1/120"}) {
        EXPECT_FALSE(ip_cidr::try_parse(bad)) << bad;
    }
    EXPECT_THROW((void)ip_cidr("10.0.0.0/08"), std::invalid_argument);
    EXPECT_EQ(ip_cidr(ip_address("10.0.0.0"), 8).family(), ip_address_family::ipv4);
    EXPECT_FALSE(ip_cidr::try_from_value(ip_address("10.0.0.1"), 8).has_value());
}

TEST(RuviaHttp, ip_prefix_masking_containment_and_validation) {
    EXPECT_TRUE(ip_prefix{}.prefix_length() == 32U && ip_prefix{}.family() == ip_address_family::ipv4 && !ip_prefix{}.contains("192.0.2.1"));
    for (const auto& [text, masked_text, last, inside, outside] : std::array<std::tuple<std::string_view, std::string_view, std::string_view, std::string_view, std::string_view>, 4>{{{"192.0.2.5/24", "192.0.2.0/24", "192.0.2.255", "192.0.2.0", "192.0.3.1"}, {"0.0.0.1/0", "0.0.0.0/0", "255.255.255.255", "203.0.113.9", "2001:db8::1"}, {"2001:db8:0:0:8000::5/65", "2001:db8::8000:0:0:0/65", "2001:db8::ffff:ffff:ffff:ffff", "2001:db8::ffff:ffff:ffff:ffff", "2001:db8::7fff:ffff:ffff:ffff"}, {"::1/0", "::/0", "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff", "fe80::1%2", "192.0.2.1"}}}) {
        const auto parsed = ip_prefix::try_parse(text);
        ASSERT_TRUE(parsed) << text;
        const auto masked = parsed->masked();
        EXPECT_TRUE(parsed->has_host_bits() && !masked.has_host_bits() && masked == ip_prefix(masked_text));
        EXPECT_TRUE(parsed->network_address() == masked.address() && parsed->first_address() == masked.address() && parsed->last_address() == ip_address(last));
        EXPECT_TRUE(parsed->contains(inside) && !parsed->contains(outside));
    }
    const ip_prefix v4("192.0.2.5/24");
    std::array<char, ip_prefix::max_text_size> buf{};
    const auto formatted = v4.format_to(buf);
    EXPECT_TRUE(v4.address() == ip_address("192.0.2.5") && v4.prefix_length() == 24U && v4.to_string() == "192.0.2.5/24");
    EXPECT_TRUE(formatted == "192.0.2.5/24" && formatted.data() == buf.data());
    EXPECT_TRUE(v4.contains(ip_address("192.0.2.255")) && !v4.contains(ip_address("::ffff:192.0.2.1")) && v4.contains(ip_address("::ffff:192.0.2.1").normalized_ipv4()));

    const auto built = ip_prefix::try_from_value(ip_address("10.1.2.3"), 8);
    ASSERT_TRUE(built);
    EXPECT_EQ(built->masked(), ip_prefix("10.0.0.0/8"));
    EXPECT_FALSE(ip_prefix::try_from_value(ip_address("fe80::1%2"), 64));
    // Checked in original integral domain before narrowing to uint8_t (e.g. 264 must not wrap to /8).
    for (const int bad_len : {-1, 33, 264}) {
        EXPECT_FALSE(ip_prefix::try_from_value(ip_address("10.1.2.3"), bad_len));
        EXPECT_THROW((void)ip_prefix(ip_address("10.1.2.3"), bad_len), std::invalid_argument);
    }
    EXPECT_THROW((void)ip_prefix("192.0.2.1"), std::invalid_argument);
    for (const std::string_view bad : {"", "192.0.2.1", "192.0.2.0/", "192.0.2.0/00", "192.0.2.0/08", "192.0.2.0/33", "192.0.2.0/-1", "192.0.2.0/+1", "192.0.2.0/24/1", "192.0.2.0/24 ", "::1", "::/129", "::/064", "fe80::%0/10", "fe80::1%2/64"}) {
        EXPECT_FALSE(ip_prefix::try_parse(bad)) << bad;
    }
}
