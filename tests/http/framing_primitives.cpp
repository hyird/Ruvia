#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/fixed_string.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_alt_svc.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_range.h"
#include "ruvia/http_response.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/quic_varint.h"
#include "ruvia/utf8.h"
#include "ruvia/websocket_frame.h"

#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif

#if defined(RUVIA_ENABLE_HTTP3)
#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#endif

static_assert(ruvia::parse_integer<std::int64_t>("-9223372036854775808") == (std::numeric_limits<std::int64_t>::min)() && ruvia::parse_integer<std::uint64_t>("18446744073709551615") == (std::numeric_limits<std::uint64_t>::max)());
static_assert(!ruvia::parse_integer<std::int64_t>("-9223372036854775809") && !ruvia::parse_integer<std::uint64_t>("18446744073709551616") && ruvia::parse_integer<std::int8_t>("-00128") == -128 && !ruvia::parse_integer<std::int8_t>("128"));
static_assert(ruvia::parse_integer<int>("-0") == 0 && !ruvia::parse_integer<unsigned>("-0") && !ruvia::parse_integer<int>(std::string_view{}) && !ruvia::parse_integer<int>("-") && !ruvia::parse_integer<int>("+1") && !ruvia::parse_integer<int>(" 1") && !ruvia::parse_integer<int>(std::string_view("1\0", 2)));
static_assert(std::is_constructible_v<ruvia::borrowed_span<const int>, std::vector<int>&> && std::is_constructible_v<ruvia::borrowed_span<const int>, const std::vector<int>&> && std::is_constructible_v<ruvia::borrowed_span<const int>, std::span<const int>> && std::is_constructible_v<ruvia::borrowed_span<const int>, std::span<int>>);
static_assert(!std::is_constructible_v<ruvia::borrowed_span<const int>, std::vector<int>> && !std::is_constructible_v<ruvia::borrowed_span<const int>, const std::vector<int>> && !std::is_constructible_v<ruvia::borrowed_span<const int>, std::initializer_list<int>>);

namespace {

template <typename S>
concept fixed_string_allows_rvalue_access = requires(S v) { std::move(v).view(); } || requires(S v) { std::move(v).data(); } || requires(S v) { static_cast<std::string_view>(std::move(v)); };
static_assert(ruvia::fixed_string{""}.empty() && ruvia::fixed_string{"alpha"}.size() == 5 && ruvia::fixed_string{"alpha"} == ruvia::fixed_string{"alpha"} && ruvia::fixed_string{"alpha"} != ruvia::fixed_string{"beta"} && !fixed_string_allows_rvalue_access<ruvia::fixed_string<6>>);

struct overloaded_field_predicate final {
    template <typename T>
    bool operator()(T&) & {
        throw std::runtime_error("mutable member");
    }
    template <typename T>
    bool operator()(const T&) & noexcept {
        return true;
    }
};
template <bool can_throw>
struct field_predicate_result final {
    bool accepted_;
    explicit operator bool() const noexcept(!can_throw) {
        if constexpr (can_throw) {
            throw std::runtime_error("predicate conversion");
        } else {
            return accepted_;
        }
    }
    bool operator!() const = delete;
    friend bool operator&&(bool, field_predicate_result) = delete;
};

struct outbound_unrelated_take_string final {
    [[nodiscard]] std::string take_string() &&;
};
struct outbound_unrelated_take_bytes final {
    [[nodiscard]] std::vector<std::byte> take_bytes() &&;
};
struct outbound_view_take_string final {
    std::string value_;
    operator std::string_view() const& noexcept {
        return value_;
    }
    operator std::string_view() const&& = delete;
    [[nodiscard]] std::string take_string() && noexcept {
        return std::move(value_);
    }
};
struct outbound_throwing_string_source final {
    operator std::string_view() const& noexcept {
        return "body";
    }
    [[nodiscard]] std::string_view take_text() && noexcept {
        return "body";
    }
    [[nodiscard]] std::string take_string() && {
        throw std::runtime_error("body extraction failed");
    }
};
struct outbound_view_take_bytes final {
    std::vector<std::byte> value_;
    operator ruvia::byte_view() const& noexcept {
        return value_;
    }
    operator ruvia::byte_view() const&& = delete;
    [[nodiscard]] std::vector<std::byte> take_bytes() && noexcept {
        return std::move(value_);
    }
};

}  // namespace

