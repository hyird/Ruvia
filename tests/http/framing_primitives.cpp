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
#include "ruvia/http_structured_field.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/quic_varint.h"
#include "ruvia/utf8.h"
#include "ruvia/websocket_frame.h"
#include "ruvia/websocket_handshake.h"

#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_hpack.h"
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

TEST(RuviaHttpPrimitives, structured_fields_decimals_bytes_unescape_and_visitors) {
    const std::string_view input = R"(-12.345;scale=3, :YWJj:;enc="b64", "hello\\world\"!", ("a";x=1 42);listp=?1)";
    ruvia::http_structured_parser parser{ruvia::http_structured_text_input{input}};

    ruvia::http_structured_item item;
    std::vector<std::pair<std::string, std::int64_t>> params;
    ASSERT_TRUE(parser.item(item));
    ASSERT_TRUE(parser.parameters([&](std::string_view k, const ruvia::http_structured_item& v) {
        EXPECT_TRUE(v.integer().has_value());
        if (!v.integer().has_value()) {
            return false;
        }
        params.emplace_back(std::string(k), *v.integer());
        return true;
    }));
    EXPECT_EQ(item.kind(), ruvia::http_structured_item::kind_type::decimal);
    ASSERT_TRUE(item.decimal().has_value());
    EXPECT_EQ(item.decimal()->milli_value_, -12345);
    EXPECT_DOUBLE_EQ(item.decimal()->to_double(), -12.345);
    ASSERT_EQ(params.size(), std::size_t{1});
    EXPECT_EQ(params[0].first, "scale");
    EXPECT_EQ(params[0].second, 3);

    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ASSERT_TRUE(parser.member(item));
    EXPECT_EQ(item.kind(), ruvia::http_structured_item::kind_type::byte_sequence);
    EXPECT_EQ(ruvia::as_chars(item.bytes()), "abc");

    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ASSERT_TRUE(parser.member(item));
    EXPECT_EQ(item.kind(), ruvia::http_structured_item::kind_type::string);
    EXPECT_TRUE(item.has_escapes());
    EXPECT_EQ(item.unescaped_string(), "hello\\world\"!");
    std::string scratch;
    EXPECT_EQ(item.unescape(scratch), "hello\\world\"!");

    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    std::vector<std::string> inner_kinds;
    bool list_param_true = false;
    ASSERT_TRUE(parser.inner_list(
        [&](const ruvia::http_structured_item& elem) {
        if (elem.kind() == ruvia::http_structured_item::kind_type::string) {
            inner_kinds.emplace_back(elem.unescaped_string());
        } else if (elem.kind() == ruvia::http_structured_item::kind_type::integer) {
            inner_kinds.push_back(std::to_string(*elem.integer()));
        }
        return true;
    },
        [&](std::string_view k, const ruvia::http_structured_item& v) {
        if (k == "listp" && v.boolean() == std::optional<bool>(true)) {
            list_param_true = true;
        }
        return true;
    }));
    ASSERT_EQ(inner_kinds.size(), std::size_t{2});
    EXPECT_EQ(inner_kinds[0], "a");
    EXPECT_EQ(inner_kinds[1], "42");
    EXPECT_TRUE(list_param_true);
    EXPECT_TRUE(parser.empty());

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

TEST(RuviaHttpPrimitives, structured_fields_rfc9651_integer_decimal_and_date_boundaries) {
    using kind = ruvia::http_structured_item::kind_type;
    struct number_vector final {
        std::string_view wire_{};
        kind type_{};
        std::int64_t value_{};
    };
    constexpr number_vector vectors[]{
        {"-999999999999999", kind::integer, -999999999999999},
        {"999999999999999", kind::integer, 999999999999999},
        {"000000000000002", kind::integer, 2},
        {"-0", kind::integer, 0},
        {"-999999999999.999", kind::decimal, -999999999999999},
        {"999999999999.999", kind::decimal, 999999999999999},
        {"000000000002.5", kind::decimal, 2500},
        {"-0.40", kind::decimal, -400},
        {"-0.0", kind::decimal, 0},
        {"@-62135596800", kind::date, -62135596800},
        {"@253402214400", kind::date, 253402214400},
        {"@0", kind::date, 0},
        {"@1659578233", kind::date, 1659578233},
        {"@-999999999999999", kind::date, -999999999999999},
        {"@999999999999999", kind::date, 999999999999999},
    };
    for (const auto& [wire, type, value] : vectors) {
        SCOPED_TRACE(wire);
        ruvia::http_structured_parser parser{ruvia::http_structured_text_input{wire}};
        ruvia::http_structured_item item;
        ASSERT_TRUE(parser.item(item));
        EXPECT_EQ(item.kind(), type);
        if (type == kind::decimal) {
            EXPECT_EQ(item.decimal()->milli_value_, value);
        } else if (type == kind::date) {
            EXPECT_EQ(item.date(), value);
        } else {
            EXPECT_EQ(item.integer(), value);
        }
        EXPECT_TRUE(parser.empty());
    }
}

