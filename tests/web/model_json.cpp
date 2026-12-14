#include "ruvia/model_json.h"

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "ruvia/http_request.h"
#include "ruvia/json_codec.h"
#include "ruvia/model_form.h"

namespace {

RUVIA_MODEL(accessor_surface_request, RUVIA_OPTIONAL_FIELD(message, ruvia::string));

RUVIA_MODEL(nested_model_item, RUVIA_REQUIRED_FIELD(id, std::uint32_t), RUVIA_OPTIONAL_FIELD(label, ruvia::string));

RUVIA_MODEL(nested_model_envelope, RUVIA_REQUIRED_FIELD(primary, nested_model_item), RUVIA_REQUIRED_FIELD(items, ruvia::array<nested_model_item>), RUVIA_OPTIONAL_FIELD(tags, ruvia::array<ruvia::string>));

#define RUVIA_TEST_BOOL_FIELD(field) RUVIA_OPTIONAL_FIELD(field, bool)
RUVIA_MODEL(unlimited_field_count_response, RUVIA_TEST_BOOL_FIELD(f01), RUVIA_TEST_BOOL_FIELD(f02), RUVIA_TEST_BOOL_FIELD(f03), RUVIA_TEST_BOOL_FIELD(f04), RUVIA_TEST_BOOL_FIELD(f05), RUVIA_TEST_BOOL_FIELD(f06), RUVIA_TEST_BOOL_FIELD(f07), RUVIA_TEST_BOOL_FIELD(f08), RUVIA_TEST_BOOL_FIELD(f09), RUVIA_TEST_BOOL_FIELD(f10), RUVIA_TEST_BOOL_FIELD(f11), RUVIA_TEST_BOOL_FIELD(f12), RUVIA_TEST_BOOL_FIELD(f13), RUVIA_TEST_BOOL_FIELD(f14), RUVIA_TEST_BOOL_FIELD(f15), RUVIA_TEST_BOOL_FIELD(f16), RUVIA_TEST_BOOL_FIELD(f17), RUVIA_TEST_BOOL_FIELD(f18), RUVIA_TEST_BOOL_FIELD(f19), RUVIA_TEST_BOOL_FIELD(f20), RUVIA_TEST_BOOL_FIELD(f21), RUVIA_TEST_BOOL_FIELD(f22), RUVIA_TEST_BOOL_FIELD(f23), RUVIA_TEST_BOOL_FIELD(f24), RUVIA_TEST_BOOL_FIELD(f25), RUVIA_TEST_BOOL_FIELD(f26), RUVIA_TEST_BOOL_FIELD(f27), RUVIA_TEST_BOOL_FIELD(f28), RUVIA_TEST_BOOL_FIELD(f29), RUVIA_TEST_BOOL_FIELD(f30), RUVIA_TEST_BOOL_FIELD(f31), RUVIA_TEST_BOOL_FIELD(f32), RUVIA_TEST_BOOL_FIELD(f33), RUVIA_TEST_BOOL_FIELD(f34), RUVIA_TEST_BOOL_FIELD(f35), RUVIA_TEST_BOOL_FIELD(f36), RUVIA_TEST_BOOL_FIELD(f37), RUVIA_TEST_BOOL_FIELD(f38), RUVIA_TEST_BOOL_FIELD(f39), RUVIA_TEST_BOOL_FIELD(f40), RUVIA_TEST_BOOL_FIELD(f41), RUVIA_TEST_BOOL_FIELD(f42), RUVIA_TEST_BOOL_FIELD(f43), RUVIA_TEST_BOOL_FIELD(f44), RUVIA_TEST_BOOL_FIELD(f45), RUVIA_TEST_BOOL_FIELD(f46), RUVIA_TEST_BOOL_FIELD(f47), RUVIA_TEST_BOOL_FIELD(f48), RUVIA_TEST_BOOL_FIELD(f49), RUVIA_TEST_BOOL_FIELD(f50), RUVIA_TEST_BOOL_FIELD(f51), RUVIA_TEST_BOOL_FIELD(f52), RUVIA_TEST_BOOL_FIELD(f53), RUVIA_TEST_BOOL_FIELD(f54), RUVIA_TEST_BOOL_FIELD(f55), RUVIA_TEST_BOOL_FIELD(f56), RUVIA_TEST_BOOL_FIELD(f57), RUVIA_TEST_BOOL_FIELD(f58), RUVIA_TEST_BOOL_FIELD(f59), RUVIA_TEST_BOOL_FIELD(f60), RUVIA_TEST_BOOL_FIELD(f61), RUVIA_TEST_BOOL_FIELD(f62), RUVIA_TEST_BOOL_FIELD(f63), RUVIA_TEST_BOOL_FIELD(f64), RUVIA_TEST_BOOL_FIELD(f65));
#undef RUVIA_TEST_BOOL_FIELD

}  // namespace

namespace {

std::size_t default_evaluations = 0;
std::size_t predicate_evaluations = 0;
std::size_t nested_default_evaluations = 0;

std::string nested_default() {
    if (++nested_default_evaluations == 2) {
        throw std::runtime_error("array default failed");
    }
    return std::string(256, 'd');
}

int codec_default() {
    ++default_evaluations;
    return 7;
}

bool counted_predicate(const ruvia::string& value) {
    ++predicate_evaluations;
    return value.view() == "valid";
}

bool allocation_failing_predicate(const ruvia::string&) {
    throw std::bad_alloc();
}

RUVIA_MODEL(codec_escaped_keys, RUVIA_REQUIRED_FIELD_NAME("caf\xC3\xA9", accented, std::int32_t), RUVIA_REQUIRED_FIELD_NAME("tab\tkey", tabbed, std::int32_t), RUVIA_REQUIRED_FIELD_NAME("ctl\x1F", control, std::int32_t));

RUVIA_MODEL(codec_leaf, RUVIA_REQUIRED_FIELD_NAME("wire\"id", id, std::uint64_t), RUVIA_OPTIONAL_FIELD(text, ruvia::string));
RUVIA_MODEL(codec_node, RUVIA_REQUIRED_FIELD(name, ruvia::string), RUVIA_OPTIONAL_FIELD(children, ruvia::boxed_array<codec_node>));
RUVIA_MODEL(codec_envelope, RUVIA_REQUIRED_FIELD(single, codec_leaf), RUVIA_REQUIRED_FIELD(array, ruvia::array<codec_leaf>), RUVIA_REQUIRED_FIELD(boxed, ruvia::boxed_array<codec_leaf>), RUVIA_REQUIRED_FIELD(tree, codec_node));
RUVIA_MODEL(codec_presence, RUVIA_REQUIRED_FIELD(required, ruvia::string), RUVIA_OPTIONAL_FIELD(nullable, ruvia::string, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(defaulted, std::int32_t, RUVIA_DEFAULT(codec_default())), RUVIA_OPTIONAL_FIELD(emitted, ruvia::string, RUVIA_NULLABLE, RUVIA_EMIT_NULL), RUVIA_OPTIONAL_FIELD(empty, ruvia::string, RUVIA_OMIT_EMPTY));
RUVIA_MODEL(codec_rules, RUVIA_REQUIRED_FIELD(value, ruvia::string, RUVIA_CUSTOM(counted_predicate, "not valid")));
RUVIA_MODEL(codec_throwing_rules, RUVIA_REQUIRED_FIELD(value, ruvia::string, RUVIA_CUSTOM(allocation_failing_predicate, "not a data error")));
RUVIA_MODEL(codec_dynamic, RUVIA_REQUIRED_FIELD(value, ruvia::json_value), RUVIA_REQUIRED_FIELD(object, ruvia::json_object));
RUVIA_MODEL(codec_dynamic_sequences, RUVIA_REQUIRED_FIELD(dense, ruvia::array<ruvia::json_value>), RUVIA_REQUIRED_FIELD(boxed, ruvia::boxed_array<ruvia::json_value>));
using dynamic_sequence_case = ruvia::tagged_variant<"type", ruvia::tagged_case<"items", codec_dynamic_sequences>>;
RUVIA_MODEL(codec_dynamic_dictionary, RUVIA_REQUIRED_FIELD(entries, ruvia::map<dynamic_sequence_case>));
RUVIA_MODEL(codec_empty);
RUVIA_MODEL(codec_root_nested, RUVIA_REQUIRED_FIELD(name, ruvia::string), RUVIA_REQUIRED_FIELD(values, ruvia::array<ruvia::string>));
RUVIA_MODEL(codec_root_types, RUVIA_REQUIRED_FIELD(child, codec_root_nested), RUVIA_REQUIRED_FIELD(flag, bool));
RUVIA_MODEL(codec_array_default, RUVIA_REQUIRED_FIELD(name, ruvia::string), RUVIA_OPTIONAL_FIELD(value, ruvia::string, RUVIA_DEFAULT(nested_default())));

struct forward_branch;
RUVIA_MODEL(forward_root, RUVIA_REQUIRED_FIELD(name, ruvia::string), RUVIA_OPTIONAL_FIELD(branches, ruvia::array<forward_branch>));
RUVIA_MODEL(forward_branch, RUVIA_REQUIRED_FIELD(name, ruvia::string), RUVIA_OPTIONAL_FIELD(roots, ruvia::boxed_array<forward_root>));

}  // namespace

namespace {

template <typename token_type, typename input_type>
concept dynamic_token_accepts_input = requires(input_type&& input) { token_type::parse(std::forward<input_type>(input)); };

using string_parse_result = tl::expected<ruvia::string, ruvia::model_parse_error>;
static_assert(std::is_nothrow_move_constructible_v<string_parse_result>);
static_assert(std::is_nothrow_move_assignable_v<string_parse_result>);
static_assert(!std::is_copy_constructible_v<string_parse_result>);
static_assert(!std::is_copy_assignable_v<string_parse_result>);
static_assert(dynamic_token_accepts_input<ruvia::json_value, std::string&>);
static_assert(dynamic_token_accepts_input<ruvia::json_value, std::string>);
static_assert(dynamic_token_accepts_input<ruvia::json_object, std::string>);
static_assert(!dynamic_token_accepts_input<ruvia::json_value, const std::string>);
static_assert(!dynamic_token_accepts_input<ruvia::json_object, const std::string>);

}  // namespace

TEST(Ruvia, model_parse_expected_separates_owned_values_structure_and_rule_diagnostics) {
    std::string input(R"("retained")");
    auto success = ruvia::parse_json<ruvia::string>(input);
    ASSERT_TRUE(success.has_value());
    input.assign("reused input");
    EXPECT_EQ(success.value().view(), "retained");
    const auto value = std::move(success).value();
    EXPECT_EQ(value.view(), "retained");

    const auto syntax = ruvia::parse_json<codec_rules>("{");
    ASSERT_FALSE(syntax.has_value());
    EXPECT_EQ(syntax.error().code(), ruvia::model_parse_error::code_type::invalid_format);
    EXPECT_FALSE(syntax.error().message().empty());
    EXPECT_TRUE(syntax.error().issues().empty());
    EXPECT_THROW((void)syntax.value(), tl::bad_expected_access<ruvia::model_parse_error>);

    for (const auto body : {"{}", R"({"value":null})", R"({"value":"valid","value":"valid"})", R"({"value":1})"}) {
        const auto structure = ruvia::parse_json<codec_rules>(body);
        ASSERT_FALSE(structure.has_value());
        EXPECT_EQ(structure.error().code(), ruvia::model_parse_error::code_type::invalid_format);
        ASSERT_EQ(structure.error().issues().size(), std::size_t{1});
        EXPECT_EQ(structure.error().issues()[0].field(), "value");
    }
    const auto form_structure = ruvia::parse_form<codec_rules>("");
    ASSERT_FALSE(form_structure.has_value());
    EXPECT_EQ(form_structure.error().code(), ruvia::model_parse_error::code_type::invalid_format);
    ASSERT_EQ(form_structure.error().issues().size(), std::size_t{1});
    EXPECT_EQ(form_structure.error().issues()[0].code(), "required");

    const auto issues = [] {
        auto parsed = ruvia::parse_form<codec_rules>("value=invalid");
        EXPECT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code(), ruvia::model_parse_error::code_type::validation_failed);
        auto error = std::move(parsed).error();
        EXPECT_FALSE(parsed.has_value());
        return std::move(error).take_issues();
    }();
    ASSERT_EQ(issues.size(), std::size_t{1});
    EXPECT_EQ(issues[0].field(), "value");
    EXPECT_EQ(issues[0].code(), "custom");
    EXPECT_EQ(issues[0].message(), "not valid");
}

TEST(Ruvia, dynamic_parse_result_retains_borrowed_storage_and_reports_domain_errors) {
    const std::string input(R"({"name":"ada"})");
    auto parsed = ruvia::json_object::parse(input);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().view().data(), input.data());
    const auto object = std::move(parsed).value();
    EXPECT_EQ(object.view().data(), input.data());
    const auto rejected = ruvia::json_value::parse("{");
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code(), ruvia::model_parse_error::code_type::invalid_format);
    EXPECT_TRUE(rejected.error().issues().empty());
}

TEST(Ruvia, model_parsers_propagate_rule_allocation_failures) {
    EXPECT_THROW((void)ruvia::parse_json<codec_throwing_rules>(R"({"value":"input"})"), std::bad_alloc);
    EXPECT_THROW((void)ruvia::parse_form<codec_throwing_rules>("value=input"), std::bad_alloc);
}

TEST(Ruvia, model_json_codec_supports_public_scalar_and_array_roots) {
    auto string_value = ruvia::parse_json<ruvia::string>(R"("escaped\\\"text")").value();
    EXPECT_EQ(string_value.view(), std::string_view("escaped\\\"text"));
    auto integer = ruvia::parse_json<std::int64_t>("-9223372036854775808").value();
    EXPECT_EQ(integer, INT64_MIN);
    EXPECT_EQ(std::string_view(ruvia::to_json(integer)), "-9223372036854775808");
    auto boolean = ruvia::parse_json<bool>("true").value();
    EXPECT_TRUE(boolean);
    auto strings = ruvia::parse_json<ruvia::array<ruvia::string>>(R"(["a","b"])").value();
    EXPECT_EQ(strings.size(), std::size_t{2});
    EXPECT_FALSE(ruvia::parse_json<ruvia::boxed_array<ruvia::string>>(R"(["x",[1]])").has_value());
    EXPECT_FALSE(ruvia::parse_json<std::int64_t>("1 trailing").has_value());
    EXPECT_FALSE(ruvia::parse_json<ruvia::string>("null").has_value());
}

TEST(Ruvia, model_json_scalar_roots_keep_short_output_in_inline_storage) {
    {
        const auto number = ruvia::to_json(1.5f);
        const auto wide_number = ruvia::to_json(2.25);
        const auto nonfinite = ruvia::to_json(std::numeric_limits<double>::infinity());
        const auto integer = ruvia::to_json(std::int64_t{7});
        EXPECT_EQ(number, "1.5");
        EXPECT_EQ(wide_number, "2.25");
        EXPECT_EQ(nonfinite, "null");
        EXPECT_EQ(integer, "7");
    }
    {
        const auto encoded = ruvia::to_json(std::numeric_limits<double>::max());
        EXPECT_EQ(ruvia::parse_json<double>(encoded).value(), std::numeric_limits<double>::max());
    }
}

TEST(Ruvia, model_json_writer_replaces_ill_formed_utf8_with_replacement_characters) {
    // Each literal piece ends at a hex escape so the next letter is not read as a
    // further hex digit.
    std::string input("a\xD3\xC9");            // GBK lead/trail bytes: two maximal subparts
    input += "b\xE4\xBD";                      // truncated 3-byte sequence: one subpart
    input += "c\xC0\xAF";                      // overlong lead and stray continuation
    input += "d\xED\xA0\x80";                  // UTF-16 surrogate code point
    input += "e\xF4\x90\x80\x80";              // above U+10FFFF
    input += "f\xE4\xB8\xAD\xF0\x9F\x98\x80";  // well-formed U+4E2D and U+1F600
    input += "\"\n\xF0\x9F\x98";               // escapes, then a sequence cut at the end
    const std::string replacement("\xEF\xBF\xBD");
    std::string expected(std::string("\"a") + replacement + replacement);
    expected += std::string("b") + replacement;
    expected += std::string("c") + replacement + replacement;
    expected += std::string("d") + replacement + replacement + replacement;
    expected += std::string("e") + replacement + replacement + replacement + replacement;
    expected += "f\xE4\xB8\xAD\xF0\x9F\x98\x80";
    expected += std::string("\\\"\\n") + replacement + "\"";

    const auto output = ruvia::to_json(ruvia::string(input));
    EXPECT_EQ(std::string_view(output), std::string_view(expected));
    // The strict parser rejects ill-formed UTF-8, so a round trip proves the
    // output is well-formed.
    const auto reparsed = ruvia::parse_json<ruvia::string>(output).value();
    EXPECT_TRUE(!reparsed.empty());

    ruvia::array<ruvia::string> nested;
    nested.emplace_back(std::string_view("\xFF"));
    EXPECT_EQ(std::string_view(ruvia::to_json(nested)), std::string_view(std::string("[\"") + replacement + "\"]"));
}

TEST(Ruvia, model_json_member_keys_escape_controls_and_keep_utf8) {
    codec_escaped_keys value;
    value.set<"accented">(1).set<"tabbed">(2).set<"control">(3);
    const auto output = ruvia::to_json(value);
    EXPECT_EQ(std::string_view(output), std::string_view("{\"caf\xC3\xA9\":1,\"tab\\tkey\":2,\"ctl\\u001f\":3}"));
    const auto reparsed = ruvia::parse_json<codec_escaped_keys>(output).value();
    EXPECT_TRUE(reparsed == value);
}

TEST(Ruvia, json_member_key_rejection_restores_output_after_escaping_prefix) {
    std::string invalid_name(65, 'a');
    invalid_name += "\t\xE2\x82";
    std::string output = R"({"saved":1)";
    EXPECT_FALSE(ruvia::append_json_member_key(output, invalid_name));
    EXPECT_EQ(output, R"({"saved":1)");
}

TEST(Ruvia, json_member_key_rejection_never_publishes_a_partial_key_to_an_append_only_sink) {
    struct writer {
        std::string text_{"prefix"};
        void append(std::string_view text) {
            text_.append(text);
        }
        void push_back(char ch) {
            text_.push_back(ch);
        }
    };
    struct resizable_writer final : writer {
        void resize(std::size_t size) {
            text_.resize(size);
        }
    };
    const auto check = [](auto output) {
        EXPECT_FALSE(ruvia::append_json_member_key(output, "part\n\xE2\x82"));
        ASSERT_EQ(output.text_, "prefix");
        ASSERT_TRUE(ruvia::append_json_member_key(output, "part\n\""));
        EXPECT_EQ(output.text_, R"(prefix,"part\n\"":)");
    };
    check(writer{});
    check(resizable_writer{});
}