TEST(RuviaHttpPrimitives, field_predicates_and_borrowed_view_primitives) {
    constexpr auto role = ruvia::http_field_list_role::recipient;
    ruvia::http_upgrade_protocols protocols;
    overloaded_field_predicate overloaded;
    const auto throwing = [](auto&) noexcept {
        return field_predicate_result<true>{false};
    };
    const auto match = [](std::string_view& m) noexcept {
        return field_predicate_result<false>{m == "h2"};
    };
    const auto reject = [](ruvia::http_upgrade_protocol&) noexcept {
        return field_predicate_result<false>{false};
    };
    constexpr std::string_view field = "h2";
    static_assert(!noexcept(ruvia::http_find_header_token(field, overloaded)) && !noexcept(protocols.parse_field(field, role, overloaded)) && !noexcept(ruvia::http_find_header_token(field, throwing)) && !noexcept(protocols.parse_field(field, role, throwing)) && noexcept(ruvia::http_find_header_token(field, match)) && noexcept(protocols.parse_field(field, role, reject)));
    EXPECT_THROW((void)ruvia::http_find_header_token("h2", overloaded), std::runtime_error);
    EXPECT_THROW((void)protocols.parse_field("h2", role, overloaded), std::runtime_error);
    EXPECT_THROW((void)ruvia::http_find_header_token("h2", throwing), std::runtime_error);
    EXPECT_THROW((void)protocols.parse_field("h2", role, throwing), std::runtime_error);
    EXPECT_TRUE(!protocols.has_field() && ruvia::http_find_header_token("foo, h2", match) == "h2" && protocols.parse_field("h2", role, reject) == ruvia::http_field_list_parse_status::rejected);

    constexpr ruvia::http1_chunk_header prefix(0x10), constant_copy = prefix;
    static_assert(constant_copy.view() == "10\r\n");
    auto copy = ruvia::http1_chunk_header(0x2f);
    ruvia::http1_chunk_header assigned(0xabc);
    assigned = copy;
    copy = ruvia::http1_chunk_header(0);
    EXPECT_TRUE(assigned.view() == "2f\r\n" && copy.view() == "0\r\n");

    struct traits final : std::char_traits<char> {};
    using custom_str = std::basic_string<char, traits>;
    static_assert(!std::is_constructible_v<ruvia::borrowed_text, custom_str&&> && !std::is_assignable_v<ruvia::borrowed_text&, custom_str&&>);
    const custom_str first("a\0b", 3), second("a\0c", 3);
    ruvia::borrowed_text text(first);
    EXPECT_TRUE(text.view() == std::string_view("a\0b", 3) && text.data() == first.data() && text == first && !(text == second));
    text = second;
    EXPECT_TRUE(text.data() == second.data() && second == text && !(first == text));

    static constexpr char literal[] = "a\0b";
    constexpr ruvia::static_text st{literal};
    const auto chars = ruvia::as_chars(st.bytes());
    std::vector<int> values{10, 20, 30};
    const std::array<int, 2> fixed_values{40, 50};
    ruvia::borrowed_span<const int> span_ref(values);
    EXPECT_TRUE(chars.data() == literal && chars == std::string_view(literal, sizeof(literal) - 1) && ruvia::static_text{}.bytes().empty() && span_ref.size() == 3U && span_ref.view()[1] == 20);
    span_ref = std::span<int>(values);
    EXPECT_EQ(span_ref.data(), values.data());
    span_ref = fixed_values;
    EXPECT_TRUE(span_ref.size() == 2U && span_ref[0] == 40);
}

