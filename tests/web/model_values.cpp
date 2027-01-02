#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/model_form.h"
#include "ruvia/model_json.h"

namespace {

RUVIA_MODEL(narrow_values, RUVIA_REQUIRED_FIELD(i8, std::int8_t), RUVIA_REQUIRED_FIELD(u8, std::uint8_t), RUVIA_REQUIRED_FIELD(i16, std::int16_t), RUVIA_REQUIRED_FIELD(u16, std::uint16_t), RUVIA_REQUIRED_FIELD(real, double));
RUVIA_MODEL(narrow_nullable, RUVIA_OPTIONAL_FIELD(value, std::uint8_t, RUVIA_NULLABLE));
RUVIA_MODEL(wide_values, RUVIA_OPTIONAL_FIELD(i32, std::int32_t), RUVIA_OPTIONAL_FIELD(u32, std::uint32_t), RUVIA_OPTIONAL_FIELD(i64, std::int64_t), RUVIA_OPTIONAL_FIELD(u64, std::uint64_t));
RUVIA_MODEL(floating_nullable, RUVIA_OPTIONAL_FIELD(single, float, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(real, double, RUVIA_NULLABLE));
RUVIA_MODEL(wrapped_scalars, RUVIA_OPTIONAL_FIELD(count, std::uint32_t), RUVIA_OPTIONAL_FIELD(ratio, double), RUVIA_OPTIONAL_FIELD(enabled, bool), RUVIA_OPTIONAL_FIELD(delta, std::int64_t));
RUVIA_MODEL(binary_model, RUVIA_REQUIRED_FIELD(bytes, std::vector<std::byte>), RUVIA_OPTIONAL_FIELD(optional, std::vector<std::byte>, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(empty, std::vector<std::byte>, RUVIA_OMIT_EMPTY));
RUVIA_MODEL(binary_array_model, RUVIA_REQUIRED_FIELD(items, ruvia::model_array<std::vector<std::byte>>), RUVIA_REQUIRED_FIELD(boxed, ruvia::model_boxed_array<std::vector<std::byte>>));
RUVIA_MODEL(url_binary_model, RUVIA_REQUIRED_FIELD(value, std::vector<std::byte>, RUVIA_BYTES_BASE64URL));
RUVIA_MODEL(comparable_model, RUVIA_OPTIONAL_FIELD(number, std::int32_t, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(text, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(comparable_tree, RUVIA_REQUIRED_FIELD(value, std::int32_t), RUVIA_OPTIONAL_FIELD(items, ruvia::model_array<comparable_model>), RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<comparable_tree>));

using number_view = std::span<const int>;
using fixed_number_view = std::span<const int, 2>;
RUVIA_MODEL(number_views,
    ruvia::validated,
    RUVIA_REQUIRED_FIELD(pair, fixed_number_view),
    RUVIA_OPTIONAL_FIELD(data, number_view));

void validate(const number_views& m, ruvia::validator& v) {
    v.field<"data">(m).min(2, "too few").each([](auto& item) {
        item.min(0, "negative");
    });
}

template <typename source>
concept can_set_numbers = requires(number_views& item, source&& value) { item.set<"data">(std::forward<source>(value)); };
template <typename source>
concept can_set_pair = requires(number_views& item, source&& value) { item.set<"pair">(std::forward<source>(value)); };
template <ruvia::fixed_string field, typename source>
concept can_fallback_to = requires(const number_views& item, source&& value) { item.get_or<field>(std::forward<source>(value)); };
template <typename model>
concept can_ensure_numbers = requires(model& item) { item.template ensure<"data">(); };
template <typename source>
concept can_insert_number_view = requires(ruvia::model_array<number_view>& a, source&& v) { a.push_back(std::forward<source>(v)); } ||
    requires(ruvia::model_array<number_view>& a, source&& v) { a.emplace_back(std::forward<source>(v)); } ||
    requires(ruvia::model_array<number_view>& a, source&& v) { a.resize(2, std::forward<source>(v)); } ||
    requires(ruvia::model_boxed_array<number_view>& a, source&& v) { a.emplace_back(std::forward<source>(v)); } ||
    requires(ruvia::model_map<number_view>& m, source&& v) { m.insert_or_assign("a", std::forward<source>(v)); };

static_assert(can_set_numbers<std::vector<int>&> && can_set_numbers<const std::vector<int>&> && can_set_numbers<std::span<int>>);
static_assert(!can_set_numbers<std::vector<int>> && !can_set_numbers<const std::vector<int>> && !can_set_numbers<std::array<int, 2>>);
static_assert(can_set_pair<std::array<int, 2>&> && !can_set_pair<std::array<int, 2>> && !can_set_pair<std::vector<int>&>);
static_assert(can_fallback_to<"data", std::span<int>> && !can_fallback_to<"data", std::vector<int>> && !can_fallback_to<"data", std::array<int, 2>>);
static_assert(can_fallback_to<"pair", std::array<int, 2>&> && !can_fallback_to<"pair", std::vector<int>&>);
static_assert(!can_ensure_numbers<number_views>);
static_assert(!can_insert_number_view<std::vector<int>> && !can_insert_number_view<std::array<int, 2>>);

bool invalid_format(const auto& r) {
    return !r.has_value() && r.error().code() == ruvia::model_parse_error::code_type::invalid_format;
}

struct tracked_value final {
    int value_;
    static inline std::size_t alive_{0};
    explicit tracked_value(int v) noexcept :
        value_(v) {
        ++alive_;
    }
    tracked_value(const tracked_value&) = delete;
    tracked_value(tracked_value&& o) noexcept :
        value_(std::exchange(o.value_, -1)) {
        ++alive_;
    }
    tracked_value& operator=(tracked_value&&) = delete;
    ~tracked_value() {
        --alive_;
    }
};

std::size_t evaluations{0};
int evaluated_default() {
    return ++evaluations, 7;
}
int failing_default_value() {
    ++evaluations;
    throw std::runtime_error("default evaluation failed");
}
std::string owned_default_value() {
    return ++evaluations, std::string(128, 'd');
}
ruvia::json_value dynamic_null_default() {
    return ++evaluations, ruvia::json_value::parse("null").value();
}

RUVIA_MODEL(optional_default, ruvia::validated, RUVIA_OPTIONAL_FIELD(value, std::int32_t, RUVIA_DEFAULT_FN(evaluated_default)));

void validate(const optional_default& m, ruvia::validator& v) {
    v.field<"value">(m).min(5, "too small");
}
RUVIA_MODEL(nullable_default, RUVIA_OPTIONAL_FIELD(value, std::int32_t, RUVIA_NULLABLE, RUVIA_DEFAULT_FN(evaluated_default)));
RUVIA_MODEL(null_default, RUVIA_OPTIONAL_FIELD(value, std::int32_t, RUVIA_NULLABLE, RUVIA_DEFAULT_VALUE(nullptr)));
RUVIA_MODEL(nullable_dynamic_default, RUVIA_OPTIONAL_FIELD(value, ruvia::json_value, RUVIA_NULLABLE, RUVIA_DEFAULT_FN(dynamic_null_default)));
RUVIA_MODEL(nonnullable_dynamic_default, RUVIA_OPTIONAL_FIELD(value, ruvia::json_value, RUVIA_DEFAULT_FN(dynamic_null_default)));
RUVIA_MODEL(failing_default_model, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(value, std::int32_t, RUVIA_DEFAULT_FN(failing_default_value)));
RUVIA_MODEL(owned_default_model, RUVIA_OPTIONAL_FIELD(value, std::string, RUVIA_DEFAULT_FN(owned_default_value)));

RUVIA_MODEL(json_bag_request, RUVIA_OPTIONAL_FIELD(payload, ruvia::json_value, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(object, ruvia::json_object, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(items, ruvia::model_array<ruvia::json_value>));
RUVIA_MODEL(emission_options, RUVIA_OPTIONAL_FIELD_NAME("p\"lain", plain, std::string, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(omitted, std::string, RUVIA_NULLABLE, RUVIA_OMIT_EMPTY), RUVIA_OPTIONAL_FIELD(emitted, std::string, RUVIA_NULLABLE, RUVIA_EMIT_NULL), RUVIA_OPTIONAL_FIELD(trailing, std::string, RUVIA_NULLABLE, RUVIA_OMIT_EMPTY));

RUVIA_MODEL(required_value, RUVIA_REQUIRED_FIELD(value, std::string));
RUVIA_MODEL(optional_value, RUVIA_OPTIONAL_FIELD(value, std::string));
RUVIA_MODEL(required_nullable_value, RUVIA_REQUIRED_FIELD(value, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(optional_nullable_value, RUVIA_OPTIONAL_FIELD(value, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(default_value, ruvia::validated, RUVIA_OPTIONAL_FIELD(value, std::string, RUVIA_DEFAULT_VALUE("fallback")));

void validate(const default_value& m, ruvia::validator& v) {
    v.field<"value">(m).min_bytes(2, "too short");
}

RUVIA_MODEL(nullable_default_value, ruvia::validated, RUVIA_OPTIONAL_FIELD(value, std::string, RUVIA_NULLABLE, RUVIA_DEFAULT_VALUE("fallback")));

void validate(const nullable_default_value& m, ruvia::validator& v) {
    v.field<"value">(m).min_bytes(2, "too short");
}

RUVIA_MODEL(invalid_default_value, ruvia::validated, RUVIA_OPTIONAL_FIELD(value, std::uint32_t, RUVIA_DEFAULT_VALUE(3)));

void validate(const invalid_default_value& m, ruvia::validator& v) {
    v.field<"value">(m).min(5, "too small");
}
RUVIA_MODEL(named_value, RUVIA_OPTIONAL_FIELD_NAME("wire_value", value, std::string, RUVIA_NULLABLE, RUVIA_DEFAULT_VALUE("fallback")));
RUVIA_MODEL(patch_value, RUVIA_OPTIONAL_FIELD(enabled, bool), RUVIA_OPTIONAL_FIELD(remark, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(nested_values, RUVIA_REQUIRED_FIELD(children, ruvia::model_array<nullable_default_value>));
RUVIA_MODEL(nullable_kinds, RUVIA_REQUIRED_FIELD(flag, bool, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(number, std::uint32_t, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(child, required_value, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(items, ruvia::model_array<std::string>, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(boxes, ruvia::model_boxed_array<required_value>, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(payload, ruvia::json_value, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(object, ruvia::json_object, RUVIA_NULLABLE));
RUVIA_MODEL(dynamic_value, RUVIA_OPTIONAL_FIELD(value, ruvia::json_value));
RUVIA_MODEL(nullable_dynamic_value, RUVIA_OPTIONAL_FIELD(value, ruvia::json_value, RUVIA_NULLABLE));
RUVIA_MODEL(required_dynamic_value, RUVIA_REQUIRED_FIELD(value, ruvia::json_value));
RUVIA_MODEL(required_nullable_dynamic_value, RUVIA_REQUIRED_FIELD(value, ruvia::json_value, RUVIA_NULLABLE));
RUVIA_MODEL(dynamic_object, RUVIA_OPTIONAL_FIELD(value, ruvia::json_object));
RUVIA_MODEL(owned_values, RUVIA_OPTIONAL_FIELD(value, ruvia::json_value, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(object, ruvia::json_object, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(note, std::string, RUVIA_DEFAULT_VALUE("a default string long enough to allocate storage")));
RUVIA_MODEL(nullable_response, RUVIA_REQUIRED_FIELD(required, std::string, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(optional, std::string, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(dynamic, ruvia::json_value, RUVIA_NULLABLE));
RUVIA_MODEL(form_unrepresentable_values, RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>), RUVIA_OPTIONAL_FIELD(children, ruvia::model_array<required_value>), RUVIA_OPTIONAL_FIELD(boxed, ruvia::model_boxed_array<std::string>), RUVIA_OPTIONAL_FIELD(data, std::vector<std::byte>), RUVIA_OPTIONAL_FIELD(child, required_value), RUVIA_OPTIONAL_FIELD(note, std::string));

RUVIA_MODEL(resource_child, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>));
RUVIA_MODEL(resource_parent, RUVIA_REQUIRED_FIELD(title, std::string), RUVIA_OPTIONAL_FIELD(child, resource_child), RUVIA_OPTIONAL_FIELD(children, ruvia::model_array<resource_child>), RUVIA_OPTIONAL_FIELD(boxed, ruvia::model_boxed_array<resource_child>));
RUVIA_MODEL(resource_node, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<resource_node>));
RUVIA_MODEL(nested_patch, RUVIA_OPTIONAL_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(count, int));
RUVIA_MODEL(patch_target, RUVIA_OPTIONAL_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(count, std::uint8_t), RUVIA_OPTIONAL_FIELD(input, nested_patch));
RUVIA_MODEL(resource_dense_node, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(children, ruvia::model_array<resource_dense_node>));
RUVIA_MODEL(nullable_node, RUVIA_OPTIONAL_FIELD(children, ruvia::model_array<std::optional<nullable_node>>));
RUVIA_MODEL(resource_map_node, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(children, ruvia::model_map<resource_map_node>));
struct resource_variant_node;
using resource_branch = ruvia::tagged_variant<"kind", ruvia::tagged_case<"node", resource_variant_node>, ruvia::tagged_case<"leaf", resource_child>>;
RUVIA_MODEL(resource_variant_node, RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<resource_branch>));
RUVIA_MODEL(resource_text_sequences, RUVIA_OPTIONAL_FIELD(dense, ruvia::model_array<ruvia::model_boxed_array<std::string>>), RUVIA_OPTIONAL_FIELD(boxed, ruvia::model_boxed_array<std::string>));
RUVIA_MODEL(resource_json_node, RUVIA_OPTIONAL_FIELD(text, std::string), RUVIA_OPTIONAL_FIELD(tokens, ruvia::model_array<ruvia::json_object>), RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<resource_json_node>));

template <typename m>
concept model_offers_has_value = requires(const m& x) { x.template has_value<"optional">(); };
template <typename m>
concept model_offers_is_set = requires(const m& x) { x.template is_set<"optional">(); };
template <typename m>
concept form_parsable_model = requires { ruvia::parse_form<m>(""); };
static_assert(model_offers_has_value<nullable_response> && !model_offers_is_set<nullable_response>);
static_assert(!form_parsable_model<json_bag_request> && !form_parsable_model<dynamic_value> && !form_parsable_model<dynamic_object> && !form_parsable_model<resource_variant_node>);

using compact_tagged_union = ruvia::tagged_variant<"kind", ruvia::tagged_case<"a", resource_parent>, ruvia::tagged_case<"b", resource_node>>;
static_assert(!std::is_copy_constructible_v<resource_parent> && !std::is_move_assignable_v<ruvia::json_field_lookup<std::string>>);
static_assert(std::is_nothrow_move_constructible_v<ruvia::model_array<std::string>> && std::is_nothrow_move_assignable_v<ruvia::model_array<std::string>> && std::is_nothrow_move_constructible_v<ruvia::model_parse_error> && std::is_nothrow_move_assignable_v<ruvia::model_parse_error>);
static_assert(std::is_nothrow_move_constructible_v<ruvia::model_boxed_array<resource_node>> && !std::is_nothrow_move_assignable_v<ruvia::model_boxed_array<resource_node>> && std::is_nothrow_move_constructible_v<ruvia::model_map<resource_parent>> && !std::is_nothrow_move_assignable_v<ruvia::model_map<resource_parent>> && std::is_nothrow_move_constructible_v<resource_parent> && !std::is_nothrow_move_assignable_v<resource_parent> && std::is_nothrow_move_constructible_v<compact_tagged_union> && !std::is_nothrow_move_assignable_v<compact_tagged_union>);

template <typename c, typename arg>
concept offers_rvalue_assign = requires(c x, arg a) { std::move(x).assign(std::move(a)); };
template <typename c>
concept offers_rvalue_mutators = requires(c x) { std::move(x).reserve(1); } || requires(c x) { std::move(x).clear(); } || requires(c x) { std::move(x).resize(1); };
template <typename c>
concept offers_rvalue_items = requires(c x) { std::move(x).items(); };
template <typename e>
concept offers_lvalue_take_message = requires(e& x) { x.take_message(); };

template <typename model_type>
void check_presence_matrix(bool required, bool nullable_value) {
    for (auto in : {R"({"value":42})", R"({"value":false})", R"({"value":[]})", R"({"value":{}})", R"({"value":null,"value":"note"})", R"({"value":"note","value":null})", R"({"value":null,"value":null})", R"({"value":42,"value":"note"})", R"({"value":"note","va\u006cue":"again"})"}) {
        EXPECT_TRUE(invalid_format(ruvia::parse_json<model_type>(in))) << in;
    }
    for (const auto& [in, ok] : {std::pair{"{}", !required}, std::pair{R"({"value":null})", nullable_value}, std::pair{R"({"value":"note"})", true}}) {
        const auto res = ruvia::parse_json<model_type>(in);
        ASSERT_EQ(res.has_value(), ok) << in;
        if (!ok) {
            EXPECT_TRUE(res.error().code() == ruvia::model_parse_error::code_type::invalid_format && !res.error().issues().empty());
        }
    }
}

}  // namespace

TEST(Ruvia, decimal_scaling_bounds_and_exact_formatting) {
    constexpr auto u64_max = (std::numeric_limits<std::uint64_t>::max)();
    EXPECT_EQ(ruvia::decimal::from_scaled(-25, 1), ruvia::decimal("-2.5"));
    EXPECT_THROW((void)ruvia::decimal::from_scaled(1, 256), std::out_of_range);
    EXPECT_THROW((void)ruvia::decimal::from_scaled(1, -256), std::out_of_range);
    EXPECT_THROW((void)ruvia::decimal::from_scaled(u64_max), std::out_of_range);

    const auto zero_scaled = ruvia::decimal::try_from_scaled(0, 3).value();
    EXPECT_TRUE(ruvia::decimal::try_from_scaled(-25, 1)->to_string() == "-2.5" && !zero_scaled.is_negative() && zero_scaled.is_zero() && zero_scaled.scale() == 3U && zero_scaled.to_string() == "0.000");
    EXPECT_TRUE(ruvia::decimal::try_from_scaled((std::numeric_limits<std::int64_t>::max)(), 2)->to_string() == "92233720368547758.07" && ruvia::decimal::try_from_scaled((std::numeric_limits<std::int64_t>::min)(), 2)->to_string() == "-92233720368547758.08");
    constexpr auto over_i64_max = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1ULL;
    EXPECT_FALSE(ruvia::decimal::try_from_scaled(1, -1).has_value() || ruvia::decimal::try_from_scaled(1, 29).has_value() || ruvia::decimal::try_from_scaled(over_i64_max, 0).has_value() || ruvia::decimal::try_from_scaled(u64_max, 0).has_value());

    for (const std::string_view text : {"0", "0.000", "-7", "12.3400", "-0.0000000000000000000000000001", "9999999999999999999999999999", "-9999999999999999999999999999"}) {
        const ruvia::decimal dec(text);
        std::string out = "amount=";
        dec.append_to(out);
        std::array<char, ruvia::decimal::max_text_size> buf{};
        const auto formatted = dec.format_to(buf);
        EXPECT_TRUE(dec.to_string() == text && out == std::string("amount=").append(text) && formatted.data() == buf.data() && formatted == text) << text;
    }
    EXPECT_EQ(ruvia::decimal("-0.00").to_string(), "0.00");
}

TEST(Ruvia, model_numeric_boundaries_syntax_overflow_and_nonfinite_emission) {
    narrow_values b;
    b.set<"i8">(-128).set<"u8">(255).set<"i16">(-32768).set<"u16">(65535).set<"real">(1.0);
    EXPECT_TRUE(b.get<"i8">() == -128 && b.get<"u8">() == 255 && b.get<"i16">() == -32768 && b.get<"u16">() == 65535);
    EXPECT_THROW(b.set<"i8">(128), std::out_of_range);
    EXPECT_THROW(b.set<"u8">(-1), std::out_of_range);
    EXPECT_THROW(b.set<"i16">(32768), std::out_of_range);
    EXPECT_THROW(b.set<"u16">(65536), std::out_of_range);

    narrow_nullable narrow;
    EXPECT_EQ(narrow.get_or<"value">(std::uint8_t{99}), 99U);
    EXPECT_THROW((void)narrow.get_or<"value">(-1), std::out_of_range);
    EXPECT_THROW((void)narrow.get_or<"value">(256), std::out_of_range);
    EXPECT_EQ(narrow.try_get<"value">(), nullptr);
    narrow.set<"value">(7);
    EXPECT_EQ(narrow.get_or<"value">(std::uint8_t{99}), 7U);
    EXPECT_EQ(narrow.get_or<"value">(256), 7U);
    const auto reject_narrow = [&](auto v) {
        EXPECT_THROW(narrow.set<"value">(v), std::out_of_range);
        EXPECT_TRUE(narrow.get<"value">() == 7 && !narrow.is_null<"value">() && narrow.is_present<"value">());
    };
    reject_narrow(-1);
    reject_narrow(256);
    reject_narrow(std::int32_t{-1});
    reject_narrow(std::uint64_t{256});
    auto parsed_null = ruvia::parse_json<narrow_nullable>(R"({"value":null})").value();
    EXPECT_THROW(parsed_null.set<"value">(std::int64_t{-1}), std::out_of_range);
    EXPECT_TRUE(parsed_null.is_present<"value">() && parsed_null.is_null<"value">());

    wide_values wide;
    wide.set<"i32">(7).set<"u32">(7).set<"i64">(7).set<"u64">(7);
    const auto orig = ruvia::to_json(wide);
    const auto reject_wide = [&]<ruvia::fixed_string field>(auto v) {
        EXPECT_THROW(wide.set<field>(v), std::out_of_range);
        EXPECT_EQ(ruvia::to_json(wide), orig);
    };
    reject_wide.template operator()<"i32">(std::int64_t{2147483648});
    reject_wide.template operator()<"i32">(std::int64_t{-2147483649});
    reject_wide.template operator()<"i32">(std::uint64_t{4294967296});
    reject_wide.template operator()<"u32">(-1);
    reject_wide.template operator()<"u32">(std::uint64_t{4294967296});
    reject_wide.template operator()<"u32">(std::int64_t{-1});
    reject_wide.template operator()<"i64">((std::numeric_limits<std::uint64_t>::max)());
    reject_wide.template operator()<"u64">(-1);
    reject_wide.template operator()<"u64">(std::int64_t{-1});

    auto flt = ruvia::parse_json<floating_nullable>(R"({"single":7,"real":9})").value(), flt_null = ruvia::parse_json<floating_nullable>(R"({"single":null,"real":null})").value();
    const auto reject_flt = [&]<ruvia::fixed_string field>(auto v) {
        for (floating_nullable* m : {&flt, &flt_null}) {
            EXPECT_THROW(m->template set<field>(v), std::out_of_range);
        }
        EXPECT_TRUE(flt.get<"single">() == 7.0f && flt.get<"real">() == 9.0 && flt_null.is_null<"single">() && flt_null.is_null<"real">());
    };
    reject_flt.template operator()<"single">((std::numeric_limits<double>::max)());
    reject_flt.template operator()<"single">(-(std::numeric_limits<double>::max)());
    reject_flt.template operator()<"single">((std::numeric_limits<double>::min)());
    reject_flt.template operator()<"single">(-(std::numeric_limits<double>::min)());
    if constexpr ((std::numeric_limits<long double>::max)() > (std::numeric_limits<double>::max)()) {
        reject_flt.template operator()<"real">((std::numeric_limits<long double>::max)());
    }
    flt.set<"single">(static_cast<double>(std::numeric_limits<float>::denorm_min()));
    EXPECT_EQ(flt.get<"single">(), std::numeric_limits<float>::denorm_min());

    // JSON/form numeric parsing, RFC8259 strictness, nonfinite serialization, wrapped scalars.
    const auto json = ruvia::parse_json<narrow_values>(R"({"i8":-128,"u8":255,"i16":-32768,"u16":65535,"real":1.5})").value();
    const auto frac = ruvia::parse_json<narrow_values>(R"({"i8":1.5,"u8":2,"i16":3,"u16":4,"real":1})");
    EXPECT_TRUE(json.get<"i8">() == -128 && json.get<"u16">() == 65535 && json.get<"real">() == 1.5 && !frac.has_value() && frac.error().issues().front().field() == "i8");
    EXPECT_TRUE(invalid_format(ruvia::parse_json<std::int8_t>("128")) && invalid_format(ruvia::parse_json<std::int8_t>("-129")) && invalid_format(ruvia::parse_json<std::uint8_t>("-1")) && invalid_format(ruvia::parse_json<std::uint8_t>("256")) && invalid_format(ruvia::parse_json<std::int16_t>("32768")) && invalid_format(ruvia::parse_json<std::int16_t>("-32769")) && invalid_format(ruvia::parse_json<std::uint16_t>("65536")) && invalid_format(ruvia::parse_json<std::uint16_t>("-1")));
    const auto form_ok = ruvia::parse_form<narrow_values>("i8=-128&u8=255&i16=-32768&u16=65535&real=1.5").value();
    EXPECT_TRUE(invalid_format(ruvia::parse_form<narrow_values>("i8=128&u8=255&i16=-32768&u16=65535&real=1.5")) && form_ok.get<"i8">() == -128);

    const auto f_lz = ruvia::parse_form<floating_nullable>("real=001.5").value(), f_nd = ruvia::parse_form<floating_nullable>("real=-.5").value(), f_sz = ruvia::parse_form<floating_nullable>("real=-00.0e9999").value();
    const auto* sz = f_sz.try_get<"real">();
    EXPECT_TRUE(f_lz.get<"real">() == 1.5 && !ruvia::parse_json<double>("001.5").has_value() && f_nd.get<"real">() == -0.5 && !ruvia::parse_json<double>("-.5").has_value() && sz != nullptr && *sz == 0.0 && std::signbit(*sz));
    for (const std::string_view bad : {"1.", "1e-", "1.5x"}) {
        EXPECT_FALSE(ruvia::parse_form<floating_nullable>(std::string("real=").append(bad)).has_value() || ruvia::parse_json<double>(bad).has_value()) << bad;
    }

    floating_nullable nonfin;
    nonfin.set<"single">(std::numeric_limits<double>::infinity()).set<"real">(std::numeric_limits<double>::quiet_NaN());
    EXPECT_EQ(nonfin.get<"single">(), std::numeric_limits<float>::infinity());
    nonfin.set<"single">(-std::numeric_limits<double>::infinity());
    EXPECT_TRUE(nonfin.get<"single">() == -std::numeric_limits<float>::infinity() && std::isnan(nonfin.get<"real">()) && !nonfin.is_null<"single">() && !nonfin.is_null<"real">() && ruvia::to_json(nonfin) == R"({"single":null,"real":null})");

    const auto wrapped = ruvia::parse_json<wrapped_scalars>(R"({"count":36,"ratio":9.5,"enabled":true,"delta":-7})").value();
    const auto wform = ruvia::parse_form<wrapped_scalars>("count=41&ratio=2.5&enabled=true&delta=-9").value();
    EXPECT_TRUE(wrapped.get<"count">() == 36U && wrapped.get<"ratio">() == 9.5 && wrapped.get<"enabled">() == true && wrapped.get<"delta">() == -7 && wform.get<"count">() == 41U && wform.get<"ratio">() == 2.5 && ruvia::parse_json<wrapped_scalars>("{}").has_value() && invalid_format(ruvia::parse_json<wrapped_scalars>(R"({"count":"nan"})")) && invalid_format(ruvia::parse_json<wrapped_scalars>(R"({"count":null})")) && invalid_format(ruvia::parse_form<wrapped_scalars>("count=not-a-number")));
}

TEST(Ruvia, model_bytes_and_string_ownership_aliasing_and_json_encoding) {
    std::vector<std::byte> octets(256);
    for (std::size_t i = 0; i < octets.size(); ++i) {
        octets[i] = static_cast<std::byte>(i);
    }
    const auto encoded = ruvia::to_json(octets);
    const auto dec_octets = ruvia::parse_json<std::vector<std::byte>>(encoded).value();
    EXPECT_TRUE(encoded.starts_with('"') && encoded.ends_with('"') && encoded.find("AAECAwQF") != std::string::npos && encoded.find("/w==") != std::string::npos && std::ranges::equal(dec_octets, octets) && ruvia::parse_json<std::vector<std::byte>>(R"("")").value().empty() && ruvia::to_json(std::vector<std::byte>{}) == R"("")");

    const auto b64_1 = ruvia::parse_json<std::vector<std::byte>>(R"("Zg==")").value(), b64_2 = ruvia::parse_json<std::vector<std::byte>>(R"("Zm8=")").value(), b64_e = ruvia::parse_json<std::vector<std::byte>>(R"("\u005ag\u003d=")").value();
    EXPECT_TRUE(b64_1.front() == std::byte{0x66} && b64_2.back() == std::byte{0x6f} && b64_e.front() == std::byte{0x66});
    for (const auto bad : {R"("Zg")", R"("Zh==")", R"("Zm=9")", R"("Zm9v=")", R"("Zm-v")", R"("Zm_v")", R"("Zm9v\n")", R"("Zm9=")", R"("====")", R"("Zg==AAAA")", R"("AA== ")", "null", "[1]", "123"}) {
        EXPECT_TRUE(invalid_format(ruvia::parse_json<std::vector<std::byte>>(bad))) << bad;
    }
    EXPECT_EQ(ruvia::to_json(ruvia::parse_json<url_binary_model>(R"({"value":"-_8="})").value()), R"({"value":"-_8"})");
    for (const auto bad : {R"({"value":"+/8="})", R"({"value":"-_9="})", R"({"value":"-_8=="})"}) {
        EXPECT_TRUE(invalid_format(ruvia::parse_json<url_binary_model>(bad))) << bad;
    }

    auto nested = ruvia::parse_json<binary_array_model>(R"({"items":["AQI=",""],"boxed":["/w==","","+w=="]})").value();
    const auto form = ruvia::to_form(nested);
    EXPECT_EQ(form, "items=AQI%3D&items=&boxed=%2Fw%3D%3D&boxed=&boxed=%2Bw%3D%3D");
    const auto restored = ruvia::parse_form<binary_array_model>(form);
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(*restored, nested);
    EXPECT_FALSE(ruvia::parse_form<binary_array_model>(form, {.limits_ = {.max_array_elements_ = 4}}).has_value());
    auto bm = ruvia::parse_json<binary_model>(R"({"bytes":"AQI=","optional":null,"empty":""})").value();
    EXPECT_TRUE(nested.get<"items">()[0].size() == 2U && nested.get<"boxed">().front().front() == std::byte{255} && ruvia::to_json(bm) == R"({"bytes":"AQI=","optional":null})" && invalid_format(ruvia::parse_json<ruvia::model_array<std::vector<std::byte>>>(R"(["AQIDBA==","Zh=="])")));
    bm.set<"bytes">(std::vector<std::byte>(128, std::byte{7}));
    bm.ensure<"bytes">().erase(bm.ensure<"bytes">().begin());
    EXPECT_EQ(bm.get<"bytes">().size(), 127U);
}

TEST(Ruvia, model_span_fields_preserve_presence_and_borrowed_elements_across_copy_and_take) {
    std::array pair{3, 4};
    const std::array other{3, 4};
    const std::vector<int> numbers{-1};
    number_views source;
    EXPECT_EQ(source.try_get<"pair">(), nullptr);
    EXPECT_EQ(source.get_or<"pair">(pair).data(), pair.data());
    EXPECT_EQ(source.get_or<"data">(numbers).data(), numbers.data());
    EXPECT_THROW((void)source.get<"pair">(), std::logic_error);
    source.set<"pair">(pair).set<"data">(numbers);
    const auto checks = ruvia::validate_model(source);
    ASSERT_EQ(checks.issues().size(), 2U);
    EXPECT_EQ(checks.issues()[0].field(), "data");
    EXPECT_EQ(checks.issues()[1].field(), "data[0]");

    const auto projected = ruvia::project_fields_view<number_views>(source);
    EXPECT_EQ(projected.get<"pair">().data(), pair.data());
    EXPECT_EQ(projected.get<"data">().data(), numbers.data());
    auto copy = source.clone();
    copy.set<"pair">(other);
    EXPECT_EQ(copy, source);
    pair[1] = 7;
    EXPECT_EQ(ruvia::to_json(projected), R"({"pair":[3,7],"data":[-1]})");
    EXPECT_NE(copy, source);
    const auto taken = std::move(source).take<"pair">();
    EXPECT_EQ(taken.data(), pair.data());
    EXPECT_FALSE(source.has_value<"pair">());
    EXPECT_EQ(ruvia::to_json(taken), "[3,7]");
    ASSERT_TRUE(copy.has_value<"data">());
    EXPECT_EQ(copy.get<"data">().data(), numbers.data());

    ruvia::model_array<number_view> groups;
    groups.push_back(taken);
    groups.emplace_back(numbers);
    groups.resize(3, other);
    ruvia::model_map<ruvia::model_array<number_view>> by_name;
    by_name.insert_or_assign("group", std::move(groups));
    const auto borrowed = by_name.clone();
    EXPECT_EQ(borrowed.at("group").front().data(), pair.data());
    EXPECT_EQ(ruvia::to_json(borrowed), R"({"group":[[3,7],[-1],[3,4]]})");
}

TEST(Ruvia, model_containers_lifecycle_ranges_bool_span_and_zero_copy_contracts) {
    static_assert(!offers_rvalue_mutators<ruvia::model_array<std::int32_t>> && !offers_rvalue_mutators<ruvia::model_boxed_array<std::int32_t>> && !offers_rvalue_items<ruvia::model_array<std::int32_t>> && !offers_rvalue_assign<ruvia::model_array<std::int32_t>, std::vector<std::int32_t>> && !offers_lvalue_take_message<ruvia::model_parse_error>);

    {
        ruvia::model_boxed_array<tracked_value> src, dst;
        static_assert(std::ranges::random_access_range<decltype(src)> && std::ranges::random_access_range<const decltype(src)>);
        EXPECT_EQ(std::ranges::distance(src), 0);
        for (int i : {1, 2, 3}) {
            src.emplace_back(i);
        }
        auto middle = src.end() - 2;
        EXPECT_EQ(std::as_const(src).end() - middle, 2);
        EXPECT_EQ(&middle[-1], &src.front());
        EXPECT_EQ(&*(1 + middle), &src.back());
        EXPECT_TRUE(tracked_value::alive_ == 3U && &*std::ranges::find(src, 2, &tracked_value::value_) == &src[1] && std::ranges::count_if(std::as_const(src), [](const auto& v) {
            return v.value_ % 2 != 0;
        }) == 2);
        dst.emplace_back(9);
        dst = std::move(src);
        EXPECT_TRUE(src.empty() && dst.size() == 3U && tracked_value::alive_ == 3U);
        dst.clear();
        EXPECT_EQ(tracked_value::alive_, 0U);
    }
    EXPECT_EQ(tracked_value::alive_, 0U);

    ruvia::model_array<bool> bools, bool_assigned;
    static_assert(std::same_as<std::ranges::range_reference_t<const ruvia::model_array<bool>>, const bool&>);
    static_assert(std::same_as<decltype(std::as_const(bools).end()), const bool*>);
    static_assert(std::same_as<decltype(bools[0]), bool&> && std::same_as<decltype(std::as_const(bools)[0]), const bool&> && std::same_as<decltype(bools.front()), bool&> && std::same_as<decltype(bools.back()), bool&> && std::same_as<decltype(std::as_const(bools).items()), std::span<const bool>>);
    for (int i = 0; i < 17; ++i) {
        bools.push_back((i % 2) == 0);
    }
    bools[0] = false;
    const auto* bool_storage = std::as_const(bools).items().data();
    ruvia::model_array<bool> bool_moved(std::move(bools));
    bool_assigned.push_back(true);
    bool_assigned = std::move(bool_moved);
    EXPECT_TRUE(bools.empty() && std::as_const(bool_assigned).items().data() == bool_storage);
    bool_assigned.resize(20, true);
    bool_assigned.assign(std::vector<bool>{true, false, true});
    auto parsed_bools = ruvia::parse_json<ruvia::model_array<bool>>("[true,false]");
    ASSERT_TRUE(parsed_bools);
    EXPECT_TRUE(ruvia::to_json(bool_assigned) == "[true,false,true]" && std::move(*parsed_bools).take_items() == (std::vector<bool>{true, false}) && parsed_bools->empty());

    auto boxed = ruvia::parse_json<ruvia::model_boxed_array<bool>>("[true,false]");
    ASSERT_TRUE(boxed);
    auto copy = boxed->clone();
    copy.front() = false;
    EXPECT_EQ(ruvia::to_json(*boxed), "[true,false]");
    EXPECT_EQ(ruvia::to_json(copy), "[false,false]");
    boxed->clear();
    EXPECT_TRUE(boxed->empty());

    const auto check_scalar_move = []<typename seq_type>() {
        seq_type a, b;
        for (int i = 0; i < 64; ++i) {
            a.push_back(i);
        }
        b.push_back(-1);
        b = std::move(a);
        EXPECT_TRUE(a.empty() && b.size() == 64U && b[63] == 63);
    };
    check_scalar_move.template operator()<ruvia::model_array<std::int32_t>>();
    check_scalar_move.template operator()<ruvia::model_boxed_array<std::int32_t>>();

    std::vector<std::int32_t> init_v{10, 20}, repl_v{30, 40, 50};
    const auto *init_ptr = init_v.data(), *repl_ptr = repl_v.data();
    ruvia::model_array<std::int32_t> arr(std::move(init_v));
    EXPECT_EQ(arr.items().data(), init_ptr);
    arr.assign(std::move(repl_v));
    EXPECT_TRUE(arr.items().data() == repl_ptr && std::move(arr).take_items().front() == 30);

    auto err = ruvia::parse_json<narrow_values>("{invalid").error();
    const std::string expected_msg(err.message());
    EXPECT_TRUE(!expected_msg.empty() && std::move(err).take_message() == expected_msg);

    // Model equality across presence, null, values, nested arrays, and recursive boxed trees.
    comparable_model c1, c2;
    c2.set<"number">(7);
    EXPECT_TRUE(c1 != c2 && ruvia::parse_json<comparable_model>(R"({"number":7})").value() == c2);
    c1.set<"number">(nullptr);
    EXPECT_NE(c1, comparable_model{});
    c2.set<"number">(nullptr);
    EXPECT_EQ(c1, c2);

    constexpr auto tree_json = R"({"value":1,"items":[{"text":"a"},{"text":"b"}],"children":[{"value":2,"children":[{"value":3}]}]})";
    const auto t1 = ruvia::parse_json<comparable_tree>(tree_json).value();
    auto t2 = ruvia::parse_json<comparable_tree>(tree_json).value();
    EXPECT_EQ(t1, t2);
    t2.ensure<"items">()[0].set<"text">("b");
    EXPECT_NE(t1, t2);
    t2.ensure<"items">()[0].set<"text">("a");
    t2.ensure<"children">().front().ensure<"children">().front().set<"value">(4);
    EXPECT_NE(t1, t2);
}

TEST(Ruvia, model_defaults_evaluation_lifecycle_nullability_and_exception_unwinding) {
    evaluations = 0;
    optional_default constructed;
    EXPECT_TRUE(ruvia::validate_model(constructed).ok());
    EXPECT_EQ(evaluations, 0U);
    EXPECT_EQ(constructed.try_get<"value">(), nullptr);
    const auto od_j = ruvia::parse_json<optional_default>(R"({"value":9})").value(), od_f = ruvia::parse_form<optional_default>("value=9").value();
    EXPECT_TRUE(constructed.try_get<"value">() == nullptr && od_j.get<"value">() == 9 && ruvia::parse_json<nullable_default>(R"({"value":null})").value().is_null<"value">() && ruvia::parse_json<optional_default>(R"({"value":3})").error().code() == ruvia::model_parse_error::code_type::validation_failed && od_f.get<"value">() == 9 && invalid_format(ruvia::parse_form<optional_default>("value=wrong")) && invalid_format(ruvia::parse_form<optional_default>("value=8&value=9")));
    for (auto bad : {R"({"value":null})", R"({"value":"wrong"})", R"({"value":8,"value":9})", R"({"value":)"}) {
        EXPECT_TRUE(invalid_format(ruvia::parse_json<optional_default>(bad))) << bad;
    }
    EXPECT_EQ(evaluations, 0U);

    auto absent = ruvia::parse_json<optional_default>("{}").value();
    EXPECT_TRUE(evaluations == 1U && !absent.is_present<"value">() && absent.get<"value">() == 7);
    optional_default moved(std::move(absent)), assigned;
    assigned = std::move(moved);
    assigned.reset<"value">();
    const auto form_absent = ruvia::parse_form<optional_default>("").value();
    EXPECT_TRUE(assigned.try_get<"value">() == nullptr && !form_absent.is_present<"value">() && form_absent.get<"value">() == 7 && evaluations == 2U);

    evaluations = 0;
    const std::string prefix = "{\"name\":\"" + std::string(128, 'n') + "\"";
    const auto f_sup = ruvia::parse_json<failing_default_model>(prefix + ",\"value\":9}").value();
    EXPECT_TRUE(f_sup.get<"value">() == 9 && evaluations == 0U);
    EXPECT_THROW((void)ruvia::parse_json<failing_default_model>(prefix + "}"), std::runtime_error);
    EXPECT_EQ(evaluations, 1U);

    evaluations = 0;
    const auto nd_sup = ruvia::parse_json<null_default>(R"({"value":9})").value();
    const auto nnd_def = ruvia::parse_json<nonnullable_dynamic_default>("{}").value();
    EXPECT_TRUE(ruvia::parse_json<null_default>("{}").value().is_null<"value">() && nd_sup.get<"value">() == 9 && ruvia::parse_json<nullable_dynamic_default>("{}").value().is_null<"value">() && !ruvia::parse_json<nonnullable_dynamic_default>(R"({"value":1})").value().is_null<"value">() && !nnd_def.is_null<"value">() && nnd_def.get<"value">().is_null());
    EXPECT_EQ(evaluations, 2U);

    evaluations = 0;
    owned_default_model retained = ruvia::parse_json<owned_default_model>("{}").value();
    EXPECT_TRUE(evaluations == 1U && retained.get<"value">() == std::string(128, 'd') && !retained.is_present<"value">());
}

TEST(Ruvia, model_projection_emits_required_nullable_fields_for_missing_source_values) {
    const optional_value unset;
    EXPECT_EQ(ruvia::to_json(ruvia::project_fields<required_nullable_value>(unset)), R"({"value":null})");
    EXPECT_EQ(ruvia::to_json(ruvia::project_as<required_nullable_value>(json_bag_request{})), R"({"value":null})");
}

TEST(Ruvia, model_presence_nullability_patch_form_and_256_state_emission) {
    check_presence_matrix<required_value>(true, false);
    check_presence_matrix<optional_value>(false, false);
    check_presence_matrix<required_nullable_value>(true, true);
    check_presence_matrix<optional_nullable_value>(false, true);
    const auto rn_null = ruvia::parse_json<required_nullable_value>(R"({"value":null})").value(), rn_note = ruvia::parse_json<required_nullable_value>(R"({"value":"note"})").value();
    EXPECT_TRUE(rn_null.try_get<"value">() == nullptr && rn_note.get<"value">() == "note");

    std::optional<std::string> remark(std::in_place, "original");
    auto apply = [&](std::string_view json) {
        if (const auto patch = ruvia::parse_json<patch_value>(json).value(); patch.is_present<"remark">()) {
            patch.is_null<"remark">() ? remark.reset() : (void)remark.emplace(patch.get<"remark">());
        }
    };
    apply("{}");
    EXPECT_EQ(remark, "original");
    apply(R"({"remark":null})");
    EXPECT_FALSE(remark.has_value());
    apply(R"({"remark":"replacement"})");
    EXPECT_EQ(remark, "replacement");
    apply(R"({"remark":""})");
    EXPECT_TRUE(remark && remark->empty() && invalid_format(ruvia::parse_json<patch_value>(R"({"enabled":null})")));

    const auto ndv_j = ruvia::parse_json<nullable_default_value>("{}").value();
    const auto dv_f = ruvia::parse_form<default_value>("").value();
    EXPECT_TRUE(ndv_j.get<"value">() == "fallback" && dv_f.get<"value">() == "fallback" && ruvia::parse_form<invalid_default_value>("").error().code() == ruvia::model_parse_error::code_type::validation_failed);

    auto absent = ruvia::parse_json<nullable_default_value>("{}").value(), present = ruvia::parse_json<nullable_default_value>(R"({"value":null})").value();
    EXPECT_TRUE(!absent.is_present<"value">() && present.is_present<"value">());
    absent.set<"value">("app");
    present.ensure<"value">().assign("repl");
    EXPECT_TRUE(absent.is_present<"value">() && present.is_present<"value">() && !present.is_null<"value">());
    present.reset<"value">();
    EXPECT_TRUE(!present.is_present<"value">() && !present.has_value<"value">());
    present.set<"value">(nullptr);
    nullable_default_value moved(std::move(present));
    EXPECT_TRUE(moved.is_present<"value">() && moved.is_null<"value">() && !present.is_present<"value">());

    const auto nested = ruvia::parse_json<nested_values>(R"({"children":[{},{"value":null},{"value":"note"}]})").value();
    const auto named_f = ruvia::parse_form<named_value>("wire_value=null").value();
    const auto tags_f = ruvia::parse_form<form_unrepresentable_values>("tags=a&tags=b&data=YQ%3D%3D").value();
    EXPECT_TRUE(ruvia::parse_json<named_value>(R"({"wire_value":null})").value().is_null<"value">() && named_f.get<"value">() == "null" && invalid_format(ruvia::parse_form<named_value>("wire_value=a&wire_value=b")) && !nested.get<"children">()[0].is_present<"value">() && nested.get<"children">()[1].is_null<"value">() && !nested.get<"children">()[2].is_null<"value">() && tags_f.get<"tags">().size() == 2U && tags_f.get<"data">().size() == 1U);
    const auto boxed = ruvia::parse_form<form_unrepresentable_values>("boxed=a&boxed=b%2Bc").value();
    ASSERT_EQ(boxed.get<"boxed">().size(), 2U);
    EXPECT_EQ(boxed.get<"boxed">()[0], "a");
    EXPECT_EQ(boxed.get<"boxed">()[1], "b+c");
    for (const auto body : {"children=a", "children=a&children=b", "boxed=a&boxed=%FF", "data=a", "child=a"}) {
        EXPECT_TRUE(invalid_format(ruvia::parse_form<form_unrepresentable_values>(body))) << body;
    }

    // 256-state Cartesian product covering all emission options & comma positions.
    constexpr std::string_view names[] = {R"("p\"lain")", R"("omitted")", R"("emitted")", R"("trailing")"};
    for (unsigned c = 0; c != 256; ++c) {
        emission_options v;
        const auto set_st = [&]<ruvia::fixed_string field>(unsigned st) {
            if (st == 1) {
                v.set<field>(nullptr);
            } else if (st == 2) {
                v.set<field>("");
            } else if (st == 3) {
                v.set<field>("\"\n");
            }
        };
        set_st.template operator()<"plain">(c & 3);
        set_st.template operator()<"omitted">((c >> 2) & 3);
        set_st.template operator()<"emitted">((c >> 4) & 3);
        set_st.template operator()<"trailing">((c >> 6) & 3);
        std::string exp("{");
        for (unsigned i = 0; i != 4; ++i) {
            const auto st = (c >> (i * 2)) & 3;
            if ((st == 0 && i != 2) || (st == 2 && (i == 1 || i == 3))) {
                continue;
            }
            if (exp.size() != 1) {
                exp.push_back(',');
            }
            exp.append(names[i]).append(":").append(st < 2 ? "null" : (st == 2 ? R"("")" : R"("\"\n")"));
        }
        EXPECT_EQ(ruvia::to_json(v), exp + '}');
    }
}

TEST(Ruvia, model_dynamic_fields_nullability_setters_and_owned_token_rebinding) {
    const auto bag = ruvia::parse_json<json_bag_request>(R"({"payload":[1,{"k":null}],"object":{"a":true},"items":[null,"x",{"z":2}]})").value();
    const auto nulls = ruvia::parse_json<nullable_kinds>(R"({"flag":null,"number":null,"child":null,"items":null,"boxes":null,"payload":null,"object":null})").value();
    EXPECT_TRUE(bag.get<"payload">().is_array() && bag.get<"object">().view() == R"({"a":true})" && bag.get<"items">()[2].get<int>("z").take_value() == 2 && nulls.is_null<"flag">() && nulls.is_null<"number">() && nulls.is_null<"child">() && nulls.is_null<"items">() && nulls.is_null<"boxes">() && nulls.is_null<"payload">() && nulls.is_null<"object">());
    const auto dyn_null = ruvia::parse_json<dynamic_value>(R"({"value":null})");
    EXPECT_TRUE(dyn_null.has_value() && !dyn_null->is_null<"value">() && dyn_null->get<"value">().is_null() && invalid_format(ruvia::parse_json<dynamic_object>(R"({"value":null})")) && invalid_format(ruvia::parse_json<dynamic_object>(R"({"value":[]})")) && ruvia::parse_json<dynamic_value>(R"({"value":{"nested":null}})").has_value());

    auto dyn = ruvia::parse_json<dynamic_value>(R"({"value":1})").value();
    auto null_tok = ruvia::json_value::parse("null").value();
    dyn.set<"value">(std::move(null_tok));
    EXPECT_TRUE(dyn.get<"value">().is_null() && dyn.get<"value">().view() == "null" && null_tok.is_null());
    dynamic_value empty_dyn;
    empty_dyn.set<"value">(ruvia::json_value::parse("null").value());
    EXPECT_EQ(ruvia::to_json(empty_dyn), R"({"value":null})");
    empty_dyn.reset<"value">();
    EXPECT_EQ(ruvia::to_json(empty_dyn), "{}");
    empty_dyn.set<"value">(ruvia::json_value::parse(R"({"nested":null})").value());
    EXPECT_EQ(ruvia::to_json(empty_dyn), R"({"value":{"nested":null}})");

    for (const auto input : {"{}", R"({"value":null})"}) {
        auto m = ruvia::parse_json<nullable_dynamic_value>(input).value();
        m.reset<"value">();
        EXPECT_TRUE(!m.is_null<"value">() && !m.is_present<"value">() && ruvia::to_json(m) == "{}");
        m.set<"value">(nullptr);
        EXPECT_TRUE(m.is_null<"value">() && m.is_present<"value">() && ruvia::to_json(m) == R"({"value":null})");
        m.set<"value">(ruvia::json_value::parse("[null,false,1]").value());
        EXPECT_EQ(ruvia::to_json(m), R"({"value":[null,false,1]})");
        m.set<"value">(ruvia::json_value::parse("null").value());
        EXPECT_TRUE(m.is_null<"value">() && m.is_present<"value">());
    }

    const auto parsed_req_null = ruvia::parse_json<required_dynamic_value>(R"({"value":null})");
    EXPECT_TRUE(invalid_format(ruvia::parse_json<required_dynamic_value>("{}")) && parsed_req_null.has_value() && parsed_req_null->get<"value">().is_null() && invalid_format(ruvia::parse_json<required_nullable_dynamic_value>("{}")));
    auto req_dyn = ruvia::parse_json<required_dynamic_value>(R"({"value":1})").value();
    req_dyn.set<"value">(ruvia::json_value::parse("null").value());
    EXPECT_EQ(ruvia::to_json(req_dyn), R"({"value":null})");
    req_dyn.set<"value">(ruvia::json_value::parse("false").value());
    EXPECT_EQ(ruvia::to_json(req_dyn), R"({"value":false})");

    required_nullable_dynamic_value req_null;
    const auto v_miss = ruvia::validate_model(req_null);
    req_null.set<"value">(nullptr);
    const auto v_ok = ruvia::validate_model(req_null);
    nullable_response resp;
    resp.set<"required">(nullptr).set<"optional">(nullptr).set<"dynamic">(ruvia::json_value::parse("null").value());
    EXPECT_TRUE(!v_miss.ok() && v_ok.ok() && ruvia::to_json(req_null) == R"({"value":null})" && ruvia::to_json(resp) == R"({"required":null,"optional":null,"dynamic":null})");
    resp.set_null<"optional">().reset<"optional">().set<"required">("note");
    EXPECT_EQ(ruvia::to_json(resp), R"({"required":"note","dynamic":null})");

    const std::string text(256, 'x'), prefix = "{\"value\":{\"text\":\"" + text + "\"},\"object\":{\"text\":\"" + text + "\"}";
    owned_values retained;
    {
        auto mutable_body = prefix + "}";
        auto parsed = ruvia::parse_json<owned_values>(mutable_body).value();
        mutable_body.assign(mutable_body.size(), '?');
        retained = std::move(parsed);
    }
    EXPECT_TRUE(retained.get<"value">().get<std::string>("text").take_value() == text && invalid_format(ruvia::parse_json<owned_values>(prefix + ",\"value\":null}")) && invalid_format(ruvia::parse_json<owned_values>(prefix + ",\"note\":42}")) && retained.get<"object">().get<std::string>("text").take_value() == text);
}

TEST(Ruvia, model_ownership_take_and_container_replacement_safety) {
    const std::string text(160, 'a'), jtext = R"({"value":17})";
    resource_parent target, moved_parent;
    {
        target.set<"title">(text);
        resource_child c1, c2;
        c1.set<"name">(text).ensure<"tags">().emplace_back(text);
        c2.set<"name">(text).ensure<"tags">().emplace_back(text);
        target.set<"child">(std::move(c1));
        const auto& borrowed = c2;
        target.ensure<"children">().emplace_back(borrowed);
        target.ensure<"boxed">().emplace_back(std::move(c2));
    }
    const char *title_ptr = target.get<"title">().data(), *child_ptr = target.get<"children">().front().get<"name">().data();
    moved_parent = std::move(target);
    EXPECT_TRUE(moved_parent.get<"title">().data() == title_ptr && moved_parent.get<"children">().front().get<"name">().data() == child_ptr && moved_parent.get<"child">().get<"tags">().front() == text && moved_parent.get<"boxed">().front().get<"name">() == text);

    // Parsing a sibling's text must make the fields independent before take().
    owned_values om;
    om.set<"note">(R"({"n":7})");
    om.ensure<"object">() = ruvia::json_object::parse(om.get<"note">()).value();
    const auto taken_obj = std::move(om).take<"object">();
    ASSERT_NE(taken_obj.view().data(), om.get<"note">().data());
    om.set<"note">(R"({"n":9})");
    om.ensure<"object">() = ruvia::json_object::parse(om.get<"note">()).value();
    const auto orig_addr = reinterpret_cast<std::uintptr_t>(om.get<"note">().data());
    const auto taken_note = std::move(om).take<"note">();
    ASSERT_NE(reinterpret_cast<std::uintptr_t>(om.get<"object">().view().data()), orig_addr);
    EXPECT_TRUE(taken_obj.get<int>("n").take_value() == 7 && taken_note == R"({"n":9})");
    EXPECT_THROW((void)std::move(om).take<"note">(), std::logic_error);
    om.set<"note">(R"({"n":1})");
    EXPECT_EQ(om.get<"object">().get<int>("n").take_value(), 9);

    const auto check_tail = []<typename seq_type>() {
        seq_type vals;
        vals.reserve(4);
        vals.emplace_back();
        vals.emplace_back().template set<"text">(R"({"n":7})");
        auto& toks = vals.front().template ensure<"tokens">();
        toks.emplace_back() = ruvia::json_object::parse(vals.back().template get<"text">()).value();
        vals.push_back(std::move(vals.back()));
        EXPECT_EQ(toks.front().template get<int>("n").take_value(), 7);
        toks.emplace_back() = ruvia::json_object::parse(vals.back().template get<"text">()).value();
        vals.resize(1);
        vals.emplace_back().template set<"text">(R"({"n":9})");
        EXPECT_EQ(toks.back().template get<int>("n").take_value(), 7);
    };
    check_tail.template operator()<ruvia::model_array<resource_json_node>>();
    check_tail.template operator()<ruvia::model_boxed_array<resource_json_node>>();

    ruvia::model_array<ruvia::json_value> jarr;
    jarr.reserve(3);
    jarr.resize(2);
    jarr.back() = ruvia::json_value::parse(R"({"\u005b23]":1})").value();
    ASSERT_TRUE(jarr.back().for_each_field([&](std::string_view name, const auto&) {
        jarr.front() = ruvia::json_value::parse(name).value();
        return true;
    }));
    jarr.push_back(std::move(jarr.back()));
    EXPECT_TRUE(jarr.front().view() == "[23]" && jarr.back().get<int>("[23]").take_value() == 1);

    ruvia::model_array<resource_json_node> grow_arr;
    grow_arr.resize(2);
    grow_arr.back().set<"text">(R"({"n":7})");
    grow_arr.front().ensure<"tokens">().emplace_back() = ruvia::json_object::parse(grow_arr.back().get<"text">()).value();
    grow_arr.resize(grow_arr.capacity() + 1, grow_arr.front());
    EXPECT_EQ(grow_arr.back().get<"tokens">().front().get<int>("n").take_value(), 7);
    grow_arr.front().ensure<"tokens">().back() = ruvia::json_object::parse(grow_arr[1].get<"text">()).value();
    grow_arr.resize(1, grow_arr[1]);
    grow_arr.emplace_back().set<"text">(R"({"n":9})");
    EXPECT_EQ(grow_arr.front().get<"tokens">().back().get<int>("n").take_value(), 7);

    ruvia::model_array<std::string> self_fill;
    self_fill.emplace_back(text);
    const auto fill_n = self_fill.capacity() + 8;
    self_fill.resize(fill_n, self_fill.front());
    EXPECT_TRUE(self_fill.size() == fill_n && self_fill.back() == text);

    // Replacing a destination must not invalidate tokens parsed from its old contents.
    const auto parse_child = [](resource_json_node& node, std::string_view in) {
        node.ensure<"children">().emplace_back().ensure<"tokens">().emplace_back() = ruvia::json_object::parse(in).value();
        return reinterpret_cast<std::uintptr_t>(in.data());
    };
    const auto check_owned = [&](const resource_json_node& node, std::uintptr_t orig) {
        const auto& tok = node.get<"children">().front().get<"tokens">().front();
        EXPECT_TRUE(reinterpret_cast<std::uintptr_t>(tok.view().data()) != orig && tok.view() == jtext);
    };
    const auto check_seq_replace = [&]<typename seq>() {
        seq dst_s, src_s;
        dst_s.emplace_back().template set<"text">(jtext);
        const auto orig = parse_child(src_s.emplace_back(), dst_s.front().template get<"text">());
        dst_s = std::move(src_s);
        check_owned(dst_s.front(), orig);
    };
    check_seq_replace.template operator()<ruvia::model_array<resource_json_node>>();
    check_seq_replace.template operator()<ruvia::model_boxed_array<resource_json_node>>();

    ruvia::model_array<resource_json_node> vec_target;
    vec_target.emplace_back().set<"text">(jtext);
    std::vector<resource_json_node> native(1);
    const auto orig_v = parse_child(native.front(), vec_target.front().get<"text">());
    const auto* native_ptr = native.data();
    vec_target.assign(std::move(native));
    EXPECT_EQ(vec_target.items().data(), native_ptr);
    check_owned(vec_target.front(), orig_v);

    ruvia::model_map<resource_json_node> m_dst, m_src;
    m_dst.insert_or_assign(jtext);
    const auto orig_k = parse_child(m_src.insert_or_assign("new"), m_dst.begin()->key_.view());
    m_dst = std::move(m_src);
    check_owned(m_dst.at("new"), orig_k);

    resource_json_node n_dst, n_src;
    n_dst.set<"text">(jtext);
    const auto orig_f = parse_child(n_src, n_dst.get<"text">());
    n_dst = std::move(n_src);
    check_owned(n_dst, orig_f);

    using choice = ruvia::tagged_variant<"kind", ruvia::tagged_case<"text", resource_child>, ruvia::tagged_case<"json", resource_json_node>>;
    choice ch1, ch2;
    ch1.get<resource_child>().set<"name">(jtext);
    const auto orig_c = parse_child(ch2.emplace<resource_json_node>(), ch1.get<resource_child>().get<"name">());
    ch1 = std::move(ch2);
    check_owned(ch1.get<resource_json_node>(), orig_c);
}

TEST(Ruvia, model_collection_conversions_reject_narrowing_before_mutation) {
    ruvia::model_array<std::uint8_t> bytes;
    bytes.push_back(255);
    EXPECT_THROW(bytes.push_back(-1), std::out_of_range);
    EXPECT_THROW(bytes.resize(2, 256), std::out_of_range);
    EXPECT_THROW(bytes.push_back(1.5), std::out_of_range);
    EXPECT_THROW(bytes.resize(2, -1.0), std::out_of_range);
    EXPECT_EQ(ruvia::to_json(bytes), "[255]");

    ruvia::model_array<std::optional<std::uint8_t>> values;
    values.push_back(std::optional<int>{});
    values.emplace_back(std::in_place, 7);
    EXPECT_THROW(values.emplace_back(std::in_place, 256), std::out_of_range);
    EXPECT_THROW(values.push_back(std::optional<int>{-1}), std::out_of_range);
    EXPECT_THROW(values.resize(3, 256), std::out_of_range);
    EXPECT_THROW(values.push_back(std::optional<double>{256.0}), std::out_of_range);
    EXPECT_THROW(values.emplace_back(std::in_place, std::numeric_limits<double>::quiet_NaN()), std::out_of_range);
    EXPECT_EQ(ruvia::to_json(values), "[null,7]");

    ruvia::model_boxed_array<std::int64_t> counts;
    counts.push_back(-0x1p63);
    EXPECT_THROW(counts.push_back(0x1p63), std::out_of_range);
    ASSERT_EQ(counts.size(), 1U);
    EXPECT_EQ(counts.front(), (std::numeric_limits<std::int64_t>::min)());

    ruvia::model_map<std::uint64_t> totals;
    totals.insert_or_assign("value", 42.0);
    EXPECT_THROW(totals.insert_or_assign("value", 0x1p64), std::out_of_range);
    EXPECT_EQ(totals.at("value"), 42U);

    ruvia::model_boxed_array<float> ratios;
    EXPECT_THROW(ratios.push_back((std::numeric_limits<double>::max)()), std::out_of_range);
    EXPECT_TRUE(ratios.empty());
}

TEST(Ruvia, model_nullable_array_resize_preserves_unused_aliased_fill) {
    ruvia::model_array<std::optional<ruvia::model_array<int>>> rows;
    rows.emplace_back().emplace().push_back(7);
    rows.emplace_back();
    rows.resize(2, std::move(*rows.front()));
    EXPECT_EQ(ruvia::to_json(rows), "[[7],null]");
    rows.resize(1, std::move(*rows.front()));
    EXPECT_EQ(ruvia::to_json(rows), "[[7]]");
    ruvia::model_array<int> fill;
    fill.push_back(9);
    rows.resize(3, std::move(fill));
    EXPECT_EQ(ruvia::to_json(rows), "[[7],[9],[9]]");
}

TEST(Ruvia, model_patch_preserves_aliased_targets_during_staging) {
    resource_node root;
    auto& child = root.set<"name">("parent").ensure<"children">().emplace_back().set<"name">("child");
    const auto original = root.clone();
    EXPECT_THROW(ruvia::apply_patch(child, std::move(root)), std::invalid_argument);
    ASSERT_EQ(root, original);
    ruvia::apply_patch(root, std::move(child));
    EXPECT_EQ(ruvia::to_json(root), R"({"name":"child","children":[{"name":"child"}]})");

    patch_target target;
    auto& input = target.set<"name">("old").ensure<"input">();
    input.set<"name">("new").set<"count">(256);
    const auto before = target.clone();
    EXPECT_THROW(ruvia::apply_patch(target, std::move(input)), std::out_of_range);
    EXPECT_EQ(target, before);
}

TEST(Ruvia, model_recursive_moves_promote_children_and_reject_owned_ancestors) {
    const std::string text(160, 'e'), second(160, 'b');
    resource_node root;
    root.set<"name">("parent").ensure<"children">().emplace_back().set<"name">(text).ensure<"children">().emplace_back().set<"name">("grandchild");
    root = std::move(root.ensure<"children">().front());
    root.set<"children">(std::move(root.ensure<"children">()));
    EXPECT_TRUE(root.get<"name">() == text && root.get<"children">().front().get<"name">() == "grandchild");

    resource_dense_node dense;
    auto& dch = dense.ensure<"children">();
    dch.emplace_back().ensure<"children">().emplace_back().set<"name">(text);
    dch = std::move(dch.front().ensure<"children">());
    EXPECT_TRUE(dch.size() == 1U && dch.front().get<"name">() == text);

    const auto check_ancestor = []<typename node_type>() {
        node_type r;
        r.template set<"name">("root");
        auto& ch = r.template ensure<"children">();
        auto& c = ch.emplace_back().template set<"name">("child");
        auto& gch = c.template ensure<"children">();
        auto& gc = gch.emplace_back().template set<"name">("grandchild");
        EXPECT_THROW(gc = std::move(r), std::invalid_argument);
        EXPECT_THROW(gch = std::move(ch), std::invalid_argument);
        EXPECT_THROW(c.template set<"children">(std::move(ch)), std::invalid_argument);
        EXPECT_THROW(gch.push_back(std::move(r)), std::invalid_argument);
        EXPECT_THROW(ch.emplace_back(std::move(r)), std::invalid_argument);
        EXPECT_TRUE(r.template get<"name">() == "root" && gch.front().template get<"name">() == "grandchild");
    };
    check_ancestor.template operator()<resource_node>();
    check_ancestor.template operator()<resource_dense_node>();

    nullable_node nullable;
    auto& child = nullable.ensure<"children">().emplace_back().emplace();
    auto& descendant = child.ensure<"children">().emplace_back().emplace();
    EXPECT_THROW(descendant = std::move(nullable), std::invalid_argument);
    auto& nested = child.ensure<"children">();
    EXPECT_THROW(nested.emplace_back(std::move(nullable)), std::invalid_argument);
    EXPECT_THROW(nested.emplace_back(std::in_place, std::move(nullable)), std::invalid_argument);
    EXPECT_THROW(nested.push_back(std::move(nullable)), std::invalid_argument);
    EXPECT_THROW(nested.resize(2, std::move(nullable)), std::invalid_argument);
    EXPECT_EQ(ruvia::to_json(nullable), R"({"children":[{"children":[{}]}]})");
    nullable_node sibling;
    sibling.ensure<"children">().emplace_back();
    nested.push_back(std::move(sibling));
    EXPECT_EQ(ruvia::to_json(nullable), R"({"children":[{"children":[{},{"children":[null]}]}]})");

    resource_map_node mroot;
    auto& mch = mroot.ensure<"children">();
    auto& mc = mch.insert_or_assign("child").set<"name">("promoted");
    auto& mgch = mc.ensure<"children">();
    mgch.insert_or_assign("keep").set<"name">("grandchild");
    EXPECT_THROW(mc = std::move(mroot), std::invalid_argument);
    EXPECT_THROW(mgch = std::move(mch), std::invalid_argument);
    EXPECT_THROW(mgch.insert_or_assign("keep", std::move(mroot)), std::invalid_argument);
    EXPECT_THROW(mgch.insert_or_assign("new", std::move(mroot)), std::invalid_argument);
    EXPECT_FALSE(mgch.contains("new"));
    mroot = std::move(mc);
    EXPECT_TRUE(mroot.get<"name">() == "promoted" && mroot.get<"children">().at("keep").get<"name">() == "grandchild");

    resource_branch broot;
    auto& bnode = broot.get<resource_variant_node>();
    auto& bch = bnode.ensure<"children">();
    resource_child leaf;
    leaf.set<"name">("leaf");
    auto& bc = bch.emplace_back(std::move(leaf));
    EXPECT_THROW(bc = std::move(broot), std::invalid_argument);
    EXPECT_THROW(bc.emplace<resource_variant_node>(std::move(bnode)), std::invalid_argument);
    EXPECT_THROW(bch.emplace_back(std::move(bnode)), std::invalid_argument);
    broot = std::move(bc);
    EXPECT_EQ(broot.get<resource_child>().get<"name">(), "leaf");

    std::vector<resource_dense_node> vec_nodes(1);
    auto& vch = vec_nodes.front().ensure<"children">();
    vch.emplace_back().set<"name">("keep");
    EXPECT_THROW(vch.assign(std::move(vec_nodes)), std::invalid_argument);
    EXPECT_EQ(vec_nodes.front().get<"children">().front().get<"name">(), "keep");

    resource_text_sequences seq;
    seq.ensure<"dense">().emplace_back().emplace_back(text);
    seq.ensure<"dense">().emplace_back().emplace_back(second);
    seq.set<"dense">(std::move(seq.ensure<"dense">()));
    seq.ensure<"boxed">().emplace_back(text);
    seq.ensure<"boxed">().emplace_back(second);
    seq.set<"boxed">(std::move(seq.ensure<"boxed">()));
    EXPECT_TRUE(seq.get<"dense">()[1].front() == second && seq.get<"boxed">()[1] == second);

    ruvia::model_array<std::string> arr;
    arr.emplace_back(text);
    while (arr.size() < arr.capacity()) {
        arr.emplace_back(second);
    }
    const char* orig_ptr = arr.front().data();
    arr.push_back(std::move(arr.front()));
    EXPECT_TRUE(arr.back().data() == orig_ptr && arr.front().empty());
}

TEST(Ruvia, model_map_ownership_order_exception_safety_and_readonly_keys) {
    ruvia::model_map<resource_json_node> m;
    m.reserve(4);
    m.insert_or_assign("reader");
    m.insert_or_assign("source").set<"text">(R"({"n":7})");
    auto& toks = m.at("reader").ensure<"tokens">();
    toks.emplace_back() = ruvia::json_object::parse(m.at("source").get<"text">()).value();
    m.insert_or_assign("target", std::move(m.at("source")));
    EXPECT_TRUE(toks.front().get<int>("n").take_value() == 7 && m.at("target").get<"text">() == R"({"n":7})");

    for (const int count : {3, 15}) {
        ruvia::model_map<ruvia::json_value> vals;
        for (int i = 0; i < count; ++i) {
            vals.insert_or_assign(std::to_string(100 + i));
        }
        vals.at("101") = ruvia::json_value::parse(vals.begin()->key_.view()).value();
        ASSERT_TRUE(vals.erase("100"));
        vals.at("102") = ruvia::json_value::parse(vals.at("101").view()).value();
        vals.insert_or_assign("101", ruvia::json_value::parse("42").value());
        EXPECT_TRUE(vals.at("102").get<int>() == 100 && vals.at("101").get<int>() == 42);
    }

    ruvia::model_map<resource_json_node> reloc;
    reloc.insert_or_assign("first");
    reloc.insert_or_assign(R"({"n":7})").set<"text">(R"({"n":8})");
    reloc.at("first").ensure<"tokens">().emplace_back() = ruvia::json_object::parse((reloc.begin() + 1)->key_.view()).value();
    reloc.reserve(64);
    auto& retained = reloc.at("first").ensure<"tokens">();
    EXPECT_EQ(retained.front().get<int>("n").take_value(), 7);
    retained.emplace_back() = ruvia::json_object::parse(reloc.at(R"({"n":7})").get<"text">()).value();
    ASSERT_TRUE(reloc.erase(R"({"n":7})"));
    EXPECT_EQ(reloc.at("first").get<"tokens">().back().get<int>("n").take_value(), 8);

    ruvia::model_array<double> floats;
    floats.emplace_back(std::int64_t{42});
    const std::string long_key(200, 'k');
    std::string mv(long_key);
    ruvia::model_map<std::string> self_map;
    EXPECT_TRUE(floats[0] == 42.0 && self_map.insert_or_assign(std::string_view(mv), std::move(mv)) == long_key && self_map.contains(long_key));

    using map_type = ruvia::model_map<int>;
    using key_type = decltype(std::declval<map_type&>().begin()->key_);
    static_assert(!std::is_move_constructible_v<key_type> && !std::is_move_assignable_v<key_type> && !std::is_move_constructible_v<map_type::entry_type> && !std::is_move_assignable_v<map_type::entry_type> && std::random_access_iterator<map_type::iterator>);

    map_type ordered;
    for (int i = 0; i < 48; ++i) {
        ordered.insert_or_assign(std::to_string(i), i);
    }
    for (int i = 1; i < 48; i += 2) {
        ASSERT_TRUE(ordered.erase(std::to_string(i)));
    }
    for (int i = 1; i < 48; i += 2) {
        ordered.insert_or_assign(std::to_string(i), i);
    }
    for (auto& [k, v] : ordered) {
        EXPECT_TRUE(ordered.contains(k.view()));
        v += 100;
    }
    const auto copy = ordered.clone();
    ordered.clear();
    int idx = 0;
    for (const auto& entry : copy) {
        const int exp = idx < 24 ? 2 * idx : 2 * (idx - 24) + 1;
        EXPECT_TRUE(entry.key_.view() == std::to_string(exp) && copy.at(entry.key_.view()) == exp + 100);
        ++idx;
    }
    EXPECT_EQ(idx, 48);

    struct throwing_item final {
        int value_;
        explicit throwing_item(int v) noexcept :
            value_(v) {}
        throwing_item(throwing_item&&) noexcept = default;
        throwing_item& operator=(throwing_item&& src) {
            if (this != &src) {
                if (src.value_ == 2) {
                    throw std::runtime_error("cannot shift item");
                }
                value_ = src.value_;
            }
            return *this;
        }
    };
    ruvia::model_map<throwing_item> guarded;
    for (int i = 0; i < 12; ++i) {
        guarded.insert_or_assign(std::to_string(i), i);
    }
    EXPECT_THROW(guarded.erase("0"), std::runtime_error);
    int pos = 0;
    for (const auto& entry : guarded) {
        EXPECT_TRUE(entry.key_.view() == std::to_string(pos++) && guarded.find(entry.key_.view()) == std::addressof(entry.value_));
    }
    ASSERT_TRUE(guarded.erase("2"));
    EXPECT_EQ(guarded.at("3").value_, 3);
}