TEST(Ruvia, model_json_codec_rejects_nested_wrong_null_and_duplicate_fields) {
    EXPECT_FALSE(ruvia::parse_json<codec_root_types>(R"({"child":{"name":null,"values":[]},"flag":true})").has_value());
    EXPECT_FALSE(ruvia::parse_json<codec_root_types>(R"({"child":{"name":"x","values":[1]},"flag":true})").has_value());
    EXPECT_FALSE(ruvia::parse_json<codec_root_types>(R"({"child":{"name":"x","values":[]},"flag":true,"flag":false})").has_value());
    EXPECT_FALSE(ruvia::parse_json<codec_root_types>(R"({"child":{"name":"x","values":[]},"flag":true}junk)").has_value());
}

TEST(Ruvia, model_json_codec_root_model_arrays_validate_and_roundtrip_recursively) {
    constexpr auto input = R"([{"name":"root","children":[{"name":"child"}]}])";
    auto dense = ruvia::parse_json<ruvia::array<codec_node>>(input).value();
    auto boxed = ruvia::parse_json<ruvia::boxed_array<codec_node>>(input).value();
    EXPECT_EQ(std::string_view(ruvia::to_json(dense)), input);
    EXPECT_EQ(std::string_view(ruvia::to_json(boxed)), input);
    for (const auto bad : {R"([{}])", R"([{"name":null}])", R"([{"name":"root","children":[{}]}])", R"([{"name":"a","name":"b"}])"}) {
        EXPECT_FALSE(ruvia::parse_json<ruvia::array<codec_node>>(bad).has_value());
        EXPECT_FALSE(ruvia::parse_json<ruvia::boxed_array<codec_node>>(bad).has_value());
    }
}

TEST(Ruvia, dynamic_json_rejects_model_that_exceeds_index_depth) {
    codec_node tree;
    tree.set<"name">("leaf");
    const auto wrap = [](codec_node child) {
        ruvia::boxed_array<codec_node> children;
        children.push_back(std::move(child));
        codec_node parent;
        parent.set<"name">("parent").set<"children">(std::move(children));
        return parent;
    };
    for (int i = 0; i < 31; ++i) {
        tree = wrap(std::move(tree));
    }
    const ruvia::json_value indexed(tree);
    EXPECT_TRUE(indexed.is_object());
    EXPECT_EQ(indexed.view(), ruvia::to_json(tree));
    tree = wrap(std::move(tree));
    EXPECT_THROW((void)ruvia::json_value(tree), std::length_error);
    EXPECT_THROW((void)ruvia::json_object(tree), std::length_error);
}

TEST(Ruvia, model_json_codec_forward_declared_graph_owns_nested_destination_values) {
    forward_root retained;
    constexpr std::string_view input = R"({"name":"root","branches":[{"name":"branch","roots":[{"name":"leaf"}]}]})";
    {
        auto parsed_value = ruvia::parse_json<forward_root>(input).value();
        retained = std::move(parsed_value);
    }
    EXPECT_EQ(std::string_view(ruvia::to_json(retained)), input);
}

TEST(Ruvia, model_json_codec_array_default_exception_releases_previous_elements) {
    const std::string input("[{\"name\":\"" + std::string(256, 'a') + "\"},{\"name\":\"" + std::string(256, 'b') + "\"}]");
    const auto check = [&]<typename array_t_type>() {
        nested_default_evaluations = 0;
        bool threw = false;
        try {
            (void)ruvia::parse_json<array_t_type>(input);
        } catch (const std::runtime_error& error) {
            threw = std::string_view(error.what()) == "array default failed";
        }
        EXPECT_TRUE(threw);
        EXPECT_EQ(nested_default_evaluations, std::size_t{2});
    };
    check.template operator()<ruvia::array<codec_array_default>>();
    check.template operator()<ruvia::boxed_array<codec_array_default>>();
}

TEST(Ruvia, model_json_codec_roundtrips_nested_and_recursive_models) {
    constexpr std::string_view input = R"({"single":{"wire\"id":18446744073709551615,"text":"a\\b\"c"},"array":[{"wire\"id":1}],"boxed":[{"wire\"id":2,"text":"two"}],"tree":{"name":"root","children":[{"name":"leaf","children":[{"name":"end"}]}]}})";
    auto parsed_value = ruvia::parse_json<codec_envelope>(input).value();
    const auto& single = parsed_value.get<"single">();
    const auto& tree = parsed_value.get<"tree">();
    EXPECT_EQ(single.get<"id">(), std::uint64_t{18446744073709551615ULL});
    EXPECT_EQ(single.get<"text">()->view(), "a\\b\"c");
    EXPECT_EQ(parsed_value.get<"array">().size(), std::size_t{1});
    EXPECT_EQ(parsed_value.get<"boxed">().size(), std::size_t{1});
    EXPECT_EQ(tree.get<"children">()->front().get<"name">().view(), "leaf");

    const auto output = ruvia::to_json(parsed_value);
    EXPECT_EQ(std::string_view(output), input);
    auto reparsed = ruvia::parse_json<codec_envelope>(output).value();
    EXPECT_EQ(reparsed.get<"single">().get<"id">(), std::uint64_t{18446744073709551615ULL});
    EXPECT_EQ(reparsed.get<"tree">().get<"children">()->front().get<"name">().view(), "leaf");
}

TEST(Ruvia, model_json_codec_handles_presence_defaults_and_serialization_options) {
    default_evaluations = 0;
    auto missing = ruvia::parse_json<codec_presence>(R"({"required":"x"})").value();
    EXPECT_EQ(default_evaluations, std::size_t{1});
    EXPECT_TRUE(!missing.is_present<"defaulted">());
    EXPECT_TRUE(!missing.is_present<"nullable">());
    EXPECT_EQ(std::string_view(ruvia::to_json(missing)), std::string_view(R"({"required":"x","defaulted":7,"emitted":null})"));
    EXPECT_EQ(default_evaluations, std::size_t{1});

    const auto serialized = ruvia::to_json(missing);
    const std::string roundtrip_input(serialized);
    auto roundtrip = ruvia::parse_json<codec_presence>(roundtrip_input).value();
    EXPECT_TRUE(roundtrip.is_present<"defaulted">());
    EXPECT_EQ(std::string_view(ruvia::to_json(roundtrip)), std::string_view(R"({"required":"x","defaulted":7,"emitted":null})"));

    auto values = ruvia::parse_json<codec_presence>(R"({"required":"x","nullable":null,"empty":""})").value();
    EXPECT_TRUE(values.is_present<"nullable">() && values.is_null<"nullable">());
    EXPECT_EQ(std::string_view(ruvia::to_json(values)), std::string_view(R"({"required":"x","nullable":null,"defaulted":7,"emitted":null})"));
}

TEST(Ruvia, public_json_primitives_escape_parse_and_consume_one_cursor) {
    static_assert(ruvia::json_encoded_string_size("") == 2U);
    static_assert(ruvia::json_encoded_string_size("plain") == 7U);
    static_assert(ruvia::json_encoded_string_size("a\"\\b\n\r\t\b\f") == 18U);
    static_assert(ruvia::json_encoded_string_size(std::string_view("\x00\x1f", 2)) == 14U);
    static_assert(ruvia::json_encoded_string_size("\xE4\xB8\xAD\xF0\x9F\x98\x80") == 9U);
    static_assert(ruvia::json_encoded_string_size("\x80\xE2\x82\xF0\x9F\x98") == 11U);

    const std::string long_ascii(64, 'x');
    const std::string long_mixed = long_ascii + "\"\\\n\t" + std::string("\x00\x01\x1f", 3) + "\xE4\xB8\xAD\x80\xE2\x82\xF0\x9F\x98\xED\xA0\x80" + long_ascii;
    for (const std::string_view sample : {
             std::string_view{},
             std::string_view("hello"),
             std::string_view(long_ascii),
             std::string_view("line\n\"\b\f\r\t\\"),
             std::string_view("\x00\x07\x0b\x1f", 4),
             std::string_view("\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80"),
             std::string_view("\x80"),
             std::string_view("\xC0\xAF"),
             std::string_view("\xE2\x82"),
             std::string_view("\xF0\x9F\x98"),
             std::string_view("\xED\xA0\x80"),
             std::string_view(long_mixed),
         }) {
        std::string encoded;
        ruvia::append_json_string(encoded, sample);
        EXPECT_EQ(ruvia::json_encoded_string_size(sample), encoded.size());
    }

    std::string escaped;
    escaped.reserve(ruvia::json_string_size_hint("line\n\""));
    ruvia::append_json_string(escaped, "line\n\"");
    EXPECT_EQ(escaped, R"("line\n\"")");
    std::string_view input = escaped;
    std::string decoded;
    const auto token = ruvia::parse_json_string(input, &decoded);
    ASSERT_TRUE(token.has_value());
    EXPECT_EQ(ruvia::json_string_text(*token, decoded), "line\n\"");
    EXPECT_TRUE(input.empty());

    input = R"({"na\u006de":[1,2],"flag":true} trailing)";
    std::size_t fields = 0;
    std::size_t elements = 0;
    ASSERT_TRUE(ruvia::consume_json_object_fields(input, 0, [&](std::string_view key, std::string_view& value) {
        ++fields;
        if (key == "name") {
            return ruvia::consume_json_array_elements(value, 1, [&](std::string_view& element) {
                int number = 0;
                if (!ruvia::parse_json_number_value(element, number)) {
                    return false;
                }
                elements += static_cast<std::size_t>(number);
                return true;
            });
        }
        return key == "flag" && ruvia::consume_json_literal(value, "true");
    }));
    EXPECT_EQ(fields, std::size_t{2});
    EXPECT_EQ(elements, std::size_t{3});
    EXPECT_EQ(input, " trailing");
    EXPECT_EQ(ruvia::visit_json_object_fields(R"({"x":null})", [](std::string_view key, std::string_view value) {
        return key == "x" && value == "null";
    }),
        ruvia::json_object_visit_result::complete);
}

TEST(Ruvia, json_field_visitor_can_stop_at_an_escaped_key_before_an_invalid_suffix) {
    using result = ruvia::json_object_visit_result;
    const auto visit = [](std::string_view&& key, std::string_view&& value) {
        return key != "stop" || value != R"([1,{"x":2}])";
    };
    EXPECT_EQ(ruvia::visit_json_object_fields(R"({"go":0,"st\u006fp":[1,{"x":2}],"later":})", visit), result::stopped);
    EXPECT_EQ(ruvia::visit_json_object_fields(R"({"stop":[1,]})", visit), result::invalid);
    EXPECT_EQ(ruvia::visit_json_object_fields(R"({"go":0} extra)", visit), result::invalid);
}

namespace {

bool reject_json_element() noexcept {
    return false;
}

bool allow_short_escape(std::size_t bytes) {
    return bytes <= 2;
}

}  // namespace

TEST(Ruvia, json_cursor_retries_alternatives_after_whitespace) {
    std::string_view input = " \tfalse \n, null";
    EXPECT_FALSE(ruvia::consume_json_literal(input, "true"));
    EXPECT_EQ(input, " \tfalse \n, null");
    ASSERT_TRUE(ruvia::consume_json_literal(input, "false"));
    EXPECT_FALSE(ruvia::consume_json_char(input, ']'));
    EXPECT_EQ(input, " \n, null");
    ASSERT_TRUE(ruvia::consume_json_char(input, ','));
    EXPECT_EQ(input, " null");
    ASSERT_TRUE(ruvia::skip_json_value(input, 0));
    EXPECT_TRUE(input.empty());

    for (const std::string_view wire : {" \ttru", " \r-1e+", "  \"unfinished", " \n{\"k\":false"}) {
        auto cursor = wire;
        EXPECT_FALSE(ruvia::skip_json_value(cursor, 0));
        EXPECT_EQ(cursor, wire);
    }
}

TEST(Ruvia, json_budget_functions_reject_nested_elements_and_escaped_text_without_consuming_input) {
    std::string_view array = "[0] tail";
    EXPECT_FALSE(ruvia::skip_json_array(array, 0, reject_json_element));
    EXPECT_EQ(array, "[0] tail");
    std::string_view object = R"({"x":[0]} tail)";
    EXPECT_FALSE(ruvia::skip_json_object(object, 0, reject_json_element));
    EXPECT_FALSE(ruvia::skip_json_value(object, 0, reject_json_element));
    EXPECT_EQ(object, R"({"x":[0]} tail)");

    std::string decoded;
    std::string_view text = R"("\u0061" tail)";
    EXPECT_FALSE(ruvia::parse_json_string(text, &decoded, allow_short_escape));
    EXPECT_EQ(text, R"("\u0061" tail)");
    text = R"("\n" tail)";
    ASSERT_TRUE(ruvia::parse_json_string(text, &decoded, allow_short_escape));
    EXPECT_EQ(decoded, "\n");
    EXPECT_EQ(text, " tail");
}

TEST(Ruvia, json_skip_uses_the_nothrow_implicit_budget_conversion) {
    struct decision final {
        bool allowed_;
        operator int() const noexcept {
            return allowed_ ? 1 : 0;
        }
        explicit operator bool() const = delete;
    };
    std::size_t remaining = 2;
    const auto consume = [&remaining]() noexcept {
        if (remaining == 0) {
            return decision{false};
        }
        --remaining;
        return decision{true};
    };
    std::string_view input = " \t[1,[2]] tail";
    EXPECT_FALSE(ruvia::skip_json_value(input, 0, consume));
    EXPECT_EQ(input, " \t[1,[2]] tail");
    EXPECT_EQ(remaining, 0U);
    remaining = 3;
    EXPECT_TRUE(ruvia::skip_json_value(input, 0, consume));
    EXPECT_EQ(input, " tail");
    EXPECT_EQ(remaining, 0U);
}

TEST(Ruvia, json_number_rejection_preserves_whitespace_and_output_for_retry) {
    const auto reject = []<typename number_type>(std::string_view wire, number_type original) {
        SCOPED_TRACE(wire);
        auto input = wire;
        auto value = original;
        EXPECT_FALSE(ruvia::parse_json_number_value(input, value));
        EXPECT_EQ(input, wire);
        EXPECT_EQ(value, original);
    };
    for (const auto wire : {" \t", " -", " +1", " 01", " -01", " 0.5", " 1e0", " -2E+1", " -9223372036854775809,"}) {
        reject(wire, std::int64_t{7});
    }
    reject(" -0", std::uint64_t{7});
    reject(" 18446744073709551616]", std::uint64_t{7});
    reject(" 1e-", 7.0);
    reject(" 1e5000", 7.0);

    std::string_view input = " \t12.5,0";
    int integer = 7;
    EXPECT_FALSE(ruvia::parse_json_number_value(input, integer));
    EXPECT_EQ(integer, 7);
    EXPECT_EQ(input, " \t12.5,0");
    double real = 0;
    ASSERT_TRUE(ruvia::parse_json_number_value(input, real));
    EXPECT_EQ(real, 12.5);
    EXPECT_EQ(input, ",0");
}

TEST(Ruvia, json_integer_consumes_only_the_number_through_the_full_unsigned_range) {
    std::string_view input = " -0,18446744073709551615]";
    std::int64_t zero = 1;
    ASSERT_TRUE(ruvia::parse_json_number_value(input, zero));
    EXPECT_EQ(zero, 0);
    ASSERT_TRUE(ruvia::consume_json_char(input, ','));
    std::uint64_t maximum = 0;
    ASSERT_TRUE(ruvia::parse_json_number_value(input, maximum));
    EXPECT_EQ(maximum, (std::numeric_limits<std::uint64_t>::max)());
    EXPECT_EQ(input, "]");
}

TEST(Ruvia, json_primitives_preserve_outputs_on_rejected_input) {
    std::string scratch = R"("line\n" tail)";
    std::string_view input = scratch;
    EXPECT_THROW((void)ruvia::parse_json_string(input, &scratch), std::invalid_argument);
    EXPECT_EQ(input, R"("line\n" tail)");
    EXPECT_EQ(scratch, input);
}

TEST(Ruvia, json_escaped_key_budget_propagates_allocation_failure) {
    std::string_view input = R"({"na\u006de":true})";
    const auto original = input;
    const auto consume = [](std::string_view, std::string_view&) {
        return true;
    };
    const auto budget = [](std::size_t, bool) -> bool {
        throw std::bad_alloc();
    };
    EXPECT_THROW((void)ruvia::consume_json_object_fields(input, 0, consume, budget), std::bad_alloc);
    EXPECT_EQ(input, original);
}

TEST(Ruvia, model_json_strict_fields_reject_unknown_names_recursively_in_one_parse) {
    constexpr ruvia::model_parse_options strict{.reject_unknown_fields_ = true};
    const auto check_unknown = [](const auto& result, std::string_view expected) {
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code(), ruvia::model_parse_error::code_type::invalid_format);
        ASSERT_EQ(result.error().issues().size(), std::size_t{1});
        EXPECT_EQ(result.error().issues()[0].field(), expected);
        EXPECT_EQ(result.error().issues()[0].code(), "unknown_field");
    };
    const auto root = ruvia::parse_json<codec_empty>(R"({"extra":null})", strict);
    check_unknown(root, "extra");
    const auto escaped = ruvia::parse_json<codec_empty>(R"({"ex\u0074ra":null})", strict);
    check_unknown(escaped, "extra");
    const auto nested = ruvia::parse_json<nested_model_envelope>(R"({"primary":{"id":1,"extra":true},"items":[]})", strict);
    check_unknown(nested, "primary.extra");
    const auto array = ruvia::parse_json<nested_model_envelope>(R"({"primary":{"id":1},"items":[{"id":2,"extra":true}]})", strict);
    check_unknown(array, "items[0].extra");
    const auto root_array = ruvia::parse_json<ruvia::array<nested_model_item>>(R"([{"id":2,"extra":true}])", strict);
    check_unknown(root_array, "[0].extra");
    const auto boxed = ruvia::parse_json<codec_node>(R"({"name":"root","children":[{"name":"leaf","extra":true}]})", strict);
    check_unknown(boxed, "children[0].extra");
    EXPECT_TRUE(ruvia::parse_json<codec_dynamic>(R"({"value":{"arbitrary":true},"object":{"arbitrary":null}})", strict).has_value());
    EXPECT_TRUE(ruvia::parse_json<codec_empty>(R"({"extra":null})").has_value());
    default_evaluations = 0;
    const auto rejected_before_defaults = ruvia::parse_json<codec_presence>(R"({"extra":null,"required":"x"})", strict);
    check_unknown(rejected_before_defaults, "extra");
    EXPECT_EQ(default_evaluations, std::size_t{0});
}

TEST(Ruvia, model_json_omits_incomplete_findings_after_syntax_or_budget_failure) {
    constexpr ruvia::model_parse_options strict{.max_array_elements_ = 1, .reject_unknown_fields_ = true};
    for (const auto body : {R"({"extra":null,)", R"({"extra":null} false)", R"({"extra":null,"over":[1,2]})"}) {
        SCOPED_TRACE(body);
        const auto result = ruvia::parse_json<codec_empty>(body, strict);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code(), ruvia::model_parse_error::code_type::invalid_format);
        EXPECT_TRUE(result.error().issues().empty());
    }
}