TEST(RuviaHttpPrimitives, structured_fields_rfc9651_dates_in_inner_lists_and_parameters) {
    using kind = ruvia::http_structured_item::kind_type;
    using parameter = std::tuple<std::string_view, kind, std::int64_t>;
    const std::string_view wire = "(@0 0;end=@1659578233;epoch=@0;start=@-86400 @1659578233 @-86400);until=@1659578234;since=@-86401";
    ruvia::http_structured_parser parser{ruvia::http_structured_text_input{wire}};
    std::vector<std::pair<kind, std::int64_t>> elements;
    std::vector<parameter> item_parameters;
    std::vector<parameter> list_parameters;
    const auto numeric_value = [](const ruvia::http_structured_item& item) -> std::int64_t {
        return item.kind() == kind::date ? *item.date() : *item.integer();
    };
    ASSERT_TRUE(parser.inner_list(
        [&](const ruvia::http_structured_item& element, auto& list) {
        elements.emplace_back(element.kind(), numeric_value(element));
        return list.parameters([&](std::string_view key, const ruvia::http_structured_item& value) {
            EXPECT_EQ(elements.size(), 2u);
            item_parameters.emplace_back(key, value.kind(), numeric_value(value));
        });
    },
        [&](std::string_view key, const ruvia::http_structured_item& value) {
        list_parameters.emplace_back(key, value.kind(), numeric_value(value));
    }));
    EXPECT_EQ(elements, (std::vector<std::pair<kind, std::int64_t>>{
                            {kind::date, 0},
                            {kind::integer, 0},
                            {kind::date, 1659578233},
                            {kind::date, -86400},
                        }));
    EXPECT_EQ(item_parameters, (std::vector<parameter>{
                                   {"end", kind::date, 1659578233},
                                   {"epoch", kind::date, 0},
                                   {"start", kind::date, -86400},
                               }));
    EXPECT_EQ(list_parameters, (std::vector<parameter>{
                                   {"until", kind::date, 1659578234},
                                   {"since", kind::date, -86401},
                               }));
    EXPECT_TRUE(parser.empty());
}

TEST(RuviaHttpPrimitives, structured_fields_rfc9651_date_and_decimal_parameter_scope) {
    using kind = ruvia::http_structured_item::kind_type;
    using parameter = std::tuple<std::string_view, kind, std::int64_t>;
    const std::string_view wire =
        "(@-86400;offset=-0.125 @1659578233;offset=2.5);offset=0.04;at=@-1, @1659578234;offset=-1.25;at=@-2, @-3";
    ruvia::http_structured_parser parser{ruvia::http_structured_text_input{wire}};
    std::vector<std::pair<kind, std::int64_t>> dates;
    std::vector<std::vector<parameter>> item_params;
    std::vector<parameter> list_params;
    const auto collect = [](auto& params) {
        return [&params](std::string_view key, const ruvia::http_structured_item& value) {
            params.emplace_back(key, value.kind(), value.kind() == kind::decimal ? value.decimal()->milli_value_ : *value.date());
        };
    };
    const auto visit_date = [&](const ruvia::http_structured_item& element, auto& list) {
        dates.emplace_back(element.kind(), *element.date());
        return list.parameters(collect(item_params.emplace_back()));
    };
    ASSERT_TRUE(parser.inner_list(visit_date, collect(list_params)));
    EXPECT_EQ(dates, (std::vector<std::pair<kind, std::int64_t>>{
                         {kind::date, -86400},
                         {kind::date, 1659578233},
                     }));
    EXPECT_EQ(item_params, (std::vector<std::vector<parameter>>{
                               {{"offset", kind::decimal, -125}},
                               {{"offset", kind::decimal, 2500}},
                           }));
    EXPECT_EQ(list_params, (std::vector<parameter>{
                               {"offset", kind::decimal, 40},
                               {"at", kind::date, -1},
                           }));

    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ruvia::http_structured_item item;
    ASSERT_TRUE(parser.member(item));
    EXPECT_EQ(item.kind(), kind::date);
    EXPECT_EQ(item.date(), 1659578234);
    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ASSERT_TRUE(parser.member(item));
    EXPECT_EQ(item.kind(), kind::date);
    EXPECT_EQ(item.date(), -3);
    EXPECT_TRUE(parser.empty());
}

TEST(RuviaHttpPrimitives, structured_item_copy_keeps_decoded_bytes_after_parser_output_is_reused) {
    ruvia::http_structured_parser parser{ruvia::http_structured_text_input{":YWJj:, :ZA==:"}};
    ruvia::http_structured_item current;
    ASSERT_TRUE(parser.item(current));
    const ruvia::http_structured_item snapshot(current);
    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ASSERT_TRUE(parser.item(current));
    EXPECT_EQ(ruvia::as_chars(current.bytes()), "d");
    EXPECT_EQ(ruvia::as_chars(snapshot.bytes()), "abc");
}

