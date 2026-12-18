#include "ruvia/proxy_protocol.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

namespace {

using namespace ruvia;
using pp_ver = proxy_protocol_version;
using pp_cmd = proxy_protocol_command;
using pp_tr = proxy_protocol_transport;
using pp_err = proxy_protocol_parse_error;

constexpr std::string_view v1_tcp4 = "PROXY TCP4 192.168.0.1 192.168.0.11 56324 443\r\n";
constexpr std::string_view http_line = "GET / HTTP/1.1\r\n";

struct expected_tlv final {
    std::uint8_t type_;
    std::string_view value_;
};

std::span<const std::byte> wire(std::string_view text) {
    return std::as_bytes(std::span<const char>(text.data(), text.size()));
}
std::string text(std::span<const std::byte> bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}
ip_endpoint ep(std::string_view literal, std::uint16_t port) {
    return ip_endpoint(ip_address::try_parse(literal).value(), port);
}
std::string addr_bytes(std::string_view literal) {
    const auto addr = ip_address::try_parse(literal).value();
    const auto bytes = addr.bytes();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}
std::string be16(std::uint16_t value) {
    return {static_cast<char>(value >> 8), static_cast<char>(value & 0xFF)};
}
std::string v2_hdr(std::uint8_t ver_cmd, std::uint8_t fam_proto, std::string_view block) {
    return std::string("\r\n\r\n\0\r\nQUIT\n", 12) + static_cast<char>(ver_cmd) + static_cast<char>(fam_proto) + be16(static_cast<std::uint16_t>(block.size())) + std::string(block);
}
std::string tlv(std::uint8_t type, std::string_view value) {
    return std::string(1, static_cast<char>(type)) + be16(static_cast<std::uint16_t>(value.size())) + std::string(value);
}
std::string inet_block() {
    return addr_bytes("192.168.0.1") + addr_bytes("10.0.0.2") + be16(56324) + be16(443);
}
std::string inet6_block() {
    return addr_bytes("2001:db8::1") + addr_bytes("2001:db8::2") + be16(1234) + be16(80);
}
std::string v2_inet_with_tlvs() {
    return v2_hdr(0x21, 0x11, inet_block() + tlv(0xE0, "") + tlv(0x02, "example.com") + tlv(0x01, "h2"));
}

void expect_header(const proxy_protocol_header& h, pp_ver v, pp_cmd c, pp_tr t, std::optional<ip_endpoint> src, std::optional<ip_endpoint> dst, std::initializer_list<expected_tlv> tlvs = {}) {
    EXPECT_TRUE(h.version() == v && h.command() == c && h.transport() == t && h.source() == src && h.destination() == dst);
    ASSERT_EQ(h.tlvs().size(), tlvs.size());
    std::size_t i = 0;
    for (const auto& [type, value] : tlvs) {
        EXPECT_TRUE(h.tlvs()[i].type_ == type && text(h.tlvs()[i].value_) == value);
        ++i;
    }
}
void expect_v1_tcp4(const proxy_protocol_header& h) {
    expect_header(h, pp_ver::v1, pp_cmd::proxy, pp_tr::stream, ep("192.168.0.1", 56324), ep("192.168.0.11", 443));
}
void expect_v2_inet_with_tlvs(const proxy_protocol_header& h) {
    expect_header(h, pp_ver::v2, pp_cmd::proxy, pp_tr::stream, ep("192.168.0.1", 56324), ep("10.0.0.2", 443), {{0xE0, ""}, {0x02, "example.com"}, {0x01, "h2"}});
}

const proxy_protocol_header& parse_whole(proxy_protocol_parser& parser, std::string_view input) {
    const auto result = parser.parse(wire(input));
    EXPECT_TRUE(result.holds<decode_complete>() && result.consumed_bytes() == input.size() && parser.state() == codec_state::finished);
    return parser.header();
}

void expect_chunks_rejected(std::initializer_list<std::string_view> chunks, pp_err error, proxy_protocol_parser_options options = {}) {
    proxy_protocol_parser parser(options);
    std::size_t index = 0;
    for (const auto chunk : chunks) {
        const auto res = parser.parse(wire(chunk));
        if (++index < chunks.size()) {
            EXPECT_TRUE(res.holds<decode_need_input>() && res.consumed_bytes() == chunk.size());
            continue;
        }
        const auto* fail = res.get_if<proxy_protocol_parse_failure>();
        ASSERT_TRUE(fail != nullptr && fail->error() == error && res.consumed_bytes() == 0U);
    }
    EXPECT_EQ(parser.state(), codec_state::failed);
}

void expect_all_rejected(pp_err error, std::initializer_list<std::string_view> inputs, proxy_protocol_parser_options options = {}) {
    for (const auto input : inputs) {
        SCOPED_TRACE(std::string(input));
        expect_chunks_rejected({input}, error, options);
    }
}

template <typename check_type>
void expect_splits(std::string_view input, check_type check, bool also_bytewise = false) {
    const std::string packet = std::string(input) + std::string(http_line);
    const std::string_view stream(packet);
    for (std::size_t split = 0; split <= input.size(); ++split) {
        proxy_protocol_parser parser;
        const auto first = parser.parse(wire(input.substr(0, split)));
        ASSERT_EQ(first.consumed_bytes(), split);
        if (split < input.size()) {
            ASSERT_TRUE(first.holds<decode_need_input>());
            const auto tail = stream.substr(split);
            const auto second = parser.parse(wire(tail));
            ASSERT_TRUE(second.holds<decode_complete>() && second.consumed_bytes() == input.size() - split);
            EXPECT_EQ(tail.substr(second.consumed_bytes()), http_line);
        } else {
            EXPECT_TRUE(first.holds<decode_complete>());
        }
        ASSERT_EQ(parser.state(), codec_state::finished);
        check(parser.header());
    }
    if (also_bytewise) {
        proxy_protocol_parser parser;
        for (std::size_t i = 0; i < input.size(); ++i) {
            const auto res = parser.parse(wire(input.substr(i, 1)));
            EXPECT_TRUE(res.consumed_bytes() == 1U && res.holds<decode_complete>() == (i + 1 == input.size()));
        }
        ASSERT_EQ(parser.state(), codec_state::finished);
        check(parser.header());
    }
}

}  // namespace

