#include "ruvia/json_value.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

TEST(Ruvia, json_value_header_is_self_contained_for_document_parsing_and_extraction) {
    const auto parsed = ruvia::json_object::parse("{\"id\":42,\"name\":\"ruvia\",\"tags\":[\"http\",\"db\"],\"nested\":{\"ok\":true}}");
    ASSERT_TRUE(parsed.has_value());
    const auto& obj = parsed.value();
    const auto id = obj.get<std::int64_t>("id").take_value();
    const auto name = obj.get<ruvia::string>("name").take_value();
    const auto tags = obj.get<ruvia::array<ruvia::string>>("tags").take_value();
    const auto nested = obj.get<ruvia::json_object>("nested").take_value();
    ASSERT_TRUE(id.has_value());
    EXPECT_EQ(*id, 42);
    ASSERT_TRUE(name.has_value());
    EXPECT_EQ(name->view(), "ruvia");
    ASSERT_TRUE(tags.has_value());
    ASSERT_EQ(tags->size(), std::size_t{2});
    EXPECT_EQ((*tags)[0].view(), "http");
    EXPECT_EQ((*tags)[1].view(), "db");
    ASSERT_TRUE(nested.has_value());
    const auto ok = nested->get<bool>("ok").take_value();
    ASSERT_TRUE(ok.has_value());
    EXPECT_TRUE(*ok);
    std::string nested_wire;
    ruvia::append_json(nested_wire, *nested);
    EXPECT_EQ(nested_wire, "{\"ok\":true}");

    const auto scalar = ruvia::json_value::parse("125").take_value();
    const auto num = scalar.get<std::uint32_t>();
    ASSERT_TRUE(num.has_value());
    EXPECT_EQ(*num, 125U);
}

TEST(Ruvia, json_value_extracts_exact_decimal_from_exponent_notation) {
    constexpr std::pair<std::string_view, std::string_view> cases[]{
        {"1.25e2", "125"},
        {"-12.34E-01", "-1.234"},
        {"0.000123E+002", "0.0123"},
        {"123e2", "12300"},
        {"1.234567890123456789012345678e+027", "1234567890123456789012345678"},
        {"10e-29", "0.0000000000000000000000000001"},
        {"-0.0E+30", "0"},
    };
    for (const auto& [wire, expected] : cases) {
        SCOPED_TRACE(wire);
        const auto parsed = ruvia::json_value::parse(wire);
        ASSERT_TRUE(parsed.has_value());
        const auto value = parsed.value().get<ruvia::decimal>();
        ASSERT_TRUE(value.has_value());
        EXPECT_EQ(*value, ruvia::decimal(expected));
    }
    for (const auto wire : {"1e28", "1e-29", "1.2345678901234567890123456789e0"}) {
        SCOPED_TRACE(wire);
        const auto parsed = ruvia::json_value::parse(wire);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_FALSE(parsed.value().get<ruvia::decimal>().has_value());
    }
}

TEST(Ruvia, json_value_round_trips_unicode_nested_structure) {
    using namespace std::string_view_literals;
    const auto parsed = ruvia::json_value::parse(
        R"({"mixed":[null,false,{},[],{"\u00e9\uD834\uDd1E\u0000":"raw 雪 \udbFF\uDfFF\n\u0000\uFEFF"}]})");
    ASSERT_TRUE(parsed.has_value());
    std::string wire;
    ruvia::append_json(wire, parsed.value());
    const auto reparsed = ruvia::json_value::parse(wire);
    ASSERT_TRUE(reparsed.has_value());
    const auto members = reparsed.value().get<ruvia::array<ruvia::json_value>>("mixed").take_value();
    ASSERT_TRUE(members.has_value());
    ASSERT_EQ(members->size(), 5U);
    EXPECT_TRUE((*members)[0].is_null());
    EXPECT_EQ((*members)[1].get<bool>(), false);
    EXPECT_TRUE((*members)[2].is_object());
    EXPECT_TRUE((*members)[3].is_array());
    const auto text = (*members)[4].get<ruvia::string>("é𝄞\0"sv).take_value();
    ASSERT_TRUE(text.has_value());
    EXPECT_EQ(text->view(), "raw 雪 \xF4\x8F\xBF\xBF\n\0\xEF\xBB\xBF"sv);

    constexpr auto original = "\xEF\xBB\xBF\0\t雪𝄞\xE2\x80\xA8\xE2\x80\xA9\\\""sv;
    std::string encoded;
    ruvia::append_json_string(encoded, original);
    const auto written = ruvia::json_value::parse(encoded);
    ASSERT_TRUE(written.has_value());
    const auto decoded = written.value().get<ruvia::string>();
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->view(), original);
}

