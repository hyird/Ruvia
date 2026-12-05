#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/http2_frame.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_structured_field.h"

TEST(Ruvia, http_structured_scanner_borrows_contiguous_tokens_and_resets_reused_items) {
    const std::string_view source = R"("escaped\"value";note=token, ?1, ?0, 1.25)";
    ruvia::http_structured_parser parser{ruvia::http_structured_text_input{source}};
    ruvia::http_structured_item item;
    ASSERT_TRUE(parser.member(item));
    EXPECT_EQ(item.kind_, ruvia::http_structured_item::kind_type::string);
    EXPECT_EQ(item.text(), R"(escaped\"value)");
    EXPECT_EQ(item.text().data(), source.data() + 1);
    EXPECT_TRUE(item.has_escapes_);
    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ASSERT_TRUE(parser.member(item));
    EXPECT_TRUE(item.boolean_);
    EXPECT_FALSE(item.has_escapes_);
    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ASSERT_TRUE(parser.member(item));
    EXPECT_FALSE(item.boolean_);
    ASSERT_TRUE(parser.consume(','));
    parser.ows();
    ASSERT_TRUE(parser.member(item));
    EXPECT_EQ(item.kind_, ruvia::http_structured_item::kind_type::decimal);
    EXPECT_EQ(item.decimal_.milli_value_, 1250);
    EXPECT_TRUE(item.text().empty());
    EXPECT_TRUE(parser.empty());
}

TEST(Ruvia, http_structured_scanner_retains_folded_quoted_strings_and_escapes) {
    const std::string first = R"("alpha)";
    const std::string second = R"(beta\"tail";note=?1)";
    const std::array headers{ruvia::http_header_view{"Example", first}, ruvia::http_header_view{"Other", "ignored"}, ruvia::http_header_view{"example", second}};
    ruvia::http_structured_parser parser{ruvia::http_structured_header_input{headers.begin(), headers.end(), "EXAMPLE"}};
    ruvia::http_structured_item item;
    ASSERT_TRUE(parser.member(item));
    EXPECT_EQ(item.text(), R"(alpha, beta\"tail)");
    EXPECT_TRUE(item.has_escapes_);
    EXPECT_TRUE(parser.empty());
    auto moved = std::move(item);
    EXPECT_EQ(moved.text(), R"(alpha, beta\"tail)");

    const std::array invalid{ruvia::http_header_view{"Example", R"("alpha\)"}, ruvia::http_header_view{"Example", R"("tail")"}};
    ruvia::http_structured_parser invalid_parser{ruvia::http_structured_header_input{invalid.begin(), invalid.end(), "Example"}};
    EXPECT_FALSE(invalid_parser.member(item));
}

TEST(Ruvia, http_priority_structured_dictionary_types_duplicates_and_parameters) {
    const auto parsed_value = ruvia::parse_http_priority("u=5;note=\"x\", i, extra=(token :YWJj:);p=?0");
    EXPECT_TRUE((parsed_value.index() == 0));
    EXPECT_EQ(*std::get<0>(parsed_value).urgency_, 5);
    EXPECT_TRUE(std::get<0>(parsed_value).incremental_ == true);
    const auto defaults = ruvia::parse_http_priority("u=8, i=42, u=2, u=\"ignored\"");
    EXPECT_TRUE((defaults.index() == 0) && !std::get<0>(defaults).urgency_ && !std::get<0>(defaults).incremental_);
    EXPECT_EQ(std::get<0>(defaults).request_priority().urgency_, 3);
    const auto partial = ruvia::parse_http_priority("u=0");
    EXPECT_TRUE((partial.index() == 0) && std::get<0>(partial).urgency_ == 0 && !std::get<0>(partial).incremental_);
    for (const auto invalid : {"u=", "u=2,", "U=2", "i=?2", "u=1.1234", "u=(x\t y)", "x=\"bad\\q\""}) {
        EXPECT_TRUE((ruvia::parse_http_priority(invalid).index() != 0));
    }
}