TEST(RuviaHttpPrimitives, structured_fields_rfc9651_binary_and_display_strings) {
    using namespace std::string_view_literals;
    using kind = ruvia::http_structured_item::kind_type;
    constexpr std::pair<std::string_view, std::string_view> binary[]{
        {"::", ""sv},
        {":AA==:", "\0"sv},
        {":AAE=:", "\0\1"sv},
        {":AAE:", "\0\1"sv},  // §4.2.7: recipients SHOULD synthesize missing padding.
        {":+//9:", "\xfb\xff\xfd"sv},
        {":w4ZibGV0w6ZydGU=:",
            "\xc3\x86"
            "blet\xc3\xa6rte"sv},
    };
    for (const auto& [wire, value] : binary) {
        SCOPED_TRACE(wire);
        ruvia::http_structured_parser parser{ruvia::http_structured_text_input{wire}};
        ruvia::http_structured_item item;
        ASSERT_TRUE(parser.item(item));
        EXPECT_EQ(item.kind(), kind::byte_sequence);
        EXPECT_EQ(ruvia::as_chars(item.bytes()), value);
        EXPECT_TRUE(parser.empty());
    }

    constexpr std::pair<std::string_view, std::string_view> display[]{
        {R"sf(%"")sf", ""sv},
        {R"sf(%"This is intended for display to %c3%bcsers.")sf", "This is intended for display to \xc3\xbcsers."sv},
        {R"sf(%"a\%22%25%e2%82%ac%f0%9f%8c%8d")sf", "a\\\"%\xe2\x82\xac\xf0\x9f\x8c\x8d"sv},
        {R"sf(%"%00%7f")sf", "\0\x7f"sv},
    };
    for (const auto& [wire, value] : display) {
        SCOPED_TRACE(wire);
        ruvia::http_structured_parser parser{ruvia::http_structured_text_input{wire}};
        ruvia::http_structured_item item;
        ASSERT_TRUE(parser.item(item));
        EXPECT_EQ(item.kind(), kind::display_string);
        EXPECT_EQ(item.text(), value);
        EXPECT_EQ(item.unescaped_string(), value);
        EXPECT_TRUE(parser.empty());
    }
}

TEST(RuviaHttpPrimitives, structured_display_string_decodes_combined_field_lines) {
    static constexpr std::string_view clean = "cafe";
    static constexpr std::string_view escaped = "caf%c3%a9";
    for (const auto prefix : {clean, escaped}) {
        const auto first = std::string(R"sf(%" )sf").append(prefix);
        const std::array headers{
            ruvia::http_header_view{"Example-List", first},
            ruvia::http_header_view{"Other", "ignored"},
            ruvia::http_header_view{"example-list", R"sf(menu%22";at=@-1, ready)sf"},
        };
        ruvia::http_structured_parser parser{ruvia::http_structured_header_input{headers.begin(), headers.end(), "example-list"}};
        ruvia::http_structured_item item;
        ASSERT_TRUE(parser.item(item));
        EXPECT_EQ(item.kind(), ruvia::http_structured_item::kind_type::display_string);
        EXPECT_EQ(item.text(), prefix == clean ? " cafe, menu\"" : " caf\xc3\xa9, menu\"");
        std::optional<std::int64_t> timestamp;
        ASSERT_TRUE(parser.parameters([&](std::string_view key, const ruvia::http_structured_item& value) {
            if (key == "at" && value.kind() == ruvia::http_structured_item::kind_type::date) {
                timestamp = value.date();
            }
        }));
        EXPECT_EQ(timestamp, -1);
        ASSERT_TRUE(parser.consume(','));
        parser.ows();
        ASSERT_TRUE(parser.item(item));
        EXPECT_EQ(item.kind(), ruvia::http_structured_item::kind_type::token);
        EXPECT_EQ(item.text(), "ready");
        EXPECT_TRUE(parser.empty());
    }
}

TEST(RuviaHttpPrimitives, structured_display_strings_keep_inner_list_and_parameter_boundaries) {
    using kind = ruvia::http_structured_item::kind_type;
    using parameter = std::tuple<std::string_view, kind, std::string>;
    const std::string_view wire =
        R"sf((%"Tokyo %28%e6%9d%b1%e4%ba%ac%29";label=%"Caf%c3%a9%3b Paris%2c France";lang=fr ready);lang=ja, done)sf";
    ruvia::http_structured_parser parser{ruvia::http_structured_text_input{wire}};
    std::vector<std::pair<kind, std::string>> elements;
    std::vector<parameter> item_parameters;
    std::vector<parameter> list_parameters;
    const auto visit_element = [&](const ruvia::http_structured_item& element, auto& list) {
        elements.emplace_back(element.kind(), element.text());
        return list.parameters([&](std::string_view key, const ruvia::http_structured_item& value) {
            EXPECT_EQ(elements.size(), 1u);
            item_parameters.emplace_back(key, value.kind(), value.text());
        });
    };
    const auto visit_list_parameter = [&](std::string_view key, const ruvia::http_structured_item& value) {
        list_parameters.emplace_back(key, value.kind(), value.text());
    };
    ASSERT_TRUE(parser.inner_list(visit_element, visit_list_parameter));
    EXPECT_EQ(elements, (std::vector<std::pair<kind, std::string>>{
                            {kind::display_string, "Tokyo (\xe6\x9d\xb1\xe4\xba\xac)"},
                            {kind::token, "ready"},
                        }));
    EXPECT_EQ(item_parameters, (std::vector<parameter>{
                                   {"label", kind::display_string, "Caf\xc3\xa9; Paris, France"},
                                   {"lang", kind::token, "fr"},
                               }));
    EXPECT_EQ(list_parameters, (std::vector<parameter>{{"lang", kind::token, "ja"}}));

    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ruvia::http_structured_item item;
    ASSERT_TRUE(parser.item(item));
    EXPECT_EQ(item.kind(), kind::token);
    EXPECT_EQ(item.text(), "done");
    EXPECT_TRUE(parser.empty());
}

