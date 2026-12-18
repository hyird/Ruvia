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
#include <variant>
#include <vector>

#include <gtest/gtest.h>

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
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_range.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/http_server_sent_events.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/quic_varint.h"
#include "ruvia/utf8.h"
#include "ruvia/websocket_frame.h"
#include "ruvia/websocket_handshake.h"

#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#endif

#if defined(RUVIA_ENABLE_HTTP3)
#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#endif

static_assert(ruvia::parse_integer<std::int64_t>("-9223372036854775808") == (std::numeric_limits<std::int64_t>::min)());
static_assert(ruvia::parse_integer<std::uint64_t>("18446744073709551615") == (std::numeric_limits<std::uint64_t>::max)());
static_assert(!ruvia::parse_integer<std::int64_t>("-9223372036854775809"));
static_assert(!ruvia::parse_integer<std::uint64_t>("18446744073709551616"));
static_assert(ruvia::parse_integer<std::int8_t>("-00128") == -128);
static_assert(!ruvia::parse_integer<std::int8_t>("128"));
static_assert(ruvia::parse_integer<int>("-0") == 0);
static_assert(!ruvia::parse_integer<unsigned>("-0"));
static_assert(!ruvia::parse_integer<int>(std::string_view{}));
static_assert(!ruvia::parse_integer<int>("-"));
static_assert(!ruvia::parse_integer<int>("+1"));
static_assert(!ruvia::parse_integer<int>(" 1"));
static_assert(!ruvia::parse_integer<int>(std::string_view("1\0", 2)));