TEST(Ruvia, http_priority_ignores_valid_extensions_without_losing_later_members) {
    constexpr std::array headers{
        ruvia::http_header_view{"Priority", R"(u=7; i;tag="a\"b", i=?0;u=1)"},
        ruvia::http_header_view{"priority", R"(ext=(Token:/path;flag -999999999999.999; n=999999999999999 :+/8=:);*meta=?1, empty=(), more="c\\d", u=0)"},
    };
    const auto parsed = ruvia::parse_http_priority(headers);
    const auto* fields = std::get_if<ruvia::http_priority_fields>(&parsed);
    ASSERT_NE(fields, nullptr);
    EXPECT_TRUE(fields->urgency_ == 0);
    EXPECT_TRUE(fields->incremental_ == false);

    const auto extension_only = ruvia::parse_http_priority("extension=();u=0;i");
    const auto* defaults = std::get_if<ruvia::http_priority_fields>(&extension_only);
    ASSERT_NE(defaults, nullptr);
    EXPECT_FALSE(defaults->urgency_.has_value());
    EXPECT_FALSE(defaults->incremental_.has_value());
    EXPECT_EQ(defaults->request_priority().urgency_.value(), 3);
    EXPECT_FALSE(defaults->request_priority().incremental_);
}

TEST(Ruvia, http_priority_extension_keys_do_not_shadow_explicit_defaults) {
    constexpr std::array headers{
        ruvia::http_header_view{"Priority", "i=?0;source=origin, i.preview;mode=thumbnail"},
        ruvia::http_header_view{"priority", "u=3;source=origin, u.fine=2;weight=0.5"},
    };
    const auto parsed = ruvia::parse_http_priority(headers);
    const auto* fields = std::get_if<ruvia::http_priority_fields>(&parsed);
    ASSERT_NE(fields, nullptr);
    EXPECT_EQ(fields->urgency_, 3);
    EXPECT_EQ(fields->incremental_, false);
}

TEST(Ruvia, http_priority_later_field_can_explicitly_disable_incremental_at_low_urgency) {
    struct priority_case {
        std::string_view first_;
        std::string_view last_;
        std::optional<bool> incremental_;
    };
    constexpr std::array cases{
        priority_case{"u=4, i", "u=7, i=?0, i.preview=?1, u.preview=2", false},
        priority_case{"u=4", "u=7, i.preview=?1, u.preview=2", std::nullopt},
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.last_);
        const std::array headers{
            ruvia::http_header_view{"Priority", test.first_},
            ruvia::http_header_view{"priority", test.last_},
        };
        const auto parsed = ruvia::parse_http_priority(headers);
        const auto* fields = std::get_if<ruvia::http_priority_fields>(&parsed);
        ASSERT_NE(fields, nullptr);
        EXPECT_EQ(fields->urgency_, 7);
        EXPECT_EQ(fields->incremental_, test.incremental_);
        const auto request = fields->request_priority();
        EXPECT_EQ(request.urgency_.value(), 7);
        EXPECT_FALSE(request.incremental_);
    }
}

TEST(Ruvia, http_priority_roundtrip_preserves_explicit_and_omitted_defaults) {
    struct priority_case {
        std::string_view input_;
        std::optional<std::uint8_t> urgency_;
        std::optional<bool> incremental_;
    };
    constexpr std::array cases{
        priority_case{"u=5, i", 5, true},
        priority_case{"i=?1, visible, u=5", 5, true},
        priority_case{R"(preview=(image;u=2 "thumbnail");enabled, i=?1;source=origin, i.preview=thumbnail)", std::nullopt, true},
        priority_case{"i=?0, visible, u=3", 3, false},
        priority_case{"visible, u=3", 3, std::nullopt},
        priority_case{"visible, i=?0", std::nullopt, false},
        priority_case{"visible", std::nullopt, std::nullopt},
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.input_);
        const auto parsed = ruvia::parse_http_priority(test.input_);
        const auto* fields = std::get_if<ruvia::http_priority_fields>(&parsed);
        ASSERT_NE(fields, nullptr);
        const auto formatted = ruvia::format_http_priority(*fields);
        const auto roundtrip = ruvia::parse_http_priority(formatted);
        const auto* retained = std::get_if<ruvia::http_priority_fields>(&roundtrip);
        ASSERT_NE(retained, nullptr);
        EXPECT_EQ(retained->urgency_, test.urgency_);
        EXPECT_EQ(retained->incremental_, test.incremental_);
        const auto request = retained->request_priority();
        EXPECT_EQ(request.urgency_.value(), test.urgency_.value_or(3));
        EXPECT_EQ(request.incremental_, test.incremental_.value_or(false));
    }
}