TEST(RuviaHttpPrimitives, structured_fields_rfc9651_parameters_keep_first_position_and_last_value) {
    using kind = ruvia::http_structured_item::kind_type;
    const std::string_view wire = R"sf(Token/Part; flag; *opt_1.name-v=?1;expires=@-1;title=%"caf%c3%a9";flag=?0;expires=@0)sf";
    ruvia::http_structured_parser parser{ruvia::http_structured_text_input{wire}};
    ruvia::http_structured_item item;
    ASSERT_TRUE(parser.item(item));
    EXPECT_EQ(item.kind(), kind::token);
    EXPECT_EQ(item.text(), "Token/Part");
    std::vector<std::pair<std::string_view, ruvia::http_structured_item>> params;
    ASSERT_TRUE(parser.parameters([&](std::string_view key, const ruvia::http_structured_item& value) {
        params.emplace_back(key, value);
    }));
    ASSERT_EQ(params.size(), 4u);
    EXPECT_EQ(params[0].first, "flag");
    EXPECT_EQ(params[0].second.kind(), kind::boolean);
    EXPECT_EQ(params[0].second.boolean(), false);
    EXPECT_EQ(params[1].first, "*opt_1.name-v");
    EXPECT_EQ(params[1].second.kind(), kind::boolean);
    EXPECT_EQ(params[1].second.boolean(), true);
    EXPECT_EQ(params[2].first, "expires");
    EXPECT_EQ(params[2].second.kind(), kind::date);
    EXPECT_EQ(params[2].second.date(), 0);
    EXPECT_EQ(params[3].first, "title");
    EXPECT_EQ(params[3].second.kind(), kind::display_string);
    EXPECT_EQ(params[3].second.text(), "caf\xc3\xa9");
    EXPECT_TRUE(parser.empty());
}

TEST(RuviaHttpPrimitives, structured_parameters_stop_on_rejection_of_the_final_value) {
    ruvia::http_structured_parser parser{ruvia::http_structured_text_input{";a;limit=2;after;limit=10"}};
    std::vector<std::string_view> visited;
    EXPECT_FALSE(parser.parameters([&](std::string_view&& key, const ruvia::http_structured_item& value) {
        visited.push_back(key);
        return key != "limit" || value.integer().value_or(0) < 5;
    }));
    EXPECT_EQ(visited, (std::vector<std::string_view>{"a", "limit"}));
}

TEST(RuviaHttpPrimitives, structured_inner_list_honors_read_only_visitor_rejection) {
    using item = ruvia::http_structured_item;
    using parser_type = ruvia::http_structured_parser<ruvia::http_structured_text_input>;
    struct check_limit final {
        bool operator()(const item& element) const {
            return element.integer().value_or(0) < 5;
        }
        bool operator()(item&) const {
            return true;
        }
    };
    struct check_parameters final {
        bool operator()(const item&, parser_type& parser) const {
            return parser.parameters([](std::string_view key, const item&) {
                return key != "blocked";
            });
        }
        bool operator()(item&, parser_type& parser) const {
            return parser.parameters();
        }
    };
    parser_type values{ruvia::http_structured_text_input{"(1 8 3)"}};
    EXPECT_FALSE(values.inner_list(check_limit{}));
    EXPECT_EQ(values.member_count(), 3U);

    parser_type flags{ruvia::http_structured_text_input{"(1;blocked 2)"}};
    EXPECT_FALSE(flags.inner_list(check_parameters{}));
    EXPECT_EQ(flags.member_count(), 2U);
}

TEST(RuviaHttpPrimitives, structured_list_parameters_keep_types_and_scope_across_field_lines) {
    using kind = ruvia::http_structured_item::kind_type;
    const std::array headers{
        ruvia::http_header_view{"Example-List", R"sf((?0;flag;data="old";data=:YWI=: "a,b";flag=?0);flag=?1;data="x\"y")sf"},
        ruvia::http_header_view{"Example-List", "?1;flag=?0;flag;data=::"},
    };
    ruvia::http_structured_parser parser{ruvia::http_structured_header_input{headers.begin(), headers.end(), "Example-List"}};
    using parameter = std::pair<std::string_view, ruvia::http_structured_item>;
    std::vector<std::vector<parameter>> element_params;
    std::vector<parameter> list_params;
    const auto visit_element = [&](const ruvia::http_structured_item& element, auto& list) {
        if (element_params.empty()) {
            EXPECT_EQ(element.kind(), kind::boolean);
            EXPECT_EQ(element.boolean(), false);
        } else {
            EXPECT_EQ(element.kind(), kind::string);
            EXPECT_EQ(element.text(), "a,b");
        }
        auto& params = element_params.emplace_back();
        return list.parameters([&params](std::string_view key, const ruvia::http_structured_item& value) {
            params.emplace_back(key, value);
        });
    };
    const auto visit_list_parameter = [&](std::string_view key, const ruvia::http_structured_item& value) {
        list_params.emplace_back(key, value);
    };
    ASSERT_TRUE(parser.inner_list(visit_element, visit_list_parameter));
    ASSERT_EQ(element_params.size(), 2u);
    ASSERT_EQ(element_params[0].size(), 2u);
    EXPECT_EQ(element_params[0][0].first, "flag");
    EXPECT_EQ(element_params[0][0].second.kind(), kind::boolean);
    EXPECT_EQ(element_params[0][0].second.boolean(), true);
    EXPECT_EQ(element_params[0][1].first, "data");
    EXPECT_EQ(element_params[0][1].second.kind(), kind::byte_sequence);
    EXPECT_EQ(ruvia::as_chars(element_params[0][1].second.bytes()), "ab");
    ASSERT_EQ(element_params[1].size(), 1u);
    EXPECT_EQ(element_params[1][0].first, "flag");
    EXPECT_EQ(element_params[1][0].second.kind(), kind::boolean);
    EXPECT_EQ(element_params[1][0].second.boolean(), false);
    ASSERT_EQ(list_params.size(), 2u);
    EXPECT_EQ(list_params[0].first, "flag");
    EXPECT_EQ(list_params[0].second.kind(), kind::boolean);
    EXPECT_EQ(list_params[0].second.boolean(), true);
    EXPECT_EQ(list_params[1].first, "data");
    EXPECT_EQ(list_params[1].second.kind(), kind::string);
    EXPECT_EQ(list_params[1].second.unescaped_string(), "x\"y");

    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ruvia::http_structured_item item;
    ASSERT_TRUE(parser.item(item));
    EXPECT_EQ(item.kind(), kind::boolean);
    EXPECT_EQ(item.boolean(), true);
    std::vector<parameter> item_params;
    ASSERT_TRUE(parser.parameters([&](std::string_view key, const ruvia::http_structured_item& value) {
        item_params.emplace_back(key, value);
    }));
    ASSERT_EQ(item_params.size(), 2u);
    EXPECT_EQ(item_params[0].first, "flag");
    EXPECT_EQ(item_params[0].second.kind(), kind::boolean);
    EXPECT_EQ(item_params[0].second.boolean(), true);
    EXPECT_EQ(item_params[1].first, "data");
    EXPECT_EQ(item_params[1].second.kind(), kind::byte_sequence);
    EXPECT_TRUE(item_params[1].second.bytes().empty());
    EXPECT_TRUE(parser.empty());
}