TEST(RuviaHttpPrimitives, quic_varint_and_websocket_frame_primitives) {
    constexpr std::array<std::pair<std::uint64_t, std::size_t>, 8> cases{{{0ULL, 1}, {63ULL, 1}, {64ULL, 2}, {16383ULL, 2}, {16384ULL, 4}, {(1ULL << 30) - 1, 4}, {1ULL << 30, 8}, {ruvia::quic_varint_max, 8}}};
    std::array<std::byte, 8> buf{};
    for (const auto& [val, len] : cases) {
        EXPECT_EQ(ruvia::quic_varint_size(val), len);
        for (std::size_t s = 0; s < len; ++s) {
            EXPECT_EQ(ruvia::encode_quic_varint(std::span<std::byte>(buf).first(s), val).error(), ruvia::quic_varint_error::output_too_small);
        }
        const auto enc = ruvia::encode_quic_varint(buf, val);
        ASSERT_TRUE(enc.has_value() && *enc == len);
        for (std::size_t t = 0; t < len; ++t) {
            EXPECT_FALSE(ruvia::decode_quic_varint(std::span<const std::byte>(buf).first(t)).has_value());
        }
        const auto dec = ruvia::decode_quic_varint(std::span<const std::byte>(buf).first(len));
        ASSERT_TRUE(dec.has_value() && dec->value_ == val && dec->encoded_bytes_ == len);
    }
    EXPECT_EQ(ruvia::encode_quic_varint(buf, ruvia::quic_varint_max + 1).error(), ruvia::quic_varint_error::value_out_of_range);

    std::array<std::byte, ruvia::websocket_max_frame_header_bytes> hdr{};
    constexpr auto binary = static_cast<std::uint8_t>(ruvia::websocket_frame_kind::binary);
    constexpr auto ping = static_cast<std::uint8_t>(ruvia::websocket_frame_kind::ping);
    if constexpr (std::numeric_limits<std::size_t>::digits >= 64) {
        constexpr auto too_large = std::uint64_t{1} << 63;
        ASSERT_EQ(ruvia::encode_websocket_frame_header(hdr, binary, too_large - 1, {}), 10U);
        EXPECT_EQ(hdr[2], std::byte{0x7f});
        const auto before = hdr;
        EXPECT_EQ(ruvia::encode_websocket_frame_header(hdr, binary, too_large, {}), 0U);
        EXPECT_EQ(hdr, before);
    }
    EXPECT_EQ(ruvia::encode_websocket_frame_header(hdr, ping, 125, {}), 2U);
    EXPECT_EQ(ruvia::encode_websocket_frame_header(hdr, ping, 126, {}), 0U);
    EXPECT_EQ(ruvia::encode_websocket_frame_header(hdr, ping, 0, {.final_ = false}), 0U);
    EXPECT_EQ(ruvia::encode_websocket_frame_header(hdr, ping, 0, {.rsv1_ = true}), 0U);
    EXPECT_EQ(ruvia::encode_websocket_frame_header(hdr, 0, 1, {.rsv1_ = true}), 0U);
    EXPECT_EQ(ruvia::encode_websocket_frame_header(hdr, 0x3, 1, {}), 0U);
    const std::string payload = "hello-masked-websocket-frame-payload-exceeding-16-bytes!";
    const std::array<std::byte, 4> mask{std::byte{0x12}, std::byte{0x34}, std::byte{0x56}, std::byte{0x78}};
    const auto hlen = ruvia::encode_websocket_frame_header(hdr, static_cast<std::uint8_t>(ruvia::websocket_frame_kind::text), payload.size(), {.final_ = true, .rsv1_ = false, .masking_ = ruvia::websocket_frame_masking::masked});
    ASSERT_TRUE(hlen == 2U && hdr[0] == std::byte{0x81} && hdr[1] == static_cast<std::byte>(0x80U | payload.size()));
    std::vector<std::byte> masked(ruvia::as_bytes(payload).begin(), ruvia::as_bytes(payload).end());
    ruvia::mask_websocket_payload(masked, mask);
    ruvia::http_io_buffer wire;
    wire.append(ruvia::byte_view(hdr).first(hlen));
    wire.append(ruvia::byte_view(mask));
    wire.append(ruvia::byte_view(masked));
    std::size_t pending = 0;
    const auto parsed = ruvia::websocket_try_read_frame(wire, pending, ruvia::protocol_byte_limit::limited(1024), {.permessage_deflate_ = false, .masking_ = ruvia::websocket_frame_masking::masked});
    const auto* frame = parsed.get_if<ruvia::websocket_frame_view>();
    ASSERT_TRUE(frame != nullptr && frame->kind() == ruvia::websocket_frame_kind::text && frame->final() && !frame->compressed() && frame->text() == payload && parsed.consumed_bytes() == wire.size());
    ruvia::consume_websocket_read_frame(wire, pending);
    // The key can be a view into the payload. Every byte, including the
    // final incomplete word, must use the original key at the same phase.
    for (const auto length : {11U, 31U, 255U, 256U, 257U, 1055U, 4093U}) {
        std::vector<std::byte> packet(length + 1);
        for (std::size_t i = 0; i < packet.size(); ++i) {
            packet[i] = static_cast<std::byte>((i * 37 + 11) & 0xffU);
        }
        auto expected = packet;
        for (std::size_t i = 0; i < length; ++i) {
            expected[i + 1] ^= packet[1 + i % 4];
        }
        auto bytes = std::span(packet).subspan(1);
        ruvia::mask_websocket_payload(bytes, bytes.first<4>());
        EXPECT_EQ(packet, expected) << length;
    }
    const auto close_ok = ruvia::encode_websocket_close_payload(ruvia::websocket_close_code{1000}, "normal");
    EXPECT_TRUE(wire.empty() && close_ok.has_value() && !ruvia::websocket_close_payload_failure(close_ok->bytes()).has_value());
}