TEST(Ruvia, http_priority_byte_sequences_accept_optional_padding_and_validate_quartets) {
    for (const auto value : {"u=2, i;bytes=:YQ=:", "u=2, i;bytes=:YQ==:", "u=2, i;bytes=:YQ:", "u=2, i;bytes=:YWJj:", "u=2, i;bytes=:YWJ:", "u=2, i;bytes=:YWJ=:", "u=2, i;bytes=:YR==:", "u=2, i, x=:YQ=:", "u=2, i, x=(:YQ=:)", "u=2, i;bytes=::"}) {
        const auto parsed_value = ruvia::parse_http_priority(value);
        EXPECT_TRUE((parsed_value.index() == 0));
        if ((parsed_value.index() == 0)) {
            EXPECT_TRUE(std::get<0>(parsed_value).urgency_ == 2);
            EXPECT_TRUE(std::get<0>(parsed_value).incremental_ == true);
        }
    }
    for (const auto value : {"u=2, i;bytes=:Y:", "u=2, i;bytes=:Y=:", "u=2, i;bytes=:YWJj=:", "u=2, i;bytes=:YWJ==:", "u=2, i;bytes=:YQ===:", "u=2, i;bytes=:Y=Q:", "u=2, i;bytes=:YQ$:", "u=2, i;bytes=:YQ\n:", "u=2, i;bytes=:YQ"}) {
        EXPECT_TRUE((ruvia::parse_http_priority(value).index() != 0));
    }
}

TEST(Ruvia, http_priority_repeated_headers_combine_members_and_replace_invalid_values) {
    const std::array headers{ruvia::http_header_view{"Priority", "u=2, i"}, ruvia::http_header_view{"X-Other", "u=0"}, ruvia::http_header_view{"pRIORITY", "u=\"ignored\""}};
    const auto parsed_value = ruvia::parse_http_priority(headers);
    EXPECT_TRUE((parsed_value.index() == 0) && !std::get<0>(parsed_value).urgency_ && std::get<0>(parsed_value).incremental_ == true);
    const std::array malformed{ruvia::http_header_view{"priority", "u=2"}, ruvia::http_header_view{"priority", "i=?2"}};
    EXPECT_TRUE((ruvia::parse_http_priority(malformed).index() != 0));
    const std::array empty_repeated{ruvia::http_header_view{"priority", ""}, ruvia::http_header_view{"priority", "u=1"}};
    EXPECT_TRUE((ruvia::parse_http_priority(empty_repeated).index() != 0));
    EXPECT_TRUE(std::get<0>(ruvia::parse_http_priority(std::span<const ruvia::http_header_view>{})).request_priority().urgency_ == 3);
}

TEST(Ruvia, http_priority_repeated_fields_match_their_comma_joined_dictionary) {
    const std::array headers{ruvia::http_header_view{"Priority", "extra=\"alpha"}, ruvia::http_header_view{"X-Other", "ignored"}, ruvia::http_header_view{"priority", "beta\", u=1, i"}};
    const auto combined = ruvia::parse_http_priority("extra=\"alpha, beta\", u=1, i");
    EXPECT_TRUE((combined.index() == 0) && std::get<0>(combined).urgency_ == 1 && std::get<0>(combined).incremental_ == true);
    const auto parsed_value = ruvia::parse_http_priority(headers);
    EXPECT_TRUE((parsed_value.index() == 0));
    if (parsed_value.index() == 0) {
        EXPECT_TRUE(std::get<0>(parsed_value).urgency_ == 1);
        EXPECT_TRUE(std::get<0>(parsed_value).incremental_ == true);
    }

    const std::array parameter_headers{ruvia::http_header_view{"priority", "i;note=\"a"}, ruvia::http_header_view{"priority", "b\", u=0"}};
    const auto parameters = ruvia::parse_http_priority(parameter_headers);
    EXPECT_TRUE((parameters.index() == 0));
    if (parameters.index() == 0) {
        EXPECT_TRUE(std::get<0>(parameters).urgency_ == 0);
        EXPECT_TRUE(std::get<0>(parameters).incremental_ == true);
    }
}