TEST(Ruvia, models_convert_directly_to_owned_dynamic_tokens_and_back_with_schema_diagnostics) {
    auto model = ruvia::parse_json<codec_presence>(R"({"required":"retained","nullable":null,"empty":""})").value();
    default_evaluations = 0;
    const auto object = ruvia::json_object(model);
    const auto value = ruvia::json_value(model);
    const ruvia::json_object constructed_object(model);
    const ruvia::json_value constructed_value(model);
    EXPECT_EQ(default_evaluations, std::size_t{0});
    model.set<"required">("changed");
    EXPECT_EQ(object.view(), R"({"required":"retained","nullable":null,"defaulted":7,"emitted":null})");
    EXPECT_EQ(value.view(), object.view());
    EXPECT_EQ(constructed_object.view(), object.view());
    EXPECT_EQ(constructed_value.view(), object.view());
    const auto owned = [&] {
        const ruvia::json_object token(model);
        return ruvia::from_json<codec_presence>(token).value();
    }();
    EXPECT_EQ(owned.get<"required">().view(), "changed");
    EXPECT_TRUE(owned.is_null<"nullable">());
    EXPECT_TRUE(owned.is_null<"emitted">());
    EXPECT_EQ(owned.get<"defaulted">(), 7);
    EXPECT_TRUE(ruvia::from_json<codec_presence>(value).has_value());
    const auto unknown = ruvia::json_object::parse(R"({"required":"x","extra":null})").value();
    const auto rejected = ruvia::from_json<codec_presence>(unknown, {.reject_unknown_fields_ = true});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().issues()[0].field(), "extra");
    const auto invalid = ruvia::json_value::parse(R"({"value":"invalid"})").value();
    const auto rules = ruvia::from_json<codec_rules>(invalid);
    ASSERT_FALSE(rules.has_value());
    EXPECT_EQ(rules.error().code(), ruvia::model_parse_error::code_type::validation_failed);
    EXPECT_EQ(rules.error().issues()[0].field(), "value");
    const auto nested = ruvia::json_object::parse(R"({"primary":{},"items":[]})").value();
    const auto structure = ruvia::from_json<nested_model_envelope>(nested);
    ASSERT_FALSE(structure.has_value());
    EXPECT_EQ(structure.error().issues()[0].field(), "primary.id");
}

TEST(Ruvia, dynamic_json_indexes_the_active_tagged_model_alternative) {
    using tagged = ruvia::tagged_variant<"type", ruvia::tagged_case<"empty", codec_empty>, ruvia::tagged_case<"leaf", codec_leaf>>;
    codec_leaf leaf;
    leaf.set<"id">(std::uint64_t{42});
    const auto token = static_cast<ruvia::json_object>(tagged(std::move(leaf)));

    const auto tag = token.get<ruvia::string>("type").take_value();
    ASSERT_TRUE(tag.has_value());
    EXPECT_EQ(tag->view(), "leaf");
    EXPECT_EQ(token.get<std::uint64_t>("wire\"id").take_value(), std::uint64_t{42});
}

TEST(Ruvia, model_json_codec_validates_on_parse_and_serializes_without_running_validation_rules) {
    predicate_evaluations = 0;
    const auto rejected = ruvia::parse_json<codec_rules>(R"({"value":"invalid"})");
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code(), ruvia::model_parse_error::code_type::validation_failed);
    ASSERT_EQ(rejected.error().issues().size(), std::size_t{1});
    EXPECT_EQ(rejected.error().issues()[0].field(), "value");
    EXPECT_EQ(predicate_evaluations, std::size_t{1});

    auto parsed_value = ruvia::parse_json<codec_rules>(R"({"value":"valid"})").value();
    EXPECT_EQ(predicate_evaluations, std::size_t{2});
    parsed_value.set<"value">("invalid");
    EXPECT_EQ(std::string_view(ruvia::to_json(parsed_value)), R"({"value":"invalid"})");
    EXPECT_EQ(predicate_evaluations, std::size_t{2});
}

TEST(Ruvia, model_json_codec_preserves_default_null_dynamic_array_elements) {
    const auto check = [](std::initializer_list<std::string_view> tokens, std::string_view expected_array) {
        ruvia::array<ruvia::json_value> dense;
        ruvia::boxed_array<ruvia::json_value> boxed;
        for (const auto token : tokens) {
            if (token == "null") {
                dense.emplace_back();
                boxed.emplace_back();
            } else {
                const auto scalar = ruvia::json_value::parse(token).value();
                dense.push_back(scalar);
                boxed.push_back(scalar);
            }
        }
        codec_dynamic_sequences value;
        value.set<"dense">(std::move(dense));
        value.set<"boxed">(std::move(boxed));
        const auto output = ruvia::to_json(value);
        const auto expected = "{\"dense\":" + std::string(expected_array) + ",\"boxed\":" + std::string(expected_array) + "}";
        EXPECT_EQ(std::string_view(output), std::string_view(expected));
        const auto reparsed = ruvia::parse_json<codec_dynamic_sequences>(output).value();
        EXPECT_EQ(reparsed.get<"dense">().size(), tokens.size());
        EXPECT_EQ(reparsed.get<"boxed">().size(), tokens.size());
        if (reparsed.get<"dense">().size() != tokens.size() || reparsed.get<"boxed">().size() != tokens.size()) {
            return;
        }
        std::size_t index = 0;
        for (const auto token : tokens) {
            EXPECT_EQ(reparsed.get<"dense">()[index].view(), token);
            EXPECT_EQ(reparsed.get<"boxed">()[index].view(), token);
            ++index;
        }
    };
    check({"null"}, "[null]");
    check({"null", "null", "null"}, "[null,null,null]");
    check({"null", "true", "null", R"("text")"}, R"([null,true,null,"text"])");
}

TEST(Ruvia, model_json_codec_roundtrips_default_dynamic_objects) {
    auto scalar = ruvia::json_value::parse("true").value();
    codec_dynamic value;
    value.set<"value">(std::move(scalar));
    value.set<"object">(ruvia::json_object{});
    const auto output = ruvia::to_json(value);
    EXPECT_EQ(std::string_view(output), R"({"value":true,"object":{}})");
    const auto reparsed = ruvia::parse_json<codec_dynamic>(output).value();
    EXPECT_EQ(reparsed.get<"object">().view(), std::string_view("{}"));
    EXPECT_EQ(std::string_view(ruvia::to_json(reparsed)), std::string_view(output));
}

TEST(Ruvia, dynamic_json_keeps_escaped_scalar_text_when_embedded_and_cloned) {
    using namespace std::string_view_literals;
    codec_dynamic model;
    model.set<"value">(ruvia::json_value::parse(R"("prefix\\\u0061\u0000\u00e9\u96ea\ud834\udd1e\n")").value());
    model.set<"object">(ruvia::json_object{});
    const ruvia::json_value indexed(model);
    const auto copy = indexed.clone();
    const auto text = copy.get<ruvia::string>("value").take_value();
    ASSERT_TRUE(text);
    EXPECT_EQ(text->view(), "prefix\\a\0é雪𝄞\n"sv);
}

TEST(Ruvia, dynamic_json_rebases_nested_arrays_and_preserves_wire_order_across_model_fields) {
    const auto token = [] {
        auto model = ruvia::parse_json<codec_dynamic>(R"({"value":[0,{"before":1},2],"object":{"z":0,"y":1,"x":2,"w":3,"v":4,"u":5,"t":6,"s":7,"\u0061":[0,{"n":42},3]}})").value();
        return ruvia::json_value(model);
    }();
    EXPECT_TRUE(token.visit_pointer("/object/a/2", [](const auto& number) {
        EXPECT_EQ(number.view(), "3");
    }));
    const auto decoded = ruvia::from_json<codec_dynamic>(token);
    ASSERT_TRUE(decoded);
    const auto& object = decoded->get<"object">();
    std::string names;
    ASSERT_TRUE(object.for_each_field([&](std::string_view name, const ruvia::json_value&) {
        names.append(name);
        return true;
    }));
    EXPECT_EQ(names, "zyxwvutsa");
    const auto items = object.get<ruvia::json_value>("a").take_value();
    ASSERT_TRUE(items);
    EXPECT_TRUE(items->visit_pointer("/1/n", [](const auto& number) {
        EXPECT_EQ(number.view(), "42");
    }));
}

TEST(Ruvia, model_json_codec_owns_dynamic_tokens_and_preserves_retained_results) {
    {
        codec_dynamic retained;
        std::string retained_json;
        std::string input(R"({"value":{"keep":")");
        input.append(256, 'q');
        input += R"("},"object":{"n":1}})";
        auto parsed_value = ruvia::parse_json<codec_dynamic>(input).value();
        retained = std::move(parsed_value);
        input.assign(input.size(), 'x');
        std::string expected_token(R"({"keep":")");
        expected_token.append(256, 'q');
        expected_token += R"("})";
        EXPECT_EQ(retained.get<"value">().view(), expected_token);
        retained_json = ruvia::to_json(retained);
        const auto saved = std::string(retained_json);
        const std::string temporary_input("{\"value\":\"" + std::string(160, 't') + "\",\"object\":{\"later\":true}}");
        for (std::size_t i = 0; i < 32; ++i) {
            {
                auto temporary = ruvia::parse_json<codec_dynamic>(temporary_input).value();
                const auto output = ruvia::to_json(temporary);
                EXPECT_EQ(std::string_view(output), temporary_input);
            }
            EXPECT_EQ(retained.get<"value">().view(), expected_token);
            EXPECT_EQ(std::string_view(retained_json), saved);
        }
        const std::string invalid_input("{\"value\":\"" + std::string(160, 'i') + "\",\"object\":[]}");
        for (std::size_t i = 0; i < 32; ++i) {
            EXPECT_FALSE(ruvia::parse_json<codec_dynamic>(invalid_input).has_value());
        }
    }
}

TEST(Ruvia, model_set_copies_borrowed_dynamic_tokens_and_adopts_owned_rvalues) {
    const std::string expected("{\"payload\":\"" + std::string(160, 'x') + "\"}");
    codec_dynamic model;
    {
        const std::string input(expected);
        auto value = ruvia::json_value::parse(input).value();
        const auto object = ruvia::json_object::parse(input).value();
        model.set<"value">(std::move(value)).set<"object">(object);
        EXPECT_TRUE(value.is_null());
        EXPECT_EQ(object.view().data(), input.data());
        EXPECT_NE(model.get<"value">().view().data(), input.data());
        EXPECT_NE(model.get<"object">().view().data(), input.data());
    }
    EXPECT_EQ(model.get<"value">().view(), expected);
    EXPECT_EQ(model.get<"object">().view(), expected);

    auto value = model.get<"value">().clone();
    const auto* storage = value.view().data();
    model.set<"value">(std::move(value));
    EXPECT_EQ(model.get<"value">().view().data(), storage);
    EXPECT_TRUE(value.is_null());
}

TEST(Ruvia, model_set_retains_borrowed_array_tokens_without_copying_owned_siblings) {
    std::string input = R"({"v":17})";
    std::vector<ruvia::json_value> native;
    native.push_back(ruvia::json_value::parse(input).value());
    native.push_back(ruvia::json_value::parse(std::string(input)).value());
    const auto* storage = native.data();
    const auto* owned_text = native.back().view().data();

    codec_dynamic_sequences model;
    model.set<"dense">(ruvia::array<ruvia::json_value>(std::move(native)));
    const auto& items = model.get<"dense">();
    EXPECT_EQ(items.items().data(), storage);
    EXPECT_EQ(items.back().view().data(), owned_text);
    input[5] = '9';
    EXPECT_EQ(items.front().get<int>("v").take_value(), 17);
}

TEST(Ruvia, model_set_retains_array_tokens_borrowing_a_siblings_decoded_key) {
    std::string input = R"({"\u005b12,34]":0})";
    std::vector<ruvia::json_value> native;
    native.reserve(2);
    native.push_back(ruvia::json_value::parse(input).value());
    ASSERT_TRUE(native.front().for_each_field([&](std::string_view key, const ruvia::json_value&) {
        native.push_back(ruvia::json_value::parse(key).value());
        return true;
    }));
    codec_dynamic_sequences model;
    model.set<"dense">(ruvia::array<ruvia::json_value>(std::move(native)));
    const auto& items = model.get<"dense">();
    input.back() = ' ';
    EXPECT_EQ(items.front().view(), R"({"\u005b12,34]":0})");
    EXPECT_EQ(items.back().view(), "[12,34]");
}

TEST(Ruvia, model_take_retains_nested_tokens_before_releasing_a_sibling_decoded_key) {
    codec_dynamic_sequences model;
    auto& owner = model.ensure<"dense">().emplace_back();
    owner = ruvia::json_value::parse(R"({"\u005b12,34]":0})").value();
    auto& boxed = model.ensure<"boxed">();
    ASSERT_TRUE(owner.for_each_field([&](std::string_view key, const ruvia::json_value&) {
        boxed.emplace_back() = ruvia::json_value::parse(key).value();
        return true;
    }));
    boxed.emplace_back() = ruvia::json_value::parse(std::string(R"({"owned":true})")).value();
    const auto* owned = boxed.back().view().data();
    const auto key_address = reinterpret_cast<std::uintptr_t>(boxed.front().view().data());
    const auto items = std::move(model).take<"boxed">();
    EXPECT_FALSE(model.has_value<"boxed">());
    ASSERT_NE(reinterpret_cast<std::uintptr_t>(items.front().view().data()), key_address);
    EXPECT_EQ(items.back().view().data(), owned);
    model.ensure<"dense">().clear();
    EXPECT_EQ(items.front().view(), "[12,34]");
}

TEST(Ruvia, model_set_retains_borrowed_json_inside_map_variant_model_and_boxed_array) {
    std::string input = R"("before")";
    ruvia::map<dynamic_sequence_case> entries;
    auto& fields = entries.insert_or_assign("key").get<codec_dynamic_sequences>();
    auto& boxed = fields.ensure<"boxed">();
    boxed.resize(1);
    boxed.front() = ruvia::json_value::parse(input).value();
    const auto* element = std::addressof(boxed.front());

    codec_dynamic_dictionary model;
    model.set<"entries">(std::move(entries));
    input[1] = 'x';
    const auto& retained = model.get<"entries">().at("key").get<codec_dynamic_sequences>();
    EXPECT_FALSE(retained.has_value<"dense">());
    EXPECT_EQ(std::addressof(retained.get<"boxed">().front()), element);
    EXPECT_EQ(retained.get<"boxed">().front().view(), R"("before")");
}

TEST(Ruvia, model_json_codec_roundtrips_empty_schema_and_rejects_non_object_root) {
    auto parsed_value = ruvia::parse_json<codec_empty>(R"({})").value();
    const auto output = ruvia::to_json(parsed_value);
    EXPECT_EQ(std::string_view(output), "{}");
    auto reparsed = ruvia::parse_json<codec_empty>(output).value();
    EXPECT_EQ(std::string_view(ruvia::to_json(reparsed)), "{}");
    EXPECT_FALSE(ruvia::parse_json<codec_empty>(R"([])").has_value());
}

TEST(Ruvia, json_array_limits_apply_across_nested_collections_and_model_fields) {
    using nested_array = ruvia::array<ruvia::array<std::int32_t>>;
    EXPECT_TRUE(ruvia::parse_json<nested_array>("[[1,2],[3]]", {.max_array_elements_ = 5}).has_value());
    EXPECT_FALSE(ruvia::parse_json<nested_array>("[[1,2],[3]]", {.max_array_elements_ = 4}).has_value());
    EXPECT_THROW((void)ruvia::parse_json<nested_array>("[]", {.max_array_elements_ = 0}), std::invalid_argument);
    EXPECT_TRUE(ruvia::parse_json<nested_array>("[[]]", {.max_array_elements_ = 1}).has_value());
    EXPECT_FALSE(ruvia::parse_json<nested_array>("[[],[]]", {.max_array_elements_ = 1}).has_value());

    constexpr auto tree = R"({"name":"a","children":[{"name":"b","children":[{"name":"c"}]},{"name":"d"}]})";
    EXPECT_TRUE(ruvia::parse_json<codec_node>(tree, {.max_array_elements_ = 3}).has_value());
    EXPECT_FALSE(ruvia::parse_json<codec_node>(tree, {.max_array_elements_ = 2}).has_value());
}

TEST(Ruvia, json_array_limits_include_dynamic_tokens_and_unknown_fields) {
    constexpr auto nested = R"({"value":[[1,2],[3]],"object":{}})";
    EXPECT_TRUE(ruvia::parse_json<codec_dynamic>(nested, {.max_array_elements_ = 5}).has_value());
    EXPECT_FALSE(ruvia::parse_json<codec_dynamic>(nested, {.max_array_elements_ = 4}).has_value());

    constexpr auto dynamic = R"({"value":[1,2],"object":{"nested":[3]}})";
    EXPECT_TRUE(ruvia::parse_json<codec_dynamic>(dynamic, {.max_array_elements_ = 3}).has_value());
    EXPECT_FALSE(ruvia::parse_json<codec_dynamic>(dynamic, {.max_array_elements_ = 2}).has_value());

    constexpr auto mixed = R"({"dense":[[1,2]],"boxed":[{"nested":[3]}]})";
    EXPECT_TRUE(ruvia::parse_json<codec_dynamic_sequences>(mixed, {.max_array_elements_ = 5}).has_value());
    EXPECT_FALSE(ruvia::parse_json<codec_dynamic_sequences>(mixed, {.max_array_elements_ = 4}).has_value());

    EXPECT_TRUE(ruvia::parse_json<codec_empty>(R"({"unknown":[1,2]})", {.max_array_elements_ = 2}).has_value());
    EXPECT_FALSE(ruvia::parse_json<codec_empty>(R"({"unknown":[1,2]})", {.max_array_elements_ = 1}).has_value());
}

TEST(Ruvia, model_json_dynamic_fields_share_the_representation_budget) {
    std::string wire = R"({"object":{},"value":[0)";
    for (int i = 1; i < 32; ++i) {
        wire += ",0";
    }
    wire += "]}";
    constexpr ruvia::model_parse_options tight{.max_representation_bytes_ = 1024};
    EXPECT_TRUE(ruvia::parse_json<codec_dynamic>(R"({"object":{},"value":[0]})", tight).has_value());
    EXPECT_FALSE(ruvia::parse_json<codec_dynamic>(wire, tight).has_value());
    EXPECT_TRUE(ruvia::parse_json<codec_dynamic>(wire).has_value());
}

TEST(Ruvia, model_json_late_discriminator_staging_obeys_the_representation_budget) {
    using tagged = ruvia::tagged_variant<"type", ruvia::tagged_case<"empty", codec_empty>>;
    constexpr ruvia::model_parse_options tight{.max_representation_bytes_ = sizeof(tagged)};
    EXPECT_TRUE(ruvia::parse_json<tagged>(R"({"type":"empty","ignored":0})", tight).has_value());
    EXPECT_FALSE(ruvia::parse_json<tagged>(R"({"ignored":0,"type":"empty"})", tight).has_value());
    EXPECT_TRUE(ruvia::parse_json<tagged>(R"({"ignored":0,"type":"empty"})").has_value());
}

