#include "ruvia/json_value.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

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

    const auto scalar = ruvia::json_value::parse("125").value();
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
    constexpr std::string_view wire =
        " \r\n\t"
        R"(["雪\uD834\uDD1E",1E+002,{"ok":true}] false)";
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
    EXPECT_THROW((void)ruvia::json_value::parse(wire, {.max_representation_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::json_value::parse(std::string(wire), {.max_representation_bytes_ = 0}), std::invalid_argument);
    EXPECT_FALSE(ruvia::json_value::parse(wire, {.max_representation_bytes_ = 1}).has_value());
    EXPECT_FALSE(ruvia::json_value::parse(std::string(wire), {.max_representation_bytes_ = 1}).has_value());

    const auto bounded = ruvia::json_value::parse(std::string(wire), {.max_representation_bytes_ = 1024});
    ASSERT_TRUE(bounded.has_value());
    EXPECT_EQ(bounded.value().view(), wire);

    constexpr std::string_view object_wire = R"({"key":"value","list":[1,2,3]})";
    EXPECT_THROW((void)ruvia::json_object::parse(std::string(object_wire) + "   ", {.max_representation_bytes_ = 0}), std::invalid_argument);
    EXPECT_FALSE(ruvia::json_object::parse(std::string(object_wire) + "   ", {.max_representation_bytes_ = 1}).has_value());
    EXPECT_FALSE(ruvia::json_object::parse(std::string(object_wire) + "   ", {.max_representation_bytes_ = object_wire.size()}).has_value());
    const auto bounded_object = ruvia::json_object::parse(std::string(object_wire) + "   ", {.max_representation_bytes_ = 4096U});
    ASSERT_TRUE(bounded_object.has_value());
    const auto key_value = bounded_object.value().get<ruvia::string>("key").take_value();
    ASSERT_TRUE(key_value.has_value());
    EXPECT_EQ(key_value->view(), std::string_view("value"));
}

TEST(Ruvia, json_value_charges_escaped_wire_bytes_before_extracting_an_indexed_string) {
    std::string wire = "\"";
    for (int i = 0; i < 512; ++i) {
        wire.append(R"(\u0061)");
    }
    wire.push_back('"');

    const auto limited = ruvia::json_value::parse(wire, {.max_representation_bytes_ = 4096});
    ASSERT_TRUE(limited);
    EXPECT_FALSE(limited->get<ruvia::string>());
    const auto parsed = ruvia::json_value::parse(wire, {.max_representation_bytes_ = 8192});
    ASSERT_TRUE(parsed);
    const auto text = parsed->get<ruvia::string>();
    ASSERT_TRUE(text);
    EXPECT_EQ(text->view(), std::string(512, 'a'));
}

TEST(Ruvia, json_value_does_not_retain_discarded_padding_beyond_its_budget) {
    constexpr ruvia::model_parse_options options{.max_representation_bytes_ = 1024};
    std::string body(64 * 1024, ' ');
    body.append("[7]\t");
    auto parsed = ruvia::json_value::parse(std::move(body), options);
    ASSERT_TRUE(parsed);
    const auto text = std::move(*parsed).take_string();
    EXPECT_EQ(text, "[7]");
    EXPECT_LE(text.capacity(), options.max_representation_bytes_);
}

TEST(Ruvia, json_value_budget_covers_indexes_even_when_the_wire_is_borrowed) {
    std::string array = "[0";
    std::string object = R"({"0":0)";
    // The records themselves must exceed the budget, independent of spare capacity.
    for (int i = 1; i < 64; ++i) {
        array += ",0";
        object.append(",\"").append(std::to_string(i)).append("\":0");
    }
    array += ']';
    object += '}';
    constexpr ruvia::model_parse_options options{.max_representation_bytes_ = 768};
    EXPECT_TRUE(ruvia::json_value::parse("[0]", options).has_value());
    EXPECT_TRUE(ruvia::json_object::parse(R"({"0":0})", options).has_value());
    EXPECT_FALSE(ruvia::json_value::parse(array, options).has_value());
    EXPECT_FALSE(ruvia::json_object::parse(object, options).has_value());
}

TEST(Ruvia, json_value_iteration_keeps_the_entry_document_when_the_root_is_replaced) {
    const auto source = ruvia::json_value::parse(R"({"items":[1,2]})").value();
    auto array = source.get<ruvia::json_value>("items").take_value().value();
    auto other_array = ruvia::json_value::parse("[3,4]").value();
    std::string elements;
    EXPECT_TRUE(array.for_each_element([&](const ruvia::json_value& element) {
        if (elements.empty()) {
            std::swap(array, other_array);
        }
        elements.append(element.view());
        return true;
    }));
    EXPECT_EQ(elements, "12");
    EXPECT_EQ(array.view(), "[3,4]");

    auto object = ruvia::json_object::parse(R"({"a":1,"\u0062":2})").value();
    auto other_object = ruvia::json_object::parse(R"({"c":3,"d":4})").value();
    std::string fields;
    EXPECT_TRUE(object.for_each_field([&](std::string_view key, const ruvia::json_value& value) {
        if (fields.empty()) {
            std::swap(object, other_object);
        }
        fields.append(key).append(value.view());
        return true;
    }));
    EXPECT_EQ(fields, "a1b2");
    EXPECT_EQ(object.view(), R"({"c":3,"d":4})");
}

TEST(Ruvia, json_object_indexed_lookup_preserves_tightened_budgets_and_detects_duplicates) {
    std::string body = "{";
    for (int index = 0; index < 32; ++index) {
        if (index != 0) {
            body.push_back(',');
        }
        body.append("\"k").append(std::to_string(index)).append("\":").append(std::to_string(index * 10));
    }
    body.append(R"(,"es\u0063":77,"payload":"0123456789abcdef","items":[1,2,3],"dup":1,"\u0064up":2})");

    constexpr ruvia::model_parse_options tight{
        .max_array_elements_ = 3,
        .max_representation_bytes_ = 4096,
        .max_scanned_tokens_ = 128,
    };
    const auto parsed = ruvia::json_object::parse(body, tight);
    ASSERT_TRUE(parsed.has_value());
    const auto& obj = parsed.value();

    EXPECT_EQ(obj.get<int>("k0").take_value(), 0);
    EXPECT_EQ(obj.get<int>("k31").take_value(), 310);
    EXPECT_EQ(obj.get<int>("esc").take_value(), 77);
    EXPECT_EQ(obj.get<int>("missing").status(), ruvia::unique_lookup_status::absent);
    EXPECT_EQ(obj.get<int>("dup").status(), ruvia::unique_lookup_status::repeated);
    EXPECT_FALSE(obj.get<int>("dup").take_value().has_value());

    const auto items = obj.get<ruvia::array<int>>("items").take_value();
    ASSERT_TRUE(items.has_value());
    EXPECT_EQ(items->size(), std::size_t{3});

    const auto sub_items = obj.get<ruvia::json_value>("items").take_value();
    ASSERT_TRUE(sub_items.has_value());
    EXPECT_TRUE(sub_items->get<ruvia::array<int>>().has_value());

    const auto strict_elements = ruvia::json_object::parse(R"({"items":[1,2]})", {.max_array_elements_ = 2, .max_representation_bytes_ = 4096});
    ASSERT_TRUE(strict_elements.has_value());
    const auto within_elements = strict_elements.value().get<ruvia::array<int>>("items").take_value();
    EXPECT_TRUE(within_elements.has_value());

    // Tight byte quota from parse() must propagate into .get<ruvia::string>() rather than reverting to defaults.
    const std::string tight_text_json = std::string(R"({"small":"abc","long":")") + std::string(1024, 'z') + R"("})";
    const auto tight_obj = ruvia::json_object::parse(tight_text_json, {.max_representation_bytes_ = 768});
    ASSERT_TRUE(tight_obj.has_value());
    EXPECT_TRUE(tight_obj.value().get<ruvia::string>("small").take_value().has_value());
    EXPECT_FALSE(tight_obj.value().get<ruvia::string>("long").take_value().has_value());
}

TEST(Ruvia, json_value_extraction_shares_element_limits_without_precharging_dynamic_siblings) {
    using counts = ruvia::map<ruvia::array<int>>;
    constexpr std::string_view wire = R"({"a":[1,2],"b":[3]})";
    const auto limited = ruvia::json_value::parse(wire, {.max_array_elements_ = 4}).value();
    EXPECT_FALSE(limited.get<counts>());
    const auto exact = ruvia::json_value::parse(wire, {.max_array_elements_ = 5}).value();
    const auto decoded = exact.get<counts>();
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->at("a").back(), 2);
    EXPECT_EQ(decoded->at("b").front(), 3);

    const auto source = ruvia::json_value::parse(R"([{"a":1,"b":2},null])", {.max_array_elements_ = 3}).value();
    const auto children = source.get<ruvia::array<ruvia::json_value>>();
    ASSERT_TRUE(children);
    const auto first = children->front().get<ruvia::map<int>>();
    ASSERT_TRUE(first);
    EXPECT_EQ(first->at("b"), 2);
}

TEST(Ruvia, json_object_rejects_ambiguous_lookups_on_either_side_of_a_sorted_match) {
    constexpr std::string_view cases[]{
        R"({"a":0,"b":1,"c":2,"d":3,"e":4,"\u0065":5,"f":6,"g":7,"h":8,"i":9})",
        R"({"a":0,"b":1,"c":2,"d":3,"da":4,"e":5,"\u0065":6,"g":7,"h":8,"i":9})",
    };
    for (const auto wire : cases) {
        const auto object = ruvia::json_object::parse(wire).value();
        EXPECT_EQ(object.get<int>("e").status(), ruvia::unique_lookup_status::repeated);
        EXPECT_EQ(object.get<int>("i").take_value(), 9);
    }
}

TEST(Ruvia, json_value_indexes_each_wide_object_in_a_sequence_independently) {
    std::string input = "[";
    for (int i = 0; i < 64; ++i) {
        if (i != 0) {
            input.push_back(',');
        }
        input.append(R"({"z":0,"y":1,"x":2,"w":3,"v":4,"u":5,"t":6,"s":7,"\u0061":)")
            .append(std::to_string(i))
            .push_back('}');
    }
    input.push_back(']');
    const auto root = ruvia::json_value::parse(std::move(input));
    ASSERT_TRUE(root.has_value());
    int i = 0;
    EXPECT_TRUE(root.value().for_each_element([&](const auto& object) {
        EXPECT_EQ(object.template get<int>("a").take_value(), i++);
        EXPECT_EQ(object.template get<int>("z").take_value(), 0);
        return true;
    }));
    EXPECT_EQ(i, 64);
}

TEST(Ruvia, json_codec_preserves_siblings_across_nested_wide_containers_and_escaped_keys) {
    const auto doc = ruvia::json_model_codec<ruvia::json_value>::parse(
        R"( [0,1,2,3,4,5,6,7,8,[9,10],{"a":1,"b":2,"c":3,"d":4,"e":5,"f":6,"g":7,"h":8,"i":9,"\u0078":{"\u0079":42},"tail":11},12] )");
    ASSERT_TRUE(doc);
    EXPECT_TRUE(doc->visit_pointer("/9/1", [](const auto& value) {
        EXPECT_EQ(value.view(), "10");
    }));
    EXPECT_TRUE(doc->visit_pointer("/10", [](const ruvia::json_value& object) {
        const auto copy = object.clone();
        EXPECT_EQ(copy.get<int>("i").take_value(), 9);
        EXPECT_TRUE(copy.visit_pointer("/x/y", [](const auto& value) {
            EXPECT_EQ(value.view(), "42");
        }));
        EXPECT_EQ(copy.get<int>("tail").take_value(), 11);
    }));
    EXPECT_TRUE(doc->visit_pointer("/11", [](const auto& value) {
        EXPECT_EQ(value.view(), "12");
    }));
}

TEST(Ruvia, json_value_clones_mixed_width_objects_with_escaped_and_repeated_names) {
    const auto copy = [] {
        std::string wire = R"({"before":[0,[1],2],"rows":[)";
        for (int count : {63, 64, 65}) {
            if (count != 63) {
                wire.push_back(',');
            }
            wire.append(R"({"z":0,"a\/b":1,"\u007e":2,"dup":3,"customer.settings.home.notification.enabled":4,"customer.settings.work.notification.enabled":5,)");
            for (int i = 6; i < count - 1; ++i) {
                wire.append("\"field").append(std::to_string(i)).append("\":").append(std::to_string(i)).push_back(',');
            }
            wire.append(R"("\u0064up":4})");
        }
        wire.append(R"(],"after":[[0],1,2]})");
        const auto root = ruvia::json_value::parse(wire).value();
        return root.get<ruvia::json_value>("rows").take_value().value().clone();
    }();
    int count = 63;
    ASSERT_TRUE(copy.for_each_element([&](const ruvia::json_value& row) {
        EXPECT_EQ(row.get<int>("field" + std::to_string(count - 2)).take_value(), count - 2);
        EXPECT_EQ(row.get<int>("a/b").take_value(), 1);
        EXPECT_EQ(row.get<int>("customer.settings.home.notification.enabled").take_value(), 4);
        EXPECT_EQ(row.get<int>("customer.settings.work.notification.enabled").take_value(), 5);
        EXPECT_TRUE(row.visit_pointer("/a~1b", [](const auto& value) {
            EXPECT_EQ(value.view(), "1");
        }));
        EXPECT_TRUE(row.visit_pointer("/~0", [](const auto& value) {
            EXPECT_EQ(value.view(), "2");
        }));
        EXPECT_EQ(row.get<int>("dup").status(), ruvia::unique_lookup_status::repeated);
        EXPECT_EQ(row.get<int>("absent").status(), ruvia::unique_lookup_status::absent);
        ++count;
        return true;
    }));
    EXPECT_EQ(count, 66);
}

TEST(Ruvia, json_value_locates_wide_array_rows_before_and_after_a_short_row) {
    std::string prefix = "[";
    for (int i = 0; i < 256; ++i) {
        prefix.append("0,");
    }
    const auto rows = prefix + "41]," + prefix + "42]," + prefix + "43]";
    const auto parsed = ruvia::json_value::parse("[[" + rows + "],[" + rows + ",[7]," + prefix + "44]]]");
    ASSERT_TRUE(parsed);
    const auto check = [&](std::string_view path, int expected) {
        EXPECT_TRUE(parsed->visit_pointer(path, [&](const ruvia::json_value& value) {
            EXPECT_EQ(value.get<int>(), expected);
        })) << path;
    };
    check("/0/2/256", 43);
    check("/1/1/256", 42);
    check("/1/3/0", 7);
    check("/1/4/256", 44);
}

TEST(Ruvia, json_value_keeps_parent_keys_and_array_positions_across_nested_wide_siblings) {
    const auto root = ruvia::json_value::parse(
        R"({"a":0,"b":1,"c":2,"d":3,"e":4,"f":5,"g":6,"h":7,"long-parent-key\u002fpart\tend":[0,[1],2,3,4,5,6,7,8,{"long-child-key\u002fpart\tend":9,"j":10,"k":11,"l":12,"m":13,"n":14,"o":15,"p":16,"q":17},[0,[1],2,3,4,5,6,7,8,9],11],"t\u0061il":12})");
    ASSERT_TRUE(root);
    const auto items = root->get<ruvia::json_value>("long-parent-key/part\tend").take_value();
    ASSERT_TRUE(items);
    const auto copy = items->clone();
    EXPECT_TRUE(copy.visit_pointer("/9/long-child-key~1part\tend", [](const auto& value) {
        EXPECT_EQ(value.view(), "9");
    }));
    EXPECT_TRUE(copy.visit_pointer("/10/9", [](const auto& value) {
        EXPECT_EQ(value.view(), "9");
    }));
    EXPECT_TRUE(copy.visit_pointer("/11", [](const auto& value) {
        EXPECT_EQ(value.view(), "11");
    }));
    EXPECT_EQ(root->get<int>("tail").take_value(), 12);
}

TEST(Ruvia, json_value_clones_nested_indexes_independently_of_the_parent_document) {
    constexpr std::string_view subtree = R"({"z":[],"a":{},"\u0062":[{"a\/b":{"m~n":42}},null],"":3,"d":4,"\u00e9/z":5,"f":6,"x/y":7,"x\u002fy":8})";
    ruvia::json_value copy;
    {
        std::string input = R"({"before":[{"\u0061":1,"b":2,"c":3,"d":4,"e":5,"f":6,"g":7,"h":8,"i":9}],"target":)";
        input.append(subtree).append(R"(,"after":{"\u0061":[10]}})");
        auto root = ruvia::json_value::parse(input).value();
        auto selected = root.get<ruvia::json_value>("target").take_value();
        ASSERT_TRUE(selected);
        copy = std::move(*selected).take_owned();
    }
    EXPECT_EQ(copy.view(), subtree);
    EXPECT_EQ(copy.get<int>("").take_value(), 3);
    EXPECT_TRUE(copy.visit_pointer("/é~1z", [](const auto& number) {
        EXPECT_EQ(number.view(), "5");
    }));
    EXPECT_EQ(copy.get<int>("f").take_value(), 6);
    EXPECT_EQ(copy.get<int>("x/y").status(), ruvia::unique_lookup_status::repeated);
    EXPECT_FALSE(copy.visit_pointer("/x~1y", [](const auto&) {
        ADD_FAILURE();
    }));
    EXPECT_TRUE(copy.visit_pointer("/b/0/a~1b/m~0n", [](const auto& number) {
        EXPECT_EQ(number.template get<int>(), 42);
    }));
    EXPECT_TRUE(copy.visit_pointer("/b", [](const ruvia::json_value& items) {
        const auto nested = items.clone();
        EXPECT_TRUE(nested.visit_pointer("/0/a~1b/m~0n", [](const auto& number) {
            EXPECT_EQ(number.view(), "42");
        }));
        EXPECT_TRUE(nested.visit_pointer("/1", [](const auto& value) {
            EXPECT_TRUE(value.clone().is_null());
        }));
    }));
}

TEST(Ruvia, json_object_clone_rebases_a_trimmed_borrowed_root) {
    const auto value = ruvia::json_value::parse(" \n {\"a\":1,\"\\u0062\":2} \t").value();
    const auto full = value.clone();
    EXPECT_EQ(full.view(), value.view());
    EXPECT_EQ(full.get<int>("a").take_value(), 1);
    EXPECT_EQ(full.get<int>("b").take_value(), 2);
    const auto object = value.get<ruvia::json_object>();
    ASSERT_TRUE(object);
    const auto copy = object->clone();
    EXPECT_EQ(copy.view(), R"({"a":1,"\u0062":2})");
    EXPECT_EQ(copy.get<int>("a").take_value(), 1);
    EXPECT_EQ(copy.get<int>("b").take_value(), 2);
}

TEST(Ruvia, json_value_visit_pointer_reads_nested_and_escaped_targets_without_copy) {
    const auto parsed = ruvia::json_value::parse(R"({"user":{"count":42,"tags":["fast","zero"]},"escaped":{"a/b":{"m~n":true}}})");
    ASSERT_TRUE(parsed.has_value());
    const auto& root = parsed.value();
    const char* const root_begin = root.view().data();
    const char* const root_end = root_begin + root.view().size();

    bool visited_root = false;
    EXPECT_TRUE(root.visit_pointer("", [&](const ruvia::json_value& visited) {
        visited_root = true;
        EXPECT_EQ(&visited, &root);
        EXPECT_EQ(visited.view().data(), root_begin);
    }));
    EXPECT_TRUE(visited_root);

    bool visited_user = false;
    EXPECT_TRUE(root.visit_pointer("/user", [&](const ruvia::json_value& visited) {
        visited_user = true;
        EXPECT_TRUE(visited.is_object());
        EXPECT_GE(visited.view().data(), root_begin);
        EXPECT_LE(visited.view().data() + visited.view().size(), root_end);
        EXPECT_EQ(visited.view(), R"({"count":42,"tags":["fast","zero"]})");
    }));
    EXPECT_TRUE(visited_user);

    bool visited_count = false;
    EXPECT_TRUE(root.visit_pointer("/user/count", [&](const ruvia::json_value& visited) {
        visited_count = true;
        EXPECT_GE(visited.view().data(), root_begin);
        EXPECT_LE(visited.view().data() + visited.view().size(), root_end);
        EXPECT_EQ(visited.get<int>(), 42);
    }));
    EXPECT_TRUE(visited_count);

    bool visited_tag = false;
    EXPECT_TRUE(root.visit_pointer("/user/tags/1", [&](const ruvia::json_value& visited) {
        visited_tag = true;
        EXPECT_TRUE(visited.is_string());
        EXPECT_GE(visited.view().data(), root_begin);
        EXPECT_LE(visited.view().data() + visited.view().size(), root_end);
        const auto text = visited.get<ruvia::string>();
        ASSERT_TRUE(text.has_value());
        EXPECT_EQ(text->view(), "zero");
    }));
    EXPECT_TRUE(visited_tag);

    bool visited_escaped = false;
    EXPECT_TRUE(root.visit_pointer("/escaped/a~1b/m~0n", [&](const ruvia::json_value& visited) {
        visited_escaped = true;
        EXPECT_GE(visited.view().data(), root_begin);
        EXPECT_LE(visited.view().data() + visited.view().size(), root_end);
        EXPECT_EQ(visited.get<bool>(), true);
    }));
    EXPECT_TRUE(visited_escaped);

    bool visited_missing = false;
    const auto mark_visited = [&](const ruvia::json_value&) {
        visited_missing = true;
    };
    EXPECT_FALSE(root.visit_pointer("/user/missing", mark_visited));
    EXPECT_FALSE(root.visit_pointer("/user/tags/9", mark_visited));
    EXPECT_FALSE(root.visit_pointer("user", mark_visited));
    EXPECT_FALSE(root.visit_pointer("/user/tags/-", mark_visited));
    EXPECT_FALSE(root.visit_pointer("/escaped/bad~2", mark_visited));
    EXPECT_FALSE(visited_missing);
}

TEST(Ruvia, append_json_into_prereserved_buffer_avoids_reallocation) {
    const auto value_parsed = ruvia::json_value::parse(R"({"nested":{"items":[1,2,3],"flag":true}})");
    const auto object_parsed = ruvia::json_object::parse(R"({"name":"ruvia","ok":false})");
    ASSERT_TRUE(value_parsed.has_value());
    ASSERT_TRUE(object_parsed.has_value());

    const auto& value = value_parsed.value();
    const auto& object = object_parsed.value();
    const ruvia::json_value empty_value;
    const ruvia::json_object empty_object;

    constexpr std::string_view expected_items = "[1,2,3]";
    const std::size_t required = std::string_view("{\"v\":").size() + value.view().size() + std::string_view(",\"o\":").size() + object.view().size() + std::string_view(",\"n\":").size() + expected_items.size() + std::string_view(",\"ev\":null,\"eo\":{}}").size();

    std::string output;
    output.reserve(required + 32U);
    const std::size_t reserved_capacity = output.capacity();
    const char* const reserved_data = output.data();

    output.append("{\"v\":");
    ruvia::append_json(output, value);
    EXPECT_EQ(output.capacity(), reserved_capacity);
    EXPECT_EQ(output.data(), reserved_data);

    output.append(",\"o\":");
    ruvia::append_json(output, object);
    EXPECT_EQ(output.capacity(), reserved_capacity);
    EXPECT_EQ(output.data(), reserved_data);

    output.append(",\"n\":");
    ASSERT_TRUE(value.visit_pointer("/nested/items", [&](const ruvia::json_value& visited) {
        ruvia::append_json(output, visited);
    }));
    EXPECT_EQ(output.capacity(), reserved_capacity);
    EXPECT_EQ(output.data(), reserved_data);

    output.append(",\"ev\":");
    ruvia::append_json(output, empty_value);
    output.append(",\"eo\":");
    ruvia::append_json(output, empty_object);
    output.push_back('}');

    EXPECT_EQ(output.capacity(), reserved_capacity);
    EXPECT_EQ(output.data(), reserved_data);
    EXPECT_EQ(output, R"({"v":{"nested":{"items":[1,2,3],"flag":true}},"o":{"name":"ruvia","ok":false},"n":[1,2,3],"ev":null,"eo":{}})");
}
