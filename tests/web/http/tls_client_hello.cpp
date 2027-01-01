#include "ruvia/tls_client_hello.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

TEST(RuviaHttpPublicApi, tls_client_hello_rejects_ambiguous_extensions_and_empty_vectors) {
    using namespace std::string_view_literals;
    const auto parse = [](std::string_view extensions, std::string_view compression = "\x00"sv, char legacy_minor = '\x03') {
        std::string message("\x01\x00\x00\x00\x03", 5);
        message.push_back(legacy_minor);
        message.append(32, 'r');
        message.append("\x00\x00\x02\xc0\x2f"sv);
        message.push_back(static_cast<char>(compression.size()));
        message.append(compression);
        message.push_back('\0');
        message.push_back(static_cast<char>(extensions.size()));
        message.append(extensions);
        message[3] = static_cast<char>(message.size() - 4);
        return ruvia::parse_tls_client_hello(message);
    };
    constexpr auto tls13 = "\x00\x2b\x00\x05\x04\x03\x04\x03\x03"sv;
    EXPECT_FALSE(parse(tls13, "\x00"sv, '\x02'));
    EXPECT_FALSE(parse(tls13, "\x01"sv));
    EXPECT_FALSE(parse(tls13, "\x01\x00"sv));
    EXPECT_TRUE(parse("\x00\x2b\x00\x03\x02\x03\x03"sv, "\x01\x00"sv));
    ASSERT_TRUE(parse("\xfa\x01\x00\x00\xfa\x02\x00\x00"sv));
    EXPECT_FALSE(parse("\xfa\x01\x00\x00\xfa\x01\x00\x00"sv));
    EXPECT_FALSE(parse("\x00\x00\x00\x0a\x00\x08\x00\x00\x01x\x00\x00\x01y"sv));
    EXPECT_FALSE(parse("\x00\x00\x00\x02\x00\x00"sv));
    EXPECT_FALSE(parse("\x00\x0a\x00\x02\x00\x00"sv));
    EXPECT_FALSE(parse("\x00\x0d\x00\x02\x00\x00"sv));
    EXPECT_FALSE(parse("\x00\x29\x00\x00\x00\x17\x00\x00"sv));

    constexpr auto limit = "\x00\x1c\x00\x02\x00\x40"sv;
    constexpr auto invalid_fragment = "\x00\x01\x00\x01\x05"sv;
    EXPECT_TRUE(parse(limit));
    EXPECT_TRUE(parse("\x00\x1c\x00\x02\xff\xff"sv));
    EXPECT_FALSE(parse("\x00\x1c\x00\x02\x00\x3f"sv));
    EXPECT_FALSE(parse("\x00\x1c\x00\x01\x40"sv));
    EXPECT_FALSE(parse("\x00\x1c\x00\x03\x00\x40\x00"sv));
    EXPECT_TRUE(parse("\x00\x01\x00\x01\x01"sv));
    EXPECT_TRUE(parse("\x00\x01\x00\x01\x04"sv));
    EXPECT_FALSE(parse("\x00\x01\x00\x00"sv));
    EXPECT_FALSE(parse("\x00\x01\x00\x01\x00"sv));
    EXPECT_FALSE(parse(invalid_fragment));
    EXPECT_TRUE(parse(std::string(limit).append(invalid_fragment)));
    EXPECT_TRUE(parse(std::string(invalid_fragment).append(limit)));

    EXPECT_TRUE(parse("\x00\x15\x00\x00\x00\x31\x00\x00"sv));
    EXPECT_FALSE(parse("\x00\x15\x00\x02\x00\x01"sv));
    EXPECT_FALSE(parse("\x00\x31\x00\x01\x00"sv));
    EXPECT_FALSE(parse("\x00\x2c\x00\x02\x00\x00"sv));
    EXPECT_FALSE(parse("\x00\x2f\x00\x05\x00\x03\x00\x02x"sv));
    EXPECT_TRUE(parse("\x00\x1b\x00\x05\x04\x00\x02\xfa\xfa"sv));
    EXPECT_FALSE(parse("\x00\x1b\x00\x01\x00"sv));
    EXPECT_FALSE(parse("\x00\x1b\x00\x04\x03\x00\x02\x00"sv));
    EXPECT_FALSE(parse("\x00\x1b\x00\x03\x04\x00\x02"sv));
    EXPECT_FALSE(parse("\x00\x1b\x00\x04\x02\x00\x02\x00"sv));
    EXPECT_FALSE(parse("\x00\x32\x00\x05\x00\x03\x04\x03\x04"sv));
    const auto distinct = parse("\x00\x0d\x00\x04\x00\x02\x04\x03\x00\x32\x00\x04\x00\x02\x08\x04"sv);
    ASSERT_TRUE(distinct);
    ASSERT_EQ(distinct->signature_algorithms().size(), 1U);
    EXPECT_EQ(distinct->signature_algorithms().front(), 0x0403U);

    constexpr auto groups = "\x00\x0a\x00\x04\x00\x02\x00\x1d"sv;
    EXPECT_TRUE(parse(std::string(groups).append("\x00\x33\x00\x02\x00\x00"sv)));
    EXPECT_FALSE(parse(std::string(groups).append("\x00\x33\x00\x06\x00\x04\x00\x1d\x00\x00"sv)));
    EXPECT_FALSE(parse(std::string(groups).append("\x00\x33\x00\x07\x00\x05\x00\x1d\x00\x02x"sv)));

    constexpr auto modes = "\x00\x2d\x00\x02\x01\x01"sv;
    constexpr auto early = "\x00\x2a\x00\x00"sv;
    std::string offer("\x00\x29\x00\x2c\x00\x07\x00\x01x\x00\x00\x00\x00\x00\x21\x20"sv);
    offer.append(32, 'b');
    EXPECT_TRUE(parse(std::string(modes).append(early) + offer));
    EXPECT_FALSE(parse(offer));
    EXPECT_FALSE(parse(std::string(modes).append(early)));
    EXPECT_FALSE(parse("\x00\x2d\x00\x01\x00"sv));
    EXPECT_FALSE(parse(std::string(modes) + offer + std::string(early)));
    // A second well-framed binder lacks a corresponding identity.
    offer[3] = '\x4d';
    offer[14] = '\x42';
    offer.push_back('\x20');
    offer.append(32, 'c');
    EXPECT_FALSE(parse(std::string(modes) + offer));
}