TEST(Ruvia, model_json_duplicate_discriminator_requires_a_complete_object) {
    using tagged = ruvia::tagged_variant<"type", ruvia::tagged_case<"empty", codec_empty>>;
    for (auto wire : {R"({"type":"empty","type":"empty")", R"({"type":"empty","type":)", R"({"type":"empty","type":"empty","next":[)"}) {
        const auto result = ruvia::parse_json<tagged>(wire);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code(), ruvia::model_parse_error::code_type::invalid_format);
        EXPECT_TRUE(result.error().issues().empty());
    }
    const auto complete = ruvia::parse_json<tagged>(R"({"type":"empty","type":"empty"})");
    ASSERT_FALSE(complete.has_value());
    ASSERT_EQ(complete.error().issues().size(), 1U);
    EXPECT_EQ(complete.error().issues().front().code(), "duplicate");
}

TEST(Ruvia, json_representation_budget_bounds_scalar_and_owned_string_results) {
    EXPECT_THROW((void)ruvia::parse_json<std::int32_t>("1", {.max_representation_bytes_ = 0}), std::invalid_argument);
    EXPECT_FALSE(ruvia::parse_json<std::int32_t>("1", {.max_representation_bytes_ = 1}).has_value());

    const std::string text("\"" + std::string(4096, 'x') + "\"");
    EXPECT_FALSE(ruvia::parse_json<ruvia::string>(text, {.max_representation_bytes_ = 1024}).has_value());
    EXPECT_TRUE(ruvia::parse_json<ruvia::string>(text, {.max_representation_bytes_ = 16384}).has_value());

    // A literal string is retained as one sized copy and is charged once;
    // decoding an escaped string grows its buffer, so it is charged twice.
    constexpr std::size_t single_copy_budget = 4096 + 1024;
    EXPECT_TRUE(ruvia::parse_json<ruvia::string>(text, {.max_representation_bytes_ = single_copy_budget}).has_value());
    const std::string escaped("\"\\n" + std::string(4094, 'x') + "\"");
    EXPECT_FALSE(ruvia::parse_json<ruvia::string>(escaped, {.max_representation_bytes_ = single_copy_budget}).has_value());
    const std::string prefix(4094, 'x');
    const auto late_escape = "\"" + prefix + "é\\u0000\\n\"";
    EXPECT_FALSE(ruvia::parse_json<ruvia::string>(late_escape, {.max_representation_bytes_ = single_copy_budget}).has_value());
    const auto decoded = ruvia::parse_json<ruvia::string>(late_escape);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->view(), prefix + std::string("é\0\n", 4));
}

TEST(Ruvia, json_representation_budget_includes_decoded_field_names) {
    const std::string key(R"(\u0075)" + std::string(2048, 'x'));
    const std::string member(std::string("\"") + key + "\":0");
    const std::string single(std::string("{") + member + "}");
    const std::string repeated(std::string("{") + member + "," + member + "}");
    const auto one_key_budget = sizeof(codec_empty) + key.size() + 128;
    {
        auto parsed_value = ruvia::parse_json<codec_empty>(single, {.max_representation_bytes_ = one_key_budget}).value();
        EXPECT_EQ(std::string_view(ruvia::to_json(parsed_value)), "{}");
        EXPECT_FALSE(ruvia::parse_json<codec_empty>(single, {.max_representation_bytes_ = sizeof(codec_empty) + 1024}).has_value());
        EXPECT_FALSE(ruvia::parse_json<codec_empty>(repeated, {.max_representation_bytes_ = one_key_budget}).has_value());
    }
}

TEST(Ruvia, json_budget_failure_releases_partial_results_and_preserves_retained_values) {
    {
        auto retained = ruvia::parse_json<ruvia::array<ruvia::string>>(R"(["retained value with owned storage"])").value();
        for (std::size_t index = 0; index < 8; ++index) {
            EXPECT_FALSE(ruvia::parse_json<ruvia::boxed_array<ruvia::string>>(R"(["first element with owned storage","second element with owned storage"])", {.max_array_elements_ = 1}).has_value());
            EXPECT_EQ(retained[0].view(), std::string_view("retained value with owned storage"));
        }
    }
}

TEST(Ruvia, model_json_codec_validates_field_rules_on_root_and_nested_model_arrays) {
    predicate_evaluations = 0;
    const auto valid_dense = ruvia::parse_json<ruvia::array<codec_rules>>(R"([{"value":"valid"}])").value();
    EXPECT_EQ(valid_dense.size(), std::size_t{1});
    EXPECT_EQ(predicate_evaluations, std::size_t{1});

    const auto valid_boxed = ruvia::parse_json<ruvia::boxed_array<codec_rules>>(R"([{"value":"valid"}])").value();
    EXPECT_EQ(valid_boxed.size(), std::size_t{1});
    EXPECT_EQ(predicate_evaluations, std::size_t{2});

    for (const bool boxed : {false, true}) {
        auto rejected = boxed
            ? ruvia::parse_json<ruvia::boxed_array<codec_rules>>(R"([{"value":"valid"},{"value":"invalid"}])").error()
            : ruvia::parse_json<ruvia::array<codec_rules>>(R"([{"value":"valid"},{"value":"invalid"}])").error();
        EXPECT_EQ(rejected.code(), ruvia::model_parse_error::code_type::validation_failed);
        ASSERT_EQ(rejected.issues().size(), std::size_t{1});
        EXPECT_EQ(rejected.issues()[0].field(), std::string_view("[1].value"));
        EXPECT_EQ(rejected.issues()[0].code(), std::string_view("custom"));
        EXPECT_EQ(rejected.issues()[0].message(), std::string_view("not valid"));
    }

    const auto nested = ruvia::parse_json<ruvia::array<ruvia::array<codec_rules>>>(R"([[{"value":"valid"}],[{"value":"bad"}]])");
    ASSERT_FALSE(nested.has_value());
    EXPECT_EQ(nested.error().code(), ruvia::model_parse_error::code_type::validation_failed);
    ASSERT_EQ(nested.error().issues().size(), std::size_t{1});
    EXPECT_EQ(nested.error().issues()[0].field(), std::string_view("[1][0].value"));
    EXPECT_EQ(nested.error().issues()[0].code(), std::string_view("custom"));
}

namespace {

std::size_t evaluations{0};

int counted_default() {
    ++default_evaluations;
    return 11;
}

int initial_number() {
    ++evaluations;
    return 7;
}

std::string_view initial_name() {
    ++evaluations;
    return "seed";
}

int failing_initial() {
    ++evaluations;
    throw std::runtime_error("initial evaluation failed");
}

RUVIA_MODEL(initial_model, RUVIA_REQUIRED_FIELD(required, std::int32_t), RUVIA_OPTIONAL_FIELD(number, std::int32_t, RUVIA_INITIAL(initial_number())), RUVIA_OPTIONAL_FIELD(defaulted, std::int32_t, RUVIA_DEFAULT(9)), RUVIA_OPTIONAL_FIELD(name, ruvia::string, RUVIA_INITIAL(initial_name())));

RUVIA_MODEL(failing_initial_model, RUVIA_OPTIONAL_FIELD(name, ruvia::string, RUVIA_INITIAL(std::string(128, 'n'))), RUVIA_OPTIONAL_FIELD(value, std::int32_t, RUVIA_INITIAL(failing_initial())));

RUVIA_MODEL(required_initial_model, RUVIA_REQUIRED_FIELD(value, std::int32_t, RUVIA_INITIAL(initial_number())));

RUVIA_MODEL(null_initial_model, RUVIA_OPTIONAL_FIELD(value, ruvia::string, RUVIA_NULLABLE, RUVIA_INITIAL(nullptr)));

RUVIA_MODEL(nested_initial_model, RUVIA_OPTIONAL_FIELD(child, initial_model), RUVIA_OPTIONAL_FIELD(children, ruvia::array<initial_model>));

RUVIA_MODEL(counted_lifecycle, RUVIA_OPTIONAL_FIELD(seeded, std::int32_t, RUVIA_INITIAL(initial_number())), RUVIA_OPTIONAL_FIELD(value, std::int32_t, RUVIA_DEFAULT(counted_default())));

constexpr std::size_t initial_payload_size = 4096;
std::size_t payload_evaluations{0};

std::string initial_payload() {
    ++payload_evaluations;
    return std::string(initial_payload_size, 'p');
}

RUVIA_MODEL(payload_initial_model, RUVIA_OPTIONAL_FIELD(payload, ruvia::string, RUVIA_INITIAL(initial_payload())));

}  // namespace

TEST(Ruvia, model_initial_values_only_run_for_explicit_construction) {
    evaluations = 0;
    initial_model model;
    EXPECT_EQ(evaluations, std::size_t{2});
    EXPECT_EQ(*model.get<"number">(), 7);
    EXPECT_TRUE(!model.optional<"defaulted">());
    EXPECT_EQ(model.get<"name">()->view(), std::string_view("seed"));
    EXPECT_TRUE(!model.is_present<"number">());
    EXPECT_TRUE(!model.is_present<"name">());

    auto parsed_value = ruvia::parse_json<initial_model>(R"({"required":1})").value();
    EXPECT_TRUE(parsed_value.get<"defaulted">() == 9);
    EXPECT_TRUE(!parsed_value.optional<"number">());
    EXPECT_TRUE(!parsed_value.optional<"name">());
    EXPECT_TRUE(!parsed_value.is_present<"defaulted">());
    EXPECT_TRUE(!parsed_value.is_null<"name">());
    EXPECT_EQ(evaluations, std::size_t{2});
}

TEST(Ruvia, model_initial_exception_releases_partial_values) {
    evaluations = 0;
    bool failed = false;
    try {
        failing_initial_model model;
    } catch (const std::runtime_error& error) {
        failed = std::string_view(error.what()) == "initial evaluation failed";
    }
    EXPECT_TRUE(failed);
}

TEST(Ruvia, model_null_initial_is_a_value_state_without_allocation) {
    null_initial_model model;
    EXPECT_TRUE(model.is_null<"value">());
}

TEST(Ruvia, model_required_initial_is_not_used_by_parsing) {
    evaluations = 0;
    EXPECT_EQ(evaluations, std::size_t{0});
    EXPECT_FALSE(ruvia::parse_json<required_initial_model>("{}").has_value());
    EXPECT_FALSE(ruvia::parse_form<required_initial_model>("").has_value());
    EXPECT_EQ(evaluations, std::size_t{0});
}

TEST(Ruvia, model_initial_is_only_for_explicit_nested_construction) {
    evaluations = 0;
    nested_initial_model model;
    EXPECT_EQ(evaluations, std::size_t{0});
    (void)model.ensure<"child">();
    EXPECT_EQ(evaluations, std::size_t{2});
}

TEST(Ruvia, model_initial_does_not_recur_in_nested_move_or_array_emplace) {
    evaluations = 0;
    initial_model child_value;
    nested_initial_model parent_value;
    parent_value.set<"child">(std::move(child_value));
    EXPECT_EQ(evaluations, std::size_t{2});

    initial_model array_child;
    parent_value.ensure<"children">().emplace_back(std::move(array_child));
    EXPECT_EQ(evaluations, std::size_t{4});
    EXPECT_EQ(parent_value.get<"children">()->size(), std::size_t{1});
}

TEST(Ruvia, model_initial_and_default_modes_are_evaluated_once_across_codecs_and_moves) {
    evaluations = 0;
    default_evaluations = 0;
    counted_lifecycle explicit_value;
    EXPECT_EQ(evaluations, std::size_t{1});
    EXPECT_EQ(default_evaluations, std::size_t{0});
    EXPECT_EQ(*explicit_value.get<"seeded">(), 7);
    EXPECT_TRUE(!explicit_value.optional<"value">());

    auto json = ruvia::parse_json<counted_lifecycle>("{}").value();
    auto form = ruvia::parse_form<counted_lifecycle>("").value();
    EXPECT_EQ(evaluations, std::size_t{1});
    EXPECT_EQ(default_evaluations, std::size_t{2});
    counted_lifecycle moved(std::move(json));
    EXPECT_TRUE(!json.optional<"value">());
    EXPECT_TRUE(!moved.optional<"seeded">());
    EXPECT_EQ(moved.get<"value">(), 11);
    EXPECT_EQ(form.get<"value">(), 11);
    EXPECT_TRUE(!moved.is_present<"value">());
    EXPECT_EQ(std::string_view(ruvia::to_json(moved)), std::string_view(R"({"value":11})"));
    EXPECT_EQ(evaluations, std::size_t{1});
    EXPECT_EQ(default_evaluations, std::size_t{2});
}

TEST(Ruvia, model_initial_fresh_container_elements_are_built_once) {
    payload_evaluations = 0;
    ruvia::array<payload_initial_model> dense;
    ruvia::boxed_array<payload_initial_model> boxed;
    dense.reserve(4);
    boxed.reserve(4);
    for (std::size_t index = 0; index != 4; ++index) {
        (void)dense.emplace_back();
        (void)boxed.emplace_back();
    }
    EXPECT_EQ(payload_evaluations, std::size_t{8});
    dense.resize(6);
    boxed.resize(6);
    EXPECT_EQ(payload_evaluations, std::size_t{12});
    for (const auto& value : dense) {
        EXPECT_EQ(value.get<"payload">()->size(), initial_payload_size);
    }
    for (const auto& value : boxed) {
        EXPECT_EQ(value.get<"payload">()->size(), initial_payload_size);
    }
}

RUVIA_MODEL(json_object_child, RUVIA_REQUIRED_FIELD(name, ruvia::string));
RUVIA_MODEL(json_object_envelope, RUVIA_REQUIRED_FIELD(child, json_object_child), RUVIA_REQUIRED_FIELD(items, ruvia::array<json_object_child>));
namespace {

RUVIA_MODEL(json_token_holder, RUVIA_OPTIONAL_FIELD(object, ruvia::json_object), RUVIA_OPTIONAL_FIELD(items, ruvia::array<ruvia::json_value>));

RUVIA_MODEL(json_validated_child, RUVIA_REQUIRED_FIELD(name, ruvia::string, RUVIA_MIN_BYTES(3, "name too short")));

// get<T>() may borrow the token's bytes, so only lvalue tokens offer it.
template <typename token_type>
concept token_offers_get = requires(token_type&& token) { std::forward<token_type>(token).template get<ruvia::string>(); };
template <typename token_type>
concept token_offers_field_get = requires(token_type&& token) { std::forward<token_type>(token).template get<ruvia::string>("name"); };
static_assert(token_offers_get<const ruvia::json_value&>);
static_assert(!token_offers_get<ruvia::json_value>);
static_assert(!token_offers_get<const ruvia::json_value>);
static_assert(token_offers_field_get<const ruvia::json_value&>);
static_assert(!token_offers_field_get<ruvia::json_value>);
static_assert(token_offers_field_get<const ruvia::json_object&>);
static_assert(!token_offers_field_get<ruvia::json_object>);
static_assert(!token_offers_field_get<const ruvia::json_object>);

// A lookup hands its value out by reference only from an lvalue and by move
// from a mutable rvalue, so no reference into a temporary lookup escapes.
using string_lookup = ruvia::json_field_lookup<ruvia::string>;
template <typename lookup_type>
concept lookup_offers_value = requires(lookup_type&& lookup) { std::forward<lookup_type>(lookup).value(); };
static_assert(!lookup_offers_value<string_lookup>);
static_assert(!lookup_offers_value<const string_lookup>);

using lookup_status = ruvia::unique_lookup_status;

template <typename token_type>
concept token_offers_take_owned = requires(token_type&& token) { { std::forward<token_type>(token).take_owned() } -> std::same_as<std::remove_cvref_t<token_type>>; };
static_assert(token_offers_take_owned<ruvia::json_value>);
static_assert(token_offers_take_owned<ruvia::json_object>);
static_assert(!token_offers_take_owned<ruvia::json_value&>);
static_assert(!token_offers_take_owned<ruvia::json_object&>);
static_assert(!token_offers_take_owned<const ruvia::json_value>);
static_assert(!token_offers_take_owned<const ruvia::json_object>);

}  // namespace

TEST(Ruvia, json_token_moves_preserve_complete_tokens_and_reset_sources) {
    const std::string input("{\"payload\":\"" + std::string(160, 'x') + "\"}");
    const auto check = [&]<typename token_type>(std::string_view empty) {
        for (const bool owning : {false, true}) {
            auto source = owning ? token_type::parse(std::string(input)).value() : token_type::parse(input).value();
            const auto* storage = source.view().data();
            EXPECT_EQ(storage == input.data(), !owning);
            token_type moved(std::move(source));
            EXPECT_EQ(moved.view(), input);
            EXPECT_EQ(moved.view().data(), storage);
            EXPECT_EQ(source.view(), empty);
            auto target = token_type::parse(std::string(input)).value();
            target = std::move(moved);
            EXPECT_EQ(target.view(), input);
            EXPECT_EQ(target.view().data(), storage);
            EXPECT_EQ(moved.view(), empty);
            auto* const self = &target;
            target = std::move(*self);
            EXPECT_EQ(target.view(), input);
            EXPECT_EQ(target.view().data(), storage);
            source = std::move(target);
            EXPECT_EQ(source.view(), input);
            EXPECT_EQ(source.view().data(), storage);
            EXPECT_EQ(target.view(), empty);
        }
    };
    check.template operator()<ruvia::json_value>("null");
    check.template operator()<ruvia::json_object>("{}");
}

TEST(Ruvia, json_token_explicit_ownership_copies_borrows_and_reuses_owned_storage) {
    const std::string trimmed("{\"payload\":\"" + std::string(160, 'x') + "\"}");
    const std::string expected(" \n" + trimmed + "\t ");
    const auto check = [&]<typename token_type>(std::string_view empty) {
        const auto [cloned, converted] = [&] {
            std::string input(expected);
            auto source = token_type::parse(input).value();
            auto copy = std::as_const(source).clone();
            EXPECT_EQ(source.view(), expected);
            EXPECT_EQ(source.view().data(), input.data());
            EXPECT_NE(copy.view().data(), input.data());
            auto owned = std::move(source).take_owned();
            EXPECT_NE(owned.view().data(), input.data());
            EXPECT_EQ(source.view(), empty);
            return std::array<token_type, 2>{std::move(copy), std::move(owned)};
        }();
        EXPECT_EQ(cloned.view(), expected);
        EXPECT_EQ(converted.view(), expected);

        auto source = token_type::parse(std::string(expected)).value();
        const auto* storage = source.view().data();
        const auto copy = source.clone();
        EXPECT_EQ(source.view().data(), storage);
        EXPECT_NE(copy.view().data(), storage);
        const auto adopted = std::move(source).take_owned();
        EXPECT_EQ(adopted.view().data(), storage);
        EXPECT_EQ(adopted.view(), trimmed);
        EXPECT_EQ(copy.view(), trimmed);
        EXPECT_EQ(source.view(), empty);
    };
    check.template operator()<ruvia::json_value>("null");
    check.template operator()<ruvia::json_object>("{}");
}