namespace {

struct overloaded_field_predicate final {
    template <typename argument_type>
    bool operator()(argument_type&) & {
        throw std::runtime_error("mutable member");
    }
    template <typename argument_type>
    bool operator()(const argument_type&) & noexcept {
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

TEST(RuviaHttpPrimitives, field_predicates_propagate_callback_and_conversion_exceptions) {
    constexpr auto role = ruvia::http_field_list_role::recipient;
    ruvia::http_upgrade_protocols protocols;
    overloaded_field_predicate overloaded;
    const auto throwing_conversion = [](auto&) noexcept {
        return field_predicate_result<true>{false};
    };
    static_assert(!noexcept(ruvia::http_find_header_token("h2", overloaded)));
    static_assert(!noexcept(protocols.parse_field("h2", role, overloaded)));
    static_assert(!noexcept(ruvia::http_find_header_token("h2", throwing_conversion)));
    static_assert(!noexcept(protocols.parse_field("h2", role, throwing_conversion)));
    EXPECT_THROW((void)ruvia::http_find_header_token("h2", overloaded), std::runtime_error);
    EXPECT_THROW((void)protocols.parse_field("h2", role, overloaded), std::runtime_error);
    EXPECT_THROW((void)ruvia::http_find_header_token("h2", throwing_conversion), std::runtime_error);
    EXPECT_THROW((void)protocols.parse_field("h2", role, throwing_conversion), std::runtime_error);
    EXPECT_FALSE(protocols.has_field());

    const auto match = [](std::string_view& member) noexcept {
        return field_predicate_result<false>{member == "h2"};
    };
    const auto reject = [](ruvia::http_upgrade_protocol&) noexcept {
        return field_predicate_result<false>{false};
    };
    static_assert(noexcept(ruvia::http_find_header_token("h2", match)));
    static_assert(noexcept(protocols.parse_field("h2", role, reject)));
    EXPECT_EQ(ruvia::http_find_header_token("foo, h2", match), "h2");
    EXPECT_EQ(protocols.parse_field("h2", role, reject), ruvia::http_field_list_parse_status::rejected);
}

TEST(RuviaHttpPrimitives, chunk_header_copies_keep_their_wire_prefix) {
    constexpr ruvia::http1_chunk_header prefix(0x10);
    constexpr auto constant_copy = prefix;
    static_assert(constant_copy.view() == "10\r\n");

    const ruvia::http1_chunk_header original(0x2f);
    auto copy = original;
    ruvia::http1_chunk_header assigned(0xabc);
    assigned = copy;
    copy = ruvia::http1_chunk_header(0);
    EXPECT_EQ(assigned.view(), "2f\r\n");
    EXPECT_EQ(copy.view(), "0\r\n");
}

TEST(RuviaHttpPrimitives, borrowed_text_preserves_custom_traits_string_bytes) {
    struct traits final : std::char_traits<char> {};
    using string_type = std::basic_string<char, traits>;
    static_assert(!std::is_constructible_v<ruvia::borrowed_text, string_type&&>);
    static_assert(!std::is_assignable_v<ruvia::borrowed_text&, string_type&&>);

    const string_type first("a\0b", 3);
    const string_type second("a\0c", 3);
    ruvia::borrowed_text text(first);
    EXPECT_EQ(text.view(), std::string_view("a\0b", 3));
    EXPECT_EQ(text.data(), first.data());
    EXPECT_TRUE(text == first);
    EXPECT_FALSE(text == second);
    text = second;
    EXPECT_EQ(text.data(), second.data());
    EXPECT_TRUE(second == text);
    EXPECT_FALSE(first == text);
}

TEST(RuviaHttpPrimitives, static_text_bytes_borrow_literal_without_terminator) {
    static constexpr char literal[] = "a\0b";
    constexpr ruvia::static_text text{literal};

    const auto bytes = text.bytes();
    const auto characters = ruvia::as_chars(bytes);
    EXPECT_EQ(characters.data(), literal);
    EXPECT_EQ(characters, std::string_view(literal, sizeof(literal) - 1));
    EXPECT_TRUE(ruvia::static_text{}.bytes().empty());
}

TEST(RuviaHttpPrimitives, quic_varint_roundtrips_all_width_boundaries) {
    constexpr std::array<std::pair<std::uint64_t, std::size_t>, 8> cases{{
        {0ULL, 1},
        {63ULL, 1},
        {64ULL, 2},
        {16383ULL, 2},
        {16384ULL, 4},
        {(1ULL << 30) - 1, 4},
        {1ULL << 30, 8},
        {ruvia::quic_varint_max, 8},
    }};
    for (const auto& [val, expected_len] : cases) {
        EXPECT_EQ(ruvia::quic_varint_size(val), expected_len);
        std::array<std::byte, 8> buf{};
        for (std::size_t short_len = 0; short_len < expected_len; ++short_len) {
            const auto too_small = ruvia::encode_quic_varint(std::span<std::byte>(buf).first(short_len), val);
            ASSERT_FALSE(too_small.has_value());
            EXPECT_EQ(too_small.error(), ruvia::quic_varint_error::output_too_small);
        }
        const auto encoded = ruvia::encode_quic_varint(buf, val);
        ASSERT_TRUE(encoded.has_value());
        EXPECT_EQ(*encoded, expected_len);
        for (std::size_t trunc = 0; trunc < expected_len; ++trunc) {
            EXPECT_FALSE(ruvia::decode_quic_varint(std::span<const std::byte>(buf).first(trunc)).has_value());
        }
        const auto decoded = ruvia::decode_quic_varint(std::span<const std::byte>(buf).first(expected_len));
        ASSERT_TRUE(decoded.has_value());
        EXPECT_EQ(decoded->value_, val);
        EXPECT_EQ(decoded->encoded_bytes_, expected_len);
    }
    std::array<std::byte, 8> buf{};
    const auto overflow = ruvia::encode_quic_varint(buf, ruvia::quic_varint_max + 1);
    ASSERT_FALSE(overflow.has_value());
    EXPECT_EQ(overflow.error(), ruvia::quic_varint_error::value_out_of_range);
}

TEST(RuviaHttpPrimitives, websocket_frame_codec_and_accept_key) {
    const auto accept = ruvia::compute_websocket_accept("dGhlIHNhbXBsZSBub25jZQ==");
    EXPECT_EQ(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    std::array<std::byte, ruvia::websocket_max_frame_header_bytes> header{};
    const std::string payload_text = "hello-masked-websocket-frame-payload-exceeding-16-bytes!";
    const std::array<std::byte, 4> mask_key{std::byte{0x12}, std::byte{0x34}, std::byte{0x56}, std::byte{0x78}};
    const auto header_len = ruvia::encode_websocket_frame_header(header, static_cast<std::uint8_t>(ruvia::websocket_frame_kind::text), payload_text.size(), {.final_ = true, .rsv1_ = false, .masking_ = ruvia::websocket_frame_masking::masked});
    ASSERT_EQ(header_len, std::size_t{2});
    EXPECT_EQ(header[0], std::byte{0x81});
    EXPECT_EQ(header[1], static_cast<std::byte>(0x80U | payload_text.size()));

    std::vector<std::byte> masked_payload(ruvia::as_bytes(payload_text).begin(), ruvia::as_bytes(payload_text).end());
    ruvia::mask_websocket_payload(masked_payload, mask_key);

    ruvia::http_io_buffer wire;
    wire.append(ruvia::byte_view(header).first(header_len));
    wire.append(ruvia::byte_view(mask_key));
    wire.append(ruvia::byte_view(masked_payload));

    std::size_t pending_consume = 0;
    const auto parsed = ruvia::websocket_try_read_frame(wire, pending_consume, ruvia::protocol_byte_limit::limited(1024), {.permessage_deflate_ = false, .masking_ = ruvia::websocket_frame_masking::masked});
    const auto* parsed_frame = parsed.get_if<ruvia::websocket_frame_view>();
    ASSERT_NE(parsed_frame, nullptr);
    EXPECT_EQ(parsed_frame->kind(), ruvia::websocket_frame_kind::text);
    EXPECT_TRUE(parsed_frame->final());
    EXPECT_FALSE(parsed_frame->compressed());
    EXPECT_EQ(parsed_frame->text(), payload_text);
    EXPECT_EQ(parsed.consumed_bytes(), wire.size());
    ruvia::consume_websocket_read_frame(wire, pending_consume);
    EXPECT_TRUE(wire.empty());

    const auto close_ok = ruvia::encode_websocket_close_payload(ruvia::websocket_close_code{1000}, "normal");
    ASSERT_TRUE(close_ok.has_value());
    EXPECT_FALSE(ruvia::websocket_close_payload_failure(close_ok->bytes()).has_value());
}

TEST(RuviaHttpPrimitives, content_length_combined_members_preserve_uint64_boundaries) {
    constexpr auto maximum = (std::numeric_limits<std::uint64_t>::max)();
    EXPECT_EQ(ruvia::parse_http_content_length("18446744073709551615 \t, \t018446744073709551615"), maximum);
    EXPECT_EQ(ruvia::parse_http_content_length("18446744073709551615, 18446744073709551616"), std::nullopt);
    EXPECT_EQ(ruvia::parse_http_content_length("5, \"5\""), std::nullopt);
    EXPECT_EQ(ruvia::parse_http_content_length(std::string_view{}), std::nullopt);
}

TEST(RuviaHttpPrimitives, http1_chunk_sse_and_trailer_primitives) {
    std::string wire;
    ruvia::append_http1_chunk(wire, std::string_view("hello "));
    ruvia::append_http1_chunk(wire, ruvia::as_bytes("world"));
    ruvia::append_http1_chunk(wire, std::string_view{});  // Empty chunk is a no-op!
    const std::array<ruvia::http_header_view, 1> raw_trailers{{{"x-checksum", "abc123"}}};
    const auto validated_trailers = ruvia::validate_http_response_trailers(raw_trailers);
    ruvia::append_http1_final_chunk(wire, validated_trailers);

    ruvia::http1_chunked_body_decoder decoder({.trailer_message_ = ruvia::http1_trailer_message::response});
    std::string body;
    std::string_view cursor(wire);
    bool done = false;
    while (!done) {
        const auto step = decoder.decode(cursor);
        cursor.remove_prefix(step.consumed_bytes());
        if (const auto* chunk = step.get_if<ruvia::decode_output>()) {
            body.append(chunk->text());
        } else if (step.holds<ruvia::http1_chunk_decode_complete>()) {
            done = true;
        } else {
            FAIL() << "unexpected chunk decode state";
        }
    }
    EXPECT_EQ(body, "hello world");
    auto taken = decoder.extract_trailers();
    ASSERT_EQ(taken.size(), std::size_t{1});
    EXPECT_EQ(taken[0].name(), "x-checksum");
    EXPECT_EQ(taken[0].value(), "abc123");

    std::string sse;
    ruvia::append_sse_message(sse, {.data_ = "line1\nline2", .event_ = "tick", .id_ = "42", .retry_ = std::chrono::milliseconds{1500}});
    EXPECT_EQ(sse, "event: tick\nid: 42\nretry: 1500\ndata: line1\ndata: line2\n\n");
}

TEST(RuviaHttpPrimitives, http_quoted_pair_decodes_whitespace_visible_ascii_and_obs_text) {
    // RFC 9110 §5.6.4: recipients remove the backslash from any quoted-pair,
    // not just escaped quotes and backslashes.
    constexpr std::string_view input = "\"a\\\t\\ \\x\\\x80\"; mode=fast";
    ruvia::http_quoted_string_cursor cursor(input);
    std::string decoded;
    unsigned char byte = 0;
    while (cursor.next(byte)) {
        decoded.push_back(static_cast<char>(byte));
    }

    ASSERT_TRUE(cursor.closed());
    EXPECT_EQ(decoded, "a\t x\x80");
    EXPECT_EQ(input.substr(cursor.consumed()), "; mode=fast");
}

TEST(RuviaHttpPrimitives, origin_advertisement_roundtrips_encoded_payload) {
    const auto prio = ruvia::format_http_priority({.urgency_ = 1, .incremental_ = true});
    EXPECT_EQ(prio, "u=1, i");

    const std::array<std::string_view, 1> origins{"https://api.example.com"};
    std::array<std::byte, 64> adv_buf{};
    const auto adv_len = ruvia::encode_http_origin_payload(adv_buf, origins);
    ASSERT_TRUE(adv_len.has_value());
    const auto decoded_adv = ruvia::decode_http_origin_advertisement(ruvia::byte_view(adv_buf).first(*adv_len));
    ASSERT_TRUE(decoded_adv.has_value());
    ASSERT_EQ(decoded_adv->origins_.size(), std::size_t{1});
    EXPECT_EQ(decoded_adv->origins_[0], "https://api.example.com");
}

TEST(RuviaHttpPrimitives, http_connect_udp_validation_returns_expected_errors) {
    const std::array<ruvia::http_header_view, 3> valid_h1_headers{{
        {"Host", "example.test"},
        {"Connection", "Upgrade"},
        {"Upgrade", "connect-udp"},
    }};
    EXPECT_TRUE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http11, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = valid_h1_headers}).has_value());

