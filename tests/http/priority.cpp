#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "ruvia/http2_frame.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"

namespace {

void expect_priority_fields(const ruvia::http_priority_fields& parsed, std::optional<std::uint8_t> urgency, std::optional<bool> incremental) {
    EXPECT_EQ(parsed.urgency_, urgency);
    EXPECT_EQ(parsed.incremental_, incremental);
    EXPECT_EQ(parsed.request_priority().urgency_.value(), urgency.value_or(3));
    EXPECT_EQ(parsed.request_priority().incremental_, incremental.value_or(false));
}

void expect_priority_fields(const tl::expected<ruvia::http_priority_fields, ruvia::http_priority_error>& parsed, std::optional<std::uint8_t> urgency, std::optional<bool> incremental) {
    ASSERT_TRUE(parsed.has_value());
    expect_priority_fields(*parsed, urgency, incremental);
}

}  // namespace

TEST(Ruvia, http_priority_dictionary_roundtrip_and_out_of_range_peers) {
    expect_priority_fields(ruvia::parse_http_priority("u=-0, ext=(00.1 -0.0 1.00), i;weight=0.120"), 0, true);
    expect_priority_fields(ruvia::parse_http_priority("u=02"), 2, std::nullopt);
    for (const auto& [input, urgency, incremental] : std::array<std::tuple<std::string_view, std::optional<std::uint8_t>, std::optional<bool>>, 13>{{{"u=5;note=\"x\", i, extra=(token :YWJj:);p=?0", 5, true}, {"u=8, i=42, u=2, u=\"ignored\"", std::nullopt, std::nullopt}, {"u=0", 0, std::nullopt}, {"u=7, i=?0", 7, false}, {"extension=();u=0;i", std::nullopt, std::nullopt}, {"u=5, i", 5, true}, {"i=?1, visible, u=5", 5, true}, {R"(preview=(image;u=2 "thumbnail");enabled, i=?1;source=origin, i.preview=thumbnail)", std::nullopt, true}, {"i=?0, visible, u=3", 3, false}, {"visible, u=3", 3, std::nullopt}, {"visible, i=?0", std::nullopt, false}, {"visible", std::nullopt, std::nullopt}, {R"(ext=(image "preview");enabled, u=5)", 5, std::nullopt}}}) {
        SCOPED_TRACE(input);
        const auto parsed = ruvia::parse_http_priority(input);
        expect_priority_fields(parsed, urgency, incremental);
        if (parsed) {
            expect_priority_fields(ruvia::parse_http_priority(ruvia::format_http_priority(*parsed)), urgency, incremental);
        }
    }
    // RFC 9651 §4.2: last occurrence wins on receipt, including parameters.
    expect_priority_fields(ruvia::parse_http_priority("u=4, u=2;a=1;a=2, i"), 2, true);
    // RFC 9218 §4 ignores parsed urgency values outside 0..7, including when replacing a valid member.
    for (const std::string_view out_of_range : {"u=-256", "u=-1", "u=8", "u=256", "u=259", "u=2, u=256"}) {
        expect_priority_fields(ruvia::parse_http_priority(out_of_range), std::nullopt, std::nullopt);
    }
    for (const std::string_view invalid : {"u=", "u=2,", "U=2", "i=?2", "u=1.1234", "u=(x\t y)", "x=\"bad\\q\""}) {
        EXPECT_FALSE(ruvia::parse_http_priority(invalid).has_value()) << invalid;
    }
}

TEST(Ruvia, http_priority_byte_sequences_validate_padding_and_quartets) {
    for (const std::string_view value : {"u=2, i;bytes=:YQ=:", "u=2, i;bytes=:YQ==:", "u=2, i;bytes=:YQ:", "u=2, i;bytes=:YWJj:", "u=2, i;bytes=:YWJ:", "u=2, i;bytes=:YWJ=:", "u=2, i;bytes=:YR==:", "u=2, i, x=:YQ=:", "u=2, i, x=(:YQ=:)", "u=2, i;bytes=::"}) {
        expect_priority_fields(ruvia::parse_http_priority(value), 2, true);
    }
    for (const std::string_view value : {"u=2, i;bytes=:Y:", "u=2, i;bytes=:Y=:", "u=2, i;bytes=:YWJj=:", "u=2, i;bytes=:YWJ==:", "u=2, i;bytes=:YQ===:", "u=2, i;bytes=:Y=Q:", "u=2, i;bytes=:YQ$:", "u=2, i;bytes=:YQ\n:", "u=2, i;bytes=:YQ"}) {
        EXPECT_FALSE(ruvia::parse_http_priority(value).has_value()) << value;
    }
}

