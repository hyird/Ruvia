#include "ruvia/json_value.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/json_builder.h"
#include "ruvia/model_containers.h"

namespace {

template <typename value_type>
std::optional<value_type> parse_get(std::string_view wire, ruvia::json_parse_options options = {}) {
    const auto parsed = ruvia::json_value_view::parse(wire, options);
    return parsed ? parsed.value().get<value_type>() : std::nullopt;
}

void expect_pointer_text(const ruvia::json_value& root, std::string_view path, std::string_view expected) {
    int calls = 0;
    EXPECT_TRUE(root.visit_pointer(path, [&](const ruvia::json_value& v) {
        ++calls;
        EXPECT_EQ(v.view(), expected);
    })) << path;
    EXPECT_EQ(calls, 1);
}

}  // namespace

TEST(Ruvia, json_value_header_is_self_contained_for_document_parsing_and_extraction) {
    const auto obj = ruvia::json_object::parse(R"({"id":42,"name":"ruvia","tags":["http","db"],"nested":{"ok":true}})").value();
    const auto tags = obj.get<ruvia::model_array<std::string>>("tags").take_value();
    const auto nested = obj.get<ruvia::json_object>("nested").take_value();
    ASSERT_TRUE(tags && tags->size() == 2U && nested);
    std::string nested_wire;
    ruvia::append_json(nested_wire, *nested);
    EXPECT_TRUE(obj.get<std::int64_t>("id").take_value() == 42 && obj.get<std::string>("name").take_value() == "ruvia" && (*tags)[0] == "http" && (*tags)[1] == "db" && nested->get<bool>("ok").take_value() == true && nested_wire == R"({"ok":true})" && parse_get<std::uint32_t>("125") == 125U);
}

TEST(Ruvia, json_document_accepts_one_leading_utf8_bom_without_reemitting_it) {
    constexpr std::string_view wire = "\xEF\xBB\xBF \t{\"id\":42}\n";
    const auto view = ruvia::json_object_view::parse(wire);
    ASSERT_TRUE(view.has_value());
    EXPECT_EQ(ruvia::to_json(*view), wire.substr(3));
    EXPECT_EQ(view->get<int>("id").take_value(), 42);

    const auto owned = ruvia::json_value::parse(std::string(wire));
    ASSERT_TRUE(owned.has_value());
    EXPECT_EQ(owned->view(), R"({"id":42})");
    expect_pointer_text(*owned, "/id", "42");
    for (const auto invalid : {"\xEF\xBB\xBF\xEF\xBB\xBF{}", " \xEF\xBB\xBF{}", "[\xEF\xBB\xBF{}]", "{}\xEF\xBB\xBF"}) {
        EXPECT_FALSE(ruvia::json_value::parse(invalid).has_value());
    }
}