TEST(RuviaHttpPublicApi, tls_client_hello_record_limit_does_not_limit_reassembled_handshakes) {
    using namespace std::string_view_literals;
    for (const std::size_t length : {16384U, 16385U}) {
        std::string record("\x16\x03\x01"sv);
        const auto put16 = [&](std::size_t n) {
            record.push_back(static_cast<char>(n >> 8U));
            record.push_back(static_cast<char>(n & 0xffU));
        };
        put16(length);
        record.append("\x01\x00"sv);
        put16(length - 4U);
        record.append("\x03\x03"sv);
        record.append(32, 'r');
        record.append("\x00\x00\x02\x13\x01\x01\x00"sv);
        put16(length - 47U);
        record.append("\x00\x2b\x00\x03\x02\x03\x04\x00\x15"sv);
        put16(length - 58U);
        record.resize(5U + length, '\0');
        EXPECT_TRUE(ruvia::parse_tls_client_hello(std::string_view(record).substr(5)));
        EXPECT_EQ(ruvia::parse_tls_client_hello(record).has_value(), length == 16384U);
        record[1] = '\x7f';
        EXPECT_EQ(ruvia::parse_tls_client_hello(record).has_value(), length == 16384U);
    }
}

TEST(RuviaHttpPublicApi, tls_client_hello_yields_ja3_ja4_and_peetprint) {
    const auto put16 = [](std::vector<std::uint8_t>& v, std::initializer_list<std::uint16_t> vals) {
        for (const auto x : vals) {
            v.push_back(static_cast<std::uint8_t>((x >> 8U) & 0xffU));
            v.push_back(static_cast<std::uint8_t>(x & 0xffU));
        }
    };
    const auto put_str = [](std::vector<std::uint8_t>& v, std::string_view s) {
        for (const char c : s) {
            v.push_back(static_cast<std::uint8_t>(c));
        }
    };

    // Synthetic TLS 1.3 ClientHello with GREASE, SNI, ALPN, supported_groups, ec_point_formats, sig_algs, supported_versions.
    std::vector<std::uint8_t> body;
    put16(body, {0x0303});
    body.insert(body.end(), 32, 0x42);
    body.push_back(0);
    put16(body, {6, 0x0a0a, 0x1301, 0xc02f});
    body.insert(body.end(), {1, 0});

    std::vector<std::uint8_t> exts;
    put16(exts, {0x1a1a, 0, 0x0000, 16, 14});
    const auto name_type_offset = exts.size();
    exts.push_back(0);
    put16(exts, {11});
    put_str(exts, "example.com");
    put16(exts, {0x000a, 8, 6, 0x2a2a, 29, 23, 0x000b, 2});
    exts.insert(exts.end(), {1, 0});
    put16(exts, {0x000d, 6, 4, 0x0403, 0x0804, 0x0010, 14, 12});
    exts.push_back(2);
    const auto alpn_offset = exts.size();
    put_str(exts, "h2");
    exts.push_back(8);
    put_str(exts, "http/1.1");
    put16(exts, {0x002b, 7});
    exts.push_back(6);
    put16(exts, {0x3a3a, 0x0304, 0x0303});

    put16(body, {static_cast<std::uint16_t>(exts.size())});
    body.insert(body.end(), exts.begin(), exts.end());

    std::vector<std::byte> msg{std::byte{0x01}, static_cast<std::byte>((body.size() >> 16U) & 0xffU), static_cast<std::byte>((body.size() >> 8U) & 0xffU), static_cast<std::byte>(body.size() & 0xffU)};
    for (const auto b : body) {
        msg.push_back(static_cast<std::byte>(b));
    }

    const auto parsed = ruvia::parse_tls_client_hello(msg);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->legacy_version() == 0x0303U && parsed->version() == 0x0304U && parsed->server_name() == "example.com");
    EXPECT_EQ(parsed->ja3_raw(), "771,4865-49199,0-10-11-13-16-43,29-23,0");
    EXPECT_EQ(parsed->ja3(), "97737df38853b88c4324af06e211c4a1");

    const auto tcp_ja4 = parsed->ja4(ruvia::connection_carrier::tcp), quic_ja4 = parsed->ja4(ruvia::connection_carrier::quic);
    EXPECT_TRUE(tcp_ja4 == "t13d0206h2_c1929292aa6b_fb71836bce29" && quic_ja4 == "q13d0206h2_c1929292aa6b_fb71836bce29" && parsed->fingerprints(ruvia::connection_carrier::tcp).ja4_ == tcp_ja4);
    const auto comp = ruvia::compute_tls_client_hello_fingerprints(msg, ruvia::connection_carrier::quic);
    ASSERT_TRUE(comp.has_value() && comp->ja4_ == quic_ja4);
    EXPECT_EQ(parsed->peetprint(), "772-771|4865-49199|0-10-11-13-16-43|29-23|0|h2-http/1.1|1027-2052");
    EXPECT_EQ(parsed->peetprint_hash(), "b308f5858ccef86e46e03d24b7489aaa");

    const auto extension_start = msg.size() - exts.size();
    msg[extension_start + alpn_offset] = std::byte{0xab};
    msg[extension_start + alpn_offset + 1] = std::byte{0xcd};
    const auto opaque = ruvia::compute_tls_client_hello_fingerprints(msg);
    ASSERT_TRUE(opaque);
    EXPECT_EQ(opaque->ja4_, "t13d0206ad_c1929292aa6b_fb71836bce29");

    // An unrecognized name type leaves the host empty but SNI is present.
    msg[extension_start + name_type_offset] = std::byte{1};
    const auto unknown_name = ruvia::parse_tls_client_hello(msg);
    ASSERT_TRUE(unknown_name);
    EXPECT_TRUE(unknown_name->server_name().empty());
    EXPECT_EQ(unknown_name->ja4(), opaque->ja4_);
}