TEST(Ruvia, http_priority_display_strings_preserve_field_line_joins) {
    const std::array headers{ruvia::http_header_view{"Priority", R"(title=%"caf%c3%a9)"}, ruvia::http_header_view{"priority", R"(%22tea%22";flag, u=2, i)"}};
    expect_priority_fields(ruvia::parse_http_priority(headers), 2, true);

    for (const auto first : {R"(title=%"%)", R"(title=%"a%c)", R"(title=%"%c3)", R"(title=%"%C3%a9)"}) {
        const std::array split{ruvia::http_header_view{"Priority", first}, ruvia::http_header_view{"priority", R"(abc", u=2)"}};
        EXPECT_FALSE(ruvia::parse_http_priority(split).has_value()) << first;
    }
}

TEST(Ruvia, http_priority_repeated_headers_combine_and_validate_boundaries) {
    expect_priority_fields(ruvia::parse_http_priority("u=2 \t,\ti; flag,x=( a  b ), y=( )"), 2, true);
    const std::vector<std::tuple<std::vector<ruvia::http_header_view>, std::optional<std::uint8_t>, std::optional<bool>>> valid_cases{
        {{}, std::nullopt, std::nullopt},
        {{{"Priority", R"(u=7; i;tag="a\"b", i=?0;u=1)"}, {"priority", R"(ext=(Token:/path;flag -999999999999.999; n=999999999999999 :+/8=:);*meta=?1, empty=(), more="c\\d", u=0)"}}, 0, false},
        {{{"Priority", "i=?0;source=origin, i.preview;mode=thumbnail"}, {"priority", "u=3;source=origin, u.fine=2;weight=0.5"}}, 3, false},
        {{{"Priority", "u=4, i"}, {"priority", "u=7, i=?0, i.preview=?1, u.preview=2"}}, 7, false},
        {{{"Priority", "u=4;at=@-1"}, {"priority", R"(ext=(%"demo" @0), i)"}}, 4, true},
        {{{"Priority", "u=4"}, {"priority", "u=7, i.preview=?1, u.preview=2"}}, 7, std::nullopt},
        {{{"Priority", "u=2, i"}, {"X-Other", "u=0"}, {"pRIORITY", "u=\"ignored\""}}, std::nullopt, true},
        {{{"Priority", "extra=\"alpha"}, {"X-Other", "ignored"}, {"priority", "beta\", u=1, i"}}, 1, true},
        {{{"priority", "i;note=\"a"}, {"priority", "b\", u=0"}}, 0, true},
        {{{"Priority", "extra=\"alpha"}, {"priority", ""}, {"pRIORITY", "beta\", u=1, i"}}, 1, true},
        {{{"priority", "u=0"}, {"priority", "\ti"}}, 0, true},
    };
    for (const auto& [headers, urgency, incremental] : valid_cases) {
        expect_priority_fields(ruvia::parse_http_priority(headers), urgency, incremental);
    }
    expect_priority_fields(ruvia::parse_http_priority("extra=\"alpha, beta\", u=1, i"), 1, true);

    for (const auto& pair : std::array<std::array<std::string_view, 2>, 8>{{{"u=2", "i=?2"}, {"", "u=1"}, {"u=1", ""}, {"u=1", "\t"}, {"u=1, i=?", "1"}, {"u=1, i, x=:YQ", ":"}, {"u=1", "2, i"}, {"x=\"a\\", "\"b\", u=1, i"}}}) {
        const std::array headers{ruvia::http_header_view{"priority", pair[0]}, ruvia::http_header_view{"priority", pair[1]}};
        EXPECT_FALSE(ruvia::parse_http_priority(headers).has_value()) << pair[0] << " | " << pair[1];
    }
}

TEST(Ruvia, http_priority_http2_frame_roundtrips_and_output_bounds) {
    std::array<std::byte, 64> bytes{};
    // HTTP/2 uses a fixed-width 31-bit target instead of a QUIC varint; omitted parameters reset to defaults.
    for (const auto& [id, push, submitted, urgency, incremental] : std::array<std::tuple<std::uint32_t, bool, ruvia::http_priority_fields, std::uint8_t, bool>, 5>{{{5, false, {.urgency_ = 1, .incremental_ = true}, 1, true}, {0x7fffffff, false, {.urgency_ = 7, .incremental_ = true}, 7, true}, {0x7fffffff, false, {.incremental_ = false}, 3, false}, {0x7fffffff, false, {}, 3, false}, {0x7ffffffe, true, {.urgency_ = 0}, 0, false}}}) {
        SCOPED_TRACE(id);
        const auto encoded = ruvia::encode_http2_priority_update(bytes, id, submitted);
        ASSERT_TRUE(encoded.has_value() && *encoded <= bytes.size());
        const auto header = ruvia::parse_http2_frame_header(bytes);
        ASSERT_TRUE(header.has_value());
        EXPECT_TRUE(header->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::priority_update) && header->stream_id_ == 0U && *encoded == ruvia::http2_frame_header_bytes + header->length_ && header->length_ >= 4U);
        if (!submitted.urgency_ && !submitted.incremental_) {
            EXPECT_EQ(header->length_, 4U);
        }
        const auto decoded = ruvia::decode_http2_priority_update(std::span(bytes).subspan(ruvia::http2_frame_header_bytes, header->length_));
        ASSERT_TRUE(decoded.has_value());
        EXPECT_TRUE(decoded->element_id_ == id && decoded->push_ == push && decoded->fields_.urgency_.has_value() == submitted.urgency_.has_value() && decoded->fields_.incremental_ == submitted.incremental_);
        EXPECT_TRUE(decoded->fields_.request_priority().urgency_.value() == urgency && decoded->fields_.request_priority().incremental_ == incremental);
    }

    constexpr char payload[] =
        "\x00\x00\x00\x03"
        R"(i=?0;source=origin, ext=(image "preview");enabled, u=5)";
    const auto decoded = ruvia::decode_http2_priority_update(ruvia::as_bytes(std::string_view(payload, sizeof(payload) - 1)));
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->element_id_, 3U);
    expect_priority_fields(decoded->fields_, 5, false);
    const auto reencoded = ruvia::encode_http2_priority_update(bytes, 3, decoded->fields_);
    ASSERT_TRUE(reencoded.has_value());
    const auto reencoded_payload = std::span(bytes).first(*reencoded).subspan(ruvia::http2_frame_header_bytes);
    ASSERT_GE(reencoded_payload.size(), 4U);
    EXPECT_EQ(ruvia::as_chars(reencoded_payload.subspan(4)), "u=5, i=?0");
    const auto roundtrip = ruvia::decode_http2_priority_update(reencoded_payload);
    ASSERT_TRUE(roundtrip.has_value());
    expect_priority_fields(roundtrip->fields_, 5, false);

    // Output-too-small errors leave buffers untouched; stream 0 is rejected.
    const auto written = bytes;
    const auto frame_small = ruvia::encode_http2_priority_update(std::span(bytes).first(*reencoded - 1), 7, {.urgency_ = 6, .incremental_ = false});
    EXPECT_TRUE(!frame_small.has_value() && frame_small.error() == ruvia::http_priority_error::output_too_small && bytes == written);
    EXPECT_FALSE(ruvia::encode_http2_priority_update(bytes, 0, {}).has_value());

    constexpr std::string_view expected = "u=2, i=?0";
    constexpr ruvia::http_priority_fields fields{.urgency_ = 2, .incremental_ = false};
    std::array<char, expected.size() - 1> small_buf{};
    small_buf.fill('X');
    const auto untouched = small_buf;
    const auto text_small = ruvia::encode_http_priority(small_buf, fields);
    EXPECT_TRUE(!text_small.has_value() && text_small.error() == ruvia::http_priority_error::output_too_small && small_buf == untouched);
    std::array<char, expected.size()> exact{};
    const auto encoded_text = ruvia::encode_http_priority(exact, fields);
    ASSERT_TRUE(encoded_text.has_value());
    EXPECT_TRUE(std::string_view(exact.data(), *encoded_text) == expected && ruvia::format_http_priority(fields) == expected);
}

TEST(Ruvia, http_priority_rejects_wide_local_urgency_without_mutating_existing_fields) {
    std::array<char, 64> bytes{};
    for (const auto input : std::array<std::int64_t, 7>{std::numeric_limits<std::int64_t>::min(), -256, -1, 8, 256, 259, std::numeric_limits<std::int64_t>::max()}) {
        EXPECT_THROW((void)ruvia::encode_http_priority(bytes, {.urgency_ = input}), std::invalid_argument);
    }
    EXPECT_THROW((void)ruvia::encode_http_priority(bytes, {.urgency_ = std::numeric_limits<std::uint64_t>::max()}), std::invalid_argument);

    ruvia::http_priority_fields fields{.urgency_ = 2, .incremental_ = true};
    EXPECT_THROW(fields.urgency_ = 259, std::invalid_argument);
    const auto encoded = ruvia::encode_http_priority(bytes, fields);
    ASSERT_TRUE(encoded.has_value());
    expect_priority_fields(ruvia::parse_http_priority(std::string_view(bytes.data(), *encoded)), 2, true);
}