TEST(RuviaHttpPrimitives, http_framing_syntax_connect_and_alt_svc_primitives) {
    std::string chunk_wire;
    ruvia::append_http1_chunk(chunk_wire, std::string_view("hello "));
    ruvia::append_http1_chunk(chunk_wire, ruvia::as_bytes("world"));
    ruvia::append_http1_chunk(chunk_wire, std::string_view{});  // Empty chunk is a no-op.
    const std::array<ruvia::http_header_view, 1> raw_trailers{{{"x-checksum", "abc123"}}};
    ruvia::append_http1_final_chunk(chunk_wire, ruvia::validate_http_response_trailers(raw_trailers));
    EXPECT_EQ(chunk_wire, "6\r\nhello \r\n5\r\nworld\r\n0\r\nx-checksum: abc123\r\n\r\n");

    EXPECT_EQ(ruvia::parse_http_content_length("18446744073709551615 \t, \t018446744073709551615"), (std::numeric_limits<std::uint64_t>::max)());
    for (const std::string_view bad : {"18446744073709551615, 18446744073709551616", "5, \"5\"", ""}) {
        EXPECT_EQ(ruvia::parse_http_content_length(bad), std::nullopt);
    }
    constexpr std::string_view quoted = "\"a\\\t\\ \\x\\\x80\"; mode=fast";
    ruvia::http_quoted_string_cursor qcur(quoted);
    std::string decoded;
    for (unsigned char b = 0; qcur.next(b);) {
        decoded.push_back(static_cast<char>(b));
    }
    const auto prio = ruvia::parse_http_priority(R"sf(u=1, title=%"Caf%c3%a9, %2210%25 off%22";style=short, i=?0)sf");
    const std::array<std::string_view, 1> origins{"https://api.example.com"};
    std::array<std::byte, 64> adv_buf{};
    const auto adv_len = ruvia::encode_http_origin_payload(adv_buf, origins);
    ASSERT_TRUE(adv_len.has_value());
    const auto adv = ruvia::decode_http_origin_advertisement(ruvia::byte_view(adv_buf).first(*adv_len));
    EXPECT_TRUE(qcur.closed() && decoded == "a\t x\x80" && quoted.substr(qcur.consumed()) == "; mode=fast" && prio.has_value() && prio->urgency_ == 1 && prio->incremental_ == false && adv.has_value() && adv->origins_.size() == 1U && adv->origins_[0] == origins[0]);

    // CONNECT & CONNECT-UDP invalid protocol version, multipart file body, and Trailer rejection.
    const auto bad_ver = static_cast<ruvia::http_protocol_version>(255);
    const std::array<ruvia::http_header_view, 3> cap_hdrs{{{"Connection", "Upgrade"}, {"Upgrade", "connect-udp"}, {"Capsule-Protocol", "?1"}}};
    EXPECT_TRUE(ruvia::validate_http_connect_udp_request(bad_ver, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = cap_hdrs}).error() == ruvia::http_connect_udp_error::invalid_request && ruvia::validate_http_connect_udp_response(bad_ver, ruvia::http_status::ok, {}).error() == ruvia::http_connect_udp_error::invalid_response && ruvia::prepare_http_connect_udp_response(ruvia::http_response{}, bad_ver).error() == ruvia::http_connect_udp_error::invalid_response);
    const auto attach_mp = [](ruvia::http_response& r) {
        r.multipart_file_body(ruvia::http_native_path_string(8, static_cast<ruvia::http_native_path_char>('f')), 10, ruvia::http_response_file_identity::unchecked(), ruvia::make_http_multipart_byte_range_plan(ruvia::resolve_http_byte_range_set("bytes=0-1,4-5", 10), 10, "text/plain", "b"));
    };
    ruvia::http_response mp_resp, trailer_resp;
    attach_mp(mp_resp);
    trailer_resp.header("Trailer", "X-Checksum");
    auto prep_101 = ruvia::prepare_http_connect_udp_response(ruvia::http_response{}, ruvia::http_protocol_version::http11);
    ASSERT_TRUE(prep_101.has_value());
    attach_mp(*prep_101);
    EXPECT_TRUE(ruvia::prepare_http1_connect_response_head(mp_resp, ruvia::http_protocol_version::http11).error() == ruvia::http_response_head_error::invalid_message && ruvia::prepare_http_connect_udp_response(std::move(mp_resp), ruvia::http_protocol_version::http11).error() == ruvia::http_connect_udp_error::invalid_response && ruvia::prepare_http1_connect_udp_response_head(*prep_101).error() == ruvia::http_response_head_error::invalid_message && ruvia::prepare_http1_connect_response_head(trailer_resp, ruvia::http_protocol_version::http11).error() == ruvia::http_response_head_error::invalid_message);

    // Alt-Svc RFC 7838 parsing, parameters, malformed skips, and clear.
    const auto absent = ruvia::parse_http_alt_svc(std::array{ruvia::http_header_view{"Content-Type", "text/plain"}});
    const auto parsed = ruvia::parse_http_alt_svc(R"(w%3Dx%3Ay#z="alt.example:443", h3="\:8443"; ma="3\600"; persist=1, h3="[::1]:443"; ext="a,b;c"; persist=2, h2=":0", bad%ZZ=":443", h3=":443"; ma=10; ma=20, h3=":9443"; ma=0)");
    constexpr std::array<std::tuple<std::string_view, std::string_view, std::uint16_t, std::uint64_t, bool>, 4> expected{{{"w%3Dx%3Ay#z", "alt.example", 443, ruvia::http_alt_svc_default_max_age, false}, {"h3", "", 8443, 3600, true}, {"h3", "[::1]", 443, ruvia::http_alt_svc_default_max_age, false}, {"h3", "", 9443, 0, false}}};
    ASSERT_TRUE(!absent.present_ && !absent.clear_ && absent.entries_.empty() && parsed.present_ && !parsed.clear_ && parsed.entries_.size() == expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto& [proto, host, port, ma, persist] = expected[i];
        const auto& a = parsed.entries_[i];
        EXPECT_TRUE(a.protocol_id_ == proto && a.host_ == host && a.port_.value() == port && a.max_age_ == ma && a.persist_ == persist);
    }
    const auto canonical = ruvia::parse_http_alt_svc(R"(p%25%2F=":443", %68%33=":1", h%2f=":2", %aF=":3", h3 =":4", h3= ":5", h3=":6"; flag, h3=":7"; ma =60, h3=":8"; x=bad value, h3=":9";, h3=":10" ; ext="x;y"; ma=60)");
    ASSERT_EQ(canonical.entries_.size(), 2U);
    EXPECT_EQ(canonical.entries_[0].protocol_id_, "p%25%2F");
    EXPECT_EQ(canonical.entries_[1].port_.value(), 10U);
    EXPECT_EQ(canonical.entries_[1].max_age_, 60U);
    const auto max_id = std::string(254, 'a') + "%FF";
    const auto bounded = ruvia::parse_http_alt_svc(max_id + R"(=":443", )" + max_id + R"(b=":444")");
    ASSERT_EQ(bounded.entries_.size(), 1U);
    EXPECT_EQ(bounded.entries_.front().protocol_id_, max_id);
    const auto cleared = ruvia::parse_http_alt_svc(R"(h3=":443", clear)"), wrong_case = ruvia::parse_http_alt_svc("CLEAR");
    const auto multi = ruvia::parse_http_alt_svc(std::array{ruvia::http_header_view{"Alt-Svc", R"(h3=":443"; ma=3600)"}, ruvia::http_header_view{"alt-svc", "clear"}});
    EXPECT_TRUE(cleared.present_ && cleared.clear_ && cleared.entries_.empty() && wrong_case.present_ && !wrong_case.clear_ && wrong_case.entries_.empty() && multi.present_ && multi.clear_ && multi.entries_.empty());
}