TEST(Ruvia, json_value_from_owns_text_and_indexes_scalars_and_containers) {
    using namespace std::string_view_literals;
    using ruvia::json_value;
    std::string source("雪\n\"\\\0end"sv);
    const auto text = json_value::from(std::string_view(source));
    source.clear();
    EXPECT_TRUE(text.is_string());
    EXPECT_EQ(text.get<std::string>(), "雪\n\"\\\0end"sv);
    EXPECT_EQ(text.get_coerced<std::string>(), "雪\n\"\\\0end"sv);
    const auto literal = json_value::from("false");
    EXPECT_TRUE(literal.is_string());
    EXPECT_EQ(literal.get_coerced<bool>(), false);
    const auto integer = json_value::from(std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(integer.get<std::uint64_t>(), std::numeric_limits<std::uint64_t>::max());
    EXPECT_FALSE(integer.get<std::string>());
    EXPECT_EQ(integer.get_coerced<std::string>(), "18446744073709551615");
    const auto zero = json_value::from(-0.0);
    const auto number = zero.get<double>();
    ASSERT_TRUE(number);
    EXPECT_TRUE(std::signbit(*number));
    EXPECT_TRUE(json_value::from(std::numeric_limits<double>::infinity()).is_null());
    EXPECT_TRUE(json_value::from(std::numeric_limits<float>::quiet_NaN()).is_null());
    EXPECT_TRUE(json_value::from(nullptr).is_null());
    EXPECT_TRUE(json_value::from(std::optional<int>{}).is_null());

    ruvia::model_array<json_value> items;
    items.push_back(json_value::from(std::optional<bool>{false}));
    items.push_back(json_value::from(ruvia::decimal("12.50")));
    ruvia::model_map<ruvia::model_array<json_value>> fields;
    fields.insert_or_assign("a/b", std::move(items));
    const auto result = json_value::from(fields);
    expect_pointer_text(result, "/a~1b/0", "false");
    EXPECT_TRUE(result.visit_pointer("/a~1b/1", [](const json_value& item) {
        EXPECT_TRUE(item.is_string());
        EXPECT_EQ(item.get<ruvia::decimal>(), ruvia::decimal("12.50"));
    }));
}

TEST(Ruvia, json_value_get_coerced_is_local_and_preserves_scalar_spelling) {
    using ruvia::json_value;
    const auto digits = json_value::parse(R"("1844674407370955161\u0035")").value();
    EXPECT_EQ(digits.get_coerced<std::uint64_t>(), std::numeric_limits<std::uint64_t>::max());
    EXPECT_FALSE(digits.get<std::uint64_t>());
    EXPECT_FALSE(digits.get_coerced<std::int64_t>());
    const auto exponent = json_value::parse(" \t -1.250E+02\n").value();
    const auto spelling = exponent.get_coerced<std::string>();
    ASSERT_TRUE(spelling);
    EXPECT_EQ(*spelling, "-1.250E+02");
    EXPECT_FALSE(exponent.get_coerced<int>());
    const auto number = json_value::from(std::string("-1.250E+02"));
    EXPECT_EQ(number.get_coerced<double>(), -125.0);
    EXPECT_FALSE(number.get<double>());
    for (const bool flag : {false, true}) {
        const auto boolean = json_value::from(flag);
        EXPECT_EQ(boolean.get_coerced<int>(), flag ? 1 : 0);
        EXPECT_FALSE(boolean.get<std::string>());
        EXPECT_EQ(boolean.get_coerced<std::string>(), flag ? "true" : "false");
        EXPECT_FALSE(boolean.get<int>());
        EXPECT_FALSE(boolean.get_coerced<double>());
        const auto numeric = json_value::from(flag ? 1 : 0);
        EXPECT_EQ(numeric.get_coerced<bool>(), flag);
        EXPECT_FALSE(numeric.get<bool>());
        const auto quoted = json_value::from(flag ? "1" : "0");
        EXPECT_EQ(quoted.get_coerced<bool>(), flag);
    }
}

TEST(Ruvia, json_value_get_coerced_rejects_partial_out_of_range_and_non_scalars) {
    using ruvia::json_value;
    for (const auto input : {"", " 1", "1 ", "1x", "1e", "1e+", "1.", "inf", "NaN", "1e999", "1e-999"}) {
        const auto value = json_value::from(input);
        EXPECT_FALSE(value.get_coerced<double>()) << input;
        EXPECT_FALSE(value.get_coerced<int>()) << input;
    }
    for (const auto input : {"-1", "256", "1.0", "1e0", "18446744073709551616"}) {
        const auto value = json_value::from(input);
        EXPECT_FALSE(value.get_coerced<std::uint8_t>()) << input;
        EXPECT_FALSE(value.get_coerced<bool>()) << input;
    }
    for (const auto wire : {"2", "-1", "1.0", "0e0", R"("TRUE")", R"("yes")", R"("true\u0000")"}) {
        const auto value = json_value::parse(wire).value();
        EXPECT_FALSE(value.get_coerced<bool>()) << wire;
    }
    for (const auto wire : {"null", "[]", R"({"n":1})"}) {
        const auto value = json_value::parse(wire).value();
        EXPECT_FALSE(value.get_coerced<bool>());
        EXPECT_FALSE(value.get_coerced<int>());
        EXPECT_FALSE(value.get_coerced<std::string>());
    }
}

TEST(Ruvia, json_value_get_coerced_fields_respect_uniqueness_and_remaining_budget) {
    const auto obj = ruvia::json_object::parse(R"({"v":"12","bad":{},"dup":"1","d\u0075p":0})").value();
    EXPECT_EQ(obj.get<std::string>("v").take_value(), "12");
    EXPECT_EQ(obj.get<std::string>("dup").status(), ruvia::unique_lookup_status::repeated);
    EXPECT_EQ(obj.get<std::string>("missing").status(), ruvia::unique_lookup_status::absent);
    const auto fields = ruvia::json_value::parse(R"({"text":"a\u0000b","number":42})", {.coerce_scalars_ = true}).value();
    EXPECT_EQ(fields.get<std::string>("text").take_value(), std::string("a\0b", 3));
    EXPECT_FALSE(fields.get<std::string>("number").take_value());
    EXPECT_EQ(fields.get_coerced<std::string>("number").take_value(), "42");
    EXPECT_EQ(obj.get_coerced<int>("v").take_value(), 12);
    EXPECT_FALSE(obj.get<int>("v").take_value());
    EXPECT_EQ(obj.get_coerced<int>("missing").status(), ruvia::unique_lookup_status::absent);
    EXPECT_EQ(obj.get_coerced<int>("dup").status(), ruvia::unique_lookup_status::repeated);
    const auto mismatch = obj.get_coerced<int>("bad");
    EXPECT_EQ(mismatch.status(), ruvia::unique_lookup_status::found);
    EXPECT_FALSE(mismatch.value());
    const std::string body = R"({"n":1)" + std::string(1024, '0') + "}";
    EXPECT_FALSE(ruvia::json_value::parse(body, {.limits_ = {.max_representation_bytes_ = 768}}));
    const auto tight = ruvia::json_value_view::parse(body, {.limits_ = {.max_representation_bytes_ = 768}}).value();
    EXPECT_FALSE(tight.get<ruvia::json_value>("n").take_value());
    EXPECT_FALSE(tight.get_coerced<std::string>("n").take_value());
}

TEST(Ruvia, json_value_extracts_numeric_boundaries_and_exact_decimals) {
    for (const auto& [wire, expected] : {std::pair{"1.25e2", "125"}, std::pair{"-12.34E-01", "-1.234"}, std::pair{"0.000123E+002", "0.0123"}, std::pair{"123e2", "12300"}, std::pair{"1.234567890123456789012345678e+027", "1234567890123456789012345678"}, std::pair{"10e-29", "0.0000000000000000000000000001"}, std::pair{"-0.0E+30", "0"}}) {
        EXPECT_EQ(parse_get<ruvia::decimal>(wire), ruvia::decimal(expected)) << wire;
    }
    for (const auto wire : {"1e28", "1e-29", "1.2345678901234567890123456789e0"}) {
        EXPECT_FALSE(parse_get<ruvia::decimal>(wire).has_value()) << wire;
    }
    EXPECT_EQ(parse_get<std::int64_t>("-9223372036854775808"), std::numeric_limits<std::int64_t>::min());
    EXPECT_EQ(parse_get<std::int64_t>("9223372036854775807"), std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(parse_get<std::uint64_t>("18446744073709551615"), std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(parse_get<double>("0.000125E+003"), 0.125);
    EXPECT_EQ(parse_get<double>("1.7976931348623157e308"), std::numeric_limits<double>::max());
    EXPECT_EQ(parse_get<double>("2.2250738585072014e-308"), std::numeric_limits<double>::min());
    EXPECT_EQ(parse_get<double>("5e-324"), std::numeric_limits<double>::denorm_min());
    EXPECT_EQ(parse_get<float>("3.4028234663852886e38"), std::numeric_limits<float>::max());
    EXPECT_EQ(parse_get<float>("1e-45"), std::numeric_limits<float>::denorm_min());
    const auto zero = parse_get<double>("-0.000e+10");
    EXPECT_TRUE(zero && *zero == 0.0 && std::signbit(*zero));
}

TEST(Ruvia, json_value_round_trips_unicode_surrogate_pairs_and_cursor_retry) {
    using namespace std::string_view_literals;
    const auto parsed = ruvia::json_value::parse(R"({"mixed":[null,false,{},[],{"\u00e9\uD834\uDd1E\u0000":"raw 雪 \udbFF\uDfFF\n\u0000\uFEFF"}]})").value();
    std::string wire, encoded, written;
    ruvia::append_json(wire, parsed);
    const auto reparsed = ruvia::json_value::parse(wire).value();
    const auto members = reparsed.get<ruvia::model_array<ruvia::json_value>>("mixed").take_value();
    ASSERT_TRUE(members && members->size() == 5U);
    EXPECT_TRUE((*members)[0].is_null() && (*members)[1].get<bool>() == false && (*members)[2].is_object() && (*members)[3].is_array() && (*members)[4].get<std::string>("é𝄞\0"sv).take_value() == "raw 雪 \xF4\x8F\xBF\xBF\n\0\xEF\xBB\xBF"sv);

    constexpr auto original = "\xEF\xBB\xBF\0\t雪𝄞\xE2\x80\xA8\xE2\x80\xA9\\\""sv;
    ruvia::append_json_string(encoded, original);
    EXPECT_EQ(parse_get<std::string>(encoded), original);

    for (const auto length : {159U, 160U, 161U, 191U, 192U, 193U, 511U}) {
        const auto prefix = std::string(length, 'x') + "中文雪";
        const auto text = prefix + "\xe2\x82\"\\\n" + std::string(173, 'z');
        std::string result;
        ruvia::append_json_string(result, text);
        EXPECT_EQ(result, "\"" + prefix + "\xef\xbf\xbd\\\"\\\\\\n" + std::string(173, 'z') + "\"");
        EXPECT_EQ(result.size(), ruvia::json_encoded_string_size(text));
        const auto decoded = parse_get<std::string>(result);
        ASSERT_TRUE(decoded);
        EXPECT_EQ(*decoded, prefix + "\xef\xbf\xbd\"\\\n" + std::string(173, 'z'));
        std::string object = R"({"ok":1)";
        EXPECT_FALSE(ruvia::append_json_member_key(object, text));
        EXPECT_EQ(object, R"({"ok":1)");
    }

    // RFC 8259 §§7–8: escaped surrogate pairs and literal UTF-8 represent the same characters.
    constexpr std::string_view escaped = R"({"track-\uD834\uDD1E":"intro \ud83d\ude00\uD83D\uDe03 end","track-\ud834\udd22":"encore"})";
    constexpr std::string_view literal = R"({"track-𝄞":"intro 😀😃 end","track-𝄢":"encore"})";
    constexpr std::pair<std::string_view, std::string_view> expected[]{{"track-𝄞", "intro 😀😃 end"}, {"track-𝄢", "encore"}};
    const auto sur = ruvia::json_value::parse(escaped).value();
    const auto map = sur.get<ruvia::model_map<std::string>>();
    ASSERT_TRUE(map);
    ruvia::append_json(written, sur);
    for (const auto& [key, val] : expected) {
        EXPECT_EQ(*map->find(key), val);
    }
    for (const auto candidate : {escaped, literal, std::string_view(written)}) {
        const auto obj = ruvia::json_object::parse(candidate).value();
        for (const auto& [key, val] : expected) {
            EXPECT_EQ(obj.get<std::string>(key).take_value(), val) << candidate;
        }
    }

    // Cursor retries split unicode & number without mutating cursor.
    constexpr std::string_view split_wire =
        " \r\n\t"
        R"(["雪\uD834\uDD1E",1E+002,{"ok":true}] false)";
    for (std::size_t split = 1; split <= split_wire.find(']'); ++split) {
        auto in = split_wire.substr(0, split);
        EXPECT_TRUE(!ruvia::skip_json_value(in, 0) && in == split_wire.substr(0, split)) << split;
    }
    auto in = split_wire;
    EXPECT_TRUE(ruvia::skip_json_value(in, 0) && in == " false" && ruvia::skip_json_value(in, 0) && in.empty());
}

TEST(Ruvia, json_value_parse_enforces_representation_padding_index_and_element_quotas) {
    constexpr std::string_view arr_wire = R"(["alpha","beta","gamma","delta"])", obj_wire = R"({"key":"value","list":[1,2,3]})";
    const std::string padded_obj = std::string(obj_wire) + "   ";
    EXPECT_THROW((void)ruvia::json_value::parse(arr_wire, {.limits_ = {.max_representation_bytes_ = 0}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::json_value::parse(std::string(arr_wire), {.limits_ = {.max_representation_bytes_ = 0}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::json_object::parse(padded_obj, {.limits_ = {.max_representation_bytes_ = 0}}), std::invalid_argument);
    const auto ok_arr = ruvia::json_value::parse(std::string(arr_wire), {.limits_ = {.max_representation_bytes_ = 1024}}).value();
    const auto ok_obj = ruvia::json_object::parse(padded_obj, {.limits_ = {.max_representation_bytes_ = 4096U}}).value();
    EXPECT_TRUE(!ruvia::json_value::parse(arr_wire, {.limits_ = {.max_representation_bytes_ = 1}}).has_value() && !ruvia::json_value::parse(std::string(arr_wire), {.limits_ = {.max_representation_bytes_ = 1}}).has_value() && ok_arr.view() == arr_wire);
    EXPECT_TRUE(!ruvia::json_object::parse(padded_obj, {.limits_ = {.max_representation_bytes_ = 1}}).has_value() && !ruvia::json_object::parse(padded_obj, {.limits_ = {.max_representation_bytes_ = obj_wire.size()}}).has_value() && ok_obj.get<std::string>("key").take_value() == "value");

    std::string escaped_wire = "\"";
    for (int i = 0; i < 512; ++i) {
        escaped_wire.append(R"(\u0061)");
    }
    escaped_wire.push_back('"');
    EXPECT_TRUE(!parse_get<std::string>(escaped_wire, {.limits_ = {.max_representation_bytes_ = 4096}}) && parse_get<std::string>(escaped_wire, {.limits_ = {.max_representation_bytes_ = 8192}}) == std::string(512, 'a'));

    // Discarded padding must not be retained beyond budget; index budget applies to borrowed inputs.
    constexpr ruvia::json_parse_options pad_opts{.limits_ = {.max_representation_bytes_ = 1024}}, idx_opts{.limits_ = {.max_representation_bytes_ = 768}};
    std::string body(64 * 1024, ' ');
    body.append("[7]\t");
    auto trimmed = ruvia::json_value::parse(std::move(body), pad_opts).value().take_string();
    EXPECT_TRUE(trimmed == "[7]" && trimmed.capacity() <= pad_opts.limits_.max_representation_bytes_);

    std::string wide_arr = "[0", wide_obj = R"({"0":0)";
    for (int i = 1; i < 64; ++i) {
        wide_arr += ",0";
        wide_obj.append(",\"").append(std::to_string(i)).append("\":0");
    }
    wide_arr += ']';
    wide_obj += '}';
    EXPECT_TRUE(ruvia::json_value_view::parse("[0]", idx_opts).has_value() && ruvia::json_object_view::parse(R"({"0":0})", idx_opts).has_value());
    EXPECT_FALSE(ruvia::json_value_view::parse(wide_arr, idx_opts));
    EXPECT_FALSE(ruvia::json_object_view::parse(wide_obj, idx_opts));

    using counts = ruvia::model_map<ruvia::model_array<int>>;
    constexpr std::string_view nested_wire = R"({"a":[1,2],"b":[3]})";
    const auto decoded = parse_get<counts>(nested_wire, {.limits_ = {.max_array_elements_ = 5}});
    const auto children = parse_get<ruvia::model_array<ruvia::json_value>>(R"([{"a":1,"b":2},null])", {.limits_ = {.max_array_elements_ = 3}});
    EXPECT_TRUE(!parse_get<counts>(nested_wire, {.limits_ = {.max_array_elements_ = 4}}) && decoded && decoded->at("a").back() == 2 && decoded->at("b").front() == 3 && children && children->front().get<ruvia::model_map<int>>()->at("b") == 2);
}

TEST(Ruvia, json_value_iteration_swap_and_indexed_object_lookup_budgets) {
    const auto src_items = ruvia::json_value::parse(R"({"items":[1,2]})").value();
    auto array = src_items.get<ruvia::json_value>("items").take_value().value(), other_array = ruvia::json_value::parse("[3,4]").value();
    auto object = ruvia::json_object::parse(R"({"a":1,"\u0062":2})").value(), other_object = ruvia::json_object::parse(R"({"c":3,"d":4})").value();
    std::string elements, fields;
    EXPECT_TRUE(array.for_each_element([&](const ruvia::json_value& el) {
        if (elements.empty()) {
            std::swap(array, other_array);
        }
        elements.append(el.view());
        return true;
    }));
    EXPECT_TRUE(object.for_each_field([&](std::string_view key, const ruvia::json_value& v) {
        if (fields.empty()) {
            std::swap(object, other_object);
        }
        fields.append(key).append(v.view());
        return true;
    }));
    EXPECT_TRUE(elements == "12" && array.view() == "[3,4]" && fields == "a1b2" && object.view() == R"({"c":3,"d":4})");

    std::string body = "{";
    for (int i = 0; i < 32; ++i) {
        body.append(i ? ",\"k" : "\"k").append(std::to_string(i)).append("\":").append(std::to_string(i * 10));
    }
    body.append(R"(,"es\u0063":77,"payload":"0123456789abcdef","items":[1,2,3],"dup":1,"\u0064up":2})");
    const auto obj = ruvia::json_object_view::parse(body, {.limits_ = {.max_array_elements_ = 3, .max_representation_bytes_ = 4096, .max_scanned_tokens_ = 128}}).value();
    auto dup = obj.get<int>("dup");
    EXPECT_TRUE(obj.get<int>("k0").take_value() == 0 && obj.get<int>("k31").take_value() == 310 && obj.get<int>("esc").take_value() == 77 && obj.get<int>("missing").status() == ruvia::unique_lookup_status::absent && dup.status() == ruvia::unique_lookup_status::repeated && !std::move(dup).take_value() && obj.get<ruvia::model_array<int>>("items").take_value()->size() == 3U && obj.get<ruvia::json_value>("items").take_value()->get<ruvia::model_array<int>>().has_value());

    const std::string tight_text = std::string(R"({"small":"abc","long":")") + std::string(1024, 'z') + R"("})";
    const auto tight_obj = ruvia::json_object_view::parse(tight_text, {.limits_ = {.max_representation_bytes_ = 768}}).value();
    EXPECT_EQ(tight_obj.get<std::string>("small").take_value(), "abc");
    EXPECT_FALSE(tight_obj.get<std::string>("long").take_value());

    for (const auto wire : {R"({"a":0,"b":1,"c":2,"d":3,"e":4,"\u0065":5,"f":6,"g":7,"h":8,"i":9})", R"({"a":0,"b":1,"c":2,"d":3,"da":4,"e":5,"\u0065":6,"g":7,"h":8,"i":9})"}) {
        const auto parsed = ruvia::json_object::parse(wire).value();
        EXPECT_TRUE(parsed.get<int>("e").status() == ruvia::unique_lookup_status::repeated && parsed.get<int>("i").take_value() == 9);
    }

    std::string seq = "[";
    for (int i = 0; i < 64; ++i) {
        seq.append(i ? "," : "").append(R"({"z":0,"y":1,"x":2,"w":3,"v":4,"u":5,"t":6,"s":7,"\u0061":)").append(std::to_string(i)).push_back('}');
    }
    const auto root = ruvia::json_value::parse(seq + ']').value();
    int i = 0;
    EXPECT_TRUE(root.for_each_element([&](const auto& item) {
        EXPECT_TRUE(item.template get<int>("a").take_value() == i++ && item.template get<int>("z").take_value() == 0);
        return true;
    }) &&
        i == 64);
}

TEST(Ruvia, json_value_clones_and_rebases_nested_wide_containers_and_escaped_keys) {
    const auto doc = ruvia::json_model_codec<ruvia::json_value>::parse(R"( [0,1,2,3,4,5,6,7,8,[9,10],{"a":1,"b":2,"c":3,"d":4,"e":5,"f":6,"g":7,"h":8,"i":9,"\u0078":{"\u0079":42},"tail":11},12] )").value();
    expect_pointer_text(doc, "/9/1", "10");
    expect_pointer_text(doc, "/11", "12");
    EXPECT_TRUE(doc.visit_pointer("/10", [](const ruvia::json_value& object) {
        const auto copy = object.clone();
        EXPECT_TRUE(copy.get<int>("i").take_value() == 9 && copy.get<int>("tail").take_value() == 11);
        expect_pointer_text(copy, "/x/y", "42");
    }));

    // Mixed-width objects (63/64/65 keys) with escaped & repeated names.
    std::string row_wire = R"({"before":[0,[1],2],"rows":[)";
    for (int count : {63, 64, 65}) {
        row_wire.append(count == 63 ? "" : ",").append(R"({"z":0,"a\/b":1,"\u007e":2,"dup":3,"customer.settings.home.notification.enabled":4,"customer.settings.work.notification.enabled":5,)");
        for (int k = 6; k < count - 1; ++k) {
            row_wire.append("\"field").append(std::to_string(k)).append("\":").append(std::to_string(k)).push_back(',');
        }
        row_wire.append(R"("\u0064up":4})");
    }
    const auto rows_doc = ruvia::json_value::parse(row_wire + R"(],"after":[[0],1,2]})").value();
    const auto rows_copy = rows_doc.get<ruvia::json_value>("rows").take_value()->clone();
    int count = 63;
    ASSERT_TRUE(rows_copy.for_each_element([&](const ruvia::json_value& row) {
        EXPECT_TRUE(row.get<int>("field" + std::to_string(count - 2)).take_value() == count - 2 && row.get<int>("a/b").take_value() == 1 && row.get<int>("customer.settings.home.notification.enabled").take_value() == 4 && row.get<int>("customer.settings.work.notification.enabled").take_value() == 5 && row.get<int>("dup").status() == ruvia::unique_lookup_status::repeated && row.get<int>("absent").status() == ruvia::unique_lookup_status::absent);
        expect_pointer_text(row, "/a~1b", "1");
        expect_pointer_text(row, "/~0", "2");
        return ++count, true;
    }));
    EXPECT_EQ(count, 66);

    // Wide 256-element array rows, nested wide siblings, and independent subtree extraction.
    std::string prefix = "[";
    for (int i = 0; i < 256; ++i) {
        prefix.append("0,");
    }
    const auto rows = prefix + "41]," + prefix + "42]," + prefix + "43]";
    const auto wide_arr = ruvia::json_value::parse("[[" + rows + "],[" + rows + ",[7]," + prefix + "44]]]").value();
    for (const auto& [path, expected] : {std::pair{"/0/2/256", "43"}, std::pair{"/1/1/256", "42"}, std::pair{"/1/3/0", "7"}, std::pair{"/1/4/256", "44"}}) {
        expect_pointer_text(wide_arr, path, expected);
    }

    const auto nested_root = ruvia::json_value::parse(R"({"a":0,"b":1,"c":2,"d":3,"e":4,"f":5,"g":6,"h":7,"long-parent-key\u002fpart\tend":[0,[1],2,3,4,5,6,7,8,{"long-child-key\u002fpart\tend":9,"j":10,"k":11,"l":12,"m":13,"n":14,"o":15,"p":16,"q":17},[0,[1],2,3,4,5,6,7,8,9],11],"t\u0061il":12})").value();
    const auto items_copy = nested_root.get<ruvia::json_value>("long-parent-key/part\tend").take_value()->clone();
    expect_pointer_text(items_copy, "/9/long-child-key~1part\tend", "9");
    expect_pointer_text(items_copy, "/10/9", "9");
    expect_pointer_text(items_copy, "/11", "11");
    EXPECT_EQ(nested_root.get<int>("tail").take_value(), 12);

    constexpr std::string_view subtree = R"({"z":[],"a":{},"\u0062":[{"a\/b":{"m~n":42}},null],"":3,"d":4,"\u00e9/z":5,"f":6,"x/y":7,"x\u002fy":8})";
    const auto owned_sub = [&] {
        std::string in = R"({"before":[{"\u0061":1,"b":2,"c":3,"d":4,"e":5,"f":6,"g":7,"h":8,"i":9}],"target":)" + std::string(subtree) + R"(,"after":{"\u0061":[10]}})";
        const auto doc_in = ruvia::json_value_view::parse(in).value();
        return doc_in.get<ruvia::json_value>("target").take_value().value();
    }();
    EXPECT_TRUE(owned_sub.view() == subtree && owned_sub.get<int>("").take_value() == 3 && owned_sub.get<int>("x/y").status() == ruvia::unique_lookup_status::repeated && !owned_sub.visit_pointer("/x~1y", [](const auto&) {
        ADD_FAILURE();
    }));
    expect_pointer_text(owned_sub, "/é~1z", "5");
    expect_pointer_text(owned_sub, "/b/0/a~1b/m~0n", "42");
    EXPECT_TRUE(owned_sub.visit_pointer("/b", [](const ruvia::json_value& items) {
        const auto nested = items.clone();
        expect_pointer_text(nested, "/0/a~1b/m~0n", "42");
        EXPECT_TRUE(nested.visit_pointer("/1", [](const auto& v) {
            EXPECT_TRUE(v.clone().is_null());
        }));
    }));

    const auto padded = ruvia::json_value::parse(" \n {\"a\":1,\"\\u0062\":2} \t").value();
    const auto full = padded.clone();
    const auto trimmed_obj = padded.get<ruvia::json_object>()->clone();
    EXPECT_TRUE(full.view() == padded.view() && full.get<int>("b").take_value() == 2 && trimmed_obj.view() == R"({"a":1,"\u0062":2})" && trimmed_obj.get<int>("a").take_value() == 1 && trimmed_obj.get<int>("b").take_value() == 2);
}

TEST(Ruvia, json_views_keep_visitors_borrowed_and_materialize_owning_results) {
    ruvia::json_object extracted;
    ruvia::json_value element, root, encoded;
    {
        const std::string source = " \n {\"rows\":[{\"n\":7}],\"flag\":true} \t";
        const auto view = ruvia::json_value_view::parse(source).value();
        EXPECT_EQ(view.view(), source);
        EXPECT_EQ(view.view().data(), source.data());
        root = view.get<ruvia::json_value>().value();
        encoded = ruvia::json_value::from(view);
        ASSERT_TRUE(view.visit_pointer("/rows", [&](const ruvia::json_value_view& rows) {
            EXPECT_EQ(rows.view().data(), source.data() + source.find('['));
            EXPECT_TRUE(rows.for_each_element([&](const ruvia::json_value_view& item) {
                extracted = item.get<ruvia::json_object>().value();
                return true;
            }));
        }));
        ASSERT_TRUE(view.for_each_field([&](std::string_view key, const ruvia::json_value_view& field) {
            if (key == "flag") {
                element = field.get_coerced<ruvia::json_value>().value();
            }
            return true;
        }));
    }
    EXPECT_EQ(extracted.get<int>("n").take_value(), 7);
    EXPECT_EQ(element.get<bool>(), true);
    EXPECT_EQ(root.view(), R"({"rows":[{"n":7}],"flag":true})");
    EXPECT_EQ(encoded, root);
    expect_pointer_text(encoded.clone(), "/rows/0/n", "7");
}

TEST(Ruvia, json_value_visit_pointer_reads_targets_without_copy_and_append_json_avoids_reallocation) {
    const auto root = ruvia::json_value::parse(R"({"user":{"count":42,"tags":["fast","zero"]},"escaped":{"a/b":{"m~n":true}}})").value();
    for (const auto& [path, exp] : {std::pair{"", root.view()}, std::pair{"/user", std::string_view{R"({"count":42,"tags":["fast","zero"]})"}}, std::pair{"/user/count", std::string_view{"42"}}, std::pair{"/user/tags/1", std::string_view{R"("zero")"}}, std::pair{"/escaped/a~1b/m~0n", std::string_view{"true"}}}) {
        const auto offset = root.view().find(exp);
        ASSERT_NE(offset, std::string_view::npos);
        EXPECT_TRUE(root.visit_pointer(path, [&](const ruvia::json_value& v) {
            EXPECT_TRUE(v.view().data() == root.view().data() + offset && v.view() == exp && (!path[0] ? (&v == &root) : true));
        })) << path;
    }
    for (const auto path : {"/user/missing", "/user/tags/9", "user", "/user/tags/-", "/escaped/bad~2"}) {
        EXPECT_FALSE(root.visit_pointer(path, [](const ruvia::json_value&) {
            ADD_FAILURE();
        })) << path;
    }

    const auto value = ruvia::json_value::parse(R"({"nested":{"items":[1,2,3],"flag":true}})").value();
    const auto object = ruvia::json_object::parse(R"({"name":"ruvia","ok":false})").value();
    constexpr std::string_view expected = R"({"v":{"nested":{"items":[1,2,3],"flag":true}},"o":{"name":"ruvia","ok":false},"n":[1,2,3],"ev":null,"eo":{}})";
    std::string output;
    output.reserve(expected.size() + 32U);
    const auto cap = output.capacity();
    const auto* storage = output.data();
    const auto append = [&](std::string_view pfx, const auto& tok) {
        output.append(pfx);
        ruvia::append_json(output, tok);
        EXPECT_TRUE(output.capacity() == cap && output.data() == storage);
    };
    append(R"({"v":)", value);
    append(R"(,"o":)", object);
    ASSERT_TRUE(value.visit_pointer("/nested/items", [&](const ruvia::json_value& v) {
        append(R"(,"n":)", v);
    }));
    append(R"(,"ev":)", ruvia::json_value{});
    append(R"(,"eo":)", ruvia::json_object{});
    EXPECT_EQ(output + '}', expected);
}

TEST(Ruvia, json_builder_preserves_tokens_under_tight_extraction_budgets) {
    static_assert(!std::is_copy_constructible_v<ruvia::mutable_json> && !std::is_copy_assignable_v<ruvia::mutable_json>);
    static_assert(std::is_move_constructible_v<ruvia::mutable_json> && std::is_move_assignable_v<ruvia::mutable_json>);
    const std::string text(1024, 'z');
    const std::string wire = R"({"text":")" + text + R"(","values":[9007199254740993.0,18446744073709551616,0.12345678901234567890123456789,-0.0E+01,1e9999,"\u0061\n",true]})";
    constexpr ruvia::json_parse_options tight{.limits_ = {.max_representation_bytes_ = 768}};
    const auto object = ruvia::json_object_view::parse(wire, tight).value();
    const auto value = ruvia::json_value_view::parse(wire, tight).value();
    ASSERT_FALSE(object.get<std::string>("text").take_value());
    auto editable = ruvia::mutable_json(object);
    auto cloned = editable.clone();
    EXPECT_EQ(ruvia::to_json(editable), wire);
    EXPECT_EQ(ruvia::to_json(cloned), wire);
    ASSERT_NE(editable.find("values"), nullptr);
    editable.find("values")->push_back(false);
    EXPECT_EQ(ruvia::to_json(editable), wire.substr(0, wire.size() - 2) + ",false]}");
    EXPECT_EQ(ruvia::to_json(cloned), wire);

    const auto unchanged = ruvia::json_merge_patch(object, ruvia::json_object{});
    EXPECT_EQ(unchanged.view(), wire);
    const auto patched = ruvia::json_merge_patch(value, ruvia::json_value::parse(R"({"extra":9007199254740993.000})").value());
    EXPECT_EQ(patched.view(), wire.substr(0, wire.size() - 1) + R"(,"extra":9007199254740993.000})");
    EXPECT_THROW((void)ruvia::json_merge_patch(object, ruvia::json_object{}, tight), std::runtime_error);
}

TEST(Ruvia, json_merge_patch_preserves_untouched_subtrees_and_rejects_ambiguity) {
    const auto target = ruvia::json_object::parse(R"({"unaffected":{ "a":1,"\u0061":2 },"edit":{"n":9007199254740993.0,"drop":1},"replace":false})").value();
    const auto patch = ruvia::json_object::parse(R"({"edit":{"drop":null},"replace":{"remove":null},"add":{"nested":{"omit":null}}})").value();
    const auto merged = ruvia::json_merge_patch(target, patch);
    EXPECT_EQ(merged.view(), R"({"unaffected":{ "a":1,"\u0061":2 },"edit":{"n":9007199254740993.0},"replace":{},"add":{"nested":{}}})");
    EXPECT_THROW((void)ruvia::json_merge_patch(target, patch, {.reject_duplicate_keys_ = true}), std::runtime_error);
    EXPECT_THROW((void)ruvia::json_merge_patch(target, ruvia::json_object{}, {.reject_duplicate_keys_ = true}), std::runtime_error);
    const auto ambiguous = ruvia::json_object::parse(R"({"unaffected":{"a":null}})").value();
    EXPECT_THROW((void)ruvia::json_merge_patch(target, ambiguous), std::runtime_error);
    EXPECT_THROW((void)ruvia::json_merge_patch(ambiguous, target), std::runtime_error);

    auto editable = ruvia::mutable_json(target);
    auto* nested = editable.find("unaffected");
    ASSERT_NE(nested, nullptr);
    // mutable_json objects are backed by model_map<mutable_json>, collapsing duplicate keys last-write-wins.
    EXPECT_EQ(nested->as_object().size(), 1U);
    EXPECT_EQ(nested->find("a")->to_json_string(), "2");
    const auto obj = editable.to_json_object();
    EXPECT_EQ(obj.get<ruvia::json_object>("unaffected").take_value()->get<int>("a").take_value(), 2);
    nested->set("a", 3);
    EXPECT_EQ(ruvia::to_json(*nested), R"({"a":3})");
}

TEST(Ruvia, json_merge_patch_checks_replacement_and_combined_output_limits) {
    const auto target = ruvia::json_value::parse(R"({"a":[1]})").value();
    const auto array = ruvia::json_value::parse("[1,2]").value();
    const auto duplicate = ruvia::json_value::parse(R"([{"nested":{"x":1,"\u0078":2}}])").value();
    const auto patch = ruvia::json_value::parse(R"({"b":[2]})").value();
    constexpr ruvia::json_parse_options one_element{.limits_ = {.max_array_elements_ = 1}};
    EXPECT_THROW((void)ruvia::json_merge_patch(target, array, one_element), std::runtime_error);
    EXPECT_THROW((void)ruvia::json_merge_patch(target, patch, one_element), std::runtime_error);
    EXPECT_THROW((void)ruvia::json_merge_patch(target, array, {.limits_ = {.max_scanned_tokens_ = 2}}), std::runtime_error);
    EXPECT_THROW((void)ruvia::json_merge_patch(target, array, {.limits_ = {.max_representation_bytes_ = 1}}), std::runtime_error);
    EXPECT_THROW((void)ruvia::json_merge_patch(target, array, {.limits_ = {.max_scanned_tokens_ = 0}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::json_merge_patch(target, duplicate, {.reject_duplicate_keys_ = true}), std::runtime_error);
    const auto replacement = ruvia::json_merge_patch(target, array, {.limits_ = {.max_array_elements_ = 2, .max_scanned_tokens_ = 3}});
    EXPECT_EQ(replacement.view(), "[1,2]");

    const auto escaped = ruvia::json_value::parse(R"({"\u0000\"\\":{"x":1}})");
    ASSERT_TRUE(escaped);
    const auto merged = ruvia::json_merge_patch(target, *escaped);
    EXPECT_EQ(merged.view(), R"({"a":[1],"\u0000\"\\":{"x":1}})");
    EXPECT_THROW((void)ruvia::json_merge_patch(target, *escaped, {.limits_ = {.max_representation_bytes_ = 14}}), std::runtime_error);
}

TEST(Ruvia, json_builder_embeds_padded_tokens_without_guessing_their_kind) {
    const auto object = ruvia::json_object_view::parse(" \n {\"id\":9007199254740993.0} \t").value();
    ruvia::mutable_json embedded(object);
    EXPECT_TRUE(embedded.is_object() && embedded.contains("id"));
    embedded.set("label", std::string("owned"));
    const auto extracted = embedded.to_json_object();
    EXPECT_EQ(extracted.view(), R"({"id":9007199254740993.0,"label":"owned"})");
    const auto extracted_val = embedded.to_json_value();
    EXPECT_EQ(extracted_val.view(), extracted.view());
    expect_pointer_text(extracted_val, "/label", R"("owned")");
    for (const auto& [wire, trimmed, kind] : {std::tuple{" \n {} ", "{}", ruvia::json_node_kind::object}, std::tuple{"\r [1] ", "[1]", ruvia::json_node_kind::array}, std::tuple{"\t null ", "null", ruvia::json_node_kind::null}, std::tuple{"\n false ", "false", ruvia::json_node_kind::boolean}, std::tuple{" \t \"hi\" ", "\"hi\"", ruvia::json_node_kind::string}, std::tuple{" \r 1e999 ", "1e999", ruvia::json_node_kind::number}}) {
        const ruvia::mutable_json token(ruvia::json_value_view::parse(wire).value());
        EXPECT_EQ(token.kind(), kind);
        std::string output = "prefix:";
        ruvia::append_json(output, token);
        EXPECT_EQ(output, std::string("prefix:") + trimmed);
    }
}