TEST(Ruvia, proxy_protocol_v1_valid_headers_and_splits) {
    expect_splits(v1_tcp4, expect_v1_tcp4, true);

    proxy_protocol_parser parser;
    expect_header(parse_whole(parser, "PROXY TCP4 192.168.0.1 192.168.0.11 0 0\r\n"), pp_ver::v1, pp_cmd::proxy, pp_tr::stream, ep("192.168.0.1", 0), ep("192.168.0.11", 0));
    parser.reset();
    expect_header(parse_whole(parser, "PROXY TCP6 2001:db8::1 ::ffff:192.0.2.1 0 65535\r\n"), pp_ver::v1, pp_cmd::proxy, pp_tr::stream, ep("2001:db8::1", 0), ep("::ffff:192.0.2.1", 65535));

    expect_splits("PROXY TCP6 2001:0DB8:0001:0002:0003:0004:0005:0006 2001:0DB8:0007:0008:0009:000A:000B:000C 52345 12345\r\n", [](const proxy_protocol_header& h) {
        expect_header(h, pp_ver::v1, pp_cmd::proxy, pp_tr::stream, ep("2001:db8:1:2:3:4:5:6", 52345), ep("2001:db8:7:8:9:a:b:c", 12345));
    });
    for (const std::string_view input : {std::string_view("PROXY UNKNOWN\r\n"), std::string_view("PROXY UNKNOWN ffff::1 ffff::2 65535 65535\r\n"), std::string_view("PROXY UNKNOWN anything \x01 goes\r\n")}) {
        proxy_protocol_parser unknown;
        expect_header(parse_whole(unknown, input), pp_ver::v1, pp_cmd::proxy, pp_tr::unspecified, std::nullopt, std::nullopt);
    }
}