TEST(RuviaHttpPrimitives, advertisements_require_ascii_origins_and_skip_only_invalid_entries) {
    constexpr std::array<std::string_view, 1> invalid{"https://a{b}.test"};
    const auto error = ruvia::http_connection_advertisement_error::invalid_origin;
    EXPECT_EQ(ruvia::http_origin_payload_size(invalid, 64), tl::unexpected(error));
    EXPECT_EQ(ruvia::http2_alternative_service_payload_size(0, invalid.front(), "clear", 64), tl::unexpected(error));

    constexpr char wire[] = "\0\x11https://a{b}.test\0\x0ehttps://b.test";
    const auto bytes = ruvia::as_bytes(std::string_view(wire, sizeof(wire) - 1));
    const auto origins = ruvia::decode_http_origin_advertisement(bytes);
    ASSERT_TRUE(origins);
    EXPECT_EQ(origins->origins_, std::vector<std::string>{"https://b.test"});
    EXPECT_EQ(ruvia::decode_http2_alternative_service(0, bytes), tl::unexpected(error));
}

TEST(RuviaHttpPrimitives, alt_svc_decodes_quoted_host_and_port_before_validation) {
    constexpr std::string_view value = R"(h3="al\t%\32Eexample\:\443", h2="\[::1\]:080", x="[v\F.a:b]:9")";
    const auto alternatives = ruvia::parse_http_alt_svc(value);
    ASSERT_EQ(alternatives.entries_.size(), 3U);
    EXPECT_EQ(alternatives.entries_[0].host_, "alt%32Eexample");
    EXPECT_EQ(alternatives.entries_[0].port_.value(), 443U);
    EXPECT_EQ(alternatives.entries_[1].host_, "[::1]");
    EXPECT_EQ(alternatives.entries_[1].port_.value(), 80U);
    EXPECT_EQ(alternatives.entries_[2].host_, "[vF.a:b]");
    EXPECT_TRUE(ruvia::is_valid_http_response_field("Alt-Svc", value));

    const auto extended = R"(h3="[v1.)" + std::string(ruvia::max_http_header_bytes, 'x') + R"(\a]:443")";
    EXPECT_EQ(ruvia::http2_alternative_service_payload_size(1, {}, extended, 100000).value(), extended.size() + 2);
}