TEST(Ruvia, json_token_move_assignment_keeps_shared_document_children) {
    const auto check = []<typename token_type>(std::string_view empty) {
        for (const auto& expected : {std::string("{}"), "{\"payload\":\"" + std::string(160, 'x') + "\"}"}) {
            const std::string input("{\"child\":" + expected + "}");
            for (const bool owning : {false, true}) {
                auto target = owning ? token_type::parse(std::string(input)).value() : token_type::parse(input).value();
                auto child = target.template get<token_type>("child").take_value();
                ASSERT_TRUE(child.has_value());
                EXPECT_EQ(child->view(), expected);
                EXPECT_EQ(child->view().data(), target.view().data() + input.find(expected));
                const char* const child_text = child->view().data();
                target = std::move(*child);
                EXPECT_EQ(target.view(), expected);
                EXPECT_EQ(child->view(), empty);
                EXPECT_EQ(target.view().data(), child_text);
            }
        }
    };
    check.template operator()<ruvia::json_value>("null");
    check.template operator()<ruvia::json_object>("{}");
}

TEST(Ruvia, json_token_move_assignment_preserves_separately_indexed_borrow) {
    const auto check = []<typename token_type>(std::string_view empty) {
        const std::string payload(160, 'x');
        const std::string leaf = "{\"text\":\"" + payload + "\"}";
        const std::string body = "{\"left\":{},\"right\":" + leaf + "}";
        auto owner = token_type::parse(std::string(body)).value();
        auto borrowed = token_type::parse(owner.view()).value();
        auto right = borrowed.template get<token_type>("right").take_value();
        auto left = owner.template get<token_type>("left").take_value();
        ASSERT_TRUE(right && left);
        auto target = std::move(*left);
        // `right` lies outside target.view(), but inside the allocation it owns.
        target = std::move(*right);
        EXPECT_EQ(right->view(), empty);
        auto former_storage = std::move(owner).take_string();
        former_storage[body.find(payload)] = '!';
        EXPECT_EQ(target.view(), leaf);
        auto text = target.template get<ruvia::string>("text").take_value();
        ASSERT_TRUE(text);
        EXPECT_EQ(text->view(), payload);

        const std::string padded = " \n" + leaf + "\t";
        auto root = token_type::parse(std::string(padded)).value();
        auto reparsed = token_type::parse(root.view()).value();
        root = std::move(reparsed);
        EXPECT_EQ(reparsed.view(), empty);
        EXPECT_EQ(root.view(), leaf);
    };
    check.template operator()<ruvia::json_value>("null");
    check.template operator()<ruvia::json_object>("{}");
}

TEST(Ruvia, json_token_move_assignment_preserves_borrowed_decoded_member_name) {
    auto target = ruvia::json_value::parse(R"({"{\"found\":true}":0})").value();
    ruvia::json_value source;
    ASSERT_TRUE(target.for_each_field([&](std::string_view key, const auto&) {
        source = ruvia::json_value::parse(key).value();
        return true;
    }));
    target = std::move(source);
    EXPECT_TRUE(source.is_null());
    EXPECT_EQ(target.get<bool>("found").take_value(), true);
}

TEST(Ruvia, json_token_field_transfers_leave_the_source_model_serializable) {
    auto source = ruvia::parse_json<json_token_holder>(R"({"object":{"keep":true},"items":[[1,2]]})").value();
    ruvia::json_object object(std::move(source.ensure<"object">()));
    EXPECT_EQ(object.view(), std::string_view(R"({"keep":true})"));
    EXPECT_EQ(ruvia::to_json(source), R"({"object":{},"items":[[1,2]]})");
    json_token_holder target;
    target.set<"object">(std::move(object));
    EXPECT_EQ(object.view(), std::string_view("{}"));
    auto& source_items = source.ensure<"items">();
    target.ensure<"items">().push_back(std::move(source_items[0]));
    EXPECT_TRUE(source_items[0].is_null());
    EXPECT_EQ(source_items[0].view(), std::string_view("null"));
    EXPECT_EQ(ruvia::to_json(source), R"({"object":{},"items":[null]})");
    EXPECT_EQ(ruvia::to_json(target), R"({"object":{"keep":true},"items":[[1,2]]})");
    target.set<"object">(std::move(target.ensure<"object">()));
    EXPECT_EQ(ruvia::to_json(target), R"({"object":{"keep":true},"items":[[1,2]]})");
}

TEST(Ruvia, json_value_parse_classifies_kinds_and_rejects_trailing_input) {
    const auto object = ruvia::json_value::parse(R"({"name":"ada"})").value();
    EXPECT_TRUE(object.is_object());
    EXPECT_TRUE(!object.is_array());
    EXPECT_TRUE(!object.is_null());
    EXPECT_EQ(object.view(), std::string_view(R"({"name":"ada"})"));

    const auto array_value = ruvia::json_value::parse("[1,2]").value();
    EXPECT_TRUE(array_value.is_array());

    const auto null_value = ruvia::json_value::parse("null").value();
    EXPECT_TRUE(null_value.is_null());

    EXPECT_FALSE(ruvia::json_value::parse(R"({"name":"ada"} trailing)").has_value());
    EXPECT_FALSE(ruvia::json_value::parse("{").has_value());
}

TEST(Ruvia, json_object_parse_requires_a_complete_object) {
    const auto json = ruvia::json_object::parse(R"({"name":"ada"})").value();
    EXPECT_EQ(json.view(), std::string_view(R"({"name":"ada"})"));

    EXPECT_FALSE(ruvia::json_object::parse("[1,2]").has_value());
    EXPECT_FALSE(ruvia::json_object::parse("null").has_value());
    EXPECT_FALSE(ruvia::json_object::parse(R"({"name":"ada"} 1)").has_value());
}

TEST(Ruvia, dynamic_json_parse_takes_valid_rvalue_storage_only) {
    const auto check = []<typename token_type> {
        const std::string trimmed = "{\"body\":\"" + std::string(4096, 'x') + "\"}";
        std::string input = " \n" + trimmed + "\t ";
        const auto* storage = input.data();
        const auto borrowed = token_type::parse(input).value();
        EXPECT_EQ(borrowed.view().data(), storage);
        const auto token = token_type::parse(std::move(input)).value();
        EXPECT_EQ(token.view().data(), storage);
        EXPECT_EQ(token.view(), trimmed);

        std::string invalid = "{\"unterminated\":";
        EXPECT_FALSE(token_type::parse(std::move(invalid)).has_value());
        EXPECT_EQ(invalid, "{\"unterminated\":");
    };
    check.template operator()<ruvia::json_value>();
    check.template operator()<ruvia::json_object>();
}

TEST(Ruvia, json_pointer_visits_the_original_token_and_rejects_ambiguity) {
    const std::string_view source = R"( {"":[null],"key":[{"a/b":"value","~1":7}],"duplicate":1,"\u0064uplicate":2} )";
    const auto root = ruvia::json_value::parse(source).value();
    const auto storage = source.find("\"value\"");
    EXPECT_TRUE(root.visit_pointer("/key/0/a~1b", [&](const ruvia::json_value& value) {
        EXPECT_EQ(value.view(), "\"value\"");
        EXPECT_EQ(value.view().data(), source.data() + storage);
    }));
    EXPECT_TRUE(root.visit_pointer("/key/0/~01", [](const ruvia::json_value& value) {
        EXPECT_EQ(value.view(), "7");
    }));
    EXPECT_TRUE(root.visit_pointer("//0", [](const ruvia::json_value& value) {
        EXPECT_TRUE(value.is_null());
    }));
    EXPECT_TRUE(root.visit_pointer("", [&](const ruvia::json_value& value) {
        EXPECT_EQ(value.view(), source);
    }));

    for (const auto invalid : {"key", "/missing", "/duplicate", "/key/-", "/key/01", "/key/+0", "/key/1", "/key/9223372036854775808000", "/key/0/~2", "/key/0/~", "/key/0/a~1b/0"}) {
        EXPECT_FALSE(root.visit_pointer(invalid, [](const ruvia::json_value&) {
            ADD_FAILURE();
        })) << invalid;
    }
}

TEST(Ruvia, json_object_default_represents_an_empty_object) {
    const ruvia::json_object object;
    EXPECT_EQ(object.view(), std::string_view("{}"));
    const auto parsed = ruvia::json_object::parse(object.view()).value();
    EXPECT_TRUE(object == parsed);
    EXPECT_TRUE(object.get<ruvia::string>("missing").status() == lookup_status::absent);
    std::size_t fields = 0;
    EXPECT_TRUE(object.for_each_field([&](std::string_view, const ruvia::json_value&) {
        ++fields;
        return true;
    }));
    EXPECT_EQ(fields, std::size_t{0});
}

TEST(Ruvia, json_object_get_reports_a_repeated_field_name_without_a_value) {
    const auto json = ruvia::json_object::parse(R"({"name":"first","other":"x","name":"second"})").value();
    const auto name = json.get<ruvia::string>("name");
    EXPECT_TRUE(name.status() == lookup_status::repeated);
    EXPECT_TRUE(!name.value().has_value());
    const auto token = json.get<ruvia::json_value>("name");
    EXPECT_TRUE(token.status() == lookup_status::repeated);
    EXPECT_TRUE(!token.value().has_value());
    const auto other = json.get<ruvia::string>("other");
    EXPECT_TRUE(other.status() == lookup_status::found);
    EXPECT_TRUE(other.value().has_value());
    EXPECT_EQ(other.value()->view(), std::string_view("x"));
    EXPECT_TRUE(json.get<ruvia::string>("missing").status() == lookup_status::absent);

    // Repetition is decided on decoded names and regardless of which
    // occurrence would convert to the requested type.
    const auto escaped = ruvia::json_object::parse(R"({"na\u006de":"first","name":"second"})").value();
    EXPECT_TRUE(escaped.get<ruvia::string>("name").status() == lookup_status::repeated);
    const auto mixed = ruvia::json_object::parse(R"({"count":"text","count":2})").value();
    const auto count = mixed.get<std::int32_t>("count");
    EXPECT_TRUE(count.status() == lookup_status::repeated);
    EXPECT_TRUE(!count.value().has_value());
    const auto children = ruvia::json_object::parse(R"({"child":{"name":"ada"},"child":{"name":"bob"}})").value();
    EXPECT_TRUE(children.get<json_object_child>("child").status() == lookup_status::repeated);
    // A third occurrence does not change the answer.
    const auto triple = ruvia::json_object::parse(R"({"k":1,"k":2,"k":3})").value();
    EXPECT_TRUE(triple.get<std::int32_t>("k").status() == lookup_status::repeated);

    const auto value = ruvia::json_value::parse(R"({"name":"first","name":"second","id":7})").value();
    EXPECT_TRUE(value.get<ruvia::string>("name").status() == lookup_status::repeated);
    const auto id = value.get<std::int32_t>("id").take_value();
    EXPECT_TRUE(id.has_value());
    EXPECT_EQ(*id, 7);
}

TEST(Ruvia, json_value_dynamic_traversal_decodes_keys_and_preserves_order) {
    auto json = ruvia::json_value::parse(R"({"a\u0062":1,"a\u0062":2,"nested":[3,4]})").value();
    int count = 0;
    EXPECT_TRUE(json.for_each_field([&](std::string_view key, const ruvia::json_value& value) {
        ++count;
        if (count < 3) {
            EXPECT_EQ(key, std::string_view("ab"));
            EXPECT_TRUE(value.is_number());
        } else {
            EXPECT_EQ(key, std::string_view("nested"));
            EXPECT_TRUE(value.is_array());
        }
        return true;
    }));
    EXPECT_EQ(count, 3);
}

TEST(Ruvia, json_value_dynamic_traversal_handles_whitespace_and_early_stop) {
    auto array_value = ruvia::json_value::parse("[1, \n 2,\t3]").value();
    int seen = 0;
    EXPECT_TRUE(array_value.for_each_element([&](const ruvia::json_value& value) {
        ++seen;
        EXPECT_TRUE(value.is_number());
        return true;
    }));
    EXPECT_EQ(seen, 3);

    auto object = ruvia::json_value::parse("{\"plain\": 1, \n \"escaped\\u03bb\": 2}").value();
    EXPECT_TRUE(object.for_each_field([](std::string_view key, const ruvia::json_value&) {
        return key == "plain" || key == "escapedλ";
    }));

    int stopped = 0;
    EXPECT_TRUE(!array_value.for_each_element([&](const ruvia::json_value&) {
        ++stopped;
        return false;
    }));
    EXPECT_EQ(stopped, 1);
}

TEST(Ruvia, json_value_dynamic_traversal_handles_empty_wrong_kind_and_early_stop) {
    auto empty = ruvia::json_value::parse("[]").value();
    auto object = ruvia::json_value::parse("{}").value();
    auto scalar = ruvia::json_value::parse("1").value();
    EXPECT_TRUE(empty.for_each_element([](const ruvia::json_value&) {
        return true;
    }));
    EXPECT_TRUE(object.for_each_field([](std::string_view, const ruvia::json_value&) {
        return true;
    }));
    EXPECT_TRUE(!scalar.for_each_element([](const ruvia::json_value&) {
        return true;
    }));

    auto array_value = ruvia::json_value::parse("[1,2,3]").value();
    int seen = 0;
    EXPECT_TRUE(!array_value.for_each_element([&](const ruvia::json_value&) {
        ++seen;
        return false;
    }));
    EXPECT_EQ(seen, 1);
}

TEST(Ruvia, json_value_object_traversal_reports_completion_and_stops_once) {
    const auto empty = ruvia::json_value::parse("{}").value();
    const auto object = ruvia::json_value::parse(R"({"a":1,"b":2,"c":3})").value();
    int calls = 0;
    const auto stop = [&](std::string_view, const ruvia::json_value&) {
        ++calls;
        return false;
    };
    EXPECT_TRUE(empty.for_each_field(stop));
    EXPECT_EQ(calls, 0);
    EXPECT_TRUE(!object.for_each_field(stop));
    EXPECT_EQ(calls, 1);
    calls = 0;
    EXPECT_TRUE(!object.for_each_field([&](std::string_view, const ruvia::json_value&) {
        return ++calls < 2;
    }));
    EXPECT_EQ(calls, 2);
    calls = 0;
    EXPECT_TRUE(object.for_each_field([&](std::string_view, const ruvia::json_value&) {
        ++calls;
        return true;
    }));
    EXPECT_EQ(calls, 3);
}

TEST(Ruvia, json_value_dynamic_traversal_propagates_callback_exceptions_and_compares_tokens) {
    auto first = ruvia::json_value::parse("[1]").value();
    auto second = ruvia::json_value::parse("[1]").value();
    auto different = ruvia::json_value::parse("[1.0]").value();
    EXPECT_TRUE(first == second);
    EXPECT_TRUE(!(first == different));
    bool propagated = false;
    try {
        (void)first.for_each_element([](const ruvia::json_value&) -> bool {
            throw std::runtime_error("stop");
        });
    } catch (const std::runtime_error&) {
        propagated = true;
    }
    EXPECT_TRUE(propagated);
}

TEST(Ruvia, json_value_get_reads_root_scalars_and_arrays_and_models) {
    auto string_value = ruvia::json_value::parse("\"hello\"").value();
    auto boolean = ruvia::json_value::parse("true").value();
    EXPECT_EQ(string_value.get<ruvia::string>()->view(), std::string_view("hello"));
    EXPECT_TRUE(*boolean.get<bool>());

    auto valid_model = ruvia::json_value::parse(R"({"child":{"name":"ada"},"items":[{"name":"grace"}]})").value();
    EXPECT_TRUE(valid_model.get<json_object_envelope>().has_value());
    auto missing_required = ruvia::json_value::parse(R"({"child":{}})").value();
    EXPECT_TRUE(!missing_required.get<json_object_envelope>().has_value());
    auto invalid_nested_array = ruvia::json_value::parse(R"({"child":{"name":"ada"},"items":[{}]})").value();
    EXPECT_TRUE(!invalid_nested_array.get<json_object_envelope>().has_value());

    auto number = ruvia::json_value::parse("9007199254740993").value();
    const auto value = number.get<std::uint64_t>();
    EXPECT_TRUE(value.has_value());
    EXPECT_EQ(*value, 9007199254740993ULL);

    auto array_value = ruvia::json_value::parse("[1,2]").value();
    const auto parsed_value = array_value.get<ruvia::array<std::int32_t>>();
    EXPECT_TRUE(parsed_value.has_value());
    EXPECT_EQ(parsed_value->size(), 2U);
    EXPECT_TRUE(!number.get<ruvia::array<std::int32_t>>().has_value());
    auto valid_rule = ruvia::json_value::parse(R"({"name":"ada"})").value();
    EXPECT_TRUE(valid_rule.get<json_validated_child>().has_value());
    auto invalid_rule = ruvia::json_value::parse(R"({"name":"ab"})").value();
    EXPECT_TRUE(!invalid_rule.get<json_validated_child>().has_value());

    auto obj_rule = ruvia::json_object::parse(R"({"good":{"name":"ada"},"bad":{"name":"ab"}})").value();
    const auto good = obj_rule.get<json_validated_child>("good");
    EXPECT_TRUE(good.status() == lookup_status::found);
    EXPECT_TRUE(good.value().has_value());
    // Present but failing the model's rules: found without a value.
    const auto bad = obj_rule.get<json_validated_child>("bad");
    EXPECT_TRUE(bad.status() == lookup_status::found);
    EXPECT_TRUE(!bad.value().has_value());
}
TEST(Ruvia, json_value_dynamic_traversal_reclaims_decoded_key_on_exception) {
    std::string body("{\"" + std::string(256, 'k') + "\\u0061\":1}");
    const auto json = ruvia::json_value::parse(body).value();
    bool thrown = false;
    try {
        // The throw depends on the visited key, as in a real visitor: one that
        // can never return leaves the traversal after it unreachable, which
        // optimizing compilers report (MSVC C4702).
        (void)json.for_each_field([](std::string_view key, const ruvia::json_value&) {
            if (key.ends_with('a')) {
                throw std::runtime_error("visitor");
            }
            return true;
        });
    } catch (const std::runtime_error&) {
        thrown = true;
    }
    EXPECT_TRUE(thrown);
}

TEST(Ruvia, json_value_get_reads_object_fields_and_rejects_non_objects) {
    auto json = ruvia::json_value::parse(R"({"name":"ada","age":2})").value();
    const auto age = json.get<std::int32_t>("age");
    EXPECT_TRUE(age.status() == lookup_status::found);
    EXPECT_TRUE(age.value().has_value());
    EXPECT_EQ(*age.value(), 2);
    const auto mismatched = json.get<std::int32_t>("name");
    EXPECT_TRUE(mismatched.status() == lookup_status::found);
    EXPECT_TRUE(!mismatched.value().has_value());
    const auto missing = json.get<ruvia::string>("missing");
    EXPECT_TRUE(missing.status() == lookup_status::absent);
    EXPECT_TRUE(!missing.value().has_value());

    // A non-object token has no members.
    auto array_value = ruvia::json_value::parse("[1]").value();
    EXPECT_TRUE(array_value.get<std::int32_t>("age").status() == lookup_status::absent);
}