TEST(Ruvia, json_value_round_trips_adjacent_surrogate_pairs_and_utf8_keys) {
    // RFC 8259 §§7–8: escaped surrogate pairs and literal UTF-8 represent the same characters.
    constexpr std::string_view escaped = R"({"track-\uD834\uDD1E":"intro \ud83d\ude00\uD83D\uDe03 end","track-\ud834\udd22":"encore"})";
    constexpr std::string_view literal = R"({"track-𝄞":"intro 😀😃 end","track-𝄢":"encore"})";
    constexpr std::pair<std::string_view, std::string_view> expected[]{
        {"track-𝄞", "intro 😀😃 end"},
        {"track-𝄢", "encore"},
    };

    const auto parsed = ruvia::json_value::parse(escaped);
    ASSERT_TRUE(parsed.has_value());
    const auto members = parsed.value().get<ruvia::map<ruvia::string>>();
    ASSERT_TRUE(members.has_value());
    for (const auto& [key, text] : expected) {
        SCOPED_TRACE(key);
        const auto* value = members->find(key);
        ASSERT_NE(value, nullptr);
        EXPECT_EQ(value->view(), text);
    }
    std::string written;
    ruvia::append_json(written, parsed.value());

    for (const auto wire : {escaped, literal, std::string_view(written)}) {
        SCOPED_TRACE(wire);
        const auto object = ruvia::json_object::parse(wire);
        ASSERT_TRUE(object.has_value());
        for (const auto& [key, text] : expected) {
            SCOPED_TRACE(key);
            const auto value = object.value().get<ruvia::string>(key).take_value();
            ASSERT_TRUE(value.has_value());
            EXPECT_EQ(value->view(), text);
        }
    }
}

TEST(Ruvia, json_value_accepts_numeric_boundaries) {
    const auto number = []<typename value_type>(std::string_view wire, value_type expected) {
        SCOPED_TRACE(wire);
        const auto parsed = ruvia::json_value::parse(wire);
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed.value().get<value_type>(), expected);
    };
    number("-9223372036854775808", std::numeric_limits<std::int64_t>::min());
    number("9223372036854775807", std::numeric_limits<std::int64_t>::max());
    number("18446744073709551615", std::numeric_limits<std::uint64_t>::max());
    number("0.000125E+003", 0.125);
    number("1.7976931348623157e308", std::numeric_limits<double>::max());
    number("2.2250738585072014e-308", std::numeric_limits<double>::min());
    number("5e-324", std::numeric_limits<double>::denorm_min());
    number("3.4028234663852886e38", std::numeric_limits<float>::max());
    number("1e-45", std::numeric_limits<float>::denorm_min());

    const auto signed_zero = ruvia::json_value::parse("-0.000e+10");
    ASSERT_TRUE(signed_zero.has_value());
    const auto zero = signed_zero.value().get<double>();
    ASSERT_TRUE(zero.has_value());
    EXPECT_EQ(*zero, 0.0);
    EXPECT_TRUE(std::signbit(*zero));
}

TEST(Ruvia, json_value_cursor_retries_split_unicode_and_number) {
    constexpr std::string_view wire = R"(["雪\uD834\uDD1E",1E+002,{"ok":true}] false)";
    const auto array_end = wire.find(']') + 1;
    for (std::size_t split = 1; split < array_end; ++split) {
        auto input = wire.substr(0, split);
        EXPECT_FALSE(ruvia::skip_json_value(input, 0)) << split;
        EXPECT_EQ(input, wire.substr(0, split));
    }
    auto input = wire;
    ASSERT_TRUE(ruvia::skip_json_value(input, 0));
    EXPECT_EQ(input, " false");
    EXPECT_TRUE(ruvia::skip_json_value(input, 0));
    EXPECT_TRUE(input.empty());
}

TEST(Ruvia, json_value_parse_enforces_representation_byte_quota) {
    constexpr std::string_view wire = R"(["alpha","beta","gamma","delta"])";
    EXPECT_FALSE(ruvia::json_value::parse(wire, {.max_representation_bytes_ = 0}).has_value());
    EXPECT_FALSE(ruvia::json_value::parse(std::string(wire), {.max_representation_bytes_ = 0}).has_value());

    const auto bounded = ruvia::json_value::parse(std::string(wire), {.max_representation_bytes_ = sizeof(ruvia::json_value) + wire.size() + 64U});
    ASSERT_TRUE(bounded.has_value());
    EXPECT_EQ(bounded.value().view(), wire);

    constexpr std::string_view object_wire = R"({"key":"value","list":[1,2,3]})";
    EXPECT_FALSE(ruvia::json_object::parse(std::string(object_wire) + "   ", {.max_representation_bytes_ = 0}).has_value());
    EXPECT_FALSE(ruvia::json_object::parse(std::string(object_wire) + "   ", {.max_representation_bytes_ = object_wire.size()}).has_value());
    const auto bounded_object = ruvia::json_object::parse(std::string(object_wire) + "   ", {.max_representation_bytes_ = 4096U});
    ASSERT_TRUE(bounded_object.has_value());
    const auto key_value = bounded_object.value().get<ruvia::string>("key").take_value();
    ASSERT_TRUE(key_value.has_value());
    EXPECT_EQ(key_value->view(), std::string_view("value"));
}