TEST(Ruvia, proxy_protocol_v2_valid_headers_tlvs_and_splits) {
    expect_splits(v2_hdr(0x21, 0x11, inet_block()), [](const proxy_protocol_header& h) {
        expect_header(h, pp_ver::v2, pp_cmd::proxy, pp_tr::stream, ep("192.168.0.1", 56324), ep("10.0.0.2", 443));
    });
    expect_splits(v2_inet_with_tlvs(), expect_v2_inet_with_tlvs, true);

    // IPv6 datagram preserves trailing application payload and exposes raw CRC32C TLV.
    {
        proxy_protocol_parser parser;
        const auto hdr = v2_hdr(0x21, 0x22, inet6_block() + tlv(0x03, std::string_view("\x04\x16\x17\xF0", 4)));
        const auto packet = hdr + "hello";
        const auto res = parser.parse(wire(packet));
        ASSERT_TRUE(res.holds<decode_complete>() && res.consumed_bytes() == hdr.size() && std::string_view(packet).substr(res.consumed_bytes()) == "hello");
        expect_header(parser.header(), pp_ver::v2, pp_cmd::proxy, pp_tr::datagram, ep("2001:db8::1", 1234), ep("2001:db8::2", 80), {{0x03, std::string_view("\x04\x16\x17\xF0", 4)}});
    }

    // IPv6 stream with wide (>255B) TLV across all split points.
    const std::string wide_meta = std::string(256, '\0') + "metadata";
    const auto wide_v2 = v2_hdr(0x21, 0x21, addr_bytes("2001:db8:fedc:ba98::1234") + addr_bytes("2001:db8::2") + be16(65535) + be16(443) + tlv(0xE0, wide_meta) + tlv(0x01, "http/1.1"));
    expect_splits(wide_v2, [&wide_meta](const proxy_protocol_header& h) {
        expect_header(h, pp_ver::v2, pp_cmd::proxy, pp_tr::stream, ep("2001:db8:fedc:ba98::1234", 65535), ep("2001:db8::2", 443), {{0xE0, wide_meta}, {0x01, "http/1.1"}});
    });

    // LOCAL skips opaque block; AF_UNIX preserves TLVs; UNSPEC omits IP endpoints.
    const auto expect_local = [](const proxy_protocol_header& h) {
        expect_header(h, pp_ver::v2, pp_cmd::local, pp_tr::unspecified, std::nullopt, std::nullopt);
    };
    for (const auto& frame : {v2_hdr(0x20, 0x00, ""), v2_hdr(0x20, 0x00, tlv(0x04, std::string(16, '\0'))), v2_hdr(0x20, 0x11, inet_block() + tlv(0x04, ""))}) {
        expect_splits(frame, expect_local);
    }
    std::string unix_src("/run/proxy-client.sock"), unix_dst("/run/proxy-server.sock");
    unix_src.resize(108, '\0');
    unix_dst.resize(108, '\0');
    constexpr std::string_view cid = "550e8400-e29b-41d4-a716-446655440000";
    expect_splits(v2_hdr(0x21, 0x31, unix_src + unix_dst + tlv(0x02, "example.com") + tlv(0x05, cid)), [cid](const proxy_protocol_header& h) {
        expect_header(h, pp_ver::v2, pp_cmd::proxy, pp_tr::stream, std::nullopt, std::nullopt, {{0x02, "example.com"}, {0x05, cid}});
    });
    proxy_protocol_parser unspec;
    expect_header(parse_whole(unspec, v2_hdr(0x21, 0x00, "opaque")), pp_ver::v2, pp_cmd::proxy, pp_tr::unspecified, std::nullopt, std::nullopt);
    unspec.reset();
    expect_header(parse_whole(unspec, v2_hdr(0x21, 0x10, inet_block() + tlv(0x02, "a"))), pp_ver::v2, pp_cmd::proxy, pp_tr::unspecified, std::nullopt, std::nullopt, {{0x02, "a"}});
}