TEST(Ruvia, http_priority_repeated_fields_preserve_separators_and_empty_values) {
    const std::array with_empty{ruvia::http_header_view{"Priority", "extra=\"alpha"}, ruvia::http_header_view{"priority", ""}, ruvia::http_header_view{"pRIORITY", "beta\", u=1, i"}};
    const auto parsed_value = ruvia::parse_http_priority(with_empty);
    EXPECT_TRUE((parsed_value.index() == 0) && std::get<0>(parsed_value).urgency_ == 1 && std::get<0>(parsed_value).incremental_ == true);

    const std::array tab_separated{ruvia::http_header_view{"priority", "u=0"}, ruvia::http_header_view{"priority", "\ti"}};
    const auto tab = ruvia::parse_http_priority(tab_separated);
    EXPECT_TRUE((tab.index() == 0) && std::get<0>(tab).urgency_ == 0 && std::get<0>(tab).incremental_ == true);

    const std::array fragments{
        std::array<std::string_view, 2>{"u=1", ""},
        std::array<std::string_view, 2>{"u=1", "\t"},
        std::array<std::string_view, 2>{"u=1, i=?", "1"},
        std::array<std::string_view, 2>{"u=1, i, x=:YQ", ":"},
        std::array<std::string_view, 2>{"u=1", "2, i"},
        std::array<std::string_view, 2>{"x=\"a\\", "\"b\", u=1, i"},
    };
    for (const auto& values : fragments) {
        const std::array headers{ruvia::http_header_view{"priority", values[0]}, ruvia::http_header_view{"priority", values[1]}};
        EXPECT_TRUE(ruvia::parse_http_priority(headers).index() != 0);
    }
}

TEST(Ruvia, http_priority_http2_frame_roundtrips_and_output_bounds) {
    std::array<std::byte, 64> bytes_value{};
    auto h2 = ruvia::encode_http2_priority_update(bytes_value, 5, {.urgency_ = 1, .incremental_ = true});
    EXPECT_TRUE((h2.index() == 0));
    auto decoded = ruvia::decode_http2_priority_update(std::span(bytes_value).subspan(9, std::get<0>(h2) - 9));
    EXPECT_TRUE((decoded.index() == 0) && std::get<0>(decoded).element_id_ == 5 && !std::get<0>(decoded).push_ && std::get<0>(decoded).fields_.urgency_ == 1);
    std::array<char, 64> text_buf{};
    EXPECT_TRUE((ruvia::encode_http_priority(std::span(text_buf).first(1), {.urgency_ = 2}).index() != 0));
    EXPECT_TRUE((ruvia::encode_http2_priority_update(bytes_value, 0, {}).index() != 0));
}

TEST(Ruvia, http_priority_http2_updates_preserve_target_and_reset_omitted_parameters) {
    std::array<std::byte, 32> bytes{};
    const auto check_update = [&](std::uint32_t id, bool push, ruvia::http_priority_fields submitted, std::uint8_t urgency, bool incremental) {
        SCOPED_TRACE(id);
        constexpr auto header_size = ruvia::http2_frame_header_bytes;
        const auto encoded = ruvia::encode_http2_priority_update(bytes, id, submitted);
        const auto* size = std::get_if<std::size_t>(&encoded);
        ASSERT_NE(size, nullptr);
        ASSERT_LE(*size, bytes.size());
        const auto header = ruvia::parse_http2_frame_header(bytes);
        ASSERT_TRUE(header.has_value());
        EXPECT_EQ(header->type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::priority_update));
        EXPECT_EQ(header->stream_id_, 0u);
        ASSERT_EQ(*size, header_size + header->length_);
        ASSERT_GE(header->length_, 4u);
        if (!submitted.urgency_ && !submitted.incremental_) {
            EXPECT_EQ(header->length_, 4u);
        }
        const auto payload = std::span(bytes).subspan(header_size, header->length_);
        const auto decoded = ruvia::decode_http2_priority_update(payload);
        const auto* update = std::get_if<ruvia::http_priority_update>(&decoded);
        ASSERT_NE(update, nullptr);
        EXPECT_EQ(update->element_id_, id);
        EXPECT_EQ(update->push_, push);
        EXPECT_EQ(update->fields_.urgency_.has_value(), submitted.urgency_.has_value());
        EXPECT_EQ(update->fields_.incremental_, submitted.incremental_);
        EXPECT_EQ(update->fields_.request_priority().urgency_.value(), urgency);
        EXPECT_EQ(update->fields_.request_priority().incremental_, incremental);
    };
    // HTTP/2 uses a fixed-width 31-bit target instead of a QUIC varint.
    check_update(0x7fffffff, false, {.urgency_ = 7, .incremental_ = true}, 7, true);
    check_update(0x7fffffff, false, {.incremental_ = false}, 3, false);
    check_update(0x7fffffff, false, {}, 3, false);
    check_update(0x7ffffffe, true, {.urgency_ = 0}, 0, false);
}