TEST(Ruvia, json_dynamic_parse_enforces_cumulative_array_element_budget) {
    EXPECT_THROW((void)ruvia::json_value::parse("[1]", {.max_array_elements_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::json_value::parse("[]", {.max_array_elements_ = 0}), std::invalid_argument);
    EXPECT_TRUE(ruvia::json_value::parse("[1]", {.max_array_elements_ = 1}).has_value());
    EXPECT_FALSE(ruvia::json_value::parse("[1,2]", {.max_array_elements_ = 1}).has_value());
    EXPECT_FALSE(ruvia::json_value::parse("[[1],[2]]", {.max_array_elements_ = 3}).has_value());
    EXPECT_TRUE(ruvia::json_value::parse("[[1],[2]]", {.max_array_elements_ = 4}).has_value());
    EXPECT_FALSE(ruvia::json_value::parse(R"({"a":{"b":[1,2]}})", {.max_array_elements_ = 1}).has_value());

    EXPECT_THROW((void)ruvia::json_object::parse(R"({"a":[1]})", {.max_array_elements_ = 0}), std::invalid_argument);
    EXPECT_TRUE(ruvia::json_object::parse(R"({"a":[1]})", {.max_array_elements_ = 1}).has_value());
    EXPECT_FALSE(ruvia::json_object::parse(R"({"a":{"b":[1,2]},"c":[3]})", {.max_array_elements_ = 2}).has_value());
    EXPECT_THROW((void)ruvia::json_object::parse(" {} ", {.max_array_elements_ = 0}), std::invalid_argument);
    EXPECT_FALSE(ruvia::json_object::parse("[]").has_value());

    const auto elements = [](std::size_t count) {
        std::string body(R"({"a":[)");
        for (std::size_t index = 0; index != count; ++index) {
            body.append(index == 0 ? "0" : ",0");
        }
        body.append("]}");
        return body;
    };
    const auto at_default_limit = elements(64 * 1024);
    const auto over_default_limit = elements(64 * 1024 + 1);
    EXPECT_TRUE(ruvia::json_value::parse(at_default_limit).has_value());
    EXPECT_TRUE(ruvia::json_object::parse(at_default_limit).has_value());
    EXPECT_FALSE(ruvia::json_value::parse(over_default_limit).has_value());
    EXPECT_FALSE(ruvia::json_object::parse(over_default_limit).has_value());
}

TEST(Ruvia, model_json_parser_dispatches_decoded_keys) {
    const auto parsed_value = ruvia::parse_json<accessor_surface_request>(R"({"mess\u0061ge":"ready"})").value();
    EXPECT_TRUE(parsed_value.get<"message">().has_value());
    if (!parsed_value.get<"message">()) {
        return;
    }
    EXPECT_EQ(parsed_value.get<"message">()->view(), std::string_view("ready"));
}

TEST(Ruvia, model_public_parsers_own_string_fields) {
    const auto json = ruvia::parse_json<accessor_surface_request>(std::string(R"({"message":"json-owned"})"));
    std::string form_input("message=form-owned");
    const auto form = ruvia::parse_form<accessor_surface_request>(form_input);
    form_input.assign(form_input.size(), 'x');

    ASSERT_TRUE(json && json->get<"message">());
    ASSERT_TRUE(form && form->get<"message">());
    EXPECT_EQ(json->get<"message">()->view(), std::string_view("json-owned"));
    EXPECT_EQ(form->get<"message">()->view(), std::string_view("form-owned"));
}

TEST(Ruvia, model_form_parser_keeps_malformed_percent_sequences_literally) {
    for (const std::string_view invalid : {"%", "%G0", "%0G"}) {
        for (const auto& body : {std::move(std::string("message=ready&unknown=").append(invalid)), std::move(std::string("unknown=").append(invalid)) + "&message=ready", std::move(std::string("message=ready&").append(invalid)) + "=ignored"}) {
            const auto parsed = ruvia::parse_form<accessor_surface_request>(body);
            EXPECT_TRUE(parsed && parsed->get<"message">().has_value());
        }
    }
    const auto literal = ruvia::parse_form<accessor_surface_request>("message=100%");
    ASSERT_TRUE(literal && literal->get<"message">());
    EXPECT_EQ(literal->get<"message">()->view(), std::string_view("100%"));
    const auto valid = ruvia::parse_form<accessor_surface_request>("message=hello+world&unknown=%00%26%3D%FF&%75nknown=value");
    ASSERT_TRUE(valid && valid->get<"message">());
    EXPECT_EQ(valid->get<"message">()->view(), std::string_view("hello world"));
}

TEST(Ruvia, model_json_parser_fully_validates_unknown_and_duplicate_values) {
    EXPECT_FALSE(ruvia::parse_json<accessor_surface_request>(R"({"message":"ready","unknown":[1,]})").has_value());
    EXPECT_FALSE(ruvia::parse_json<accessor_surface_request>(R"({"message":"ready","unknown":"\ud83d"})").has_value());
    EXPECT_FALSE(ruvia::parse_json<accessor_surface_request>(R"({"message":"first","message":{"broken":}})").has_value());
    EXPECT_FALSE(ruvia::parse_json<accessor_surface_request>(R"({"message":"first","message":"\ud83d"})").has_value());

    EXPECT_FALSE(ruvia::parse_json<accessor_surface_request>(R"({"message":"first","message":"second"})").has_value());
}

TEST(Ruvia, model_json_parser_enforces_depth_while_skipping_unknown_values) {
    std::string input(R"({"message":"ready","unknown":)");
    input.append(70, '[');
    input.append(70, ']');
    input.push_back('}');

    EXPECT_FALSE(ruvia::parse_json<accessor_surface_request>(input).has_value());
}

namespace {

using ruvia::validator;

struct value_bound final {
    int value_;
};

struct bounded_value final {
    int value_;

    [[nodiscard]] bool operator<(value_bound bound) const noexcept {
        return value_ < bound.value_;
    }

    [[nodiscard]] bool operator>(value_bound bound) const noexcept {
        return value_ > bound.value_;
    }
};

RUVIA_MODEL(precise_numeric_bounds, RUVIA_OPTIONAL_FIELD(unsigned_limit, double, RUVIA_MAX(std::numeric_limits<std::uint64_t>::max(), "too large")), RUVIA_OPTIONAL_FIELD(signed_limit, double, RUVIA_MIN(std::numeric_limits<std::int64_t>::min() + 1, "too small"), RUVIA_MAX(std::numeric_limits<std::int64_t>::max(), "too large")), RUVIA_OPTIONAL_FIELD(exact_minimum, double, RUVIA_MIN(9007199254740993LL, "too small")));

RUVIA_MODEL(character_class_rules, RUVIA_OPTIONAL_FIELD(pattern_lower, ruvia::string, RUVIA_PATTERN(R"(^[\--0]$)", "invalid class")), RUVIA_OPTIONAL_FIELD(pattern_not_lower, ruvia::string, RUVIA_PATTERN(R"(^[^\--0]$)", "invalid class")), RUVIA_OPTIONAL_FIELD(pattern_upper, ruvia::string, RUVIA_PATTERN(R"(^[A-\]]$)", "invalid class")), RUVIA_OPTIONAL_FIELD(pattern_not_upper, ruvia::string, RUVIA_PATTERN(R"(^[^A-\]]$)", "invalid class")), RUVIA_OPTIONAL_FIELD(pattern_digits, ruvia::string, RUVIA_PATTERN(R"(^[\d]$)", "invalid class")), RUVIA_OPTIONAL_FIELD(pattern_tail, ruvia::string, RUVIA_PATTERN("^[a-]$", "invalid class")), RUVIA_OPTIONAL_FIELD(pattern_escaped_dash, ruvia::string, RUVIA_PATTERN(R"(^[a\-z]$)", "invalid class")));
inline constexpr auto wide_class_pattern = ruvia::fixed_string{"^[^aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa]*$"};

RUVIA_MODEL(bounded_pattern_rules, RUVIA_OPTIONAL_FIELD(wide_class, ruvia::string, RUVIA_PATTERN(wide_class_pattern, "invalid class")), RUVIA_OPTIONAL_FIELD(backtracking, ruvia::string, RUVIA_PATTERN("^a*a*a*b$", "pattern match limit exceeded")));

template <ruvia::fixed_string field_name>
void check_character_class_rule(std::string_view value, bool matches, std::string_view code) {
    character_class_rules model;
    model.set<field_name>(value);
    validator result;
    ruvia::validate_model(model, result);
    EXPECT_EQ(result.ok(), matches);
    EXPECT_EQ(result.issues().size(), matches ? std::size_t{0} : std::size_t{1});
    if (!result.issues().empty()) {
        EXPECT_EQ(result.issues()[0].field(), field_name.view());
        EXPECT_EQ(result.issues()[0].code(), code);
    }
}

}  // namespace

TEST(Ruvia, validator_required_flags_absent_values) {
    validator v;
    std::optional<std::string> present = std::string("x");
    std::optional<std::string> absent;
    v.required(present, "present");
    v.required(absent, "absent", "absent is required");

    EXPECT_TRUE(!v.ok());
    EXPECT_EQ(v.issues().size(), std::size_t{1});
    EXPECT_EQ(v.issues()[0].field(), std::string_view("absent"));
    EXPECT_EQ(v.issues()[0].code(), std::string_view("required"));
    EXPECT_EQ(v.issues()[0].message(), std::string_view("absent is required"));
}

TEST(Ruvia, validator_length_bounds_and_absent_skips) {
    validator v;
    std::optional<std::string> value = std::string("abc");
    v.check(value, "f", RUVIA_MIN_BYTES(2, "too short"){});  // 3 >= 2, ok
    v.check(value, "f", RUVIA_MAX_BYTES(5, "too long"){});   // 3 <= 5, ok
    v.check(value, "f", RUVIA_MIN_CHARS(2, "too short"){}, RUVIA_MAX_CHARS(5, "too long"){});
    EXPECT_TRUE(v.ok());

    v.check(value, "f", RUVIA_MIN_BYTES(5, "too short"){});  // 3 < 5 -> too_small
    v.check(value, "f", RUVIA_MAX_BYTES(2, "too long"){});   // 3 > 2 -> too_big
    // An absent value is never checked.
    std::optional<std::string> absent;
    v.check(absent, "g", RUVIA_MIN_BYTES(100, "too short"){});

    EXPECT_EQ(v.issues().size(), std::size_t{2});
    EXPECT_EQ(v.issues()[0].code(), std::string_view("too_small"));
    EXPECT_EQ(v.issues()[1].code(), std::string_view("too_big"));
}

TEST(Ruvia, validator_range_and_one_of) {
    validator v;
    std::optional<int> n = 5;
    v.range(n, "n", 1, 10);  // in range, ok
    EXPECT_TRUE(v.ok());
    v.range(n, "n", 6, 10);  // 5 < 6 -> too_small

    std::optional<std::string> s = std::string("b");
    v.one_of(s, "s", {"a", "b", "c"});  // allowed, ok
    v.one_of(s, "s", {"x", "y"});       // not allowed -> one_of

    EXPECT_EQ(v.issues().size(), std::size_t{2});
    EXPECT_EQ(v.issues()[0].code(), std::string_view("too_small"));
    EXPECT_EQ(v.issues()[1].code(), std::string_view("one_of"));
}

TEST(Ruvia, validator_range_upper_bound_inclusive_and_absent_skips) {
    validator v;
    // The upper bound is enforced independently of the lower bound.
    std::optional<int> high = 5;
    v.range(high, "high", 1, 3);  // 5 > 3 -> too_big
    EXPECT_EQ(v.issues().size(), std::size_t{1});
    EXPECT_EQ(v.issues()[0].code(), std::string_view("too_big"));
    // Both bounds are inclusive: values exactly at min or max are accepted.
    std::optional<int> at_min = 1;
    std::optional<int> at_max = 10;
    v.range(at_min, "atMin", 1, 10);
    v.range(at_max, "atMax", 1, 10);
    EXPECT_EQ(v.issues().size(), std::size_t{1});
    // An absent value skips range validation entirely.
    std::optional<int> absent;
    v.range(absent, "absent", 1, 3);
    EXPECT_EQ(v.issues().size(), std::size_t{1});
}

TEST(Ruvia, validator_range_supports_heterogeneous_value_bounds) {
    const value_bound minimum{1};
    const value_bound maximum{10};
    validator valid;
    for (const int value : {1, 5, 10}) {
        valid.range(std::optional<bounded_value>{bounded_value{value}}, "custom", minimum, maximum);
    }
    valid.range(std::optional<bounded_value>{}, "absent", minimum, maximum);
    EXPECT_TRUE(valid.ok());

    validator invalid;
    invalid.range(std::optional<bounded_value>{bounded_value{0}}, "below", minimum, maximum);
    invalid.range(std::optional<bounded_value>{bounded_value{11}}, "above", minimum, maximum);
    EXPECT_EQ(invalid.issues().size(), std::size_t{2});
    if (invalid.issues().size() != 2) {
        return;
    }
    EXPECT_EQ(invalid.issues()[0].field(), std::string_view("below"));
    EXPECT_EQ(invalid.issues()[0].code(), std::string_view("too_small"));
    EXPECT_EQ(invalid.issues()[1].field(), std::string_view("above"));
    EXPECT_EQ(invalid.issues()[1].code(), std::string_view("too_big"));
}

TEST(Ruvia, validator_range_compares_signed_and_unsigned_integers_without_conversion) {
    validator valid;
    valid.range(std::optional<std::uint64_t>{5}, "unsigned", -1, 10);
    valid.range(std::optional<std::int64_t>{5}, "signed", 0U, 10U);
    valid.range(std::optional<std::uint64_t>{std::numeric_limits<std::uint64_t>::max()}, "wide_unsigned", 0, std::numeric_limits<std::uint64_t>::max());
    valid.range(std::optional<int>{1}, "model_bounds", std::int64_t{-1}, std::uint64_t{10});
    EXPECT_TRUE(valid.ok());

    validator invalid;
    invalid.range(std::optional<std::int64_t>{-1}, "negative", 0U, 10U);
    invalid.range(std::optional<std::uint64_t>{5}, "negative_upper", -10, -1);
    invalid.range(std::optional<std::uint64_t>{std::numeric_limits<std::uint64_t>::max()}, "wide_unsigned", 0, std::numeric_limits<std::int64_t>::max());
    EXPECT_EQ(invalid.issues().size(), std::size_t{3});
    if (invalid.issues().size() != 3) {
        return;
    }
    EXPECT_EQ(invalid.issues()[0].code(), std::string_view("too_small"));
    EXPECT_EQ(invalid.issues()[1].code(), std::string_view("too_big"));
    EXPECT_EQ(invalid.issues()[2].code(), std::string_view("too_big"));
}

TEST(Ruvia, validator_range_compares_floats_and_large_integers_exactly) {
    validator valid;
    valid.range(std::optional<double>{18446744073709549568.0}, "below_unsigned_max", 0, std::numeric_limits<std::uint64_t>::max());
    valid.range(std::optional<double>{-9223372036854775808.0}, "signed_minimum", std::numeric_limits<std::int64_t>::min(), 0);
    valid.range(std::optional<std::uint64_t>{9007199254740993ULL}, "above_float_minimum", 9007199254740992.0, 9007199254740994.0);
    EXPECT_TRUE(valid.ok());

    validator invalid;
    invalid.range(std::optional<double>{18446744073709551616.0}, "unsigned_max", 0, std::numeric_limits<std::uint64_t>::max());
    invalid.range(std::optional<double>{9223372036854775808.0}, "signed_max", 0, std::numeric_limits<std::int64_t>::max());
    invalid.range(std::optional<double>{-9223372036854775808.0}, "above_signed_minimum", std::numeric_limits<std::int64_t>::min() + 1, 0);
    invalid.range(std::optional<double>{9007199254740992.0}, "large_minimum", 9007199254740993ULL, std::numeric_limits<std::uint64_t>::max());
    invalid.range(std::optional<std::uint64_t>{9007199254740993ULL}, "integer_maximum", 0.0, 9007199254740992.0);
    EXPECT_EQ(invalid.issues().size(), std::size_t{5});
    if (invalid.issues().size() != 5) {
        return;
    }
    EXPECT_EQ(invalid.issues()[0].code(), std::string_view("too_big"));
    EXPECT_EQ(invalid.issues()[1].code(), std::string_view("too_big"));
    EXPECT_EQ(invalid.issues()[2].code(), std::string_view("too_small"));
    EXPECT_EQ(invalid.issues()[3].code(), std::string_view("too_small"));
    EXPECT_EQ(invalid.issues()[4].code(), std::string_view("too_big"));
}

TEST(Ruvia, validator_range_compares_fractional_bounds_and_nonfinite_values) {
    const auto infinity = std::numeric_limits<double>::infinity();
    validator valid;
    valid.range(std::optional<int>{-1}, "negative", -1.5, -0.5);
    valid.range(std::optional<unsigned>{0}, "zero", -0.5, 0.5);
    valid.range(std::optional<int>{1}, "positive", 0.5, 1.5);
    valid.range(std::optional<std::uint64_t>{std::numeric_limits<std::uint64_t>::max()}, "infinite_bounds", -infinity, infinity);
    valid.range(std::optional<double>{std::numeric_limits<double>::quiet_NaN()}, "unordered", std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::uint64_t>::max());
    EXPECT_TRUE(valid.ok());

    validator invalid;
    invalid.range(std::optional<unsigned>{0}, "positive_minimum", 0.5, 1.0);
    invalid.range(std::optional<int>{0}, "negative_maximum", -1.0, -0.5);
    invalid.range(std::optional<double>{infinity}, "positive_infinity", 0, std::numeric_limits<std::uint64_t>::max());
    invalid.range(std::optional<double>{-infinity}, "negative_infinity", std::numeric_limits<std::int64_t>::min(), 0);
    EXPECT_EQ(invalid.issues().size(), std::size_t{4});
    if (invalid.issues().size() != 4) {
        return;
    }
    EXPECT_EQ(invalid.issues()[0].code(), std::string_view("too_small"));
    EXPECT_EQ(invalid.issues()[1].code(), std::string_view("too_big"));
    EXPECT_EQ(invalid.issues()[2].code(), std::string_view("too_big"));
    EXPECT_EQ(invalid.issues()[3].code(), std::string_view("too_small"));
}

TEST(Ruvia, model_numeric_rules_compare_float_fields_and_integer_bounds_exactly) {
    for (const auto body : {R"({"unsigned_limit":18446744073709549568})", R"({"signed_limit":9223372036854774784})", R"({"signed_limit":-9223372036854774784})", R"({"exact_minimum":9007199254740994})"}) {
        auto value = ruvia::parse_json<precise_numeric_bounds>(body).value();
        validator result;
        ruvia::validate_model(value, result);
        EXPECT_TRUE(result.ok());
    }
    for (const auto& [body, code] : {std::pair{R"({"unsigned_limit":18446744073709551616})", "too_big"}, std::pair{R"({"signed_limit":9223372036854775808})", "too_big"}, std::pair{R"({"signed_limit":-9223372036854775808})", "too_small"}, std::pair{R"({"exact_minimum":9007199254740992})", "too_small"}}) {
        const auto rejected = ruvia::parse_json<precise_numeric_bounds>(body);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().code(), ruvia::model_parse_error::code_type::validation_failed);
        ASSERT_EQ(rejected.error().issues().size(), std::size_t{1});
        EXPECT_EQ(rejected.error().issues()[0].code(), std::string_view(code));
    }
}

TEST(Ruvia, model_pattern_rules_match_escaped_character_ranges) {
    for (const auto& [value, matches] : {std::pair{"-", true}, std::pair{".", true}, std::pair{"/", true}, std::pair{"0", true}, std::pair{",", false}, std::pair{"1", false}, std::pair{"a", false}}) {
        check_character_class_rule<"pattern_lower">(value, matches, "pattern");
        check_character_class_rule<"pattern_not_lower">(value, !matches, "pattern");
    }
    for (const auto& [value, matches] : {std::pair{"A", true}, std::pair{"Z", true}, std::pair{"\\", true}, std::pair{"]", true}, std::pair{"@", false}, std::pair{"^", false}, std::pair{"a", false}}) {
        check_character_class_rule<"pattern_upper">(value, matches, "pattern");
        check_character_class_rule<"pattern_not_upper">(value, !matches, "pattern");
    }
}

TEST(Ruvia, model_pattern_rules_preserve_class_escapes_and_literal_hyphens) {
    for (const auto& [value, matches] : {std::pair{"0", true}, std::pair{"9", true}, std::pair{"d", false}, std::pair{"a", false}, std::pair{"-", false}, std::pair{"00", false}}) {
        check_character_class_rule<"pattern_digits">(value, matches, "pattern");
    }
    for (const auto& [value, matches] : {std::pair{"a", true}, std::pair{"-", true}, std::pair{"b", false}, std::pair{"z", false}}) {
        check_character_class_rule<"pattern_tail">(value, matches, "pattern");
    }
    for (const auto& [value, matches] : {std::pair{"a", true}, std::pair{"-", true}, std::pair{"z", true}, std::pair{"m", false}}) {
        check_character_class_rule<"pattern_escaped_dash">(value, matches, "pattern");
    }
}

TEST(Ruvia, model_pattern_rules_bound_matching_work) {
    // A class costs one lookup per input byte however many members it lists.
    bounded_pattern_rules model;
    model.set<"wide_class">(std::string(4096, 'b'));
    validator class_result;
    ruvia::validate_model(model, class_result);
    EXPECT_TRUE(class_result.ok());
    model.set<"wide_class">("ba");
    validator class_mismatch;
    ruvia::validate_model(model, class_mismatch);
    EXPECT_EQ(class_mismatch.issues().size(), std::size_t{1});
    model.reset<"wide_class">();

    model.set<"backtracking">("aaab");
    validator short_result;
    ruvia::validate_model(model, short_result);
    EXPECT_TRUE(short_result.ok());

    // Cubic backtracking over a long non-matching input stops at the shared
    // matching work limit instead of running unbounded, and fails closed.
    model.set<"backtracking">(std::string(4096, 'a'));
    validator long_result;
    ruvia::validate_model(model, long_result);
    EXPECT_EQ(long_result.issues().size(), std::size_t{1});
    if (long_result.issues().size() == 1) {
        EXPECT_EQ(long_result.issues()[0].field(), std::string_view("backtracking"));
        EXPECT_EQ(long_result.issues()[0].code(), std::string_view("pattern"));
        EXPECT_EQ(long_result.issues()[0].message(), std::string_view("pattern match limit exceeded"));
    }
}

TEST(Ruvia, validator_one_of_absent_skips_and_range_accepts_doubles) {
    validator v;
    // one_of on an absent optional is skipped -- the one rule whose absent-skip branch
    // the other tests don't exercise (required/check/range already cover theirs).
    std::optional<std::string> absent;
    v.one_of(absent, "a", {"x", "y"});
    EXPECT_TRUE(v.ok());

    // range validates floating-point values, not just integers (a distinct template
    // instantiation and comparison path from the int cases above).
    std::optional<double> in_range = 0.5;
    v.range(in_range, "d", 0.0, 1.0);  // 0.0 <= 0.5 <= 1.0, ok
    EXPECT_TRUE(v.ok());
    std::optional<double> low = -0.1;
    v.range(low, "d", 0.0, 1.0);  // -0.1 < 0.0 -> too_small
    std::optional<double> high = 1.1;
    v.range(high, "d", 0.0, 1.0);  // 1.1 > 1.0 -> too_big
    EXPECT_EQ(v.issues().size(), std::size_t{2});
    EXPECT_EQ(v.issues()[0].code(), std::string_view("too_small"));
    EXPECT_EQ(v.issues()[1].code(), std::string_view("too_big"));

    // Both floating bounds are inclusive: a value exactly at min or max is accepted.
    std::optional<double> at_min = 0.0;
    std::optional<double> at_max = 1.0;
    v.range(at_min, "d", 0.0, 1.0);
    v.range(at_max, "d", 0.0, 1.0);
    EXPECT_EQ(v.issues().size(), std::size_t{2});  // unchanged
}

TEST(Ruvia, validator_extracts_owned_typed_issues_and_remains_reusable) {
    validator v;
    std::optional<std::string> absent;
    v.required(absent, "email", "email is required");
    std::optional<std::string> short_name = std::string("a");
    v.check(short_name, "name", RUVIA_MIN_BYTES(3, "too short"){});

    const auto issues = std::move(v).take_issues();
    ASSERT_EQ(issues.size(), std::size_t{2});
    EXPECT_EQ(issues[0].field(), std::string_view("email"));
    EXPECT_EQ(issues[0].code(), std::string_view("required"));
    EXPECT_EQ(issues[0].message(), std::string_view("email is required"));
    EXPECT_EQ(issues[1].field(), std::string_view("name"));
    EXPECT_EQ(issues[1].code(), std::string_view("too_small"));
    EXPECT_EQ(issues[1].message(), std::string_view("too short"));
    EXPECT_TRUE(v.ok());
    v.add("later", "invalid", "reused");
    EXPECT_EQ(v.issues().size(), std::size_t{1});
    EXPECT_EQ(issues[0].field(), std::string_view("email"));
}

TEST(Ruvia, validator_extracting_no_issues_returns_empty_list) {
    validator ok;
    EXPECT_TRUE(std::move(ok).take_issues().empty());
    EXPECT_TRUE(ok.ok());
}

TEST(Ruvia, validation_diagnostic_text_preserves_complete_utf8_within_limit) {
    ruvia::validator validator;
    std::string message(ruvia::max_validation_text_bytes - 1, 'x');
    message += "中文";
    validator.add("field", "code", message);
    EXPECT_EQ(validator.issues()[0].message().size(), ruvia::max_validation_text_bytes - 1);
    EXPECT_EQ(validator.issues()[0].message(), std::string_view(message).substr(0, ruvia::max_validation_text_bytes - 1));
}

TEST(Ruvia, validation_diagnostics_stop_at_malformed_utf8) {
    ruvia::validator validator;
    validator.add("字段\xFFsuffix", "invalid\xED\xA0\x80", "message\xE2\x82");
    ASSERT_EQ(validator.issues().size(), 1U);
    const auto& issue = validator.issues()[0];
    EXPECT_EQ(issue.field(), "字段");
    EXPECT_EQ(issue.code(), "invalid");
    EXPECT_EQ(issue.message(), "message");
}

namespace {

void add_owned_issues(ruvia::validator& value) {
    value.add(std::string(128, 'f'), std::string(96, 'c'), std::string(256, 'm'));
    value.add("secondary", "invalid", "second issue");
}

void check_owned_issues(const ruvia::validator& value, std::size_t count = 2) {
    EXPECT_EQ(value.issues().size(), count);
    EXPECT_TRUE(!value.ok());
    if (value.issues().size() >= 2) {
        EXPECT_EQ(value.issues()[0].field(), std::string_view(std::string(128, 'f')));
        EXPECT_EQ(value.issues()[0].code(), std::string_view(std::string(96, 'c')));
        EXPECT_EQ(value.issues()[0].message(), std::string_view(std::string(256, 'm')));
        EXPECT_EQ(value.issues()[1].field(), std::string_view("secondary"));
        EXPECT_EQ(value.issues()[1].code(), std::string_view("invalid"));
        EXPECT_EQ(value.issues()[1].message(), std::string_view("second issue"));
    }
}

}  // namespace

TEST(Ruvia, validator_copy_and_move_semantics_own_diagnostics_and_allow_reuse) {
    std::optional<ruvia::validator> copy;
    {
        ruvia::validator input;
        add_owned_issues(input);
        copy.emplace(input);
        check_owned_issues(input);
        check_owned_issues(*copy);
    }
    copy->add("later", "required", std::string(200, 'a'));
    check_owned_issues(*copy, 3);

    for (const bool move : {false, true}) {
        ruvia::validator destination;
        destination.add("seed", "old", std::string(180, 's'));
        ruvia::validator input;
        add_owned_issues(input);
        if (move) {
            destination = std::move(input);
            EXPECT_TRUE(input.ok());
            input.add("reused", "required", std::string(190, 'r'));
            EXPECT_EQ(input.issues().size(), std::size_t{1});
        } else {
            destination = input;
            check_owned_issues(input);
        }
        auto* alias = std::addressof(destination);
        destination = *alias;
        destination = std::move(*alias);
        check_owned_issues(destination);
    }
}

TEST(Ruvia, validation_issue_copy_and_move_outlive_validator) {
    static_assert(std::is_nothrow_move_constructible_v<ruvia::validation_issue>);
    const std::string field(128, 'f');
    const std::string code(96, 'c');
    const std::string message(256, 'm');
    std::optional<ruvia::validation_issue> copied;
    {
        ruvia::validator input;
        input.add(field, code, message);
        copied.emplace(input.issues().front());
    }
    EXPECT_EQ(copied->field(), field);
    EXPECT_EQ(copied->code(), code);
    EXPECT_EQ(copied->message(), message);

    ruvia::validation_issue assigned = *copied;
    auto* alias = std::addressof(assigned);
    assigned = *alias;
    assigned = std::move(*alias);
    EXPECT_EQ(assigned.field(), field);
    EXPECT_EQ(assigned.code(), code);
    EXPECT_EQ(assigned.message(), message);
}

namespace {

RUVIA_MODEL(lazy_path_item, RUVIA_OPTIONAL_FIELD(value, std::int32_t, RUVIA_MIN(0, "must not be negative")));

RUVIA_MODEL(lazy_path_envelope, RUVIA_REQUIRED_FIELD_NAME("field_name_longer_than_small_string_storage", label, ruvia::string, RUVIA_MIN_BYTES(1, "must not be empty")), RUVIA_OPTIONAL_FIELD(items, ruvia::array<lazy_path_item>), RUVIA_OPTIONAL_FIELD(boxed, ruvia::boxed_array<lazy_path_item>));

}  // namespace

TEST(Ruvia, validator_model_paths_are_built_only_for_emitted_issues) {
    std::string body(R"({"field_name_longer_than_small_string_storage":"x","items":[)");
    for (std::size_t index = 0; index != 1024; ++index) {
        body.append(index == 0 ? R"({"value":1})" : R"(,{"value":1})");
    }
    body.append(R"(],"boxed":[{"value":1},{"value":2}]})");
    auto model = ruvia::parse_json<lazy_path_envelope>(body).value();
    {
        validator result;
        ruvia::validate_model(model, result);
        EXPECT_TRUE(result.ok());

        model.set<"label">("");
        model.ensure<"items">()[700].set<"value">(-1);
        model.ensure<"boxed">()[1].set<"value">(-2);
        ruvia::validate_model(model, result);
        EXPECT_EQ(result.issues().size(), std::size_t{3});
        if (result.issues().size() == 3) {
            EXPECT_EQ(result.issues()[0].field(), std::string_view("field_name_longer_than_small_string_storage"));
            EXPECT_EQ(result.issues()[1].field(), std::string_view("items[700].value"));
            EXPECT_EQ(result.issues()[2].field(), std::string_view("boxed[1].value"));
            for (const auto& issue : result.issues()) {
                EXPECT_EQ(issue.code(), std::string_view("too_small"));
            }
        }
    }
}

TEST(Ruvia, model_parse_diagnostic_truncates_a_nested_path_at_a_utf8_boundary) {
    constexpr std::string_view prefix = "items[0].";
    const std::string field_prefix(ruvia::max_validation_text_bytes - prefix.size() - 1, 'x');
    std::string body = R"({"field_name_longer_than_small_string_storage":"ok","items":[{")";
    body.append(field_prefix).append("\xE9\x9B\xAA").append(R"(":1}]})");

    const auto result = ruvia::parse_json<lazy_path_envelope>(body, {.reject_unknown_fields_ = true});
    ASSERT_FALSE(result.has_value());
    const auto issues = result.error().issues();
    ASSERT_EQ(issues.size(), 1U);
    EXPECT_EQ(issues[0].field(), std::string(prefix).append(field_prefix));
    EXPECT_EQ(issues[0].code(), "unknown_field");
}