TEST(Ruvia, proxy_protocol_rejects_invalid_signatures_and_v1_malformed_inputs) {
    for (const std::string_view prefix : {std::string_view("PROX"), std::string_view("\r\n\r\n\0\r\nQ", 8)}) {
        proxy_protocol_parser parser;
        const auto res = parser.parse(wire(prefix));
        EXPECT_TRUE(res.holds<decode_need_input>() && res.consumed_bytes() == prefix.size() && parser.state() == codec_state::active);
    }
    constexpr std::string_view pre = "PROXY UNKNOWN ";
    const auto longest = std::string(pre) + std::string(107 - pre.size() - 2, 'a') + "\r\n";
    ASSERT_EQ(longest.size(), 107U);
    proxy_protocol_parser max_v1;
    EXPECT_EQ(parse_whole(max_v1, longest).transport(), pp_tr::unspecified);

    expect_all_rejected(pp_err::invalid_signature, {"G", std::string_view("\0", 1), "PROXX", "proxy ", std::string_view("\r\n\r\n\x01", 5), std::string_view("\r\n\r\n\0\r\nQUIT\r", 12), http_line});
    const auto over108 = std::string(pre) + std::string(107 - pre.size() - 1, 'a') + "\r\n";
    const auto no_crlf = std::string(pre) + std::string(107 - pre.size(), 'a');
    const auto trailing_cr = std::string(pre) + std::string(107 - pre.size() - 1, 'a') + "\r";
    expect_all_rejected(pp_err::v1_line_too_long, {over108, no_crlf, trailing_cr});
    expect_all_rejected(pp_err::v1_invalid_port, {"PROXY TCP4 192.168.0.1 192.168.0.11 65536 443\r\n", "PROXY TCP4 192.168.0.1 192.168.0.11 123456 443\r\n", "PROXY TCP4 192.168.0.1 192.168.0.11 -1 443\r\n", "PROXY TCP4 192.168.0.1 192.168.0.11 +1 443\r\n", "PROXY TCP4 192.168.0.1 192.168.0.11 http 443\r\n", "PROXY TCP4 192.168.0.1 192.168.0.11 56324 0x1BB\r\n", "PROXY TCP4 192.168.0.1 192.168.0.11 056324 443\r\n", "PROXY TCP4 192.168.0.1 192.168.0.11 56324 00\r\n"});
    expect_all_rejected(pp_err::v1_invalid_address, {"PROXY TCP4 2001:db8::1 192.168.0.11 1 2\r\n", "PROXY TCP6 2001:db8::1 192.168.0.11 1 2\r\n", "PROXY TCP6 fe80::1%1 2001:db8::2 1 2\r\n", "PROXY TCP6 [2001:db8::1] 2001:db8::2 1 2\r\n", "PROXY TCP4 192.168.000.1 192.168.0.11 1 2\r\n", "PROXY TCP4 192.168.0 192.168.0.11 1 2\r\n", "PROXY TCP4 256.0.0.1 192.168.0.11 1 2\r\n", "PROXY TCP4 localhost 192.168.0.11 1 2\r\n"});
    expect_all_rejected(pp_err::v1_invalid_line_ending, {"PROXY TCP4 192.168.0.1 192.168.0.11 56324 443\n", "PROXY UNKNOWN\n", "PROXY TCP4 192.168.0.1 192.168.0.11 56324 443\rX", "PROXY UNKNOWN\r\r\n"});
    expect_chunks_rejected({"PROXY TCP4 192.168.0.1 192.168.0.11 56324 443\r", "X"}, pp_err::v1_invalid_line_ending);
    expect_all_rejected(pp_err::v1_invalid_fields, {"PROXY TCP4 192.168.0.1 192.168.0.11 56324\r\n", "PROXY TCP4  192.168.0.1 192.168.0.11 56324 443\r\n", "PROXY TCP4 192.168.0.1  192.168.0.11 56324 443\r\n", "PROXY TCP4 192.168.0.1 192.168.0.11 56324 443 \r\n", "PROXY TCP4 192.168.0.1 192.168.0.11 56324 443 1\r\n"});
    expect_all_rejected(pp_err::v1_unsupported_protocol, {"PROXY TCP5 192.168.0.1 192.168.0.11 56324 443\r\n", "PROXY tcp4 192.168.0.1 192.168.0.11 56324 443\r\n", "PROXY TCP4\r\n", "PROXY UNKNOWNX\r\n", "PROXY \r\n"});
}