TEST(RuviaHttpPrimitives, structured_fields_rfc9651_dictionary_members_across_field_lines) {
    using kind = ruvia::http_structured_item::kind_type;
    const std::array headers{
        ruvia::http_header_view{"Example-Dict", "  a=?0,\t b;valid"},
        ruvia::http_header_view{"Other", "ignored"},
        ruvia::http_header_view{"example-dict", R"sf(items=(  "foo";at=@0  %"caf%c3%a9" );level=5, empty=( ))sf"},
    };
    ruvia::http_structured_parser parser{ruvia::http_structured_header_input{headers.begin(), headers.end(), "example-Dict"}};
    ruvia::http_structured_item item;
    const auto next_member = [&] {
        parser.ows();
        if (!parser.consume(',')) {
            return false;
        }
        parser.ows();
        return true;
    };
    parser.spaces();
    EXPECT_EQ(parser.key(), "a");
    ASSERT_TRUE(parser.consume('='));
    ASSERT_TRUE(parser.member(item));
    EXPECT_EQ(item.kind(), kind::boolean);
    EXPECT_EQ(item.boolean(), false);
    ASSERT_TRUE(next_member());

    EXPECT_EQ(parser.key(), "b");
    EXPECT_FALSE(parser.consume('='));
    ASSERT_TRUE(parser.parameters([](std::string_view key, const ruvia::http_structured_item& value) {
        return key == "valid" && value.boolean() == std::optional<bool>(true);
    }));
    ASSERT_TRUE(next_member());

    EXPECT_EQ(parser.key(), "items");
    ASSERT_TRUE(parser.consume('='));
    std::vector<std::string> values;
    std::optional<std::int64_t> item_date;
    std::optional<std::int64_t> list_level;
    const auto on_element = [&](const ruvia::http_structured_item& element, auto& list) {
        values.emplace_back(element.text());
        return list.parameters([&](std::string_view key, const ruvia::http_structured_item& value) {
            if (key == "at" && value.kind() == kind::date) {
                item_date = value.date();
            }
        });
    };
    const auto on_parameter = [&](std::string_view key, const ruvia::http_structured_item& value) {
        if (key == "level" && value.kind() == kind::integer) {
            list_level = value.integer();
        }
    };
    ASSERT_TRUE(parser.inner_list(on_element, on_parameter));
    EXPECT_EQ(values, (std::vector<std::string>{"foo", "caf\xc3\xa9"}));
    EXPECT_EQ(item_date, 0);
    EXPECT_EQ(list_level, 5);
    ASSERT_TRUE(next_member());

    EXPECT_EQ(parser.key(), "empty");
    ASSERT_TRUE(parser.consume('='));
    ASSERT_TRUE(parser.member(item, false));
    EXPECT_EQ(item.kind(), kind::inner_list);
    EXPECT_TRUE(parser.empty());
}