    const auto missing_capsule_send = ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http11, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = valid_h1_headers});
    ASSERT_FALSE(missing_capsule_send.has_value());
    EXPECT_EQ(missing_capsule_send.error(), ruvia::http_connect_udp_error::invalid_capsule_protocol);

    const auto bad_resp = ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::no_content, {});
    ASSERT_FALSE(bad_resp.has_value());
    EXPECT_EQ(bad_resp.error(), ruvia::http_connect_udp_error::invalid_response);
}

TEST(RuviaHttpPrimitives, structured_priority_dictionary_skips_escaped_display_string_extension) {
    constexpr std::string_view wire = R"sf(u=1, title=%"Caf%c3%a9, %2210%25 off%22";style=short, i=?0)sf";
    const auto parsed = ruvia::parse_http_priority(wire);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->urgency_, 1);
    EXPECT_EQ(parsed->incremental_, false);
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(RuviaHttpPrimitives, custom_http2_settings_validation_and_advertisement) {
    // Custom HTTP/2 local SETTINGS validation & wire advertisement
    EXPECT_THROW((void)ruvia::http2_connection::server({.max_frame_size_ = 1000}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http2_connection::server({.initial_window_size_ = 0x80000000U}), std::invalid_argument);

    auto server = ruvia::http2_connection::server({
        .max_concurrent_streams_ = 64,
        .initial_window_size_ = 131072,
        .max_frame_size_ = 32768,
        .enable_connect_protocol_ = false,
    });
    auto client = ruvia::http2_connection::client({});
    std::string c2s;
    (void)client.drain_output_batch(65536, c2s);
    EXPECT_EQ(server.feed(ruvia::as_bytes(c2s)), ruvia::http2_feed_status::accepted);
    std::string s2c;
    (void)server.drain_output_batch(65536, s2c);
    EXPECT_EQ(client.feed(ruvia::as_bytes(s2c)), ruvia::http2_feed_status::accepted);
    ASSERT_TRUE(client.peer_settings().has_value());
    EXPECT_EQ(client.peer_settings()->max_concurrent_streams_, 64U);
    EXPECT_EQ(client.peer_settings()->max_frame_size_, 32768U);
    EXPECT_FALSE(client.peer_settings()->enable_connect_protocol_);
    const auto req_id = client.submit_request_head({.authority_ = "example.test"});
    ASSERT_TRUE(req_id.has_value());
    ASSERT_TRUE(client.send_window_state(*req_id).has_value());
    EXPECT_EQ(client.send_window_state(*req_id)->stream_window_, 131072);
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
TEST(RuviaHttpPrimitives, http3_expectation_gate_and_quic_packet_primitives) {
    auto client = ruvia::http3_connection::client({});
    ASSERT_EQ(client.bind_control_streams(2, 6, 10), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.submit_request_head(0, {
                                                .method_ = "POST",
                                                .scheme_ = "https",
                                                .authority_ = "example.test",
                                                .target_ = "/upload",
                                                .content_ = ruvia::http_request_content_plan::known_length(4),
                                                .expectation_ = ruvia::http_client_request_expectation::continue_,
                                            }),
        ruvia::http_submit_status::accepted);

    const auto gated = client.submit_data(0, ruvia::as_bytes("data"));
    EXPECT_EQ(gated.status_, ruvia::http_data_submit_status::expectation_pending);
    EXPECT_EQ(gated.consumed_bytes_, std::size_t{0});

    EXPECT_EQ(client.release_request_content(0), ruvia::http_request_content_release_status::released);
    EXPECT_EQ(client.release_request_content(0), ruvia::http_request_content_release_status::not_pending);

    const auto accepted = client.submit_data(0, ruvia::as_bytes("data"));
    EXPECT_EQ(accepted.status_, ruvia::http_data_submit_status::complete);
    EXPECT_EQ(accepted.consumed_bytes_, std::size_t{4});

    // QUIC Version Negotiation & Stateless Reset helpers (PIMPL / no ngtcp2.h leak)
    const std::array<std::byte, 8> dcid{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    const std::array<std::byte, 4> scid{std::byte{9}, std::byte{10}, std::byte{11}, std::byte{12}};
    const ruvia::quic_cid cid_obj(dcid);
    EXPECT_EQ(cid_obj.size(), std::size_t{8});
    EXPECT_EQ(cid_obj.bytes().size(), std::size_t{8});

    // Long Header packet with unsupported version 0xdeadbeef triggers version_negotiation
    std::vector<std::byte> unsupported_pkt{
        std::byte{0xC0}, std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE}, std::byte{0xEF},
        std::byte{8}
    };
    unsupported_pkt.insert(unsupported_pkt.end(), dcid.begin(), dcid.end());
    unsupported_pkt.push_back(std::byte{4});
    unsupported_pkt.insert(unsupported_pkt.end(), scid.begin(), scid.end());
    unsupported_pkt.resize(1200, std::byte{0});
    const auto decoded_unsupported = ruvia::decode_quic_packet_version_cid(unsupported_pkt, 8);
    EXPECT_EQ(decoded_unsupported.status_, ruvia::quic_packet_version_status::version_negotiation);
    EXPECT_EQ(decoded_unsupported.version_, 0xDEADBEEFU);

    const std::array<std::uint32_t, 1> versions{ruvia::quic_version_v1};
    std::array<std::byte, 128> vn_buf{};
    const auto vn_len = ruvia::write_quic_version_negotiation_packet(vn_buf, 0xAB, decoded_unsupported.scid_, decoded_unsupported.dcid_, versions);
    ASSERT_GT(vn_len, std::size_t{0});
    const auto decoded_vn = ruvia::decode_quic_packet_version_cid(ruvia::byte_view(vn_buf).first(vn_len), 8);
    EXPECT_EQ(decoded_vn.status_, ruvia::quic_packet_version_status::ok);
    EXPECT_EQ(decoded_vn.version_, 0U);
    EXPECT_TRUE(std::ranges::equal(decoded_vn.dcid_, scid));
    EXPECT_TRUE(std::ranges::equal(decoded_vn.scid_, dcid));

    std::array<std::byte, 256> long_cid{};
    EXPECT_EQ(ruvia::write_quic_version_negotiation_packet(vn_buf, 0, long_cid, dcid, versions), 0U);
    EXPECT_EQ(ruvia::write_quic_version_negotiation_packet(vn_buf, 0, scid, dcid, {}), 0U);
    unsupported_pkt[5] = std::byte{24};
    unsupported_pkt[30] = std::byte{0};
    const auto longer = ruvia::decode_quic_packet_version_cid(unsupported_pkt, 8);
    ASSERT_EQ(longer.status_, ruvia::quic_packet_version_status::version_negotiation);
    EXPECT_EQ(longer.dcid_.size(), 24U);

    ruvia::http3_quic_stateless_reset_token token{};
    token.fill(std::byte{0xEE});
    std::array<std::byte, 64> rand_bytes{};
    rand_bytes.fill(std::byte{0x55});
    std::array<std::byte, 128> sr_buf{};
    const auto sr_len = ruvia::write_http3_quic_stateless_reset(token, rand_bytes, sr_buf, 48);
    ASSERT_GT(sr_len, std::size_t{20});
    EXPECT_LE(sr_len, std::size_t{48});
    EXPECT_TRUE(std::ranges::equal(ruvia::byte_view(sr_buf).subspan(sr_len - token.size(), token.size()), token));
}
#endif

TEST(RuviaHttpPrimitives, scan_utf8_sequence_accepts_ascii_and_classifies_multibyte_sequences) {
    constexpr auto ascii_a = ruvia::scan_utf8_sequence("abc", 0);
    static_assert(ascii_a.length_ == 1U && ascii_a.well_formed_);
    constexpr auto utf8_zh = ruvia::scan_utf8_sequence("\xE4\xB8\xAD", 0);
    static_assert(utf8_zh.length_ == 3U && utf8_zh.well_formed_);
    constexpr auto bad_lead = ruvia::scan_utf8_sequence("\x80", 0);
    static_assert(bad_lead.length_ == 1U && !bad_lead.well_formed_);

    for (unsigned code = 0; code < 0x80U; ++code) {
        const char ch = static_cast<char>(code);
        const auto seq = ruvia::scan_utf8_sequence(std::string_view(&ch, 1), 0);
        EXPECT_EQ(seq.length_, std::size_t{1});
        EXPECT_TRUE(seq.well_formed_);
    }
    EXPECT_TRUE(ruvia::scan_utf8_sequence("\xC3\xA9", 0).well_formed_);
    EXPECT_EQ(ruvia::scan_utf8_sequence("\xC3\xA9", 0).length_, std::size_t{2});
    EXPECT_TRUE(ruvia::scan_utf8_sequence("\xF0\x9F\x98\x80", 0).well_formed_);
    EXPECT_EQ(ruvia::scan_utf8_sequence("\xF0\x9F\x98\x80", 0).length_, std::size_t{4});
    // Truncated 3-byte sequence yields maximal subpart length 2 and well_formed_ == false.
    const auto truncated = ruvia::scan_utf8_sequence("\xE2\x82", 0);
    EXPECT_EQ(truncated.length_, std::size_t{2});
    EXPECT_FALSE(truncated.well_formed_);
    // UTF-16 surrogate ED A0 80 is rejected with subpart length 1.
    const auto surrogate = ruvia::scan_utf8_sequence("\xED\xA0\x80", 0);
    EXPECT_EQ(surrogate.length_, std::size_t{1});
    EXPECT_FALSE(surrogate.well_formed_);

    // SWAR ASCII fast-forward across > 8-byte runs and multibyte/malformed tails.
    const std::string long_utf8 = std::string(37, 'a') + "\xE4\xB8\xAD" + std::string(19, 'z');
    EXPECT_TRUE(ruvia::is_valid_utf8(long_utf8));
    EXPECT_EQ(ruvia::utf8_codepoint_count(long_utf8), std::size_t{57});
    EXPECT_EQ(ruvia::utf8_prefix(long_utf8, 39), std::string_view(long_utf8).substr(0, 37));
    EXPECT_EQ(ruvia::utf8_prefix(long_utf8, 40), std::string_view(long_utf8).substr(0, 40));
    const std::string bad_tail = std::string(25, 'x') + "\xE2\x82";
    EXPECT_FALSE(ruvia::is_valid_utf8(bad_tail));
    EXPECT_EQ(ruvia::utf8_prefix(bad_tail, bad_tail.size()), std::string_view(bad_tail).substr(0, 25));

    // Constant-time decimal_size across every power-of-10 boundary.
    static_assert(ruvia::decimal_size(0) == 1U);
    static_assert(ruvia::decimal_size(9) == 1U);
    static_assert(ruvia::decimal_size(10) == 2U);
    static_assert(ruvia::decimal_size(9999999999999999999ULL) == 19U);
    static_assert(ruvia::decimal_size(10000000000000000000ULL) == 20U);
    static_assert(ruvia::decimal_size((std::numeric_limits<std::uint64_t>::max)()) == 20U);
    std::uint64_t power = 1;
    for (std::size_t digits = 1; digits <= 19; ++digits) {
        EXPECT_EQ(ruvia::decimal_size(power), digits);
        if (power > 1) {
            EXPECT_EQ(ruvia::decimal_size(power - 1), digits - 1);
        }
        power *= 10;
    }
    EXPECT_EQ(ruvia::decimal_size(power), std::size_t{20});

    // Self-aliasing safety on editable_http_headers::remove.
    std::vector<ruvia::http_header> raw_headers;
    raw_headers.emplace_back("X-Custom-Long-Header-Name-Exceeding-SSO", "first");
    raw_headers.emplace_back("X-Keep", "kept");
    raw_headers.emplace_back("x-custom-long-header-name-exceeding-sso", "second");
    ruvia::editable_http_headers(raw_headers).remove(raw_headers.front().name());
    ASSERT_EQ(raw_headers.size(), std::size_t{1});
    EXPECT_EQ(raw_headers.front().name(), "X-Keep");
}

TEST(RuviaHttpPrimitives, outbound_bytes_constrains_take_sources_and_stores_borrowed_bytes_for_zero_copy_take_string) {
    static_assert(!std::is_convertible_v<outbound_unrelated_take_string&&, ruvia::outbound_bytes>);
    static_assert(!std::is_constructible_v<ruvia::outbound_bytes, outbound_unrelated_take_string&&>);
    static_assert(!std::is_convertible_v<outbound_unrelated_take_bytes&&, ruvia::outbound_bytes>);
    static_assert(!std::is_constructible_v<ruvia::outbound_bytes, outbound_unrelated_take_bytes&&>);
    static_assert(std::is_convertible_v<outbound_view_take_string&&, ruvia::outbound_bytes>);
    static_assert(std::is_convertible_v<outbound_view_take_bytes&&, ruvia::outbound_bytes>);
    static_assert(std::is_nothrow_constructible_v<ruvia::outbound_bytes, outbound_view_take_string&&>);
    static_assert(std::is_nothrow_constructible_v<ruvia::outbound_bytes, outbound_view_take_bytes&&>);

    std::string owned_text(512, 's');
    const char* const owned_text_ptr = owned_text.data();
    ruvia::outbound_bytes adopted_text(outbound_view_take_string{std::move(owned_text)});
    EXPECT_EQ(adopted_text.text().data(), owned_text_ptr);
    const auto taken_text = std::move(adopted_text).take_text();
    EXPECT_EQ(taken_text.data(), owned_text_ptr);
    EXPECT_EQ(taken_text, std::string(512, 's'));

    std::vector<std::byte> owned_bytes(512, std::byte{'b'});
    const std::byte* const owned_bytes_ptr = owned_bytes.data();
    ruvia::outbound_bytes adopted_bytes(outbound_view_take_bytes{std::move(owned_bytes)});
    EXPECT_EQ(adopted_bytes.bytes().data(), owned_bytes_ptr);
    const auto taken_vector = std::move(adopted_bytes).take_bytes();
    EXPECT_EQ(taken_vector.data(), owned_bytes_ptr);
    EXPECT_EQ(taken_vector.size(), std::size_t{512});

    const outbound_view_take_string lvalue_text{std::string(64, 'l')};
    ruvia::outbound_bytes copied_lvalue_text(lvalue_text);
    EXPECT_EQ(copied_lvalue_text.text(), lvalue_text.value_);
    EXPECT_NE(copied_lvalue_text.text().data(), lvalue_text.value_.data());

    const outbound_view_take_bytes lvalue_bytes{std::vector<std::byte>(64, std::byte{'m'})};
    ruvia::outbound_bytes copied_lvalue_bytes(lvalue_bytes);
    const char* const copied_lvalue_ptr = copied_lvalue_bytes.text().data();
    const auto taken_lvalue_bytes = std::move(copied_lvalue_bytes).take_text();
    EXPECT_EQ(taken_lvalue_bytes.data(), copied_lvalue_ptr);
    EXPECT_EQ(taken_lvalue_bytes, std::string(64, 'm'));

    // Borrowed byte_view copies once directly into std::string so take_text()
    // moves out in O(1) without a second allocation or copy.
    std::vector<std::byte> borrowed_source(512, std::byte{'k'});
    ruvia::outbound_bytes from_byte_view(ruvia::byte_view{borrowed_source});
    borrowed_source.assign(512, std::byte{'x'});
    const char* const stored_ptr = from_byte_view.text().data();
    const auto taken = std::move(from_byte_view).take_text();
    EXPECT_EQ(taken.data(), stored_ptr);
    EXPECT_EQ(taken, std::string(512, 'k'));

    const char* null_text = nullptr;
    ruvia::outbound_bytes null_payload(null_text);
    EXPECT_TRUE(null_payload.empty());
    EXPECT_TRUE(null_payload.text().empty());
    EXPECT_TRUE(null_payload.bytes().empty());
}

TEST(RuviaHttpPrimitives, outbound_bytes_propagates_an_exception_from_the_selected_extractor) {
    EXPECT_THROW((void)ruvia::outbound_bytes(outbound_throwing_string_source{}), std::runtime_error);
}

namespace {

static_assert(std::is_constructible_v<ruvia::borrowed_span<const int>, std::vector<int>&>);
static_assert(std::is_constructible_v<ruvia::borrowed_span<const int>, const std::vector<int>&>);
static_assert(std::is_constructible_v<ruvia::borrowed_span<const int>, std::span<const int>>);
static_assert(std::is_constructible_v<ruvia::borrowed_span<const int>, std::span<int>>);
static_assert(!std::is_constructible_v<ruvia::borrowed_span<const int>, std::vector<int>>);
static_assert(!std::is_constructible_v<ruvia::borrowed_span<const int>, const std::vector<int>>);
static_assert(!std::is_constructible_v<ruvia::borrowed_span<const int>, std::initializer_list<int>>);

constexpr ruvia::fixed_string empty_fixed{""};
constexpr ruvia::fixed_string alpha_fixed{"alpha"};
constexpr ruvia::fixed_string alpha_same{"alpha"};
constexpr ruvia::fixed_string beta_fixed{"beta"};
static_assert(empty_fixed.empty());
static_assert(empty_fixed.size() == 0);
static_assert(!alpha_fixed.empty());
static_assert(alpha_fixed.size() == 5);
static_assert(alpha_fixed == alpha_same);
static_assert(alpha_fixed != beta_fixed);
static_assert(![]<typename str_type = ruvia::fixed_string<6>> {
    return requires(str_type value) { std::move(value).view(); };
}());
static_assert(![]<typename str_type = ruvia::fixed_string<6>> {
    return requires(str_type value) { std::move(value).data(); };
}());
static_assert(![]<typename str_type = ruvia::fixed_string<6>> {
    return requires(str_type value) { static_cast<std::string_view>(std::move(value)); };
}());

}  // namespace

TEST(RuviaHttpPrimitives, borrowed_span_const_element) {
    std::vector<int> values{10, 20, 30};
    const std::array<int, 2> fixed_values{40, 50};
    ruvia::borrowed_span<const int> span_ref(values);
    EXPECT_EQ(span_ref.size(), std::size_t{3});
    EXPECT_EQ(span_ref.view()[1], 20);
    span_ref = std::span<int>(values);
    EXPECT_EQ(span_ref.data(), values.data());
    span_ref = fixed_values;
    EXPECT_EQ(span_ref.size(), std::size_t{2});
    EXPECT_EQ(span_ref[0], 40);
}

TEST(RuviaHttpPrimitives, connect_and_connect_udp_reject_invalid_protocol_multipart_file_and_trailer) {
    const auto invalid_version = static_cast<ruvia::http_protocol_version>(255);
    const ruvia::http_header_view valid_h1_headers[] = {
        {"Connection", "Upgrade"},
        {"Upgrade", "connect-udp"},
        {"Capsule-Protocol", "?1"},
    };
    const auto req_err = ruvia::validate_http_connect_udp_request(invalid_version, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = valid_h1_headers});
    ASSERT_FALSE(req_err.has_value());
    EXPECT_EQ(req_err.error(), ruvia::http_connect_udp_error::invalid_request);

    const auto resp_err = ruvia::validate_http_connect_udp_response(invalid_version, ruvia::http_status::ok, {});
    ASSERT_FALSE(resp_err.has_value());
    EXPECT_EQ(resp_err.error(), ruvia::http_connect_udp_error::invalid_response);

    {
        ruvia::http_response resp;
        resp.status(ruvia::http_status::ok);
        const auto prep_err = ruvia::prepare_http_connect_udp_response(std::move(resp), invalid_version);
        ASSERT_FALSE(prep_err.has_value());
        EXPECT_EQ(prep_err.error(), ruvia::http_connect_udp_error::invalid_response);
    }

    {
        ruvia::http_response multipart_resp;
        multipart_resp.status(ruvia::http_status::ok);
        const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-1,4-5", 10);
        auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, 10, "text/plain", "b");
        multipart_resp.multipart_file_body(ruvia::http_native_path_string(8, static_cast<ruvia::http_native_path_char>('f')), 10, ruvia::http_response_file_identity::unchecked(), std::move(plan));

        const auto h1_connect = ruvia::prepare_http1_connect_response_head(multipart_resp, ruvia::http_protocol_version::http11);
        ASSERT_FALSE(h1_connect.has_value());
        EXPECT_EQ(h1_connect.error(), ruvia::http_response_head_error::invalid_message);

        const auto udp_prep = ruvia::prepare_http_connect_udp_response(std::move(multipart_resp), ruvia::http_protocol_version::http11);
        ASSERT_FALSE(udp_prep.has_value());
        EXPECT_EQ(udp_prep.error(), ruvia::http_connect_udp_error::invalid_response);
    }

    {
        auto prepared_101 = ruvia::prepare_http_connect_udp_response(ruvia::http_response{}, ruvia::http_protocol_version::http11);
        ASSERT_TRUE(prepared_101.has_value());
        const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-1,4-5", 10);
        auto plan = ruvia::make_http_multipart_byte_range_plan(ranges, 10, "text/plain", "b");
        prepared_101->multipart_file_body(ruvia::http_native_path_string(8, static_cast<ruvia::http_native_path_char>('f')), 10, ruvia::http_response_file_identity::unchecked(), std::move(plan));

        const auto udp_h1_head = ruvia::prepare_http1_connect_udp_response_head(*prepared_101);
        ASSERT_FALSE(udp_h1_head.has_value());
        EXPECT_EQ(udp_h1_head.error(), ruvia::http_response_head_error::invalid_message);
    }

    {
        ruvia::http_response trailer_resp;
        trailer_resp.status(ruvia::http_status::ok);
        trailer_resp.header("Trailer", "X-Checksum");
        const auto h1_connect = ruvia::prepare_http1_connect_response_head(trailer_resp, ruvia::http_protocol_version::http11);
        ASSERT_FALSE(h1_connect.has_value());
        EXPECT_EQ(h1_connect.error(), ruvia::http_response_head_error::invalid_message);
    }
}