TEST(Ruvia, http_priority_http2_complete_dictionary_roundtrip_keeps_explicit_false) {
    constexpr char payload[] =
        "\x00\x00\x00\x03"
        R"(i=?0;source=origin, ext=(image "preview");enabled, u=5)";
    const auto decoded = ruvia::decode_http2_priority_update(ruvia::as_bytes(std::string_view(payload, sizeof(payload) - 1)));
    const auto* update = std::get_if<ruvia::http_priority_update>(&decoded);
    ASSERT_NE(update, nullptr);
    EXPECT_EQ(update->element_id_, 3u);
    EXPECT_EQ(update->fields_.urgency_, 5);
    EXPECT_EQ(update->fields_.incremental_, false);

    std::array<std::byte, 64> wire{};
    const auto encoded = ruvia::encode_http2_priority_update(wire, 3, update->fields_);
    const auto* size = std::get_if<std::size_t>(&encoded);
    ASSERT_NE(size, nullptr);
    ASSERT_GE(*size, ruvia::http2_frame_header_bytes);
    ASSERT_LE(*size, wire.size());
    const auto roundtrip = ruvia::decode_http2_priority_update(std::span(wire).first(*size).subspan(ruvia::http2_frame_header_bytes));
    const auto* retained = std::get_if<ruvia::http_priority_update>(&roundtrip);
    ASSERT_NE(retained, nullptr);
    EXPECT_EQ(retained->fields_.urgency_, 5);
    EXPECT_EQ(retained->fields_.incremental_, false);

    // A response hint that only sets urgency does not ask to disable incremental delivery.
    const auto hint = ruvia::parse_http_priority("ext=(image \"preview\");enabled, u=5");
    const auto* fields = std::get_if<ruvia::http_priority_fields>(&hint);
    ASSERT_NE(fields, nullptr);
    EXPECT_EQ(fields->urgency_, 5);
    EXPECT_FALSE(fields->incremental_.has_value());
}

TEST(Ruvia, http_priority_rejects_wide_local_urgency_without_replacing_an_existing_signal) {
    std::array<char, 64> bytes{};
    const auto rejects = [&](auto input) {
        try {
            (void)ruvia::encode_http_priority(bytes, {.urgency_ = input});
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    for (const auto input : std::array<std::int64_t, 7>{std::numeric_limits<std::int64_t>::min(), -256, -1, 8, 256, 259, std::numeric_limits<std::int64_t>::max()}) {
        EXPECT_TRUE(rejects(input));
    }
    EXPECT_TRUE(rejects(std::numeric_limits<std::uint64_t>::max()));

    ruvia::http_priority_fields fields{.urgency_ = 2, .incremental_ = true};
    bool rejected = false;
    try {
        fields.urgency_ = 259;
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
    const auto encoded = ruvia::encode_http_priority(bytes, fields);
    EXPECT_TRUE(encoded.index() == 0);
    if (const auto* count = std::get_if<std::size_t>(&encoded)) {
        const auto reparsed = ruvia::parse_http_priority(std::string_view(bytes.data(), *count));
        EXPECT_TRUE(reparsed.index() == 0);
        if (const auto* retained = std::get_if<ruvia::http_priority_fields>(&reparsed)) {
            EXPECT_TRUE(retained->urgency_ == 2);
            EXPECT_TRUE(retained->incremental_ == true);
        }
    }
}

TEST(Ruvia, http_priority_ignores_out_of_range_peer_urgency_instead_of_narrowing_it) {
    // RFC 9218 section 4 requires ignoring successfully parsed values outside
    // the urgency domain, including one that replaces a valid earlier member.
    for (const auto value : {"u=-256", "u=-1", "u=8", "u=256", "u=259", "u=2, u=256"}) {
        const auto parsed = ruvia::parse_http_priority(value);
        EXPECT_TRUE(parsed.index() == 0);
        if (const auto* fields = std::get_if<ruvia::http_priority_fields>(&parsed)) {
            EXPECT_TRUE(!fields->urgency_.has_value());
            EXPECT_TRUE(fields->request_priority().urgency_ == 3);
        }
    }
    const auto maximum = ruvia::parse_http_priority("u=7, i=?0");
    EXPECT_TRUE(maximum.index() == 0);
    if (const auto* fields = std::get_if<ruvia::http_priority_fields>(&maximum)) {
        EXPECT_TRUE(fields->urgency_ == 7);
        EXPECT_TRUE(fields->incremental_ == false);
    }
}