TEST(Ruvia, proxy_protocol_v2_rejects_malformed_headers_and_enforces_limits) {
    const std::string sig("\r\n\r\n\0\r\nQUIT\n", 12);
    expect_all_rejected(pp_err::v2_unsupported_version, {sig + "\x11", sig + "\x31"});
    expect_all_rejected(pp_err::v2_unassigned_command, {sig + "\x22", sig + "\x2F"});
    expect_all_rejected(pp_err::v2_unassigned_address_family, {sig + "\x21\x41", sig + "\x21\xF1"});
    expect_all_rejected(pp_err::v2_unassigned_transport, {sig + "\x21\x13", sig + "\x20\x0F"});
    expect_all_rejected(pp_err::v2_short_address_block, {v2_hdr(0x21, 0x11, inet_block().substr(0, 11)).substr(0, 16), v2_hdr(0x21, 0x21, inet6_block().substr(0, 35)).substr(0, 16), v2_hdr(0x21, 0x31, std::string(215, '\0')).substr(0, 16), v2_hdr(0x21, 0x12, "")});
    expect_all_rejected(pp_err::v2_tlv_overrun, {v2_hdr(0x21, 0x11, inet_block() + std::string("\x01\x00\x05\x61\x62", 5)), v2_hdr(0x21, 0x11, inet_block() + std::string("\x01\x00", 2)), v2_hdr(0x21, 0x11, inet_block() + tlv(0x01, "h2") + std::string("\x02", 1))});
    expect_all_rejected(pp_err::v2_header_too_large, {v2_hdr(0x20, 0x00, std::string(0xFFFF, 'x')).substr(0, 16)});

    EXPECT_THROW((void)proxy_protocol_parser({.max_v2_header_bytes_ = 51}), std::invalid_argument);
    EXPECT_EQ(proxy_protocol_parser({.max_v2_header_bytes_ = 52}).state(), codec_state::active);
    const proxy_protocol_parser_options limited{.max_v2_header_bytes_ = 64};
    expect_all_rejected(pp_err::v2_header_too_large, {v2_hdr(0x21, 0x11, inet_block() + std::string(37, 'x')).substr(0, 16)}, limited);
    proxy_protocol_parser parser(limited);
    const auto at_limit = v2_hdr(0x21, 0x11, inet_block() + tlv(0xE0, std::string(33, 'x')));
    ASSERT_EQ(at_limit.size(), 64U);
    const auto& hdr = parse_whole(parser, at_limit);
    ASSERT_TRUE(hdr.tlvs().size() == 1U && hdr.tlvs()[0].value_.size() == 33U);
}

TEST(Ruvia, proxy_protocol_lifecycle_errors_reset_and_moves) {
    proxy_protocol_parser parser;
    EXPECT_THROW((void)parser.header(), std::logic_error);
    const auto v2 = v2_inet_with_tlvs();
    expect_v2_inet_with_tlvs(parse_whole(parser, v2));
    EXPECT_THROW((void)parser.parse(wire(http_line)), std::logic_error);
    EXPECT_THROW((void)parser.parse({}), std::logic_error);

    // Reset recovers from finished, failed, and partial states.
    parser.reset();
    EXPECT_EQ(parser.state(), codec_state::active);
    const auto rejected = parser.parse(wire("PROXY TCP4 1.2.3.4\n"));
    ASSERT_TRUE(rejected.holds<proxy_protocol_parse_failure>() && rejected.get_if<proxy_protocol_parse_failure>()->error() == pp_err::v1_invalid_line_ending && parser.state() == codec_state::failed);
    EXPECT_THROW((void)parser.parse(wire(v1_tcp4)), std::logic_error);
    EXPECT_THROW((void)parser.header(), std::logic_error);
    parser.reset();
    (void)parser.parse(wire(v2.substr(0, 20)));
    parser.reset();
    expect_v1_tcp4(parse_whole(parser, v1_tcp4));

    // Move preserves finished TLV views and partial progress; moved-from source requires reset().
    auto owned = v2;
    parser.reset();
    (void)parse_whole(parser, owned);
    const auto tlvs = parser.header().tlvs();
    owned.assign(owned.size(), 'x');
    const proxy_protocol_parser moved_done(std::move(parser));
    EXPECT_TRUE(moved_done.state() == codec_state::finished && moved_done.header().tlvs().data() == tlvs.data());
    expect_v2_inet_with_tlvs(moved_done.header());
    EXPECT_EQ(parser.state(), codec_state::failed);
    EXPECT_THROW((void)parser.header(), std::logic_error);
    parser.reset();
    expect_v2_inet_with_tlvs(moved_done.header());
    expect_v1_tcp4(parse_whole(parser, v1_tcp4));

    parser.reset();
    const auto bytes = wire(v2);
    ASSERT_TRUE(parser.parse(bytes.first(20)).holds<decode_need_input>());
    proxy_protocol_parser moved_partial(std::move(parser));
    ASSERT_TRUE(moved_partial.parse(bytes.subspan(20)).holds<decode_complete>());
    expect_v2_inet_with_tlvs(moved_partial.header());
    ASSERT_EQ(parser.state(), codec_state::failed);
    EXPECT_THROW((void)parser.parse(wire(v1_tcp4)), std::logic_error);
    parser.reset();
    expect_v1_tcp4(parse_whole(parser, v1_tcp4));
}