TEST(RuviaHttpPrimitives, alt_svc_quotes_span_field_lines_without_promoting_clear) {
    using ruvia::http_header_view;
    const auto parsed = ruvia::parse_http_alt_svc(std::array{
        http_header_view{"Alt-Svc", R"(h3=":443"; ext="alpha)"},
        http_header_view{"X-Trace", "other"},
        http_header_view{"alt-svc", "clear"},
        http_header_view{"Alt-Svc", ""},
        http_header_view{"ALT-SVC", R"(beta"; ma=30, h2=":8443"; ext="end\)"},
        http_header_view{"Alt-Svc", R"("; persist=1, h3=":9443"; ext="unfinished)"},
    });
    ASSERT_TRUE(parsed.present_ && !parsed.clear_);
    ASSERT_EQ(parsed.entries_.size(), 2U);
    EXPECT_EQ(parsed.entries_[0].port_.value(), 443U);
    EXPECT_EQ(parsed.entries_[0].max_age_, 30U);
    EXPECT_EQ(parsed.entries_[1].port_.value(), 8443U);
    EXPECT_TRUE(parsed.entries_[1].persist_);
    const auto cleared = ruvia::parse_http_alt_svc(std::array{http_header_view{"Alt-Svc", R"(h3=":443"; ext="alpha)"}, http_header_view{"Alt-Svc", R"(beta", clear, h2=":443")"}});
    EXPECT_TRUE(cleared.clear_ && cleared.entries_.empty());
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(RuviaHttpPrimitives, custom_http2_settings_validation_and_advertisement) {
    EXPECT_THROW((void)ruvia::http2_connection::server({.settings_ = {.max_frame_size_ = 1000}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http2_connection::server({.settings_ = {.initial_window_size_ = 0x80000000U}}), std::invalid_argument);
    auto server = ruvia::http2_connection::server({.settings_ = {.max_concurrent_streams_ = 64, .initial_window_size_ = 131072, .max_frame_size_ = 32768}, .enable_connect_protocol_ = false});
    auto client = ruvia::http2_connection::client({});
    std::string c2s, s2c;
    (void)client.drain_output_batch(65536, c2s);
    EXPECT_EQ(server.feed(ruvia::as_bytes(c2s)), ruvia::http2_feed_status::accepted);
    (void)server.drain_output_batch(65536, s2c);
    EXPECT_EQ(client.feed(ruvia::as_bytes(s2c)), ruvia::http2_feed_status::accepted);
    ASSERT_TRUE(client.peer_settings().has_value() && client.peer_settings()->max_concurrent_streams_ == 64U && client.peer_settings()->max_frame_size_ == 32768U && !client.peer_settings()->enable_connect_protocol_);
    const auto req_id = client.submit_request_head({.authority_ = "example.test"});
    ASSERT_TRUE(req_id.has_value() && client.send_window_state(*req_id).has_value() && client.send_window_state(*req_id)->stream_window_ == 131072);
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
TEST(RuviaHttpPrimitives, http3_expectation_gate_and_quic_packet_primitives) {
    auto client = ruvia::http3_connection::client({});
    ASSERT_EQ(client.bind_control_streams(2, 6, 10), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.submit_request_head(0, {.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/upload", .content_ = ruvia::http_request_content_plan::known_length(4), .expectation_ = ruvia::http_client_request_expectation::continue_}), ruvia::http_submit_status::accepted);
    const auto gated = client.submit_data(0, ruvia::as_bytes("data"));
    EXPECT_TRUE(gated.status_ == ruvia::http_data_submit_status::expectation_pending && gated.consumed_bytes_ == 0U && client.release_request_content(0) == ruvia::http_request_content_release_status::released && client.release_request_content(0) == ruvia::http_request_content_release_status::not_pending);
    const auto accepted = client.submit_data(0, ruvia::as_bytes("data"));
    EXPECT_TRUE(accepted.status_ == ruvia::http_data_submit_status::complete && accepted.consumed_bytes_ == 4U);

    const std::array<std::byte, 8> dcid{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    const std::array<std::byte, 4> scid{std::byte{9}, std::byte{10}, std::byte{11}, std::byte{12}};
    const ruvia::quic_cid cid(dcid);
    std::vector<std::byte> pkt{std::byte{0xC0}, std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE}, std::byte{0xEF}, std::byte{8}};
    pkt.insert(pkt.end(), dcid.begin(), dcid.end());
    pkt.push_back(std::byte{4});
    pkt.insert(pkt.end(), scid.begin(), scid.end());
    pkt.resize(1200, std::byte{0});
    const auto unsup = ruvia::decode_quic_packet_version_cid(pkt, 8);
    EXPECT_TRUE(cid.size() == 8U && cid.bytes().size() == 8U && unsup.status_ == ruvia::quic_packet_version_status::version_negotiation && unsup.version_ == 0xDEADBEEFU);

    const std::array<std::uint32_t, 1> versions{ruvia::quic_version_v1};
    std::array<std::byte, 128> vn_buf{}, sr_buf{};
    std::array<std::byte, 256> long_cid{};
    const auto vn_len = ruvia::write_quic_version_negotiation_packet(vn_buf, 0xAB, unsup.scid_, unsup.dcid_, versions);
    ASSERT_GT(vn_len, 0U);
    const auto dec_vn = ruvia::decode_quic_packet_version_cid(ruvia::byte_view(vn_buf).first(vn_len), 8);
    EXPECT_TRUE(dec_vn.status_ == ruvia::quic_packet_version_status::ok && dec_vn.version_ == 0U && std::ranges::equal(dec_vn.dcid_, scid) && std::ranges::equal(dec_vn.scid_, dcid) && ruvia::write_quic_version_negotiation_packet(vn_buf, 0, long_cid, dcid, versions) == 0U && ruvia::write_quic_version_negotiation_packet(vn_buf, 0, scid, dcid, {}) == 0U);
    pkt[5] = std::byte{24};
    pkt[30] = std::byte{0};
    const auto longer = ruvia::decode_quic_packet_version_cid(pkt, 8);
    ruvia::http3_quic_stateless_reset_token token{};
    token.fill(std::byte{0xEE});
    std::array<std::byte, 64> rand_bytes{};
    rand_bytes.fill(std::byte{0x55});
    const auto sr_len = ruvia::write_http3_quic_stateless_reset(token, rand_bytes, sr_buf, 48);
    EXPECT_TRUE(longer.status_ == ruvia::quic_packet_version_status::version_negotiation && longer.dcid_.size() == 24U && sr_len > 20U && sr_len <= 48U && std::ranges::equal(ruvia::byte_view(sr_buf).subspan(sr_len - token.size(), token.size()), token));
}
#endif

TEST(RuviaHttpPrimitives, finite_decimal_parsing_preserves_long_double_range_and_rejects_suffixes) {
    EXPECT_EQ(ruvia::parse_finite_float<long double>("-1.25e1"), -12.5L);
    EXPECT_EQ(ruvia::parse_finite_float<long double>("1.0000000000000002220446049250313080847263336181640625"), 1.0L + 0x1p-52L);
    EXPECT_EQ(ruvia::parse_finite_float<long double>("1" + std::string(20000, '0') + "e-20000"), 1.0L);
    EXPECT_EQ(ruvia::parse_finite_float<double>("1.00000000000000011102230246251565404236316680908203125" + std::string(2000, '0') + "1"), 1.0 + 0x1p-52);
    for (const auto text : {"", "+1", " 1", "1e9999", "1e-9999", "1.2x", "inf", "nan"}) {
        EXPECT_FALSE(ruvia::parse_finite_float<long double>(text)) << text;
    }
}

TEST(RuviaHttpPrimitives, scan_utf8_sequence_and_decimal_size_boundaries) {
    static_assert(ruvia::scan_utf8_sequence("abc", 0).length_ == 1U && ruvia::scan_utf8_sequence("abc", 0).well_formed_ && ruvia::scan_utf8_sequence("\xE4\xB8\xAD", 0).length_ == 3U && ruvia::scan_utf8_sequence("\xE4\xB8\xAD", 0).well_formed_ && ruvia::scan_utf8_sequence("\x80", 0).length_ == 1U && !ruvia::scan_utf8_sequence("\x80", 0).well_formed_);
    for (unsigned code = 0; code < 0x80U; ++code) {
        const char ch = static_cast<char>(code);
        const auto seq = ruvia::scan_utf8_sequence(std::string_view(&ch, 1), 0);
        EXPECT_TRUE(seq.length_ == 1U && seq.well_formed_);
    }
    for (const auto& [in, len, ok] : std::array<std::tuple<std::string_view, std::size_t, bool>, 4>{{{"\xC3\xA9", 2, true}, {"\xF0\x9F\x98\x80", 4, true}, {"\xE2\x82", 2, false}, {"\xED\xA0\x80", 1, false}}}) {
        const auto seq = ruvia::scan_utf8_sequence(in, 0);
        EXPECT_TRUE(seq.length_ == len && seq.well_formed_ == ok);
    }
    const std::string long_utf8 = std::string(37, 'a') + "\xE4\xB8\xAD" + std::string(19, 'z'), bad_tail = std::string(25, 'x') + "\xE2\x82";
    EXPECT_TRUE(ruvia::is_valid_utf8(long_utf8) && ruvia::utf8_codepoint_count(long_utf8) == 57U && ruvia::utf8_prefix(long_utf8, 39) == std::string_view(long_utf8).substr(0, 37) && ruvia::utf8_prefix(long_utf8, 40) == std::string_view(long_utf8).substr(0, 40) && !ruvia::is_valid_utf8(bad_tail) && ruvia::utf8_prefix(bad_tail, bad_tail.size()) == std::string_view(bad_tail).substr(0, 25));

    for (const auto lead : {13U, 14U, 15U, 16U, 31U, 32U}) {
        const std::string prefix = "\xc2\xa2" + std::string(lead - 2, 'x');
        const auto valid = prefix + "\xf4\x8f\xbf\xbf" + std::string(40, 'a');
        EXPECT_TRUE(ruvia::is_valid_utf8(valid));
        EXPECT_EQ(ruvia::utf8_codepoint_count(valid), lead + 40);
        EXPECT_EQ(ruvia::utf8_prefix(valid, lead + 3), prefix);
        const auto interrupted = prefix + "\xf0\x90\x80" + std::string(40, 'a');
        EXPECT_EQ(ruvia::utf8_prefix(interrupted, interrupted.size()), prefix);
        EXPECT_EQ(ruvia::utf8_codepoint_count(interrupted), lead + 40);
        for (const auto bad : {"\xe0\x9f\xbf", "\xed\xa0\x80", "\xf0\x8f\xbf\xbf", "\xf4\x90\x80\x80"}) {
            const auto text = prefix + bad + std::string(40, 'a');
            EXPECT_FALSE(ruvia::is_valid_utf8(text));
            EXPECT_EQ(ruvia::utf8_prefix(text, text.size()), prefix);
        }
    }

    static_assert(ruvia::decimal_size(0) == 1U && ruvia::decimal_size(9) == 1U && ruvia::decimal_size(10) == 2U && ruvia::decimal_size(9999999999999999999ULL) == 19U && ruvia::decimal_size(10000000000000000000ULL) == 20U && ruvia::decimal_size((std::numeric_limits<std::uint64_t>::max)()) == 20U);
    std::uint64_t power = 1;
    for (std::size_t digits = 1; digits <= 19; ++digits) {
        EXPECT_TRUE(ruvia::decimal_size(power) == digits && (power == 1 || ruvia::decimal_size(power - 1) == digits - 1));
        power *= 10;
    }
    EXPECT_EQ(ruvia::decimal_size(power), 20U);
}

TEST(RuviaHttpPrimitives, outbound_bytes_constrains_take_sources_and_stores_borrowed_bytes_for_zero_copy_take_string) {
    static_assert(!std::is_convertible_v<outbound_unrelated_take_string&&, ruvia::outbound_bytes> && !std::is_constructible_v<ruvia::outbound_bytes, outbound_unrelated_take_string&&> && !std::is_convertible_v<outbound_unrelated_take_bytes&&, ruvia::outbound_bytes> && !std::is_constructible_v<ruvia::outbound_bytes, outbound_unrelated_take_bytes&&>);
    static_assert(std::is_convertible_v<outbound_view_take_string&&, ruvia::outbound_bytes> && std::is_nothrow_constructible_v<ruvia::outbound_bytes, outbound_view_take_string&&> && std::is_convertible_v<outbound_view_take_bytes&&, ruvia::outbound_bytes> && std::is_nothrow_constructible_v<ruvia::outbound_bytes, outbound_view_take_bytes&&>);

    std::string owned_text(512, 's');
    const char* const text_ptr = owned_text.data();
    const auto taken_text = ruvia::outbound_bytes(outbound_view_take_string{std::move(owned_text)}).take_text();
    EXPECT_TRUE(taken_text.data() == text_ptr && taken_text == std::string(512, 's'));

    std::vector<std::byte> owned_bytes(512, std::byte{'b'}), borrowed(512, std::byte{'k'});
    const std::byte* const bytes_ptr = owned_bytes.data();
    const auto taken_vec = ruvia::outbound_bytes(outbound_view_take_bytes{std::move(owned_bytes)}).take_bytes();
    EXPECT_TRUE(taken_vec.data() == bytes_ptr && taken_vec.size() == 512U);

    const outbound_view_take_string lval_text{std::string(64, 'l')};
    const ruvia::outbound_bytes copied_text(lval_text);
    EXPECT_TRUE(copied_text.text() == lval_text.value_ && copied_text.text().data() != lval_text.value_.data());

    const outbound_view_take_bytes lval_bytes{std::vector<std::byte>(64, std::byte{'m'})};
    ruvia::outbound_bytes copied_bytes(lval_bytes), from_view(ruvia::byte_view{borrowed});
    borrowed.assign(512, std::byte{'x'});
    const char *const copied_ptr = copied_bytes.text().data(), *const stored_ptr = from_view.text().data();
    const auto taken_lval = std::move(copied_bytes).take_text(), taken_view = std::move(from_view).take_text();
    EXPECT_TRUE(taken_lval.data() == copied_ptr && taken_lval == std::string(64, 'm') && taken_view.data() == stored_ptr && taken_view == std::string(512, 'k'));

    const char* null_text = nullptr;
    const ruvia::outbound_bytes null_payload(null_text);
    EXPECT_TRUE(null_payload.empty() && null_payload.text().empty() && null_payload.bytes().empty());
}

TEST(RuviaHttpPrimitives, outbound_bytes_propagates_an_exception_from_the_selected_extractor) {
    EXPECT_THROW((void)ruvia::outbound_bytes(outbound_throwing_string_source{}), std::runtime_error);
}