TEST(Ruvia, validator_retains_all_model_validation_issues_beyond_64) {
    lazy_path_envelope model;
    model.set<"label">("ok");
    auto& items = model.ensure<"items">();
    constexpr std::size_t invalid_count = 80;
    for (std::size_t index = 0; index < invalid_count; ++index) {
        items.emplace_back().set<"value">(-1);
    }
    validator result;
    ruvia::validate_model(model, result);
    EXPECT_EQ(result.issues().size(), invalid_count);
    if (result.issues().size() == invalid_count) {
        EXPECT_EQ(result.issues().front().field(), std::string_view("items[0].value"));
        EXPECT_EQ(result.issues().back().field(), std::string_view("items[79].value"));
    }
}

namespace {

RUVIA_MODEL(email_rule_model, RUVIA_REQUIRED_FIELD(mail, ruvia::string, RUVIA_EMAIL("invalid email")));

}  // namespace

TEST(Ruvia, model_email_rule_rejects_empty_domain_labels_and_multiple_at_signs) {
    for (const auto* valid : {
             R"({"mail":"user@example.com"})",
             R"({"mail":"first.last@sub.example.co.uk"})",
             R"({"mail":"用户@例子.测试"})",
         }) {
        const auto parsed = ruvia::parse_json<email_rule_model>(valid).value();
        validator result;
        ruvia::validate_model(parsed, result);
        EXPECT_TRUE(result.ok());
    }

    for (const auto* invalid : {
             R"({"mail":"a@.b"})",
             R"({"mail":"a@b.c."})",
             R"({"mail":"a@b..c"})",
             R"({"mail":"a@@b.c"})",
             R"({"mail":"a@b@c.d"})",
             R"({"mail":"@example.com"})",
             R"({"mail":"user@example"})",
         }) {
        const auto rejected = ruvia::parse_json<email_rule_model>(invalid);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error().code(), ruvia::model_parse_error::code_type::validation_failed);
        ASSERT_EQ(rejected.error().issues().size(), std::size_t{1});
        EXPECT_EQ(rejected.error().issues()[0].field(), std::string_view("mail"));
        EXPECT_EQ(rejected.error().issues()[0].code(), std::string_view("email"));
    }
}

TEST(Ruvia, parse_json_and_model_take_transfer_owned_buffers_zero_copy) {
    std::string raw = R"({"mail":")" + std::string(160, 'm') + R"("})";
    const char* const raw_ptr = raw.data();
    auto parsed_token = ruvia::parse_json<ruvia::json_object>(std::move(raw));
    ASSERT_TRUE(parsed_token.has_value());
    auto token = std::move(parsed_token).value();
    EXPECT_EQ(token.view().data(), raw_ptr);
    const std::string extracted_json = std::move(token).take_string();
    EXPECT_EQ(extracted_json.data(), raw_ptr);
    EXPECT_EQ(token.view(), std::string_view("{}"));

    auto borrowed = ruvia::json_object::parse(extracted_json).value();
    EXPECT_EQ(borrowed.view().data(), extracted_json.data());
    const std::string copied_json = std::move(borrowed).take_string();
    EXPECT_EQ(copied_json, extracted_json);
    EXPECT_NE(copied_json.data(), extracted_json.data());
    EXPECT_EQ(borrowed.view(), std::string_view("{}"));

    email_rule_model model;
    std::string address(160, 'a');
    address += "@example.com";
    const char* const addr_ptr = address.data();
    model.set<"mail">(std::move(address));
    const ruvia::string moved_mail = std::move(model).take<"mail">();
    EXPECT_EQ(moved_mail.data(), addr_ptr);
    EXPECT_FALSE(model.has_value<"mail">());
    EXPECT_THROW((void)std::move(model).take<"mail">(), std::logic_error);
}

TEST(Ruvia, json_append_preserves_self_aliasing_output_across_reallocation) {
    std::string string_out(200, 'a');
    string_out[10] = '"';
    string_out[20] = '\n';
    string_out.shrink_to_fit();
    const std::string expected_source = string_out;

    ruvia::append_json_string(string_out, std::string_view(string_out));
    ASSERT_TRUE(string_out.starts_with(expected_source));
    const auto decoded = ruvia::json_value::parse(std::string_view(string_out).substr(expected_source.size()));
    ASSERT_TRUE(decoded.has_value());
    const auto decoded_str = decoded.value().get<ruvia::string>();
    ASSERT_TRUE(decoded_str.has_value());
    EXPECT_EQ(decoded_str->view(), expected_source);

    std::string key(128, 'x');
    key[9] = '\t';
    key.shrink_to_fit();
    const auto prefix = key;
    ASSERT_TRUE(ruvia::append_json_member_key(key, std::string_view(key).substr(9)));
    EXPECT_EQ(key, prefix + R"(,"\t)" + prefix.substr(10) + R"(":)");

    email_rule_model model;
    model.set<"mail">(std::string(180, 'm') + "@example.com");
    std::string model_out = R"({"mail":"seed@example.com"})";
    model_out.shrink_to_fit();
    const std::string model_prefix = model_out;
    ruvia::append_json(model_out, model);
    ASSERT_TRUE(model_out.starts_with(model_prefix));
    const auto appended = ruvia::parse_json<email_rule_model>(std::string_view(model_out).substr(model_prefix.size()));
    ASSERT_TRUE(appended.has_value());
    EXPECT_EQ(appended.value().get<"mail">().view(), model.get<"mail">().view());
}