TEST(RuviaHttpPrimitives, alt_svc_parses_rfc7838_entries_parameters_and_clear) {
    {
        const std::array headers{ruvia::http_header_view{"Content-Type", "text/plain"}};
        const auto absent = ruvia::parse_http_alt_svc(headers);
        EXPECT_FALSE(absent.present_);
        EXPECT_FALSE(absent.clear_);
        EXPECT_TRUE(absent.entries_.empty());
    }
    {
        const auto parsed = ruvia::parse_http_alt_svc(
            R"(w%3Dx%3Ay#z="alt.example:443", h3="\:8443"; ma="3\600"; persist=1, h3="[::1]:443"; ext="a,b;c"; persist=2, h2=":0", bad%ZZ=":443", h3=":443"; ma=10; ma=20, h3=":9443"; ma=0)");
        EXPECT_TRUE(parsed.present_);
        EXPECT_FALSE(parsed.clear_);
        ASSERT_EQ(parsed.entries_.size(), std::size_t{4});

        EXPECT_EQ(parsed.entries_[0].protocol_id_, "w%3Dx%3Ay#z");
        EXPECT_EQ(parsed.entries_[0].host_, "alt.example");
        EXPECT_EQ(parsed.entries_[0].port_.value(), 443U);
        EXPECT_EQ(parsed.entries_[0].max_age_, ruvia::http_alt_svc_default_max_age);
        EXPECT_FALSE(parsed.entries_[0].persist_);

        EXPECT_EQ(parsed.entries_[1].protocol_id_, "h3");
        EXPECT_TRUE(parsed.entries_[1].host_.empty());
        EXPECT_EQ(parsed.entries_[1].port_.value(), 8443U);
        EXPECT_EQ(parsed.entries_[1].max_age_, 3600U);
        EXPECT_TRUE(parsed.entries_[1].persist_);

        EXPECT_EQ(parsed.entries_[2].protocol_id_, "h3");
        EXPECT_EQ(parsed.entries_[2].host_, "[::1]");
        EXPECT_EQ(parsed.entries_[2].port_.value(), 443U);
        EXPECT_EQ(parsed.entries_[2].max_age_, ruvia::http_alt_svc_default_max_age);
        EXPECT_FALSE(parsed.entries_[2].persist_);

        EXPECT_EQ(parsed.entries_[3].protocol_id_, "h3");
        EXPECT_TRUE(parsed.entries_[3].host_.empty());
        EXPECT_EQ(parsed.entries_[3].port_.value(), 9443U);
        EXPECT_EQ(parsed.entries_[3].max_age_, 0U);
        EXPECT_FALSE(parsed.entries_[3].persist_);
    }
    {
        const auto cleared = ruvia::parse_http_alt_svc(R"(h3=":443", clear)");
        EXPECT_TRUE(cleared.present_);
        EXPECT_TRUE(cleared.clear_);
        EXPECT_TRUE(cleared.entries_.empty());
    }
    {
        const auto wrong_case = ruvia::parse_http_alt_svc("CLEAR");
        EXPECT_TRUE(wrong_case.present_);
        EXPECT_FALSE(wrong_case.clear_);
        EXPECT_TRUE(wrong_case.entries_.empty());
    }
    {
        const std::array headers{
            ruvia::http_header_view{"Alt-Svc", R"(h3=":443"; ma=3600)"},
            ruvia::http_header_view{"alt-svc", "clear"},
        };
        const auto cleared = ruvia::parse_http_alt_svc(headers);
        EXPECT_TRUE(cleared.present_);
        EXPECT_TRUE(cleared.clear_);
        EXPECT_TRUE(cleared.entries_.empty());
    }
}