TEST(RuviaHttpPrimitives, structured_fields_enforce_member_and_parameter_budgets) {
    {
        ruvia::http_structured_parser parser{ruvia::http_structured_text_input{"a=1, b=2, c=3"}, {.max_members_ = 2}};
        ruvia::http_structured_item item;
        EXPECT_EQ(parser.key(), "a");
        ASSERT_TRUE(parser.consume('='));
        ASSERT_TRUE(parser.member(item));
        ASSERT_TRUE(parser.consume(','));
        parser.ows();
        EXPECT_EQ(parser.key(), "b");
        ASSERT_TRUE(parser.consume('='));
        ASSERT_TRUE(parser.member(item));
        ASSERT_TRUE(parser.consume(','));
        parser.ows();
        EXPECT_TRUE(parser.key().empty());
        EXPECT_TRUE(parser.budget_exceeded());
        EXPECT_EQ(parser.member_count(), std::size_t{2});
    }
    {
        ruvia::http_structured_parser parser{ruvia::http_structured_text_input{"(1 2 3)"}, {.max_members_ = 3}};
        EXPECT_FALSE(parser.inner_list([](const ruvia::http_structured_item&) {}));
        EXPECT_TRUE(parser.budget_exceeded());
    }
    {
        ruvia::http_structured_parser parser{ruvia::http_structured_text_input{"tok;a=1;b=2;c=3"}, {.max_parameters_ = 2}};
        ruvia::http_structured_item item;
        ASSERT_TRUE(parser.item(item));
        std::size_t visited = 0;
        EXPECT_FALSE(parser.parameters([&](std::string_view, const ruvia::http_structured_item&) {
            ++visited;
        }));
        EXPECT_EQ(visited, std::size_t{0});
        EXPECT_TRUE(parser.budget_exceeded());
        EXPECT_EQ(parser.parameter_count(), std::size_t{2});
    }
    {
        ruvia::http_structured_parser skip_parser{ruvia::http_structured_text_input{"tok;a;b;c"}, {.max_parameters_ = 2}};
        ruvia::http_structured_item item;
        ASSERT_TRUE(skip_parser.item(item));
        EXPECT_FALSE(skip_parser.parameters());
        EXPECT_TRUE(skip_parser.budget_exceeded());
    }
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
TEST(RuviaHpackInterop, rfc7541_fragmented_literal_accepts_rvalue_view_callback) {
    using namespace std::string_view_literals;

    // RFC 7541 C.2.1: literal name and value with incremental indexing.
    constexpr auto block =
        "\x40\x0a"
        "custom-key"
        "\x0d"
        "custom-header"sv;
    const std::vector<std::pair<std::string, std::string>> expected{{"custom-key", "custom-header"}};
    for (std::size_t split = 0; split <= block.size(); ++split) {
        SCOPED_TRACE(split);
        ruvia::hpack_decoder decoder;
        std::vector<std::pair<std::string, std::string>> decoded;
        const auto collect = [&](std::string_view&& name, std::string_view&& value) {
            decoded.emplace_back(name, value);
            return true;
        };
        ASSERT_EQ(decoder.decode(block.substr(0, split), ruvia::hpack_header_block_end::more_fragments, collect), ruvia::hpack_decode_status::accepted);
        ASSERT_EQ(decoder.decode(block.substr(split), ruvia::hpack_header_block_end::end_headers, collect), ruvia::hpack_decode_status::accepted);
        EXPECT_EQ(decoded, expected);
    }
}

TEST(RuviaHpackInterop, rfc7541_never_indexed_literal_survives_forwarding) {
    using namespace std::string_view_literals;

    ruvia::hpack_decoder incoming;
    ruvia::hpack_encoder outgoing(4096);
    std::string relayed;
    const auto forward = [&](std::string_view name, std::string_view value, ruvia::hpack_indexing_policy policy) {
        outgoing.encode_field(relayed, name, value, policy);
        return true;
    };

    // RFC 7541 C.2.2 and C.2.3: ordinary non-indexed and never-indexed differ.
    ASSERT_EQ(incoming.decode("\x04\x0c/sample/path"sv, [](std::string_view name, std::string_view value, ruvia::hpack_indexing_policy policy) {
        EXPECT_EQ(name, ":path");
        EXPECT_EQ(value, "/sample/path");
        EXPECT_EQ(policy, ruvia::hpack_indexing_policy::allow_indexing);
        return true;
    }),
        ruvia::hpack_decode_status::accepted);

    constexpr auto literal =
        "\x10\x08"
        "password"
        "\x06"
        "secret"sv;
    ASSERT_EQ(incoming.decode(literal.substr(0, 6), ruvia::hpack_header_block_end::more_fragments, forward), ruvia::hpack_decode_status::accepted);
    ASSERT_EQ(incoming.decode(literal.substr(6), ruvia::hpack_header_block_end::end_headers, forward), ruvia::hpack_decode_status::accepted);
    ASSERT_FALSE(relayed.empty());
    EXPECT_EQ(static_cast<unsigned char>(relayed.front()) & 0xf0, 0x10);

    ruvia::hpack_decoder peer;
    std::vector<std::pair<std::string, std::string>> decoded;
    EXPECT_EQ(peer.decode(relayed, [&](std::string_view name, std::string_view value) {
        decoded.emplace_back(name, value);
        return true;
    }),
        ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(decoded, (std::vector<std::pair<std::string, std::string>>{{"password", "secret"}}));
}

TEST(RuviaHpackInterop, rfc7541_huffman_blocks_share_table_after_rejection) {
    using namespace std::string_view_literals;

    // RFC 7541 C.4.1 through C.4.3 are consecutive requests on one context.
    constexpr auto first = "\x82\x86\x84\x41\x8c\xf1\xe3\xc2\xe5\xf2\x3a\x6b\xa0\xab\x90\xf4\xff"sv;
    constexpr auto second = "\x82\x86\x84\xbe\x58\x86\xa8\xeb\x10\x64\x9c\xbf"sv;
    constexpr auto third = "\x82\x87\x85\xbf\x40\x88\x25\xa8\x49\xe9\x5b\xa9\x7d\x7f\x89\x25\xa8\x49\xe9\x5b\xb8\xe8\xb4\xbf"sv;
    using fields = std::vector<std::pair<std::string, std::string>>;
    const fields first_request{{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":authority", "www.example.com"}};

    ruvia::hpack_decoder decoder;
    fields decoded;
    const auto collect = [&](std::string_view name, std::string_view value) {
        decoded.emplace_back(name, value);
        return true;
    };
    ASSERT_EQ(decoder.decode(first.substr(0, 9), ruvia::hpack_header_block_end::more_fragments, collect), ruvia::hpack_decode_status::accepted);
    ASSERT_EQ(decoder.decode(first.substr(9), ruvia::hpack_header_block_end::end_headers, collect), ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(decoded, first_request);

    unsigned callbacks = 0;
    const auto reject = [&](std::string_view, std::string_view) {
        ++callbacks;
        return false;
    };
    EXPECT_EQ(decoder.decode(second.substr(0, 1), ruvia::hpack_header_block_end::more_fragments, reject), ruvia::hpack_decode_status::callback_rejected);
    EXPECT_EQ(decoder.decode(second.substr(1), ruvia::hpack_header_block_end::more_fragments, reject), ruvia::hpack_decode_status::callback_rejected);
    EXPECT_EQ(decoder.decode(""sv, ruvia::hpack_header_block_end::end_headers, reject), ruvia::hpack_decode_status::callback_rejected);
    EXPECT_EQ(callbacks, 1U);

    decoded.clear();
    ASSERT_EQ(decoder.decode(third, collect), ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(decoded, (fields{{":method", "GET"}, {":scheme", "https"}, {":path", "/index.html"}, {":authority", "www.example.com"}, {"custom-key", "custom-value"}}));

    decoder.reset();
    decoded.clear();
    // RFC 7541 C.3.1 encodes the same first request without Huffman coding.
    EXPECT_EQ(decoder.decode("\x82\x86\x84\x41\x0f"
                             "www.example.com"sv,
                  collect),
        ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(decoded, first_request);
}

TEST(RuviaHpackInterop, rfc7541_initial_zero_table_size_is_announced_in_empty_block) {
    using namespace std::string_view_literals;
    using fields = std::vector<std::pair<std::string, std::string>>;

    ruvia::hpack_encoder encoder(0);
    ruvia::hpack_decoder decoder;
    decoder.set_max_dynamic_table_size(0);
    fields decoded;
    const auto collect = [&](std::string_view name, std::string_view value) {
        decoded.emplace_back(name, value);
        return true;
    };

    std::string block;
    encoder.encode_headers(block, {});
    ASSERT_EQ(block, "\x20"sv);
    ASSERT_EQ(decoder.decode(block, collect), ruvia::hpack_decode_status::accepted);
    EXPECT_TRUE(decoded.empty());

    block.clear();
    encoder.encode_field(block, ":method", "GET");
    ruvia::hpack_encoder::encode_header(block, "x-label", "spring");
    ASSERT_EQ(decoder.decode(block, collect), ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(decoded, (fields{{":method", "GET"}, {"x-label", "spring"}}));
}

TEST(RuviaHpackInterop, rfc7541_zero_then_restored_table_size_announces_both_updates) {
    using namespace std::string_view_literals;
    using fields = std::vector<std::pair<std::string, std::string>>;

    constexpr std::array<ruvia::http_header_view, 1> headers{{{"x-label", "spring"}}};
    const fields expected{{"x-label", "spring"}};
    ruvia::hpack_encoder encoder(128);
    ruvia::hpack_decoder decoder;
    decoder.set_max_dynamic_table_size(128);
    fields decoded;
    const auto collect = [&](std::string_view name, std::string_view value) {
        decoded.emplace_back(name, value);
        return true;
    };

    std::string block;
    encoder.encode_headers(block, headers);
    ASSERT_EQ(decoder.decode(block, collect), ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(decoded, expected);

    encoder.set_max_dynamic_table_size(0);
    decoder.set_max_dynamic_table_size(0);
    encoder.set_max_dynamic_table_size(128);
    decoder.set_max_dynamic_table_size(128);
    block.clear();
    decoded.clear();
    encoder.encode_headers(block, headers);
    // RFC 7541 §4.2 requires both the smallest and the final size, in that order.
    ASSERT_TRUE(block.starts_with("\x20\x3f\x61"sv));
    ASSERT_EQ(decoder.decode(block, collect), ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(decoded, expected);

    block.clear();
    decoded.clear();
    encoder.encode_headers(block, headers);
    ASSERT_EQ(decoder.decode(block, collect), ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(decoded, expected);
}

TEST(RuviaHpackInterop, rfc7541_table_shrinks_to_zero_then_regrows_across_header_lists) {
    using namespace std::string_view_literals;
    using fields = std::vector<std::pair<std::string, std::string>>;

    constexpr std::array<ruvia::http_header_view, 2> headers{{
        {"x-label", "spring"},
        {"x-region", "west"},
    }};
    const fields expected{{"x-label", "spring"}, {"x-region", "west"}};
    ruvia::hpack_encoder encoder(128);
    ruvia::hpack_decoder decoder;
    decoder.set_max_dynamic_table_size(128);

    std::array<fields, 5> decoded;
    const auto roundtrip = [&](std::size_t index, std::string_view update) {
        SCOPED_TRACE(index);
        std::string block;
        encoder.encode_headers(block, headers);
        ASSERT_TRUE(block.starts_with(update));
        ASSERT_GT(block.size(), update.size());
        EXPECT_NE(static_cast<unsigned char>(block[update.size()]) & 0xe0, 0x20);
        const auto collect = [&](std::string_view name, std::string_view value) {
            // Copy while the callback views are valid, even for indexed fields.
            decoded[index].emplace_back(name, value);
            return true;
        };
        const auto split = update.size() + 1;
        // The first fragment's storage is gone before the continuation arrives.
        ASSERT_EQ(decoder.decode(block.substr(0, split), ruvia::hpack_header_block_end::more_fragments, collect), ruvia::hpack_decode_status::accepted);
        ASSERT_EQ(decoder.decode(std::string_view(block).substr(split), ruvia::hpack_header_block_end::end_headers, collect), ruvia::hpack_decode_status::accepted);
    };

    ASSERT_NO_FATAL_FAILURE(roundtrip(0, "\x3f\x61"sv));  // 128
    ASSERT_NO_FATAL_FAILURE(roundtrip(1, ""sv));
    encoder.set_max_dynamic_table_size(0);
    decoder.set_max_dynamic_table_size(0);
    ASSERT_NO_FATAL_FAILURE(roundtrip(2, "\x20"sv));  // 0
    encoder.set_max_dynamic_table_size(64);
    decoder.set_max_dynamic_table_size(64);
    ASSERT_NO_FATAL_FAILURE(roundtrip(3, "\x3f\x21"sv));  // 64
    ASSERT_NO_FATAL_FAILURE(roundtrip(4, ""sv));

    decoder.reset();
    for (std::size_t index = 0; index < decoded.size(); ++index) {
        SCOPED_TRACE(index);
        EXPECT_EQ(decoded[index], expected);
    }
}

TEST(RuviaHttpPrimitives, stateful_hpack_fragment_decode_and_custom_http2_settings) {
    ruvia::hpack_encoder encoder(4096);
    std::string block;
    encoder.encode_status_field(block, ruvia::http_status::ok);
    const std::array<ruvia::http_header_view, 2> fields{{
        {"x-custom-a", "alpha-dynamic-value"},
        {"authorization", "Bearer secret-never-indexed"},
    }};
    encoder.encode_headers(block, fields);

    ruvia::hpack_decoder decoder;
    decoder.set_max_dynamic_table_size(4096);
    std::vector<std::pair<std::string, std::string>> decoded;
    const auto split = block.size() / 2;
    EXPECT_EQ(decoder.decode(ruvia::as_bytes(block).first(split), ruvia::hpack_header_block_end::more_fragments, [&](std::string_view n, std::string_view v) {
        decoded.emplace_back(std::string(n), std::string(v));
        return true;
    }),
        ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(decoder.decode(ruvia::as_bytes(block).subspan(split), ruvia::hpack_header_block_end::end_headers, [&](std::string_view n, std::string_view v) {
        decoded.emplace_back(std::string(n), std::string(v));
        return true;
    }),
        ruvia::hpack_decode_status::accepted);
    ASSERT_EQ(decoded.size(), std::size_t{3});
    EXPECT_EQ(decoded[0].first, ":status");
    EXPECT_EQ(decoded[0].second, "200");
    EXPECT_EQ(decoded[1].second, "alpha-dynamic-value");
    EXPECT_EQ(decoded[2].second, "Bearer secret-never-indexed");

    encoder.reset();
    decoder.reset();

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

    // Self-aliasing safety on editable_http_headers::remove and http_structured_item::unescape.
    std::vector<ruvia::http_header> raw_headers;
    raw_headers.emplace_back("X-Custom-Long-Header-Name-Exceeding-SSO", "first");
    raw_headers.emplace_back("X-Keep", "kept");
    raw_headers.emplace_back("x-custom-long-header-name-exceeding-sso", "second");
    ruvia::editable_http_headers(raw_headers).remove(raw_headers.front().name());
    ASSERT_EQ(raw_headers.size(), std::size_t{1});
    EXPECT_EQ(raw_headers.front().name(), "X-Keep");

    std::string sf_buffer = R"("escaped\"value\\ok")";
    ruvia::http_structured_parser sf_parser{ruvia::http_structured_text_input{sf_buffer}};
    ruvia::http_structured_item sf_item;
    ASSERT_TRUE(sf_parser.item(sf_item));
    EXPECT_EQ(sf_item.unescape(sf_buffer), "escaped\"value\\ok");
}

TEST(RuviaHttpPrimitives, outbound_bytes_constrains_take_sources_and_stores_borrowed_bytes_for_zero_copy_take_string) {
    static_assert(!std::is_convertible_v<ruvia::http_structured_item&&, ruvia::outbound_bytes>);
    static_assert(!std::is_constructible_v<ruvia::outbound_bytes, ruvia::http_structured_item&&>);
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

TEST(RuviaHttpPrimitives, borrowed_span_const_element_and_structured_parser_zero_budgets) {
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

    const std::string_view sf_input = "a=1";
    EXPECT_THROW((void)ruvia::http_structured_parser(ruvia::http_structured_text_input{sf_input}, {.max_members_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_structured_parser(ruvia::http_structured_text_input{sf_input}, {.max_parameters_ = 0}), std::invalid_argument);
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