TEST(Ruvia, json_append_preserves_view_borrowing_empty_output_buffer) {
    std::string string_out;
    ASSERT_TRUE(string_out.empty());
    ruvia::append_json_string(string_out, std::string_view(string_out.data(), 1));
    EXPECT_EQ(string_out, R"("\u0000")");

    std::string key_out;
    ASSERT_TRUE(ruvia::append_json_member_key(key_out, std::string_view(key_out.data(), 1)));
    EXPECT_EQ(key_out, R"(,"\u0000":)");

    email_rule_model model;
    model.set<"mail">("a@b.c");
    std::string model_out;
    ASSERT_TRUE(model_out.empty());
    ruvia::append_json(model_out, model);
    EXPECT_EQ(model_out, R"({"mail":"a@b.c"})");
}

namespace {

inline void validate_nested_default_child(const auto& self, auto& sink) {
    if (self.template get<"id">() > self.template get<"limit">()) {
        sink.add("id", "range", "id exceeds limit");
    }
}

RUVIA_MODEL(nested_default_validated_child,
    RUVIA_MODEL_VALIDATE(validate_nested_default_child),
    RUVIA_REQUIRED_FIELD(id, std::int32_t),
    RUVIA_OPTIONAL_FIELD(limit, std::int32_t, RUVIA_DEFAULT(10)));

RUVIA_MODEL(nested_default_validated_parent,
    RUVIA_REQUIRED_FIELD(count, std::int32_t),
    RUVIA_OPTIONAL_FIELD(child, nested_default_validated_child),
    RUVIA_OPTIONAL_FIELD(items, ruvia::array<nested_default_validated_child>),
    RUVIA_OPTIONAL_FIELD(by_key, ruvia::map<nested_default_validated_child>));

std::size_t throwing_variant_initial_calls = 0;

std::string throwing_variant_initial_provider() {
    ++throwing_variant_initial_calls;
    throw std::runtime_error("RUVIA_INITIAL must not run for empty raw tagged_variant");
}

RUVIA_MODEL(throwing_initial_variant_alt,
    RUVIA_REQUIRED_FIELD(label, ruvia::string, RUVIA_INITIAL(throwing_variant_initial_provider())));

RUVIA_MODEL(plain_leaf_variant_alt,
    RUVIA_REQUIRED_FIELD(code, std::int32_t));

using throwing_initial_tagged_variant = ruvia::tagged_variant<
    "kind",
    ruvia::tagged_case<"first", throwing_initial_variant_alt>,
    ruvia::tagged_case<"second", plain_leaf_variant_alt>>;

RUVIA_MODEL(required_throwing_variant_host,
    RUVIA_REQUIRED_FIELD(payload, throwing_initial_tagged_variant));

static_assert(!std::is_nothrow_move_assignable_v<ruvia::array<ruvia::json_value>>);
static_assert(!std::is_nothrow_move_assignable_v<ruvia::array<ruvia::json_object>>);
static_assert(!std::is_nothrow_move_assignable_v<ruvia::boxed_array<ruvia::json_value>>);
static_assert(!std::is_nothrow_move_assignable_v<ruvia::map<ruvia::json_value>>);
static_assert(!std::is_nothrow_move_assignable_v<ruvia::map<ruvia::array<ruvia::json_value>>>);
static_assert(std::is_nothrow_move_assignable_v<ruvia::array<ruvia::string>>);
static_assert(std::is_nothrow_move_assignable_v<ruvia::boxed_array<ruvia::string>>);
static_assert(std::is_nothrow_move_assignable_v<ruvia::map<ruvia::string>>);
static_assert(!noexcept(std::declval<ruvia::map<ruvia::json_value>&>().erase("k")));
static_assert(!noexcept(std::declval<ruvia::map<ruvia::array<ruvia::json_value>>&>().erase("k")));
static_assert(noexcept(std::declval<ruvia::map<ruvia::string>&>().erase("k")));
static_assert(std::is_nothrow_default_constructible_v<required_throwing_variant_host>);
static_assert(std::is_nothrow_move_constructible_v<required_throwing_variant_host>);
static_assert(!std::is_nothrow_move_assignable_v<throwing_initial_tagged_variant>);

}  // namespace

TEST(Ruvia, nested_model_validators_skip_when_outer_parse_has_errors) {
    // Unknown field rejected before nested models skips applying child defaults; nested validators must not throw std::logic_error.
    const ruvia::model_parse_options strict{.reject_unknown_fields_ = true};
    for (const std::string_view body : {
             std::string_view{R"({"unknown":1,"count":1,"child":{"id":1}})"},
             std::string_view{R"({"unknown":1,"count":1,"items":[{"id":1}]})"},
             std::string_view{R"({"unknown":1,"count":1,"by_key":{"a":{"id":1}}})"},
         }) {
        const auto parsed = ruvia::parse_json<nested_default_validated_parent>(body, strict);
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code(), ruvia::model_parse_error::code_type::invalid_format);
    }

    // Sibling type error before nested models must likewise return model_parse_error instead of throwing std::logic_error.
    for (const std::string_view body : {
             std::string_view{R"({"count":"bad","child":{"id":1}})"},
             std::string_view{R"({"count":"bad","items":[{"id":1}]})"},
             std::string_view{R"({"count":"bad","by_key":{"a":{"id":1}}})"},
         }) {
        const auto parsed = ruvia::parse_json<nested_default_validated_parent>(body);
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().code(), ruvia::model_parse_error::code_type::invalid_format);
    }

    // Direct validate_model on a manually constructed model missing a non-nullable RUVIA_DEFAULT field must not throw.
    nested_default_validated_child manual;
    manual.set<"id">(5);
    ruvia::validator checks;
    EXPECT_NO_THROW(ruvia::validate_model(manual, checks));

    // Valid input applies default and executes nested RUVIA_MODEL_VALIDATE normally.
    const auto ok = ruvia::parse_json<nested_default_validated_parent>(R"({"count":1,"child":{"id":5}})");
    ASSERT_TRUE(ok.has_value());
    ASSERT_TRUE(ok.value().get<"child">().has_value());
    EXPECT_EQ(ok.value().get<"child">()->get<"limit">(), 10);

    const auto failed_rule = ruvia::parse_json<nested_default_validated_parent>(R"({"count":1,"child":{"id":25}})");
    ASSERT_FALSE(failed_rule.has_value());
    EXPECT_EQ(failed_rule.error().code(), ruvia::model_parse_error::code_type::validation_failed);
}

TEST(Ruvia, required_tagged_variant_field_skips_first_alternative_initial_when_empty) {
    throwing_variant_initial_calls = 0;
    required_throwing_variant_host host;
    EXPECT_FALSE(host.has_value<"payload">());
    required_throwing_variant_host moved(std::move(host));
    EXPECT_FALSE(moved.has_value<"payload">());
    EXPECT_EQ(throwing_variant_initial_calls, std::size_t{0});

    const auto malformed = ruvia::parse_json<required_throwing_variant_host>(R"({"payload":123})");
    ASSERT_FALSE(malformed.has_value());
    EXPECT_EQ(malformed.error().code(), ruvia::model_parse_error::code_type::invalid_format);
    EXPECT_EQ(throwing_variant_initial_calls, std::size_t{0});

    const auto valid = ruvia::parse_json<required_throwing_variant_host>(R"({"payload":{"kind":"second","code":42}})");
    ASSERT_TRUE(valid.has_value());
    ASSERT_TRUE(valid.value().get<"payload">().is<plain_leaf_variant_alt>());
    EXPECT_EQ(valid.value().get<"payload">().get<plain_leaf_variant_alt>().get<"code">(), 42);
    EXPECT_EQ(throwing_variant_initial_calls, std::size_t{0});
}

namespace {

enum class indexed_codec_mode : std::uint8_t {
    alpha,
    beta,
};

RUVIA_ENUM(indexed_codec_mode,
    RUVIA_ENUM_VALUE(indexed_codec_mode::alpha, "alpha"),
    RUVIA_ENUM_VALUE(indexed_codec_mode::beta, "be\"ta"));

RUVIA_MODEL(wide_single_pass_model,
    RUVIA_REQUIRED_FIELD(f0, std::int32_t),
    RUVIA_REQUIRED_FIELD(f1, bool),
    RUVIA_REQUIRED_FIELD(f2, ruvia::string),
    RUVIA_REQUIRED_FIELD_NAME("k\"3", f3, std::uint64_t, RUVIA_STRINGIFY_INT64),
    RUVIA_REQUIRED_FIELD(f4, ruvia::decimal),
    RUVIA_REQUIRED_FIELD(f5, ruvia::decimal, RUVIA_DECIMAL_NUMBER),
    RUVIA_REQUIRED_FIELD(f6, ruvia::bytes, RUVIA_BYTES_HEX),
    RUVIA_REQUIRED_FIELD(f7, ruvia::uuid),
    RUVIA_REQUIRED_FIELD_NAME("k\n8", f8, indexed_codec_mode),
    RUVIA_REQUIRED_FIELD(f9, ruvia::map<std::int32_t>),
    RUVIA_REQUIRED_FIELD(f10, ruvia::json_value),
    RUVIA_OPTIONAL_FIELD(f11, double, RUVIA_NULLABLE));

}  // namespace

TEST(Ruvia, single_pass_model_to_dynamic_json_indexes_wide_objects_maps_and_embedded_subtrees) {
    wide_single_pass_model source;
    std::vector<std::byte> raw_bytes{std::byte{0xDE}, std::byte{0xAD}, std::byte{0x01}};
    ruvia::map<std::int32_t> entries;
    for (int i = 0; i < 10; ++i) {
        entries.insert_or_assign("m" + std::to_string(i), i * 3);
    }
    entries.insert_or_assign("es\"c\tkey", 99);

    const std::string padded_embedded = " \n {\"inner\":[10,{\"\\u007a\":20}],\"w0\":0,\"w1\":1,\"w2\":2,\"w3\":3,\"w4\":4,\"w5\":5,\"w6\":6,\"w7\":7,\"w8\":8} \t ";
    source.set<"f0">(-42)
        .set<"f1">(true)
        .set<"f2">("plain and \"escaped\"\n雪")
        .set<"f3">(std::uint64_t{9007199254740993ULL})
        .set<"f4">(ruvia::decimal("123.4500"))
        .set<"f5">(ruvia::decimal("-0.0625"))
        .set<"f6">(std::move(raw_bytes))
        .set<"f7">(ruvia::uuid("550e8400-e29b-41d4-a716-446655440000"))
        .set<"f8">(indexed_codec_mode::beta)
        .set<"f9">(std::move(entries))
        .set<"f10">(ruvia::json_value::parse(padded_embedded).value())
        .set<"f11">(std::numeric_limits<double>::infinity());

    const ruvia::json_object object_token(source);
    const ruvia::json_value value_token(source);
    const std::string expected_wire = ruvia::to_json(source);
    EXPECT_EQ(object_token.view(), expected_wire);
    EXPECT_EQ(value_token.view(), expected_wire);

    EXPECT_EQ(object_token.get<std::int32_t>("f0").take_value(), -42);
    EXPECT_EQ(object_token.get<bool>("f1").take_value(), true);
    EXPECT_EQ(object_token.get<ruvia::string>("f2").take_value()->view(), "plain and \"escaped\"\n雪");
    EXPECT_EQ(object_token.get<ruvia::string>("k\"3").take_value()->view(), "9007199254740993");
    EXPECT_EQ(object_token.get<ruvia::decimal>("f4").take_value(), ruvia::decimal("123.45"));
    EXPECT_EQ(object_token.get<ruvia::decimal>("f5").take_value(), ruvia::decimal("-0.0625"));
    EXPECT_EQ(object_token.get<indexed_codec_mode>("k\n8").take_value(), indexed_codec_mode::beta);
    EXPECT_TRUE(value_token.visit_pointer("/f9/es\"c\tkey", [](const ruvia::json_value& hit) {
        EXPECT_EQ(hit.get<std::int32_t>(), 99);
    }));
    EXPECT_TRUE(value_token.visit_pointer("/f10/inner/1/z", [](const ruvia::json_value& hit) {
        EXPECT_EQ(hit.get<std::int32_t>(), 20);
    }));
    EXPECT_TRUE(value_token.visit_pointer("/f10/w8", [](const ruvia::json_value& hit) {
        EXPECT_EQ(hit.get<std::int32_t>(), 8);
    }));
    EXPECT_TRUE(value_token.visit_pointer("/f11", [](const ruvia::json_value& hit) {
        EXPECT_TRUE(hit.is_null());
    }));

    const auto roundtrip = ruvia::from_json<wide_single_pass_model>(object_token);
    ASSERT_TRUE(roundtrip.has_value());
    EXPECT_EQ(roundtrip->get<"f3">(), std::uint64_t{9007199254740993ULL});
    EXPECT_EQ(roundtrip->get<"f8">(), indexed_codec_mode::beta);
    EXPECT_EQ(roundtrip->get<"f9">().at("es\"c\tkey"), 99);
    EXPECT_TRUE(roundtrip->is_null<"f11">());

    // Embedded dynamic subtrees contribute to the combined max_json_depth budget.
    std::string deep_array(63, '[');
    deep_array.append("0");
    deep_array.append(63, ']');
    codec_dynamic deep_holder;
    deep_holder.set<"value">(ruvia::json_value::parse(deep_array).value());
    deep_holder.set<"object">(ruvia::json_object{});
    const ruvia::json_object at_limit(deep_holder);
    EXPECT_EQ(at_limit.view(), ruvia::to_json(deep_holder));

    std::string too_deep_array(64, '[');
    too_deep_array.append("0");
    too_deep_array.append(64, ']');
    deep_holder.set<"value">(ruvia::json_value::parse(too_deep_array).value());
    EXPECT_THROW((void)ruvia::json_object(deep_holder), std::length_error);
    EXPECT_THROW((void)ruvia::json_value(deep_holder), std::length_error);
}

TEST(Ruvia, dynamic_json_preserves_mixed_array_positions_and_duplicate_sorted_keys_across_ownership_changes) {
    constexpr std::string_view wire = R"({"value":[0,1,2,3,4,5,6,7,8,{"z":[[9],[10],11,12,13],"a":1,"b":2,"c":3,"d":4,"e":5,"f":6,"g":7,"h":8},11],"object":{"a":1,"b":2,"c":3,"d":4,"e":5,"f":6,"g":7,"h":8,"\u0068":9,"i":10}})";
    const auto source = ruvia::json_value::parse(wire).value();
    EXPECT_FALSE(ruvia::from_json<codec_dynamic>(source, {.max_array_elements_ = 17}));
    const auto model = ruvia::from_json<codec_dynamic>(source, {.max_array_elements_ = 18});
    ASSERT_TRUE(model);
    const ruvia::json_value rebuilt(*model);
    EXPECT_EQ(rebuilt.view(), wire);
    EXPECT_TRUE(rebuilt.visit_pointer("/value", [](const ruvia::json_value& value) {
        const auto copy = value.clone();
        EXPECT_TRUE(copy.visit_pointer("/8", [](const auto& hit) {
            EXPECT_EQ(hit.view(), "8");
        }));
        EXPECT_TRUE(copy.visit_pointer("/9/z/1/0", [](const auto& hit) {
            EXPECT_EQ(hit.view(), "10");
        }));
        EXPECT_TRUE(copy.visit_pointer("/9/z/3", [](const auto& hit) {
            EXPECT_EQ(hit.view(), "12");
        }));
        EXPECT_TRUE(copy.visit_pointer("/10", [](const auto& hit) {
            EXPECT_EQ(hit.view(), "11");
        }));
    }));
    EXPECT_TRUE(rebuilt.visit_pointer("/object", [](const ruvia::json_value& object) {
        EXPECT_EQ(object.get<int>("h").status(), ruvia::unique_lookup_status::repeated);
        EXPECT_EQ(object.get<int>("i").take_value(), 10);
    }));
}

TEST(Ruvia, indexed_from_json_handles_empty_tokens_tagged_variants_and_owned_subfield_cloning) {
    EXPECT_TRUE(ruvia::from_json<codec_empty>(ruvia::json_object{}).has_value());
    EXPECT_FALSE(ruvia::from_json<codec_empty>(ruvia::json_value{}).has_value());

    using tagged = ruvia::tagged_variant<"type", ruvia::tagged_case<"empty", codec_empty>, ruvia::tagged_case<"leaf", codec_leaf>>;
    const auto missing_disc = ruvia::from_json<tagged>(ruvia::json_object{});
    ASSERT_FALSE(missing_disc.has_value());
    ASSERT_EQ(missing_disc.error().issues().size(), 1U);
    EXPECT_EQ(missing_disc.error().issues()[0].field(), "type");
    EXPECT_EQ(missing_disc.error().issues()[0].code(), "required");

    const auto late_escaped = ruvia::json_object::parse(R"({"wire\"id":77,"text":"ok","ty\u0070e":"le\u0061f"})").value();
    const auto decoded_tagged = ruvia::from_json<tagged>(late_escaped, {.reject_unknown_fields_ = true});
    ASSERT_TRUE(decoded_tagged.has_value());
    ASSERT_TRUE(decoded_tagged->is<codec_leaf>());
    EXPECT_EQ(decoded_tagged->get<codec_leaf>().get<"id">(), std::uint64_t{77});
    const auto scanned = ruvia::parse_json<tagged>(late_escaped.view(), {.reject_unknown_fields_ = true});
    ASSERT_TRUE(scanned.has_value());
    EXPECT_EQ(*scanned, *decoded_tagged);

    const auto dup_disc = ruvia::json_object::parse(R"({"type":1,"wire\"id":77,"type":"leaf"})").value();
    const auto dup_err = ruvia::from_json<tagged>(dup_disc);
    ASSERT_FALSE(dup_err.has_value());
    ASSERT_EQ(dup_err.error().issues().size(), 1U);
    EXPECT_EQ(dup_err.error().issues()[0].field(), "type");
    EXPECT_EQ(dup_err.error().issues()[0].code(), "duplicate");

    codec_dynamic extracted_owned;
    {
        std::string transient = R"({"value":{"nested":[1,2,3]},"object":{"\u006b":"retained"}})";
        const auto borrowed_root = ruvia::json_object::parse(transient).value();
        const auto direct_child = borrowed_root.get<ruvia::json_object>("object").take_value();
        ASSERT_TRUE(direct_child.has_value());
        EXPECT_EQ(direct_child->view().data(), transient.data() + transient.find(R"({"\u006b")"));

        auto parsed_model = ruvia::from_json<codec_dynamic>(borrowed_root);
        ASSERT_TRUE(parsed_model.has_value());
        extracted_owned = std::move(*parsed_model);
        transient.assign(transient.size(), '!');
    }
    EXPECT_EQ(extracted_owned.get<"object">().get<ruvia::string>("k").take_value()->view(), "retained");
    EXPECT_TRUE(extracted_owned.get<"value">().visit_pointer("/nested/2", [](const ruvia::json_value& item) {
        EXPECT_EQ(item.get<int>(), 3);
    }));

    const auto array_holder = ruvia::json_object::parse(R"({"value":[1,2,3],"object":{}})").value();
    EXPECT_FALSE(ruvia::from_json<codec_dynamic>(array_holder, {.max_array_elements_ = 2}).has_value());
    EXPECT_TRUE(ruvia::from_json<codec_dynamic>(array_holder, {.max_array_elements_ = 3}).has_value());
}
