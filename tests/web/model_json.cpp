#include "ruvia/model_json.h"

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "ruvia/json_builder.h"
#include "ruvia/json_codec.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_form.h"
#include "ruvia/route_handler.h"
#include "ruvia/routes.h"
#include "ruvia/test_app.h"

namespace {

class json_builder_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto group = r.group("/json");
        group.post("/annotate", &json_builder_controller::annotate, ruvia::json_body<ruvia::json_object>{});
    }

private:
    ruvia::http_response annotate(ruvia::buffered_context&, const ruvia::json_object& body) {
        auto result = ruvia::mutable_json(body);
        result.set("accepted", true);
        return ruvia::response::json(result);
    }
};

RUVIA_MODEL(accessor_surface_request, RUVIA_OPTIONAL_FIELD(message, std::string));
RUVIA_MODEL(nested_model_item, RUVIA_REQUIRED_FIELD(id, std::uint32_t), RUVIA_OPTIONAL_FIELD(label, std::string));
RUVIA_MODEL(nested_model_envelope, RUVIA_REQUIRED_FIELD(primary, nested_model_item), RUVIA_REQUIRED_FIELD(items, ruvia::model_array<nested_model_item>), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>));

#define RUVIA_TEST_BOOL_FIELD(field) RUVIA_OPTIONAL_FIELD(field, bool)
RUVIA_MODEL(unlimited_field_count_response, RUVIA_TEST_BOOL_FIELD(f01), RUVIA_TEST_BOOL_FIELD(f02), RUVIA_TEST_BOOL_FIELD(f03), RUVIA_TEST_BOOL_FIELD(f04), RUVIA_TEST_BOOL_FIELD(f05), RUVIA_TEST_BOOL_FIELD(f06), RUVIA_TEST_BOOL_FIELD(f07), RUVIA_TEST_BOOL_FIELD(f08), RUVIA_TEST_BOOL_FIELD(f09), RUVIA_TEST_BOOL_FIELD(f10), RUVIA_TEST_BOOL_FIELD(f11), RUVIA_TEST_BOOL_FIELD(f12), RUVIA_TEST_BOOL_FIELD(f13), RUVIA_TEST_BOOL_FIELD(f14), RUVIA_TEST_BOOL_FIELD(f15), RUVIA_TEST_BOOL_FIELD(f16), RUVIA_TEST_BOOL_FIELD(f17), RUVIA_TEST_BOOL_FIELD(f18), RUVIA_TEST_BOOL_FIELD(f19), RUVIA_TEST_BOOL_FIELD(f20), RUVIA_TEST_BOOL_FIELD(f21), RUVIA_TEST_BOOL_FIELD(f22), RUVIA_TEST_BOOL_FIELD(f23), RUVIA_TEST_BOOL_FIELD(f24), RUVIA_TEST_BOOL_FIELD(f25), RUVIA_TEST_BOOL_FIELD(f26), RUVIA_TEST_BOOL_FIELD(f27), RUVIA_TEST_BOOL_FIELD(f28), RUVIA_TEST_BOOL_FIELD(f29), RUVIA_TEST_BOOL_FIELD(f30), RUVIA_TEST_BOOL_FIELD(f31), RUVIA_TEST_BOOL_FIELD(f32), RUVIA_TEST_BOOL_FIELD(f33), RUVIA_TEST_BOOL_FIELD(f34), RUVIA_TEST_BOOL_FIELD(f35), RUVIA_TEST_BOOL_FIELD(f36), RUVIA_TEST_BOOL_FIELD(f37), RUVIA_TEST_BOOL_FIELD(f38), RUVIA_TEST_BOOL_FIELD(f39), RUVIA_TEST_BOOL_FIELD(f40), RUVIA_TEST_BOOL_FIELD(f41), RUVIA_TEST_BOOL_FIELD(f42), RUVIA_TEST_BOOL_FIELD(f43), RUVIA_TEST_BOOL_FIELD(f44), RUVIA_TEST_BOOL_FIELD(f45), RUVIA_TEST_BOOL_FIELD(f46), RUVIA_TEST_BOOL_FIELD(f47), RUVIA_TEST_BOOL_FIELD(f48), RUVIA_TEST_BOOL_FIELD(f49), RUVIA_TEST_BOOL_FIELD(f50), RUVIA_TEST_BOOL_FIELD(f51), RUVIA_TEST_BOOL_FIELD(f52), RUVIA_TEST_BOOL_FIELD(f53), RUVIA_TEST_BOOL_FIELD(f54), RUVIA_TEST_BOOL_FIELD(f55), RUVIA_TEST_BOOL_FIELD(f56), RUVIA_TEST_BOOL_FIELD(f57), RUVIA_TEST_BOOL_FIELD(f58), RUVIA_TEST_BOOL_FIELD(f59), RUVIA_TEST_BOOL_FIELD(f60), RUVIA_TEST_BOOL_FIELD(f61), RUVIA_TEST_BOOL_FIELD(f62), RUVIA_TEST_BOOL_FIELD(f63), RUVIA_TEST_BOOL_FIELD(f64), RUVIA_TEST_BOOL_FIELD(f65));
#undef RUVIA_TEST_BOOL_FIELD

std::size_t default_evaluations = 0, predicate_evaluations = 0, nested_default_evaluations = 0, evaluations = 0, payload_evaluations = 0, throwing_variant_initial_calls = 0;
constexpr std::size_t initial_payload_size = 4096;

template <int val>
int counted_default() {
    ++default_evaluations;
    return val;
}
template <typename ret, auto fn>
ret counted_eval(std::size_t& counter) {
    ++counter;
    return fn();
}
std::string nested_default() {
    if (++nested_default_evaluations == 2) {
        throw std::runtime_error("array default failed");
    }
    return std::string(256, 'd');
}
int initial_number() {
    return ++evaluations, 7;
}
std::string_view initial_name() {
    return ++evaluations, "seed";
}
std::string initial_long_name() {
    return std::string(128, 'n');
}
int failing_initial() {
    ++evaluations;
    throw std::runtime_error("initial evaluation failed");
}
std::string initial_payload() {
    return ++payload_evaluations, std::string(initial_payload_size, 'p');
}
bool counted_predicate(const std::string& v) {
    return ++predicate_evaluations, v == "valid";
}
bool allocation_failing_predicate(const std::string&) {
    throw std::bad_alloc();
}
std::string throwing_variant_initial_provider() {
    ++throwing_variant_initial_calls;
    throw std::runtime_error("RUVIA_INITIAL must not run for empty raw tagged_variant");
}

RUVIA_MODEL(codec_escaped_keys, RUVIA_REQUIRED_FIELD_NAME("caf\xC3\xA9", accented, std::int32_t), RUVIA_REQUIRED_FIELD_NAME("tab\tkey", tabbed, std::int32_t), RUVIA_REQUIRED_FIELD_NAME("ctl\x1F", control, std::int32_t));
RUVIA_MODEL(codec_leaf, RUVIA_REQUIRED_FIELD_NAME("wire\"id", id, std::uint64_t), RUVIA_OPTIONAL_FIELD(text, std::string));
RUVIA_MODEL(coerced_item,
    RUVIA_REQUIRED_FIELD_NAME("wireId", id, std::uint64_t, RUVIA_ALIAS("legacy_id"), RUVIA_STRINGIFY_INT64),
    RUVIA_OPTIONAL_FIELD(enabled, bool, RUVIA_NULLABLE, RUVIA_EMIT_NULL),
    RUVIA_OPTIONAL_FIELD(label, std::string, RUVIA_OMIT_EMPTY));
RUVIA_MODEL(codec_node, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<codec_node>));
RUVIA_MODEL(nullable_node, RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<nullable_node>, RUVIA_NULLABLE));
RUVIA_MODEL(codec_envelope, RUVIA_REQUIRED_FIELD(single, codec_leaf), RUVIA_REQUIRED_FIELD(array, ruvia::model_array<codec_leaf>), RUVIA_REQUIRED_FIELD(boxed, ruvia::model_boxed_array<codec_leaf>), RUVIA_REQUIRED_FIELD(tree, codec_node));
RUVIA_MODEL(codec_presence, RUVIA_REQUIRED_FIELD(required, std::string), RUVIA_OPTIONAL_FIELD(nullable, std::string, RUVIA_NULLABLE), RUVIA_OPTIONAL_FIELD(defaulted, std::int32_t, RUVIA_DEFAULT_FN(counted_default<7>)), RUVIA_OPTIONAL_FIELD(emitted, std::string, RUVIA_NULLABLE, RUVIA_EMIT_NULL), RUVIA_OPTIONAL_FIELD(empty, std::string, RUVIA_OMIT_EMPTY));
RUVIA_MODEL(codec_rules, ruvia::validated, RUVIA_REQUIRED_FIELD(value, std::string));

void validate(const codec_rules& m, ruvia::validator& v) {
    v.field<"value">(m).custom(counted_predicate, "not valid");
}

RUVIA_MODEL(deferred_child,
    ruvia::validated,
    RUVIA_REQUIRED_FIELD(value, std::string),
    RUVIA_OPTIONAL_FIELD(limit, std::int32_t, RUVIA_NULLABLE, RUVIA_DEFAULT_FN(counted_default<7>)));

void validate(const deferred_child& m, ruvia::validator& v) {
    v.field<"value">(m).custom(counted_predicate, "not valid");
}
RUVIA_MODEL(deferred_root,
    RUVIA_REQUIRED_FIELD(child, deferred_child, RUVIA_ALIAS("legacy")),
    RUVIA_REQUIRED_FIELD(id, std::uint32_t),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>));
using deferred_choice = ruvia::tagged_variant<"kind", ruvia::tagged_case<"record", deferred_child>>;
RUVIA_MODEL(nullable_items,
    ruvia::validated,
    RUVIA_REQUIRED_FIELD(values, ruvia::model_array<std::optional<std::int32_t>>),
    RUVIA_OPTIONAL_FIELD(records, ruvia::model_array<std::optional<deferred_choice>>),
    RUVIA_OPTIONAL_FIELD(bytes, ruvia::model_array<std::optional<std::vector<std::byte>>>, RUVIA_BYTES_HEX));

void validate(const nullable_items& m, ruvia::validator& v) {
    v.field<"values">(m).each([](auto& item) {
        item.min(1, "positive");
    });
}
RUVIA_MODEL(raw_payload,
    RUVIA_REQUIRED_FIELD(payload, std::string, RUVIA_RAW_JSON),
    RUVIA_OPTIONAL_FIELD(other, std::string, RUVIA_RAW_JSON, RUVIA_NULLABLE));
RUVIA_MODEL(codec_throwing_rules, ruvia::validated, RUVIA_REQUIRED_FIELD(value, std::string));

void validate(const codec_throwing_rules& m, ruvia::validator& v) {
    v.field<"value">(m).custom(allocation_failing_predicate, "not a data error");
}
RUVIA_MODEL(codec_dynamic, RUVIA_REQUIRED_FIELD(value, ruvia::json_value), RUVIA_REQUIRED_FIELD(object, ruvia::json_object));
RUVIA_MODEL(dynamic_output, RUVIA_REQUIRED_FIELD(value, ruvia::json_value_view, RUVIA_NULLABLE), RUVIA_REQUIRED_FIELD(object, ruvia::json_object_view));
RUVIA_MODEL(nested_dynamic_output, RUVIA_REQUIRED_FIELD(children, ruvia::model_map<ruvia::model_array<dynamic_output>>));
RUVIA_MODEL(codec_dynamic_sequences, RUVIA_REQUIRED_FIELD(dense, ruvia::model_array<ruvia::json_value>), RUVIA_REQUIRED_FIELD(boxed, ruvia::model_boxed_array<ruvia::json_value>));
using dynamic_sequence_case = ruvia::tagged_variant<"type", ruvia::tagged_case<"items", codec_dynamic_sequences>>;
RUVIA_MODEL(codec_dynamic_dictionary, RUVIA_REQUIRED_FIELD(entries, ruvia::model_map<dynamic_sequence_case>));
RUVIA_MODEL(codec_empty);
RUVIA_MODEL(view_endpoint,
    RUVIA_REQUIRED_FIELD(name, ruvia::model_string_view),
    RUVIA_REQUIRED_FIELD(server, ruvia::model_string_view),
    RUVIA_OPTIONAL_FIELD(uuid, ruvia::model_string_view, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(comment, ruvia::model_string_view, RUVIA_OMIT_EMPTY));
RUVIA_MODEL(view_tree,
    RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<view_tree>),
    RUVIA_REQUIRED_FIELD(endpoints, ruvia::model_map<ruvia::model_array<view_endpoint>>));
using view_variant = ruvia::tagged_variant<"kind", ruvia::tagged_case<"plain", codec_empty>, ruvia::tagged_case<"tree", view_tree>>;

RUVIA_MODEL(span_form, RUVIA_REQUIRED_FIELD(tags, std::span<const std::string_view>));
RUVIA_MODEL(owned_span_fields, RUVIA_REQUIRED_FIELD(items, ruvia::model_array<nested_model_item>), RUVIA_REQUIRED_FIELD(tags, ruvia::model_array<std::string>));
RUVIA_MODEL(borrowed_span_fields, RUVIA_REQUIRED_FIELD(items, std::span<const nested_model_item>), RUVIA_REQUIRED_FIELD(tags, std::span<const std::string_view>));
RUVIA_MODEL(span_response,
    RUVIA_REQUIRED_FIELD(items, std::span<const nested_model_item>),
    RUVIA_REQUIRED_FIELD(names, std::span<const std::string>),
    RUVIA_OPTIONAL_FIELD(notes, std::span<const ruvia::model_string_view>, RUVIA_OMIT_EMPTY),
    RUVIA_OPTIONAL_FIELD(tokens, std::span<const ruvia::json_value_view>, RUVIA_NULLABLE));
using span_variant = ruvia::tagged_variant<"kind", ruvia::tagged_case<"plain", codec_empty>, ruvia::tagged_case<"data", span_response>>;

template <typename source>
concept can_set_view = requires(view_endpoint& item, source&& text) { item.set<"name">(std::forward<source>(text)); };

template <typename value>
concept accepts_input = requires { ruvia::parse_json<value>(""); } ||
    requires { ruvia::parse_form<value>(""); } ||
    requires(const ruvia::json_value& token) { ruvia::from_json<value>(token); } ||
    requires(const ruvia::json_value& token) { token.get<value>(); } ||
    requires(const ruvia::json_value& token) { token.get_coerced<value>(); } ||
    requires(const ruvia::json_object& object) { object.get<value>("name"); } ||
    requires(ruvia::context& c) { ruvia::read_json<value>(c); } ||
    requires(ruvia::context& c) { ruvia::read_form<value>(c); } ||
    requires { typename ruvia::json_body<value>; } ||
    ruvia::json_parsable<value>;

static_assert(can_set_view<std::string&> && can_set_view<const std::string&> && can_set_view<std::string_view>);
static_assert(!can_set_view<std::string> && !can_set_view<const std::string>);
static_assert(!std::constructible_from<ruvia::model_string_view, std::string&&>);
template <typename source>
concept can_emplace_view = requires(ruvia::model_array<ruvia::model_string_view>& items, source&& text) { items.emplace_back(std::forward<source>(text)); };
static_assert(can_emplace_view<std::string&> && !can_emplace_view<std::string>);
static_assert(ruvia::json_serializable<ruvia::model_string_view> && !accepts_input<ruvia::model_string_view>);
static_assert(ruvia::json_serializable<view_endpoint> && !accepts_input<view_endpoint>);
static_assert(ruvia::json_serializable<view_variant> && !accepts_input<view_variant>);
static_assert(!ruvia::valid_http_handler_return<view_variant> && !ruvia::valid_http_handler_return<ruvia::task<span_variant>>);
using projected_views = ruvia::model_projection<view_endpoint, ruvia::model_array<view_endpoint>>;
static_assert(ruvia::json_serializable<projected_views> && !ruvia::valid_http_handler_return<ruvia::task<projected_views>>);
static_assert(!ruvia::valid_http_handler_return<ruvia::model_projection<view_endpoint, view_endpoint>>);
using projected_span = ruvia::model_projection_view<nested_model_item, std::span<const nested_model_item>>;
static_assert(std::same_as<decltype(std::declval<projected_span>().source()), std::span<const nested_model_item>>);
static_assert(ruvia::valid_http_handler_return<codec_dynamic> && ruvia::valid_http_handler_return<ruvia::task<ruvia::json_object>>);
static_assert(!ruvia::valid_http_handler_return<const codec_dynamic&> && !ruvia::valid_http_handler_return<codec_dynamic&&>);
static_assert(!ruvia::valid_http_handler_return<ruvia::json_value&> && !ruvia::valid_http_handler_return<const ruvia::json_object&>);
static_assert(ruvia::json_serializable<ruvia::json_value_view> && !accepts_input<ruvia::json_value_view>);
static_assert(ruvia::json_serializable<ruvia::json_object_view> && !accepts_input<ruvia::json_object_view>);
static_assert(!ruvia::valid_http_handler_return<ruvia::json_value_view> && !ruvia::valid_http_handler_return<ruvia::task<ruvia::json_object_view>>);
static_assert(!ruvia::valid_http_handler_return<dynamic_output> && !ruvia::valid_http_handler_return<ruvia::task<nested_dynamic_output>>);
static_assert(ruvia::json_serializable<nested_dynamic_output> && !accepts_input<nested_dynamic_output>);
static_assert(!accepts_input<ruvia::model_boxed_array<view_endpoint>> && !accepts_input<ruvia::model_map<ruvia::model_string_view>>);
static_assert(!accepts_input<ruvia::model_boxed_array<const ruvia::model_string_view>>);
static_assert(!ruvia::model_input_field<ruvia::model_map<const ruvia::model_boxed_array<const view_endpoint>>>);
static_assert(!ruvia::model_field_type<std::span<int>> && !ruvia::model_field_type<std::span<const int* const>>);
static_assert(ruvia::model_field_type<std::string> && !ruvia::model_field_type<std::string_view>);
static_assert(ruvia::json_serializable<std::span<const std::string_view>> && !accepts_input<std::span<const std::string_view>>);
static_assert(ruvia::json_serializable<std::span<const int, 2>> && !accepts_input<std::span<const int, 2>>);
static_assert(ruvia::json_serializable<span_response> && !accepts_input<span_response> && !accepts_input<span_variant>);
static_assert(!accepts_input<ruvia::model_map<ruvia::model_boxed_array<std::span<const nested_model_item>>>>);
static_assert(ruvia::json_parsable<codec_node> && ruvia::json_parsable<dynamic_sequence_case>);
RUVIA_MODEL(codec_root_nested, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_REQUIRED_FIELD(values, ruvia::model_array<std::string>));
RUVIA_MODEL(codec_root_types, RUVIA_REQUIRED_FIELD(child, codec_root_nested), RUVIA_REQUIRED_FIELD(flag, bool));
RUVIA_MODEL(codec_array_default, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(value, std::string, RUVIA_DEFAULT_FN(nested_default)));

struct forward_branch;
RUVIA_MODEL(forward_root, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(branches, ruvia::model_array<forward_branch>));
RUVIA_MODEL(forward_branch, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(roots, ruvia::model_boxed_array<forward_root>));

RUVIA_MODEL(initial_model, RUVIA_REQUIRED_FIELD(required, std::int32_t), RUVIA_OPTIONAL_FIELD(number, std::int32_t, RUVIA_INITIAL_FN(initial_number)), RUVIA_OPTIONAL_FIELD(defaulted, std::int32_t, RUVIA_DEFAULT_VALUE(9)), RUVIA_OPTIONAL_FIELD(name, std::string, RUVIA_INITIAL_FN(initial_name)));
RUVIA_MODEL(failing_initial_model, RUVIA_OPTIONAL_FIELD(name, std::string, RUVIA_INITIAL_FN(initial_long_name)), RUVIA_OPTIONAL_FIELD(value, std::int32_t, RUVIA_INITIAL_FN(failing_initial)));
RUVIA_MODEL(required_initial_model, RUVIA_REQUIRED_FIELD(value, std::int32_t, RUVIA_INITIAL_FN(initial_number)));
RUVIA_MODEL(null_initial_model, RUVIA_OPTIONAL_FIELD(value, std::string, RUVIA_NULLABLE, RUVIA_INITIAL_VALUE(nullptr)));
RUVIA_MODEL(nested_initial_model, RUVIA_OPTIONAL_FIELD(child, initial_model), RUVIA_OPTIONAL_FIELD(children, ruvia::model_array<initial_model>));
RUVIA_MODEL(counted_lifecycle, RUVIA_OPTIONAL_FIELD(seeded, std::int32_t, RUVIA_INITIAL_FN(initial_number)), RUVIA_OPTIONAL_FIELD(value, std::int32_t, RUVIA_DEFAULT_FN(counted_default<11>)));
RUVIA_MODEL(payload_initial_model, RUVIA_OPTIONAL_FIELD(payload, std::string, RUVIA_INITIAL_FN(initial_payload)));

RUVIA_MODEL(json_token_holder, RUVIA_OPTIONAL_FIELD(object, ruvia::json_object), RUVIA_OPTIONAL_FIELD(items, ruvia::model_array<ruvia::json_value>));
RUVIA_MODEL(json_validated_child, ruvia::validated, RUVIA_REQUIRED_FIELD(name, std::string));

void validate(const json_validated_child& m, ruvia::validator& v) {
    v.field<"name">(m).min_bytes(3, "name too short");
}
RUVIA_MODEL(json_object_child, RUVIA_REQUIRED_FIELD(name, std::string));
RUVIA_MODEL(json_object_envelope, RUVIA_REQUIRED_FIELD(child, json_object_child), RUVIA_REQUIRED_FIELD(items, ruvia::model_array<json_object_child>));

RUVIA_MODEL(precise_numeric_bounds, ruvia::validated,
    RUVIA_OPTIONAL_FIELD(unsigned_limit, double),
    RUVIA_OPTIONAL_FIELD(signed_limit, double),
    RUVIA_OPTIONAL_FIELD(exact_minimum, double));

void validate(const precise_numeric_bounds& m, ruvia::validator& v) {
    v.field<"unsigned_limit">(m).max((std::numeric_limits<std::uint64_t>::max)(), "too large");
    v.field<"signed_limit">(m).min((std::numeric_limits<std::int64_t>::min)() + 1, "too small").max((std::numeric_limits<std::int64_t>::max)(), "too large");
    v.field<"exact_minimum">(m).min(9007199254740993LL, "too small");
}

RUVIA_MODEL(character_class_rules, ruvia::validated,
    RUVIA_OPTIONAL_FIELD(pattern_lower, std::string),
    RUVIA_OPTIONAL_FIELD(pattern_not_lower, std::string),
    RUVIA_OPTIONAL_FIELD(pattern_upper, std::string),
    RUVIA_OPTIONAL_FIELD(pattern_not_upper, std::string),
    RUVIA_OPTIONAL_FIELD(pattern_digits, std::string),
    RUVIA_OPTIONAL_FIELD(pattern_tail, std::string),
    RUVIA_OPTIONAL_FIELD(pattern_escaped_dash, std::string));

void validate(const character_class_rules& m, ruvia::validator& v) {
    v.field<"pattern_lower">(m).pattern<R"(^[\--0]$)">("invalid class");
    v.field<"pattern_not_lower">(m).pattern<R"(^[^\--0]$)">("invalid class");
    v.field<"pattern_upper">(m).pattern<R"(^[A-\]]$)">("invalid class");
    v.field<"pattern_not_upper">(m).pattern<R"(^[^A-\]]$)">("invalid class");
    v.field<"pattern_digits">(m).pattern<R"(^[\d]$)">("invalid class");
    v.field<"pattern_tail">(m).pattern<"^[a-]$">("invalid class");
    v.field<"pattern_escaped_dash">(m).pattern<R"(^[a\-z]$)">("invalid class");
}
inline constexpr auto wide_class_pattern = ruvia::fixed_string{"^[^aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa]*$"};
RUVIA_MODEL(bounded_pattern_rules, ruvia::validated,
    RUVIA_OPTIONAL_FIELD(wide_class, std::string),
    RUVIA_OPTIONAL_FIELD(backtracking, std::string));

void validate(const bounded_pattern_rules& m, ruvia::validator& v) {
    v.field<"wide_class">(m).pattern<wide_class_pattern>("invalid class");
    v.field<"backtracking">(m).pattern<"^a*a*a*b$">("pattern match limit exceeded");
}

RUVIA_MODEL(lazy_path_item, ruvia::validated, RUVIA_OPTIONAL_FIELD(value, std::int32_t));

void validate(const lazy_path_item& m, ruvia::validator& v) {
    v.field<"value">(m).min(0, "must not be negative");
}

RUVIA_MODEL(lazy_path_envelope, ruvia::validated,
    RUVIA_REQUIRED_FIELD_NAME("field_name_longer_than_small_string_storage", label, std::string),
    RUVIA_OPTIONAL_FIELD(items, ruvia::model_array<lazy_path_item>),
    RUVIA_OPTIONAL_FIELD(boxed, ruvia::model_boxed_array<lazy_path_item>));

void validate(const lazy_path_envelope& m, ruvia::validator& v) {
    v.field<"label">(m).min_bytes(1, "must not be empty");
}

RUVIA_MODEL(email_rule_model, ruvia::validated, RUVIA_REQUIRED_FIELD(mail, std::string));

void validate(const email_rule_model& m, ruvia::validator& v) {
    v.field<"mail">(m).email("invalid email");
}

RUVIA_MODEL(nested_default_validated_child, ruvia::validated,
    RUVIA_REQUIRED_FIELD(id, std::int32_t),
    RUVIA_OPTIONAL_FIELD(limit, std::int32_t, RUVIA_DEFAULT_VALUE(10)));

void validate(const nested_default_validated_child& m, ruvia::validator& v) {
    if (m.get<"id">() > m.get<"limit">()) {
        v.field<"id">(m).error("range", "id exceeds limit");
    }
}
RUVIA_MODEL(nested_default_validated_parent, RUVIA_REQUIRED_FIELD(count, std::int32_t), RUVIA_OPTIONAL_FIELD(child, nested_default_validated_child), RUVIA_OPTIONAL_FIELD(items, ruvia::model_array<nested_default_validated_child>), RUVIA_OPTIONAL_FIELD(by_key, ruvia::model_map<nested_default_validated_child>));

RUVIA_MODEL(throwing_initial_variant_alt, RUVIA_REQUIRED_FIELD(label, std::string, RUVIA_INITIAL_FN(throwing_variant_initial_provider)));
RUVIA_MODEL(plain_leaf_variant_alt, RUVIA_REQUIRED_FIELD(code, std::int32_t));
using throwing_initial_tagged_variant = ruvia::tagged_variant<"kind", ruvia::tagged_case<"first", throwing_initial_variant_alt>, ruvia::tagged_case<"second", plain_leaf_variant_alt>>;
RUVIA_MODEL(required_throwing_variant_host, RUVIA_REQUIRED_FIELD(payload, throwing_initial_tagged_variant));

enum class indexed_codec_mode : std::uint8_t { alpha,
    beta };
RUVIA_ENUM(indexed_codec_mode, RUVIA_ENUM_VALUE(indexed_codec_mode::alpha, "alpha"), RUVIA_ENUM_VALUE(indexed_codec_mode::beta, "be\"ta"));
RUVIA_MODEL(wide_single_pass_model, RUVIA_REQUIRED_FIELD(f0, std::int32_t), RUVIA_REQUIRED_FIELD(f1, bool), RUVIA_REQUIRED_FIELD(f2, std::string), RUVIA_REQUIRED_FIELD_NAME("k\"3", f3, std::uint64_t, RUVIA_STRINGIFY_INT64), RUVIA_REQUIRED_FIELD(f4, ruvia::decimal), RUVIA_REQUIRED_FIELD(f5, ruvia::decimal, RUVIA_DECIMAL_NUMBER), RUVIA_REQUIRED_FIELD(f6, std::vector<std::byte>, RUVIA_BYTES_HEX), RUVIA_REQUIRED_FIELD(f7, ruvia::uuid), RUVIA_REQUIRED_FIELD_NAME("k\n8", f8, indexed_codec_mode), RUVIA_REQUIRED_FIELD(f9, ruvia::model_map<std::int32_t>), RUVIA_REQUIRED_FIELD(f10, ruvia::json_value), RUVIA_OPTIONAL_FIELD(f11, double, RUVIA_NULLABLE));

// Compile-time value-category, noexcept, and lifetime contracts.
template <typename token_type, typename input_type>
concept dynamic_token_accepts_input = requires(input_type&& input) { token_type::parse(std::forward<input_type>(input)); };
template <typename token_type>
concept token_offers_get = requires(token_type&& token) { std::forward<token_type>(token).template get<std::string>(); };
template <typename token_type>
concept token_offers_field_get = requires(token_type&& token) { std::forward<token_type>(token).template get<std::string>("name"); };
template <typename lookup_type>
concept lookup_offers_value = requires(lookup_type&& lookup) { std::forward<lookup_type>(lookup).value(); };

using string_parse_result = tl::expected<std::string, ruvia::model_parse_error>;
static_assert(std::is_nothrow_move_constructible_v<string_parse_result> && std::is_nothrow_move_assignable_v<string_parse_result>);
static_assert(!std::copy_constructible<ruvia::json_value> && !std::copy_constructible<ruvia::json_object>);
static_assert(std::copyable<ruvia::json_value_view> && std::copyable<ruvia::json_object_view>);
static_assert(dynamic_token_accepts_input<ruvia::json_value_view, std::string&> && dynamic_token_accepts_input<ruvia::json_object_view, const std::string&>);
static_assert(!dynamic_token_accepts_input<ruvia::json_value_view, std::string> && !dynamic_token_accepts_input<ruvia::json_object_view, const std::string>);
static_assert(token_offers_get<const ruvia::json_value&> && !token_offers_get<ruvia::json_value> && !token_offers_get<const ruvia::json_value>);
static_assert(token_offers_field_get<const ruvia::json_value&> && !token_offers_field_get<ruvia::json_value> && token_offers_field_get<const ruvia::json_object&> && !token_offers_field_get<ruvia::json_object> && !token_offers_field_get<const ruvia::json_object>);
static_assert(!lookup_offers_value<ruvia::json_field_lookup<std::string>> && !lookup_offers_value<const ruvia::json_field_lookup<std::string>>);
static_assert(std::is_nothrow_move_assignable_v<ruvia::model_array<std::string>> && std::is_nothrow_move_assignable_v<ruvia::model_boxed_array<std::string>> && std::is_nothrow_move_assignable_v<ruvia::model_map<std::string>>);
static_assert(noexcept(std::declval<ruvia::model_map<std::string>&>().erase(std::string_view{})));
static_assert(std::is_nothrow_default_constructible_v<required_throwing_variant_host> && std::is_nothrow_move_constructible_v<required_throwing_variant_host> && !std::is_nothrow_move_assignable_v<throwing_initial_tagged_variant>);

using parse_code = ruvia::model_parse_error::code_type;
using lookup_status = ruvia::unique_lookup_status;
using ruvia::validator;

void expect_format_error_without_issues(const auto& r) {
    ASSERT_FALSE(r.has_value());
    EXPECT_TRUE(r.error().code() == parse_code::invalid_format && r.error().issues().empty());
}
void expect_issue(const ruvia::validation_issue& i, std::string_view f, std::string_view c, std::string_view m = {}) {
    EXPECT_TRUE(i.field() == f && i.code() == c && (m.empty() || i.message() == m)) << i.field() << ":" << i.code();
}
void expect_parse_issue(const auto& r, parse_code st, std::string_view f, std::string_view c, std::string_view m = {}) {
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code(), st);
    ASSERT_EQ(r.error().issues().size(), 1U);
    expect_issue(r.error().issues().front(), f, c, m);
}
void expect_empty_lookup(const auto& r, lookup_status st) {
    EXPECT_TRUE(r.status() == st && !r.value().has_value());
}
void expect_ptr(const ruvia::json_value& root, std::string_view path, std::string_view expected) {
    EXPECT_TRUE(root.visit_pointer(path, [&](const auto& v) {
        EXPECT_EQ(v.view(), expected);
    })) << path;
}
template <typename target>
void expect_elem_limit(std::string_view wire, std::size_t exact) {
    EXPECT_TRUE(ruvia::parse_json<target>(wire, {.limits_ = {.max_array_elements_ = exact}}).has_value()) << wire;
    EXPECT_FALSE(ruvia::parse_json<target>(wire, {.limits_ = {.max_array_elements_ = exact - 1}}).has_value()) << wire;
}
void expect_issue_codes(const validator& r, std::initializer_list<std::string_view> codes) {
    ASSERT_EQ(r.issues().size(), codes.size());
    std::size_t idx = 0;
    for (const auto code : codes) {
        EXPECT_EQ(r.issues()[idx++].code(), code);
    }
}

struct value_bound final {
    int value_;
};
struct bounded_value final {
    int value_;
    [[nodiscard]] bool operator<(value_bound b) const noexcept {
        return value_ < b.value_;
    }
    [[nodiscard]] bool operator>(value_bound b) const noexcept {
        return value_ > b.value_;
    }
};

template <ruvia::fixed_string field_name>
void check_character_class_rule(std::string_view value, bool matches) {
    character_class_rules model;
    model.set<field_name>(value);
    const auto r = ruvia::validate_model(model);
    EXPECT_TRUE(r.ok() == matches && r.issues().size() == (matches ? 0U : 1U)) << value;
    if (!matches && !r.issues().empty()) {
        expect_issue(r.issues().front(), field_name.view(), "pattern", "invalid class");
    }
}

}  // namespace

TEST(Ruvia, model_string_view_borrows_sources_until_json_encoding) {
    const std::string name = "香港 \"A\"\\B\n";
    const std::string server(128, 's');
    const std::string uuid = "00000000-0000-4000-8000-000000000001";
    view_endpoint endpoint;
    endpoint.set<"name">(name).set<"server">(std::string_view(server).substr(1)).set<"uuid">(uuid).set<"comment">("");
    EXPECT_EQ(endpoint.get<"name">().data(), name.data());
    EXPECT_EQ(endpoint.get<"server">().data(), server.data() + 1);
    EXPECT_EQ(endpoint.get<"uuid">().data(), uuid.data());
    auto copy = endpoint.clone();
    EXPECT_EQ(copy.get<"server">().data(), server.data() + 1);
    copy.set_null<"uuid">();
    const std::string expected = R"({"name":"香港 \"A\"\\B\n","server":")" + server.substr(1) + R"(","uuid":null})";
    EXPECT_EQ(ruvia::to_json(copy), expected);
    const ruvia::json_value indexed(copy);
    EXPECT_EQ(indexed.view(), expected);
    std::string response = "prefix:";
    ruvia::append_json(response, copy);
    EXPECT_EQ(response, "prefix:" + expected);
    EXPECT_EQ(ruvia::to_json(ruvia::model_string_view(std::string_view("x\0y", 3))), R"("x\u0000y")");

    ruvia::model_array<view_endpoint> entries;
    entries.push_back(std::move(endpoint));
    view_tree tree;
    tree.ensure<"endpoints">().insert_or_assign("all", std::move(entries));
    const auto wire = ruvia::to_json(view_variant(std::move(tree)));
    const auto parsed = ruvia::json_value::parse(wire).value();
    expect_ptr(parsed, "/endpoints/all/0/uuid", "\"" + uuid + "\"");

    const std::string owned(server);
    ruvia::model_array<ruvia::model_string_view> aliases;
    aliases.emplace_back(owned);
    EXPECT_EQ(aliases[0].data(), owned.data());
    EXPECT_EQ(ruvia::to_json(aliases), "[\"" + server + "\"]");
}

TEST(Ruvia, model_projection_materializes_borrowed_rows_text_and_json_before_return) {
    std::array<nested_model_item, 1> rows;
    rows.front().set<"id">(7);
    std::string text = "before";
    const std::array<std::string_view, 1> tags{text};
    borrowed_span_fields source;
    source.set<"items">(rows).set<"tags">(tags);
    const auto owned = ruvia::project_fields<owned_span_fields>(std::move(source));
    rows.front().set<"id">(9);
    text.front() = 'x';
    EXPECT_EQ(ruvia::to_json(owned), R"({"items":[{"id":7}],"tags":["before"]})");

    std::string wire = R"({"id":1})";
    auto object = ruvia::json_object_view::parse(wire);
    auto value = ruvia::json_value_view::parse(wire);
    ASSERT_TRUE(object);
    ASSERT_TRUE(value);
    dynamic_output tokens;
    tokens.set<"object">(*object).set<"value">(*value);
    const auto snapshot = ruvia::project_fields<codec_dynamic>(tokens);
    EXPECT_NE(snapshot.get<"value">().view().data(), wire.data());
    EXPECT_NE(snapshot.get<"object">().view().data(), wire.data());
    EXPECT_EQ(ruvia::to_json(snapshot), R"({"value":{"id":1},"object":{"id":1}})");
}

TEST(Ruvia, model_span_outputs_borrow_models_text_and_json_until_encoding) {
    std::array<nested_model_item, 2> items;
    items[0].set<"id">(1).set<"label">("first");
    const std::vector<std::string> names{"A\"B", "雪"};
    const std::string wire = R"({"ok":true})";
    const std::array tokens{ruvia::json_value_view::parse(wire).value(), ruvia::json_value_view{}};
    span_response response;
    response.set<"items">(items).set<"names">(names).set<"notes">(std::span<const ruvia::model_string_view>{}).set<"tokens">(tokens);
    EXPECT_THROW((void)ruvia::to_json(response), std::logic_error);
    const auto checks = ruvia::validate_model(response);
    ASSERT_EQ(checks.issues().size(), 1U);
    expect_issue(checks.issues().front(), "items[1].id", "required");

    auto copy = response.clone();
    span_response moved;
    moved = std::move(copy);
    EXPECT_EQ(moved.get<"items">().data(), items.data());
    EXPECT_EQ(moved.get<"names">().data(), names.data());
    ASSERT_TRUE(moved.has_value<"tokens">());
    EXPECT_EQ(moved.get<"tokens">().data(), tokens.data());
    EXPECT_EQ(tokens[0].view().data(), wire.data());
    items[1].set<"id">(2);
    const std::string expected = R"({"items":[{"id":1,"label":"first"},{"id":2}],"names":["A\"B","雪"],"tokens":[{"ok":true},null]})";
    EXPECT_EQ(ruvia::to_json(moved), expected);
    std::string out = "prefix:";
    ruvia::append_json(out, moved);
    EXPECT_EQ(out, "prefix:" + expected);
    const auto indexed = ruvia::json_value::from(moved);
    EXPECT_EQ(indexed.view(), expected);
    expect_ptr(indexed, "/tokens/0/ok", "true");
    expect_ptr(indexed, "/items/1/id", "2");

    const std::array notes{ruvia::model_string_view(names[0]), ruvia::model_string_view(std::string_view("x\0y", 3))};
    moved.set<"notes">(notes).set<"tokens">(nullptr);
    const auto variant = ruvia::json_value::from(span_variant(std::move(moved)));
    expect_ptr(variant, "/notes/1", R"("x\u0000y")");
    expect_ptr(variant, "/tokens", "null");
}

TEST(Ruvia, model_span_roots_and_nested_sequences_use_the_same_json_representation) {
    const std::array<std::string_view, 2> words{"one", "two\n"};
    const auto text = std::span(words);
    EXPECT_EQ(ruvia::to_json(text), R"(["one","two\n"])");
    expect_ptr(ruvia::json_value::from(text), "/1", R"("two\n")");
    const std::array values{1, -2, 3};
    const std::array<std::span<const int>, 3> slices{std::span(values).first(2), {}, std::span(values).last(1)};
    const auto nested = std::span(slices);
    EXPECT_EQ(ruvia::to_json(nested), "[[1,-2],[],[3]]");
    const auto indexed = ruvia::json_value::from(nested);
    expect_ptr(indexed, "/1", "[]");
    expect_ptr(indexed, "/2/0", "3");
}

TEST(Ruvia, model_parse_expected_separates_owned_values_structure_rules_and_allocation_failures) {
    std::string input(R"("retained")");
    auto success = ruvia::parse_json<std::string>(input);
    ASSERT_TRUE(success.has_value());
    input.assign("reused input");
    const auto retained_s = std::move(success).value();
    EXPECT_EQ(retained_s, "retained");

    const auto syntax = ruvia::parse_json<codec_rules>("{");
    expect_format_error_without_issues(syntax);
    EXPECT_FALSE(syntax.error().message().empty());
    EXPECT_THROW((void)syntax.value(), tl::bad_expected_access<ruvia::model_parse_error>);

    for (const auto& [body, code] : {std::pair{"{}", "required"}, std::pair{R"({"value":null})", "invalid_type"}, std::pair{R"({"value":"valid","value":"valid"})", "duplicate"}, std::pair{R"({"value":1})", "invalid_type"}}) {
        expect_parse_issue(ruvia::parse_json<codec_rules>(body), parse_code::invalid_format, "value", code);
    }
    expect_parse_issue(ruvia::parse_form<codec_rules>(""), parse_code::invalid_format, "value", "required");

    auto form_fail = ruvia::parse_form<codec_rules>("value=invalid");
    ASSERT_FALSE(form_fail.has_value());
    EXPECT_EQ(form_fail.error().code(), parse_code::validation_failed);
    const auto issues = std::move(form_fail).error().take_issues();
    ASSERT_EQ(issues.size(), 1U);
    expect_issue(issues.front(), "value", "custom", "not valid");

    const std::string dyn_in(R"({"name":"ada"})");
    const auto dyn_obj = ruvia::json_object::parse(dyn_in).value();
    EXPECT_NE(dyn_obj.view().data(), dyn_in.data());
    expect_format_error_without_issues(ruvia::json_value::parse("{"));
    EXPECT_THROW((void)ruvia::parse_json<codec_throwing_rules>(R"({"value":"input"})"), std::bad_alloc);
    EXPECT_THROW((void)ruvia::parse_form<codec_throwing_rules>("value=input"), std::bad_alloc);
}

TEST(Ruvia, model_json_rejects_map_keys_that_would_collapse_after_utf8_replacement) {
    ruvia::model_map<int> map;
    map.insert_or_assign("a\"\xEF\xBF\xBD", 1);
    map.insert_or_assign("a\"\xFF", 2);
    EXPECT_THROW((void)ruvia::to_json(map), std::invalid_argument);
    EXPECT_THROW((void)ruvia::json_value::from(map), std::invalid_argument);
    ASSERT_TRUE(map.erase("a\"\xFF"));
    const auto token = ruvia::json_value::from(map);
    EXPECT_EQ(token.view(), R"({"a\"�":1})");
    EXPECT_EQ(token.get<int>("a\"\xEF\xBF\xBD").take_value(), 1);
}

TEST(Ruvia, model_json_codec_roots_utf8_escaping_nested_graphs_and_depth_limits) {
    const auto esc_s = ruvia::parse_json<std::string>(R"("escaped\\\"text")").value();
    EXPECT_EQ(esc_s, "escaped\\\"text");
    EXPECT_EQ(ruvia::to_json(ruvia::parse_json<std::int64_t>("-9223372036854775808").value()), "-9223372036854775808");
    EXPECT_TRUE(ruvia::parse_json<bool>("true").value() && ruvia::parse_json<ruvia::model_array<std::string>>(R"(["a","b"])").value().size() == 2U);
    EXPECT_FALSE(ruvia::parse_json<ruvia::model_boxed_array<std::string>>(R"(["x",[1]])").has_value() || ruvia::parse_json<std::int64_t>("1 trailing").has_value() || ruvia::parse_json<std::string>("null").has_value());
    EXPECT_TRUE(ruvia::to_json(1.5f) == "1.5" && ruvia::to_json(2.25) == "2.25" && ruvia::to_json(std::numeric_limits<double>::infinity()) == "null" && ruvia::parse_json<double>(ruvia::to_json(std::numeric_limits<double>::max())).value() == std::numeric_limits<double>::max());

    // Ill-formed UTF-8 replaced by U+FFFD maximal subparts.
    const std::string rep("\xEF\xBF\xBD");
    const std::string bad_utf8 = std::string("a\xD3\xC9") + "b\xE4\xBD" + "c\xC0\xAF" + "d\xED\xA0\x80" + "e\xF4\x90\x80\x80" + "f\xE4\xB8\xAD\xF0\x9F\x98\x80" + "\"\n\xF0\x9F\x98";
    const auto out_utf8 = ruvia::to_json(bad_utf8);
    EXPECT_EQ(out_utf8, "\"a" + rep + rep + "b" + rep + "c" + rep + rep + "d" + rep + rep + rep + "e" + rep + rep + rep + rep + "f\xE4\xB8\xAD\xF0\x9F\x98\x80\\\"\\n" + rep + "\"");
    EXPECT_FALSE(ruvia::parse_json<std::string>(out_utf8).value().empty());

    // Escaped member keys + rollback on append_json_member_key failure (both resizable & append-only sinks).
    codec_escaped_keys escaped_keys;
    escaped_keys.set<"accented">(1).set<"tabbed">(2).set<"control">(3);
    const auto key_out = ruvia::to_json(escaped_keys);
    EXPECT_TRUE(key_out == "{\"caf\xC3\xA9\":1,\"tab\\tkey\":2,\"ctl\\u001f\":3}" && ruvia::parse_json<codec_escaped_keys>(key_out).value() == escaped_keys);

    std::string key_sink = R"({"saved":1)";
    EXPECT_TRUE(!ruvia::append_json_member_key(key_sink, std::string(65, 'a') + "\t\xE2\x82") && key_sink == R"({"saved":1)");
    struct append_writer {
        std::string text_{"prefix"};
        void append(std::string_view s) {
            text_.append(s);
        }
        void push_back(char c) {
            text_.push_back(c);
        }
    };
    struct resizable_writer final : append_writer {
        void resize(std::size_t n) {
            text_.resize(n);
        }
    };
    const auto check_sink = [](auto w) {
        EXPECT_TRUE(!ruvia::append_json_member_key(w, "part\n\xE2\x82") && w.text_ == "prefix" && ruvia::append_json_member_key(w, "part\n\"") && w.text_ == R"(prefix,"part\n\"":)");
    };
    check_sink(append_writer{});
    check_sink(resizable_writer{});

    // Nested/recursive/forward-declared roundtrips, empty schema, depth limit, and array default unwinding.
    for (const auto bad : {R"({"child":{"name":null,"values":[]},"flag":true})", R"({"child":{"name":"x","values":[1]},"flag":true})", R"({"child":{"name":"x","values":[]},"flag":true,"flag":false})", R"({"child":{"name":"x","values":[]},"flag":true}junk)"}) {
        EXPECT_FALSE(ruvia::parse_json<codec_root_types>(bad).has_value()) << bad;
    }
    constexpr std::string_view arr_in = R"([{"name":"root","children":[{"name":"child"}]}])";
    EXPECT_TRUE(ruvia::to_json(ruvia::parse_json<ruvia::model_array<codec_node>>(arr_in).value()) == arr_in && ruvia::to_json(ruvia::parse_json<ruvia::model_boxed_array<codec_node>>(arr_in).value()) == arr_in);
    for (const auto bad : {R"([{}])", R"([{"name":null}])", R"([{"name":"root","children":[{}]}])", R"([{"name":"a","name":"b"}])"}) {
        EXPECT_FALSE(ruvia::parse_json<ruvia::model_array<codec_node>>(bad).has_value() || ruvia::parse_json<ruvia::model_boxed_array<codec_node>>(bad).has_value());
    }

    constexpr std::string_view env_in = R"({"single":{"wire\"id":18446744073709551615,"text":"a\\b\"c"},"array":[{"wire\"id":1}],"boxed":[{"wire\"id":2,"text":"two"}],"tree":{"name":"root","children":[{"name":"leaf","children":[{"name":"end"}]}]}})";
    constexpr std::string_view fwd_in = R"({"name":"root","branches":[{"name":"branch","roots":[{"name":"leaf"}]}]})";
    EXPECT_TRUE(ruvia::to_json(ruvia::parse_json<codec_envelope>(env_in).value()) == env_in && ruvia::to_json(ruvia::parse_json<forward_root>(fwd_in).value()) == fwd_in && ruvia::to_json(ruvia::parse_json<codec_empty>("{}").value()) == "{}" && !ruvia::parse_json<codec_empty>("[]").has_value());

    codec_node tree;
    tree.set<"name">("leaf");
    const auto wrap = [](codec_node child) {
        codec_node parent;
        parent.set<"name">("parent").ensure<"children">().push_back(std::move(child));
        return parent;
    };
    for (int i = 0; i < 31; ++i) {
        tree = wrap(std::move(tree));
    }
    const ruvia::json_value idx_tree(tree);
    EXPECT_EQ(idx_tree.view(), ruvia::to_json(tree));
    tree = wrap(std::move(tree));
    EXPECT_THROW((void)ruvia::json_value(tree), std::length_error);
    EXPECT_THROW((void)ruvia::json_object(tree), std::length_error);

    const std::string arr_def_in = "[{\"name\":\"" + std::string(256, 'a') + "\"},{\"name\":\"" + std::string(256, 'b') + "\"}]";
    const auto check_arr_unwind = [&]<typename arr_type>() {
        nested_default_evaluations = 0;
        EXPECT_THROW((void)ruvia::parse_json<arr_type>(arr_def_in), std::runtime_error);
        EXPECT_EQ(nested_default_evaluations, 2U);
    };
    check_arr_unwind.template operator()<ruvia::model_array<codec_array_default>>();
    check_arr_unwind.template operator()<ruvia::model_boxed_array<codec_array_default>>();

    default_evaluations = 0;
    const auto pres = ruvia::parse_json<codec_presence>(R"({"required":"x"})").value();
    const auto pres_json = ruvia::to_json(pres);
    EXPECT_TRUE(default_evaluations == 1U && !pres.is_present<"defaulted">() && pres_json == R"({"required":"x","defaulted":7,"emitted":null})" && ruvia::parse_json<codec_presence>(pres_json).value().is_present<"defaulted">());
    EXPECT_EQ(ruvia::to_json(ruvia::parse_json<codec_presence>(R"({"required":"x","nullable":null,"empty":""})").value()), R"({"required":"x","nullable":null,"defaulted":7,"emitted":null})");
}

TEST(Ruvia, public_json_primitives_cursor_retry_budgets_and_number_parsing) {
    static_assert(ruvia::json_encoded_string_size("") == 2U && ruvia::json_encoded_string_size("plain") == 7U && ruvia::json_encoded_string_size("a\"\\b\n\r\t\b\f") == 18U && ruvia::json_encoded_string_size(std::string_view("\x00\x1f", 2)) == 14U && ruvia::json_encoded_string_size("\xE4\xB8\xAD\xF0\x9F\x98\x80") == 9U && ruvia::json_encoded_string_size("\x80\xE2\x82\xF0\x9F\x98") == 11U);

    const std::string long_ascii(64, 'x'), long_mixed = long_ascii + "\"\\\n\t" + std::string("\x00\x01\x1f", 3) + "\xE4\xB8\xAD\x80\xE2\x82\xF0\x9F\x98\xED\xA0\x80" + long_ascii;
    for (const std::string_view sample : {std::string_view{}, std::string_view("hello"), std::string_view(long_ascii), std::string_view("line\n\"\b\f\r\t\\"), std::string_view("\x00\x07\x0b\x1f", 4), std::string_view("\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80"), std::string_view("\x80"), std::string_view("\xC0\xAF"), std::string_view("\xE2\x82"), std::string_view("\xF0\x9F\x98"), std::string_view("\xED\xA0\x80"), std::string_view(long_mixed)}) {
        std::string encoded;
        ruvia::append_json_string(encoded, sample);
        EXPECT_EQ(ruvia::json_encoded_string_size(sample), encoded.size());
    }

    std::string escaped, decoded;
    escaped.reserve(ruvia::json_string_size_hint("line\n\""));
    ruvia::append_json_string(escaped, "line\n\"");
    std::string_view cur = escaped;
    const auto tok = ruvia::parse_json_string(cur, &decoded);
    ASSERT_TRUE(escaped == R"("line\n\"")" && tok && ruvia::json_string_text(*tok, decoded) == "line\n\"" && cur.empty());

    std::string scratch = R"("line\n" tail)";
    std::string_view aliased = scratch;
    EXPECT_THROW((void)ruvia::parse_json_string(aliased, &scratch), std::invalid_argument);
    EXPECT_EQ(aliased, scratch);

    cur = R"({"na\u006de":[1,2],"flag":true} trailing)";
    std::size_t fields = 0, sum = 0;
    ASSERT_TRUE(ruvia::consume_json_object_fields(cur, 0, [&](std::string_view key, std::string_view& val) {
        ++fields;
        if (key == "name") {
            return ruvia::consume_json_array_elements(val, 1, [&](std::string_view& el) {
                int n = 0;
                return ruvia::parse_json_number_value(el, n) && ((sum += static_cast<std::size_t>(n)), true);
            });
        }
        return key == "flag" && ruvia::consume_json_literal(val, "true");
    }));
    EXPECT_TRUE(fields == 2U && sum == 3U && cur == " trailing");

    using vr = ruvia::json_object_visit_result;
    const auto stop_visit = [](std::string_view&& k, std::string_view&& v) {
        return k != "stop" || v != R"([1,{"x":2}])";
    };
    EXPECT_EQ(ruvia::visit_json_object_fields(R"({"x":null})", [](std::string_view k, std::string_view v) {
        return k == "x" && v == "null";
    }),
        vr::complete);
    EXPECT_TRUE(ruvia::visit_json_object_fields(R"({"go":0,"st\u006fp":[1,{"x":2}],"later":})", stop_visit) == vr::stopped && ruvia::visit_json_object_fields(R"({"stop":[1,]})", stop_visit) == vr::invalid && ruvia::visit_json_object_fields(R"({"go":0} extra)", stop_visit) == vr::invalid);

    // Cursor retry, budgets, nothrow implicit int conversion, bad_alloc propagation, number range.
    cur = " \tfalse \n, null";
    EXPECT_TRUE(!ruvia::consume_json_literal(cur, "true") && cur == " \tfalse \n, null" && ruvia::consume_json_literal(cur, "false") && !ruvia::consume_json_char(cur, ']') && ruvia::consume_json_char(cur, ',') && ruvia::skip_json_value(cur, 0) && cur.empty());
    for (const std::string_view wire : {" \ttru", " \r-1e+", "  \"unfinished", " \n{\"k\":false"}) {
        auto c = wire;
        EXPECT_TRUE(!ruvia::skip_json_value(c, 0) && c == wire);
    }

    const auto reject_el = []() noexcept {
        return false;
    };
    const auto short_esc = [](std::size_t n) {
        return n <= 2;
    };
    std::string_view arr_cur = "[0] tail", obj_cur = R"({"x":[0]} tail)", str_cur = R"("\u0061" tail)";
    EXPECT_TRUE(!ruvia::skip_json_array(arr_cur, 0, reject_el) && arr_cur == "[0] tail" && !ruvia::skip_json_object(obj_cur, 0, reject_el) && !ruvia::skip_json_value(obj_cur, 0, reject_el) && !ruvia::parse_json_string(str_cur, &decoded, short_esc));
    str_cur = R"("\n" tail)";
    EXPECT_TRUE(ruvia::parse_json_string(str_cur, &decoded, short_esc) && decoded == "\n" && str_cur == " tail");

    struct decision final {
        bool ok_;
        operator int() const noexcept {
            return ok_ ? 1 : 0;
        }
        explicit operator bool() const = delete;
    };
    std::size_t rem = 2;
    const auto consume_budget = [&rem]() noexcept {
        if (rem == 0) {
            return decision{false};
        }
        --rem;
        return decision{true};
    };
    cur = " \t[1,[2]] tail";
    EXPECT_TRUE(!ruvia::skip_json_value(cur, 0, consume_budget) && cur == " \t[1,[2]] tail");
    rem = 3;
    EXPECT_TRUE(ruvia::skip_json_value(cur, 0, consume_budget) && cur == " tail");

    std::string_view alloc_cur = R"({"na\u006de":true})";
    EXPECT_THROW((void)ruvia::consume_json_object_fields(alloc_cur, 0, [](std::string_view, std::string_view&) {
        return true;
    }, [](std::size_t, bool) -> bool {
        throw std::bad_alloc();
    }),
        std::bad_alloc);
    EXPECT_EQ(alloc_cur, R"({"na\u006de":true})");

    const auto reject_num = []<typename num_type>(std::string_view wire, num_type orig) {
        auto in = wire;
        auto val = orig;
        EXPECT_TRUE(!ruvia::parse_json_number_value(in, val) && in == wire && val == orig) << wire;
    };
    for (const auto wire : {" \t", " -", " +1", " 01", " -01", " 0.5", " 1e0", " -2E+1", " -9223372036854775809,"}) {
        reject_num(wire, std::int64_t{7});
    }
    reject_num(" -0", std::uint64_t{7});
    reject_num(" 18446744073709551616]", std::uint64_t{7});
    reject_num(" 1e-", 7.0);
    reject_num(" 1e5000", 7.0);

    cur = " \t12.5,0";
    int iv = 7;
    double dv = 0;
    EXPECT_TRUE(!ruvia::parse_json_number_value(cur, iv) && ruvia::parse_json_number_value(cur, dv) && dv == 12.5 && cur == ",0");
    cur = " -0,18446744073709551615]";
    std::int64_t z = 1;
    std::uint64_t umax = 0;
    EXPECT_TRUE(ruvia::parse_json_number_value(cur, z) && z == 0 && ruvia::consume_json_char(cur, ',') && ruvia::parse_json_number_value(cur, umax) && umax == (std::numeric_limits<std::uint64_t>::max)() && cur == "]");
}

TEST(Ruvia, model_json_strict_fields_direct_conversion_and_rule_execution_timing) {
    constexpr ruvia::json_parse_options strict{.limits_ = {.reject_unknown_fields_ = true}};
    expect_parse_issue(ruvia::parse_json<codec_empty>(R"({"extra":null})", strict), parse_code::invalid_format, "extra", "unknown_field");
    expect_parse_issue(ruvia::parse_json<codec_empty>(R"({"ex\u0074ra":null})", strict), parse_code::invalid_format, "extra", "unknown_field");
    expect_parse_issue(ruvia::parse_json<nested_model_envelope>(R"({"primary":{"id":1,"extra":true},"items":[]})", strict), parse_code::invalid_format, "primary.extra", "unknown_field");
    expect_parse_issue(ruvia::parse_json<nested_model_envelope>(R"({"primary":{"id":1},"items":[{"id":2,"extra":true}]})", strict), parse_code::invalid_format, "items[0].extra", "unknown_field");
    expect_parse_issue(ruvia::parse_json<ruvia::model_array<nested_model_item>>(R"([{"id":2,"extra":true}])", strict), parse_code::invalid_format, "[0].extra", "unknown_field");
    expect_parse_issue(ruvia::parse_json<codec_node>(R"({"name":"root","children":[{"name":"leaf","extra":true}]})", strict), parse_code::invalid_format, "children[0].extra", "unknown_field");
    EXPECT_TRUE(ruvia::parse_json<codec_dynamic>(R"({"value":{"arbitrary":true},"object":{"arbitrary":null}})", strict).has_value() && ruvia::parse_json<codec_empty>(R"({"extra":null})").has_value());
    default_evaluations = 0;
    expect_parse_issue(ruvia::parse_json<codec_presence>(R"({"extra":null,"required":"x"})", strict), parse_code::invalid_format, "extra", "unknown_field");
    EXPECT_EQ(default_evaluations, 0U);

    constexpr ruvia::json_parse_options strict_small{.limits_ = {.max_array_elements_ = 1, .reject_unknown_fields_ = true}};
    for (const auto body : {R"({"extra":null,)", R"({"extra":null} false)", R"({"extra":null,"over":[1,2]})"}) {
        expect_format_error_without_issues(ruvia::parse_json<codec_empty>(body, strict_small));
    }

    auto model = ruvia::parse_json<codec_presence>(R"({"required":"retained","nullable":null,"empty":""})").value();
    default_evaluations = 0;
    const ruvia::json_object obj_tok(model);
    const ruvia::json_value val_tok(model);
    model.set<"required">("changed");
    EXPECT_TRUE(default_evaluations == 0U && obj_tok.view() == R"({"required":"retained","nullable":null,"defaulted":7,"emitted":null})" && val_tok.view() == obj_tok.view());
    const auto back = ruvia::from_json<codec_presence>(ruvia::json_object(model)).value();
    EXPECT_TRUE(back.get<"required">() == "changed" && back.is_null<"nullable">() && back.is_null<"emitted">() && back.get<"defaulted">() == 7);
    expect_parse_issue(ruvia::from_json<codec_presence>(ruvia::json_object::parse(R"({"required":"x","extra":null})").value(), strict), parse_code::invalid_format, "extra", "unknown_field");
    expect_parse_issue(ruvia::from_json<codec_rules>(ruvia::json_value::parse(R"({"value":"invalid"})").value()), parse_code::validation_failed, "value", "custom");
    expect_parse_issue(ruvia::from_json<nested_model_envelope>(ruvia::json_object::parse(R"({"primary":{},"items":[]})").value()), parse_code::invalid_format, "primary.id", "required");

    using tagged = ruvia::tagged_variant<"type", ruvia::tagged_case<"empty", codec_empty>, ruvia::tagged_case<"leaf", codec_leaf>>;
    codec_leaf leaf;
    leaf.set<"id">(42U);
    const auto tagged_tok = static_cast<ruvia::json_object>(tagged(std::move(leaf)));
    EXPECT_TRUE(tagged_tok.get<std::string>("type").take_value() == "leaf" && tagged_tok.get<std::uint64_t>("wire\"id").take_value() == 42U);

    predicate_evaluations = 0;
    expect_parse_issue(ruvia::parse_json<codec_rules>(R"({"value":"invalid"})"), parse_code::validation_failed, "value", "custom");
    auto valid_rule = ruvia::parse_json<codec_rules>(R"({"value":"valid"})").value();
    valid_rule.set<"value">("invalid");
    EXPECT_TRUE(ruvia::to_json(valid_rule) == R"({"value":"invalid"})" && predicate_evaluations == 2U);
    EXPECT_TRUE(ruvia::parse_json<ruvia::model_array<codec_rules>>(R"([{"value":"valid"}])").value().size() == 1U && ruvia::parse_json<ruvia::model_boxed_array<codec_rules>>(R"([{"value":"valid"}])").value().size() == 1U);
    expect_parse_issue(ruvia::parse_json<ruvia::model_array<codec_rules>>(R"([{"value":"valid"},{"value":"invalid"}])"), parse_code::validation_failed, "[1].value", "custom", "not valid");
    expect_parse_issue(ruvia::parse_json<ruvia::model_boxed_array<codec_rules>>(R"([{"value":"valid"},{"value":"invalid"}])"), parse_code::validation_failed, "[1].value", "custom", "not valid");
    expect_parse_issue(ruvia::parse_json<ruvia::model_array<ruvia::model_array<codec_rules>>>(R"([[{"value":"valid"}],[{"value":"bad"}]])"), parse_code::validation_failed, "[1][0].value", "custom");
}

TEST(Ruvia, model_defaults_and_predicates_wait_for_complete_input_across_decoders) {
    constexpr ruvia::json_parse_options strict_json{.limits_ = {.reject_unknown_fields_ = true}};
    constexpr ruvia::form_parse_options strict_form{.limits_ = {.reject_unknown_fields_ = true}, .bracket_notation_ = true};
    constexpr std::string_view good = R"({"child":{"value":"valid"},"id":1})";
    default_evaluations = predicate_evaluations = 0;
    for (const auto* wire : {
             R"({"child":{"value":"valid"}})",
             R"({"child":{"value":"valid"},"id":1,"id":2})",
             R"({"child":{"value":"valid"},"id":false})",
             R"({"child":{"value":"valid"},"id":1,"extra":1})"
         }) {
        SCOPED_TRACE(wire);
        const auto token = ruvia::json_value::parse(wire, strict_json).value();
        EXPECT_FALSE(ruvia::parse_json<deferred_root>(wire, strict_json));
        EXPECT_FALSE(ruvia::from_json<deferred_root>(token));
        EXPECT_FALSE(token.get<deferred_root>());
    }
    expect_format_error_without_issues(ruvia::parse_json<deferred_root>(R"({"child":{"value":"valid"},"id":)"));
    expect_format_error_without_issues(ruvia::parse_json<deferred_root>(std::string(good) + " false"));
    expect_format_error_without_issues(ruvia::parse_json<deferred_root>(good, {.limits_ = {.max_scanned_tokens_ = 6}}));
    constexpr auto oversized = R"({"child":{"value":"valid"},"id":1,"tags":["one","two"]})";
    for (const auto options : {ruvia::json_parse_options{.limits_ = {.max_array_elements_ = 1}}, ruvia::json_parse_options{.limits_ = {.max_representation_bytes_ = sizeof(deferred_root) + sizeof(std::string) + 5}}}) {
        expect_format_error_without_issues(ruvia::parse_json<deferred_root>(oversized, options));
        expect_format_error_without_issues(ruvia::from_json<deferred_root>(ruvia::json_value::parse(oversized).value(), options));
    }
    for (const auto* form : {"child[value]=valid", "child[value]=valid&id=x", "child[value]=valid&id=1&extra=2", "child[value]=valid&id=1&id=2"}) {
        EXPECT_FALSE(ruvia::parse_form<deferred_root>(form, strict_form)) << form;
    }
    expect_parse_issue(ruvia::parse_form<deferred_root>("legacy[value]=valid&child[value]=valid&id=1", strict_form), parse_code::invalid_format, "child.value", "duplicate");
    EXPECT_EQ(default_evaluations, 0U);
    EXPECT_EQ(predicate_evaluations, 0U);

    const auto token = ruvia::json_value::parse(good).value();
    const auto check = [](const deferred_root& root) {
        const auto& child = root.get<"child">();
        EXPECT_EQ(child.get<"limit">(), 7);
        EXPECT_FALSE(child.is_present<"limit">());
        EXPECT_FALSE(child.is_dirty<"limit">());
    };
    check(ruvia::parse_json<deferred_root>(good).value());
    check(ruvia::from_json<deferred_root>(token).value());
    check(token.get<deferred_root>().value());
    check(ruvia::parse_form<deferred_root>("legacy[value]=valid&id=1", strict_form).value());
    const auto explicit_null = ruvia::parse_json<deferred_root>(R"({"id":1,"child":{"value":"valid","limit":null}})").value();
    EXPECT_TRUE(explicit_null.get<"child">().is_null<"limit">());
    EXPECT_EQ(default_evaluations, 4U);
    EXPECT_EQ(predicate_evaluations, 5U);
}

TEST(Ruvia, model_json_index_depth_limit_applies_to_empty_containers) {
    ruvia::model_array<nullable_node> wrapped;
    auto& root = wrapped.emplace_back();
    auto* leaf = &root;
    for (std::size_t depth = 0; depth < ruvia::max_json_depth; depth += 2) {
        leaf = &leaf->ensure<"children">().emplace_back();
    }
    const auto indexed = ruvia::json_value::from(root);
    EXPECT_EQ(indexed.view(), ruvia::to_json(root));

    EXPECT_THROW((void)ruvia::json_value::from(wrapped), std::length_error);
    (void)leaf->ensure<"children">();
    EXPECT_THROW((void)ruvia::json_object(root), std::length_error);
}

TEST(Ruvia, model_null_fields_obey_json_depth_limits) {
    std::string tree = R"({"children":null})";
    for (std::size_t depth = 1; depth + 2 <= ruvia::max_json_depth; depth += 2) {
        tree = R"({"children":[)" + tree + "]}";
    }
    const auto at_limit = ruvia::parse_json<ruvia::model_array<nullable_node>>("[" + tree + "]");
    ASSERT_TRUE(at_limit.has_value());
    EXPECT_EQ(ruvia::to_json(*at_limit), "[" + tree + "]");
    expect_format_error_without_issues(ruvia::parse_json<nullable_node>(R"({"children":[)" + tree + "]}"));
}

TEST(Ruvia, model_nullable_array_elements_preserve_indices_rules_and_single_token_charges) {
    using numbers = ruvia::model_array<std::optional<std::int32_t>>;
    constexpr ruvia::json_parse_options exact{.limits_ = {.max_array_elements_ = 2, .max_scanned_tokens_ = 3}};
    const auto numbers_token = ruvia::json_value::parse("[null,2]", exact).value();
    const auto values = ruvia::parse_json<numbers>("[null,2]", exact).value();
    ASSERT_EQ(values.size(), 2U);
    EXPECT_FALSE(values[0]);
    EXPECT_EQ(values[1], 2);
    EXPECT_EQ(numbers_token.get<numbers>().value(), values);
    expect_format_error_without_issues(ruvia::parse_json<numbers>("[null,2]", {.limits_ = {.max_scanned_tokens_ = 2}}));
    expect_format_error_without_issues(ruvia::from_json<numbers>(numbers_token, {.limits_ = {.max_scanned_tokens_ = 2}}));
    expect_parse_issue(ruvia::parse_json<nullable_items>(R"({"values":[null,0]})"), parse_code::validation_failed, "values[1]", "too_small");
    expect_parse_issue(ruvia::parse_json<nullable_items>(R"({"values":[null,false]})"), parse_code::invalid_format, "values[1]", "invalid_type");
    using records = ruvia::model_array<std::optional<deferred_child>>;
    expect_parse_issue(ruvia::parse_json<records>(R"([null,{}])"), parse_code::invalid_format, "[1].value", "required");
    const auto invalid = ruvia::json_value::parse(R"([null,{"value":"bad"}])").value();
    expect_parse_issue(ruvia::from_json<records>(invalid), parse_code::validation_failed, "[1].value", "custom");
    EXPECT_FALSE(invalid.get<records>());
    constexpr auto wire = R"({"values":[null,1],"records":[null,{"value":"valid","kind":"record"}],"bytes":["ab",null]})";
    const auto parsed = ruvia::parse_json<nullable_items>(wire).value();
    const auto indexed = ruvia::json_value::parse(wire).value();
    EXPECT_EQ(indexed.get<nullable_items>().value(), parsed);
    EXPECT_EQ(parsed.clone(), parsed);
    constexpr auto expected = R"({"values":[null,1],"records":[null,{"kind":"record","value":"valid","limit":7}],"bytes":["ab",null]})";
    EXPECT_EQ(ruvia::to_json(parsed), expected);
    EXPECT_EQ(ruvia::mutable_json(parsed).to_json_string(), expected);
    const auto encoded = ruvia::json_value::from(parsed);
    expect_ptr(encoded, "/records/1/limit", "7");
    expect_ptr(encoded, "/bytes/1", "null");
}

TEST(Ruvia, model_raw_json_fields_preserve_tokens_null_and_strict_subtree_limits) {
    for (const auto* raw : {R"({"x":1})", R"([null,false])", "9007199254740993.10e-2", R"("a\u0062")", "true", "null"}) {
        SCOPED_TRACE(raw);
        const auto wire = std::string(R"({"payload":  )") + raw + R"(  ,"other":null})";
        const auto token = ruvia::json_object::parse(wire).value();
        const auto value = ruvia::parse_json<raw_payload>(wire).value();
        EXPECT_EQ(value.get<"payload">(), raw);
        EXPECT_TRUE(value.is_null<"other">());
        EXPECT_EQ(ruvia::from_json<raw_payload>(token).value(), value);
        const auto encoded = ruvia::json_value::from(value);
        expect_ptr(encoded, "/payload", raw);
        EXPECT_EQ(ruvia::to_json(value), encoded.view());
    }
    constexpr auto duplicate = R"({"payload":[{"a":1,"\u0061":2}]})";
    constexpr ruvia::json_parse_options strict{.reject_duplicate_keys_ = true};
    const auto loose = ruvia::json_value::parse(duplicate).value();
    EXPECT_TRUE(ruvia::from_json<raw_payload>(loose));
    EXPECT_FALSE(ruvia::parse_json<raw_payload>(duplicate, strict));
    EXPECT_FALSE(ruvia::from_json<raw_payload>(loose, strict));
    constexpr auto wire = R"({"payload":{"n":9007199254740993.10e-2,"items":[0,1]}})";
    const auto token = ruvia::json_value::parse(wire).value();
    for (const auto options : {ruvia::json_parse_options{.limits_ = {.max_array_elements_ = 1}}, ruvia::json_parse_options{.limits_ = {.max_scanned_tokens_ = 5}}, ruvia::json_parse_options{.limits_ = {.max_representation_bytes_ = sizeof(raw_payload) + 1}}}) {
        expect_format_error_without_issues(ruvia::parse_json<raw_payload>(wire, options));
        expect_format_error_without_issues(ruvia::from_json<raw_payload>(token, options));
    }
    auto model = ruvia::parse_json<raw_payload>(wire, strict).value();
    ruvia::mutable_json editable(model);
    ASSERT_NE(editable.find("payload"), nullptr);
    editable.find("payload")->set("items", false);
    EXPECT_EQ(editable.to_json_string(), R"({"payload":{"n":9007199254740993.10e-2,"items":false}})");
    model.set<"payload">("[] false");
    EXPECT_THROW((void)ruvia::mutable_json(model), std::invalid_argument);
    EXPECT_THROW((void)ruvia::to_json(model), std::invalid_argument);
}

TEST(Ruvia, json_value_from_and_get_coerced_apply_nested_model_field_policies) {
    using rows = ruvia::model_map<ruvia::model_boxed_array<coerced_item>>;
    const auto source = ruvia::json_value::parse(R"({"items":[{"legacy_id":9007199254740993,"enabled":"1","label":false},{"wireId":42,"label":""}]})").value();
    const auto decoded = source.get_coerced<rows>();
    ASSERT_TRUE(decoded);
    EXPECT_FALSE(source.get<rows>());
    const auto& items = decoded->at("items");
    ASSERT_EQ(items.size(), 2U);
    const auto first = ruvia::json_value::from(items[0]);
    EXPECT_EQ(first.view(), R"({"wireId":"9007199254740993","enabled":true,"label":"false"})");
    EXPECT_EQ(first.get_coerced<std::uint64_t>("wireId").take_value(), 9007199254740993ULL);
    const auto encoded = ruvia::json_value::from(*decoded);
    expect_ptr(encoded, "/items/1", R"({"wireId":"42","enabled":null})");
    const auto duplicate = ruvia::json_value::parse(R"({"wireId":"1","legacy_id":2})").value();
    EXPECT_FALSE(duplicate.get_coerced<coerced_item>());
    const auto invalid = ruvia::json_value::parse(R"({"name":42})").value();
    EXPECT_FALSE(invalid.get_coerced<json_validated_child>());
    EXPECT_THROW((void)ruvia::json_value::from(coerced_item{}), std::logic_error);
}

TEST(Ruvia, model_json_views_borrow_until_encoding_and_extract_independent_models) {
    const auto owned = [] {
        const std::string source = R"({"value":42,"object":{"enabled":true}})";
        const auto view = ruvia::json_object_view::parse(source).value();
        dynamic_output output;
        output.set<"value">(ruvia::json_value_view::parse("null").value()).set<"object">(view);
        const auto copy = output.clone();
        EXPECT_TRUE(copy.is_null<"value">());
        EXPECT_EQ(copy.get<"object">().view().data(), source.data());
        EXPECT_EQ(ruvia::to_json(copy), R"({"value":null,"object":{"value":42,"object":{"enabled":true}}})");
        return ruvia::from_json<codec_dynamic>(view).value();
    }();
    EXPECT_EQ(ruvia::to_json(owned), R"({"value":42,"object":{"enabled":true}})");
}

TEST(Ruvia, model_json_dynamic_defaults_escaping_rebasing_and_ownership) {
    using namespace std::string_view_literals;
    for (const auto& [tokens, expected_arr] : std::array<std::pair<std::vector<std::string_view>, std::string_view>, 2>{{{{"null"}, "[null]"}, {{"null", "true", "null", R"("text")"}, R"([null,true,null,"text"])"}}}) {
        codec_dynamic_sequences seq;
        for (const auto t : tokens) {
            if (t == "null") {
                seq.ensure<"dense">().emplace_back();
                seq.ensure<"boxed">().emplace_back();
            } else {
                const auto v = ruvia::json_value::parse(t).value();
                seq.ensure<"dense">().push_back(v);
                seq.ensure<"boxed">().push_back(v);
            }
        }
        const auto out = ruvia::to_json(seq);
        const auto reparsed_seq = ruvia::parse_json<codec_dynamic_sequences>(out).value();
        EXPECT_TRUE(out == "{\"dense\":" + std::string(expected_arr) + ",\"boxed\":" + std::string(expected_arr) + "}" && reparsed_seq.get<"dense">().size() == tokens.size());
    }
    codec_dynamic dyn;
    dyn.set<"value">(ruvia::json_value::parse("true").value()).set<"object">(ruvia::json_object{});
    EXPECT_EQ(ruvia::to_json(ruvia::parse_json<codec_dynamic>(ruvia::to_json(dyn)).value()), R"({"value":true,"object":{}})");

    dyn.set<"value">(ruvia::json_value::parse(R"("prefix\\\u0061\u0000\u00e9\u96ea\ud834\udd1e\n")").value());
    const auto dyn_clone = ruvia::json_value(dyn).clone();
    EXPECT_EQ(dyn_clone.get<std::string>("value").take_value(), "prefix\\a\0é雪𝄞\n"sv);

    const auto rebased = ruvia::json_value(ruvia::parse_json<codec_dynamic>(R"({"value":[0,{"before":1},2],"object":{"z":0,"y":1,"x":2,"w":3,"v":4,"u":5,"t":6,"s":7,"\u0061":[0,{"n":42},3]}})").value());
    expect_ptr(rebased, "/object/a/2", "3");
    const auto dec_obj = ruvia::from_json<codec_dynamic>(rebased).value();
    std::string names;
    ASSERT_TRUE(dec_obj.get<"object">().for_each_field([&](std::string_view k, const ruvia::json_value&) {
        names.append(k);
        return true;
    }));
    EXPECT_EQ(names, "zyxwvutsa");
    expect_ptr(*dec_obj.get<"object">().get<ruvia::json_value>("a").take_value(), "/1/n", "42");

    // Parsing owns text before a token enters a model. Moving it transfers the document.
    const std::string expected("{\"payload\":\"" + std::string(160, 'x') + "\"}");
    codec_dynamic m;
    {
        const std::string in(expected);
        auto v = ruvia::json_value::parse(in).value();
        const auto o = ruvia::json_object::parse(in).value();
        m.set<"value">(std::move(v)).set<"object">(o);
        EXPECT_TRUE(v.is_null() && m.get<"value">().view().data() != in.data() && m.get<"object">().view().data() != o.view().data());
    }
    EXPECT_TRUE(m.get<"value">().view() == expected && m.get<"object">().view() == expected);
    auto v_owned = m.get<"value">().clone();
    const auto* v_ptr = v_owned.view().data();
    m.set<"value">(std::move(v_owned));
    EXPECT_TRUE(m.get<"value">().view().data() == v_ptr && v_owned.is_null());

    std::string arr_src = R"({"v":17})";
    std::vector<ruvia::json_value> native;
    native.push_back(ruvia::json_value::parse(arr_src).value());
    native.push_back(ruvia::json_value::parse(std::string(arr_src)).value());
    const auto* n_ptr = native.data();
    const auto* o_ptr = native.back().view().data();
    codec_dynamic_sequences dseq;
    dseq.set<"dense">(ruvia::model_array<ruvia::json_value>(std::move(native)));
    EXPECT_TRUE(dseq.get<"dense">().items().data() == n_ptr && dseq.get<"dense">().back().view().data() == o_ptr);
    arr_src[5] = '9';
    EXPECT_EQ(dseq.get<"dense">().front().get<int>("v").take_value(), 17);

    std::string key_src = R"({"\u005b12,34]":0})";
    std::vector<ruvia::json_value> key_vec;
    key_vec.reserve(2);
    key_vec.push_back(ruvia::json_value::parse(key_src).value());
    ASSERT_TRUE(key_vec.front().for_each_field([&](std::string_view k, const ruvia::json_value&) {
        key_vec.push_back(ruvia::json_value::parse(k).value());
        return true;
    }));
    dseq.set<"dense">(ruvia::model_array<ruvia::json_value>(std::move(key_vec)));
    key_src.back() = ' ';
    EXPECT_EQ(dseq.get<"dense">().back().view(), "[12,34]");

    codec_dynamic_sequences take_m;
    auto& owner = take_m.ensure<"dense">().emplace_back();
    owner = ruvia::json_value::parse(R"({"\u005b12,34]":0})").value();
    auto& boxed = take_m.ensure<"boxed">();
    ASSERT_TRUE(owner.for_each_field([&](std::string_view k, const ruvia::json_value&) {
        boxed.emplace_back() = ruvia::json_value::parse(k).value();
        return true;
    }));
    boxed.emplace_back() = ruvia::json_value::parse(std::string(R"({"owned":true})")).value();
    const auto* owned_p = boxed.back().view().data();
    const auto taken_box = std::move(take_m).take<"boxed">();
    EXPECT_EQ(taken_box.back().view().data(), owned_p);
    take_m.ensure<"dense">().clear();
    EXPECT_EQ(taken_box.front().view(), "[12,34]");

    std::string dict_src = R"("before")";
    ruvia::model_map<dynamic_sequence_case> entries;
    auto& b = entries.insert_or_assign("key").get<codec_dynamic_sequences>().ensure<"boxed">();
    b.emplace_back() = ruvia::json_value::parse(dict_src).value();
    const auto* elem_p = std::addressof(b.front());
    codec_dynamic_dictionary dict;
    dict.set<"entries">(std::move(entries));
    dict_src[1] = 'x';
    const auto& retained = dict.get<"entries">().at("key").get<codec_dynamic_sequences>();
    EXPECT_TRUE(std::addressof(retained.get<"boxed">().front()) == elem_p && retained.get<"boxed">().front().view() == R"("before")");
}

TEST(Ruvia, json_element_representation_and_discriminator_budgets) {
    using nested_arr = ruvia::model_array<ruvia::model_array<std::int32_t>>;
    expect_elem_limit<nested_arr>("[[1,2],[3]]", 5);
    expect_elem_limit<nested_arr>("[[],[]]", 2);
    expect_elem_limit<codec_node>(R"({"name":"a","children":[{"name":"b","children":[{"name":"c"}]},{"name":"d"}]})", 3);
    expect_elem_limit<codec_dynamic>(R"({"value":[[1,2],[3]],"object":{}})", 5);
    expect_elem_limit<codec_dynamic>(R"({"value":[1,2],"object":{"nested":[3]}})", 3);
    expect_elem_limit<codec_dynamic_sequences>(R"({"dense":[[1,2]],"boxed":[{"nested":[3]}]})", 5);
    expect_elem_limit<codec_empty>(R"({"unknown":[1,2]})", 2);
    EXPECT_TRUE(ruvia::json_value::parse("[[1],[2]]", {.limits_ = {.max_array_elements_ = 4}}).has_value() && !ruvia::json_value::parse("[[1],[2]]", {.limits_ = {.max_array_elements_ = 3}}).has_value() && !ruvia::json_object::parse(R"({"a":{"b":[1,2]},"c":[3]})", {.limits_ = {.max_array_elements_ = 2}}).has_value());

    const auto make_elems = [](std::size_t n) {
        std::string s(R"({"a":[0)");
        for (std::size_t i = 1; i != n; ++i) {
            s.append(",0");
        }
        return s.append("]}");
    };
    const auto at_def = make_elems(64 * 1024), over_def = make_elems(64 * 1024 + 1);
    EXPECT_TRUE(ruvia::json_value::parse(at_def).has_value() && ruvia::json_object::parse(at_def).has_value() && !ruvia::json_value::parse(over_def).has_value() && !ruvia::json_object::parse(over_def).has_value());

    // Representation budgets: dynamic fields, late discriminator, scalars, escaped strings, decoded field names.
    std::string wide_val = R"({"object":{},"value":[0)";
    for (int i = 1; i < 32; ++i) {
        wide_val += ",0";
    }
    wide_val += "]}";
    EXPECT_TRUE(ruvia::parse_json<codec_dynamic>(R"({"object":{},"value":[0]})", {.limits_ = {.max_representation_bytes_ = 1024}}).has_value() && !ruvia::parse_json<codec_dynamic>(wide_val, {.limits_ = {.max_representation_bytes_ = 1024}}).has_value() && ruvia::parse_json<codec_dynamic>(wide_val).has_value());

    using tagged = ruvia::tagged_variant<"type", ruvia::tagged_case<"empty", codec_empty>>;
    constexpr ruvia::json_parse_options tight_tag{.limits_ = {.max_representation_bytes_ = sizeof(tagged)}};
    EXPECT_TRUE(ruvia::parse_json<tagged>(R"({"type":"empty","ignored":0})", tight_tag).has_value() && !ruvia::parse_json<tagged>(R"({"ignored":0,"type":"empty"})", tight_tag).has_value());
    for (auto wire : {R"({"type":"empty","type":"empty")", R"({"type":"empty","type":)", R"({"type":"empty","type":"empty","next":[)"}) {
        expect_format_error_without_issues(ruvia::parse_json<tagged>(wire));
    }
    expect_parse_issue(ruvia::parse_json<tagged>(R"({"type":"empty","type":"empty"})"), parse_code::invalid_format, "type", "duplicate");
    constexpr std::string_view unknown_tag = R"({"type":"other"})";
    expect_format_error_without_issues(ruvia::parse_json<tagged>(unknown_tag, {.limits_ = {.max_scanned_tokens_ = 2}}));
    expect_parse_issue(ruvia::parse_json<tagged>(unknown_tag, {.limits_ = {.max_scanned_tokens_ = 3}}), parse_code::invalid_format, "type", "one_of");

    using choices = ruvia::model_array<tagged>;
    for (const auto wire : {R"([{"type":"other","ignored":[0]},{"type":"empty"}])", R"([{"ignored":[0],"type":"other"},{"type":"empty"}])"}) {
        expect_format_error_without_issues(ruvia::parse_json<choices>(wire, {.limits_ = {.max_array_elements_ = 2}}));
        expect_parse_issue(ruvia::parse_json<choices>(wire, {.limits_ = {.max_array_elements_ = 3}}), parse_code::invalid_format, "[0].type", "one_of");
    }
    expect_elem_limit<choices>(R"([{"ignored":[0],"type":"empty"},{"type":"empty"}])", 3);

    const std::string plain("\"" + std::string(4096, 'x') + "\""), prefix(4094, 'x'), late_esc = "\"" + prefix + "é\\u0000\\n\"";
    constexpr std::size_t one_copy = 4096 + 1024;
    EXPECT_TRUE(!ruvia::parse_json<std::int32_t>("1", {.limits_ = {.max_representation_bytes_ = 1}}).has_value() && !ruvia::parse_json<std::string>(plain, {.limits_ = {.max_representation_bytes_ = 1024}}).has_value() && ruvia::parse_json<std::string>(plain, {.limits_ = {.max_representation_bytes_ = one_copy}}).has_value() && !ruvia::parse_json<std::string>("\"\\n" + std::string(4094, 'x') + "\"", {.limits_ = {.max_representation_bytes_ = one_copy}}).has_value() && !ruvia::parse_json<std::string>(late_esc, {.limits_ = {.max_representation_bytes_ = one_copy}}).has_value());
    const auto late_dec = ruvia::parse_json<std::string>(late_esc).value();
    EXPECT_EQ(late_dec, prefix + std::string("é\0\n", 4));

    const std::string big_key(R"(\u0075)" + std::string(2048, 'x')), mem = "\"" + big_key + "\":0";
    const auto key_budget = sizeof(codec_empty) + big_key.size() + 128;
    EXPECT_TRUE(ruvia::to_json(ruvia::parse_json<codec_empty>("{" + mem + "}", {.limits_ = {.max_representation_bytes_ = key_budget}}).value()) == "{}" && !ruvia::parse_json<codec_empty>("{" + mem + "}", {.limits_ = {.max_representation_bytes_ = sizeof(codec_empty) + 1024}}).has_value() && !ruvia::parse_json<codec_empty>("{" + mem + "," + mem + "}", {.limits_ = {.max_representation_bytes_ = key_budget}}).has_value());
    const auto retained = ruvia::parse_json<ruvia::model_array<std::string>>(R"(["retained"])").value();
    EXPECT_TRUE(!ruvia::parse_json<ruvia::model_boxed_array<std::string>>(R"(["first","second"])", {.limits_ = {.max_array_elements_ = 1}}).has_value() && retained[0] == "retained");
}

TEST(Ruvia, model_initial_vs_default_lifecycle_nested_and_container_construction) {
    evaluations = 0;
    initial_model model;
    const auto parsed = ruvia::parse_json<initial_model>(R"({"required":1})").value();
    EXPECT_TRUE(evaluations == 2U && model.get<"number">() == 7 && model.try_get<"defaulted">() == nullptr && model.get<"name">() == "seed" && !model.is_present<"number">() && parsed.get<"defaulted">() == 9 && parsed.try_get<"number">() == nullptr && parsed.try_get<"name">() == nullptr);
    EXPECT_THROW((void)failing_initial_model{}, std::runtime_error);
    EXPECT_TRUE(null_initial_model{}.is_null<"value">());

    evaluations = 0;
    EXPECT_TRUE(!ruvia::parse_json<required_initial_model>("{}").has_value() && !ruvia::parse_form<required_initial_model>("").has_value() && evaluations == 0U);
    nested_initial_model nested;
    (void)nested.ensure<"child">();
    initial_model c1, c2;
    nested.set<"child">(std::move(c1));
    nested.ensure<"children">().emplace_back(std::move(c2));
    EXPECT_EQ(evaluations, 6U);

    evaluations = default_evaluations = 0;
    counted_lifecycle explicit_val;
    auto json = ruvia::parse_json<counted_lifecycle>("{}").value(), form = ruvia::parse_form<counted_lifecycle>("").value();
    counted_lifecycle moved(std::move(json));
    EXPECT_TRUE(evaluations == 1U && default_evaluations == 2U && explicit_val.get<"seeded">() == 7 && json.try_get<"value">() == nullptr && moved.try_get<"seeded">() == nullptr && moved.get<"value">() == 11 && form.get<"value">() == 11 && ruvia::to_json(moved) == R"({"value":11})");

    payload_evaluations = 0;
    ruvia::model_array<payload_initial_model> dense;
    ruvia::model_boxed_array<payload_initial_model> boxed;
    dense.reserve(4);
    boxed.reserve(4);
    for (int i = 0; i < 4; ++i) {
        (void)dense.emplace_back();
        (void)boxed.emplace_back();
    }
    dense.resize(6);
    boxed.resize(6);
    EXPECT_TRUE(payload_evaluations == 12U && dense.back().get<"payload">().size() == initial_payload_size && boxed.back().get<"payload">().size() == initial_payload_size);
}

TEST(Ruvia, json_token_move_clone_shared_child_and_storage_adoption_contracts) {
    const std::string payload(160, 'x'), trimmed = "{\"payload\":\"" + payload + "\"}", padded = " \n" + trimmed + "\t ";
    const auto check_token = [&]<typename token_type>(std::string_view empty) {
        for (const bool transfer : {false, true}) {
            auto src = transfer ? token_type::parse(std::string(trimmed)).value() : token_type::parse(trimmed).value();
            const auto* ptr = src.view().data();
            EXPECT_NE(ptr, trimmed.data());
            token_type mv(std::move(src));
            auto dst = token_type::parse(std::string(trimmed)).value();
            dst = std::move(mv);
            auto* self = &dst;
            dst = std::move(*self);
            EXPECT_TRUE(src.view() == empty && mv.view() == empty && dst.view() == trimmed && dst.view().data() == ptr);
        }
        const auto own_src = token_type::parse(padded).value();
        const auto cloned = own_src.clone();
        EXPECT_EQ(cloned.view(), trimmed);
        EXPECT_NE(cloned.view().data(), own_src.view().data());

        for (const auto& exp : {std::string("{}"), trimmed}) {
            const std::string body = "{\"child\":" + exp + "}";
            for (const bool transfer : {false, true}) {
                auto target = transfer ? token_type::parse(std::string(body)).value() : token_type::parse(body).value();
                auto child = target.template get<token_type>("child").take_value();
                ASSERT_TRUE(child.has_value());
                const char* cp = child->view().data();
                target = std::move(*child);
                EXPECT_TRUE(target.view() == exp && target.view().data() == cp && child->view() == empty);
            }
        }
        const std::string leaf = "{\"text\":\"" + payload + "\"}", pair_body = "{\"left\":{},\"right\":" + leaf + "}";
        auto owner = token_type::parse(std::string(pair_body)).value();
        const auto borrowed = ruvia::json_object_view::parse(owner.view()).value();
        auto right = borrowed.template get<token_type>("right").take_value();
        auto target = std::move(*owner.template get<token_type>("left").take_value());
        target = std::move(*right);
        auto former = std::move(owner).take_string();
        former[pair_body.find(payload)] = '!';
        EXPECT_EQ(target.template get<std::string>("text").take_value(), payload);

        auto root = token_type::parse(std::string(" \n" + leaf + "\t")).value(), reparsed = token_type::parse(root.view()).value();
        root = std::move(reparsed);
        std::string invalid = "{\"unterminated\":";
        EXPECT_TRUE(reparsed.view() == empty && root.view() == leaf && !token_type::parse(std::move(invalid)).has_value() && invalid == "{\"unterminated\":");
    };
    check_token.template operator()<ruvia::json_value>("null");
    check_token.template operator()<ruvia::json_object>("{}");

    auto dec_target = ruvia::json_value::parse(R"({"{\"found\":true}":0})").value();
    ruvia::json_value dec_src;
    ASSERT_TRUE(dec_target.for_each_field([&](std::string_view k, const auto&) {
        dec_src = ruvia::json_value::parse(k).value();
        return true;
    }));
    dec_target = std::move(dec_src);
    EXPECT_TRUE(dec_src.is_null() && dec_target.get<bool>("found").take_value() == true);

    auto holder = ruvia::parse_json<json_token_holder>(R"({"object":{"keep":true},"items":[[1,2]]})").value();
    ruvia::json_object moved_obj(std::move(holder.ensure<"object">()));
    json_token_holder dst_holder;
    dst_holder.set<"object">(std::move(moved_obj)).ensure<"items">().push_back(std::move(holder.ensure<"items">()[0]));
    EXPECT_TRUE(ruvia::to_json(holder) == R"({"object":{},"items":[null]})" && ruvia::to_json(dst_holder) == R"({"object":{"keep":true},"items":[[1,2]]})");
    dst_holder.set<"object">(std::move(dst_holder.ensure<"object">()));
    EXPECT_EQ(ruvia::to_json(dst_holder), R"({"object":{"keep":true},"items":[[1,2]]})");
}

TEST(Ruvia, json_value_pointer_edges_traversal_exceptions_and_model_extraction) {
    // Classification, RFC 6901 edges (empty key, ~01, leading-zero/overflow index), early-stop & throwing visitors.
    const ruvia::json_object empty_jobj;
    EXPECT_TRUE(ruvia::json_value::parse(R"({"name":"ada"})").value().is_object() && ruvia::json_value::parse("[1,2]").value().is_array() && ruvia::json_value::parse("null").value().is_null() && !ruvia::json_value::parse(R"({"name":"ada"} trailing)").has_value() && !ruvia::json_object::parse("[1,2]").has_value() && !ruvia::json_object::parse("null").has_value() && empty_jobj.view() == "{}");

    constexpr std::string_view ptr_src = R"( {"":[null],"key":[{"a/b":"value","~1":7}],"duplicate":1,"\u0064uplicate":2} )";
    const auto ptr_root = ruvia::json_value::parse(ptr_src).value();
    expect_ptr(ptr_root, "/key/0/a~1b", R"("value")");
    expect_ptr(ptr_root, "/key/0/~01", "7");
    expect_ptr(ptr_root, "//0", "null");
    for (const auto bad : {"key", "/missing", "/duplicate", "/key/-", "/key/01", "/key/+0", "/key/1", "/key/9223372036854775808000", "/key/0/~2", "/key/0/~", "/key/0/a~1b/0"}) {
        EXPECT_FALSE(ptr_root.visit_pointer(bad, [](const auto&) {
            ADD_FAILURE();
        })) << bad;
    }

    const auto expect_rep = []<typename val_type>(std::string_view wire, std::string_view key) {
        const auto obj = ruvia::json_object::parse(wire).value();
        expect_empty_lookup(obj.get<val_type>(key), lookup_status::repeated);
    };
    expect_rep.template operator()<std::string>(R"({"na\u006de":"first","name":"second"})", "name");
    expect_rep.template operator()<std::int32_t>(R"({"count":"text","count":2})", "count");
    expect_rep.template operator()<json_object_child>(R"({"child":{"name":"ada"},"child":{"name":"bob"}})", "child");
    expect_rep.template operator()<std::int32_t>(R"({"k":1,"k":2,"k":3})", "k");

    const auto arr3 = ruvia::json_value::parse("[1, \n 2,\t3]").value(), obj3 = ruvia::json_value::parse(R"({"a":1,"b":2,"c":3})").value();
    const auto unexpected = [](const auto&...) {
        ADD_FAILURE();
        return true;
    };
    const auto empty_arr = ruvia::json_value::parse("[]").value(), empty_o = ruvia::json_value::parse("{}").value(), one_v = ruvia::json_value::parse("1").value();
    EXPECT_TRUE(empty_arr.for_each_element(unexpected) && empty_o.for_each_field(unexpected) && !one_v.for_each_element(unexpected));
    for (const auto& [stop_at, exp_calls] : {std::pair{1, 1}, std::pair{2, 2}, std::pair{4, 3}}) {
        int c = 0;
        EXPECT_EQ(obj3.for_each_field([&](std::string_view, const auto&) {
            return ++c < stop_at;
        }),
            exp_calls < stop_at);
        EXPECT_EQ(c, exp_calls);
    }
    EXPECT_TRUE(ruvia::json_value::parse("[1]").value() == ruvia::json_value::parse("[1]").value() && ruvia::json_value::parse("[1]").value() != ruvia::json_value::parse("[1.0]").value());
    EXPECT_THROW((void)arr3.for_each_element([](const auto&) -> bool {
        throw std::runtime_error("stop");
    }),
        std::runtime_error);
    const auto big_esc_key = ruvia::json_value::parse("{\"" + std::string(256, 'k') + "\\u0061\":1}").value();
    EXPECT_THROW((void)big_esc_key.for_each_field([](std::string_view k, const auto&) {
        if (k.ends_with('a')) {
            throw std::runtime_error("visitor");
        }
        return true;
    }),
        std::runtime_error);

    // Root/field get<Model> with rules, form/JSON decoded keys & malformed-unknown validation.
    const auto get_root = []<typename val_type>(std::string_view wire) {
        const auto parsed = ruvia::json_value::parse(wire).value();
        return parsed.get<val_type>();
    };
    EXPECT_TRUE(get_root.template operator()<json_object_envelope>(R"({"child":{"name":"ada"},"items":[{"name":"grace"}]})").has_value() && !get_root.template operator()<json_object_envelope>(R"({"child":{}})").has_value() && !get_root.template operator()<json_object_envelope>(R"({"child":{"name":"ada"},"items":[{}]})").has_value() && get_root.template operator()<std::uint64_t>("9007199254740993") == 9007199254740993ULL && get_root.template operator()<json_validated_child>(R"({"name":"ada"})").has_value() && !get_root.template operator()<json_validated_child>(R"({"name":"ab"})").has_value());
    const auto obj_rule = ruvia::json_object::parse(R"({"good":{"name":"ada"},"bad":{"name":"ab"}})").value();
    const auto name_val = ruvia::json_value::parse(R"({"name":"ada"})").value(), arr_val = ruvia::json_value::parse("[1]").value();
    EXPECT_TRUE(obj_rule.get<json_validated_child>("good").take_value().has_value());
    expect_empty_lookup(obj_rule.get<json_validated_child>("bad"), lookup_status::found);
    expect_empty_lookup(name_val.get<std::int32_t>("name"), lookup_status::found);
    expect_empty_lookup(arr_val.get<std::int32_t>("age"), lookup_status::absent);

    const auto bom = ruvia::parse_json<accessor_surface_request>("\xEF\xBB\xBF {\"message\":\"ok\"}");
    ASSERT_TRUE(bom.has_value());
    EXPECT_EQ(ruvia::to_json(*bom), R"({"message":"ok"})");
    EXPECT_FALSE(ruvia::parse_json<accessor_surface_request>("{\"message\":\xEF\xBB\xBF\"ok\"}").has_value());
    const auto dec_key = ruvia::parse_json<accessor_surface_request>(R"({"mess\u0061ge":"ready"})").value();
    EXPECT_EQ(dec_key.get<"message">(), "ready");
    std::string fbuf("message=form-owned");
    const auto fparsed = ruvia::parse_form<accessor_surface_request>(fbuf).value();
    fbuf.assign(fbuf.size(), 'x');
    const auto f_lit = ruvia::parse_form<accessor_surface_request>("message=100%&unknown=%G0&%0G=ignored").value();
    const auto f_val = ruvia::parse_form<accessor_surface_request>("message=hello+world&unknown=%00%26%3D%FF&%75nknown=value").value();
    EXPECT_TRUE(fparsed.get<"message">() == "form-owned" && f_lit.get<"message">() == "100%" && f_val.get<"message">() == "hello world");
    for (const auto bad : {R"({"message":"ready","unknown":[1,]})", R"({"message":"ready","unknown":"\ud83d"})", R"({"message":"first","message":{"broken":}})", R"({"message":"first","message":"\ud83d"})", R"({"message":"first","message":"second"})"}) {
        EXPECT_FALSE(ruvia::parse_json<accessor_surface_request>(bad).has_value()) << bad;
    }
    EXPECT_FALSE(ruvia::parse_json<accessor_surface_request>(R"({"message":"ready","unknown":)" + std::string(70, '[') + std::string(70, ']') + "}").has_value());
}

TEST(Ruvia, validator_rules_numeric_precision_and_email) {
    validator v;
    v.value(std::optional<std::string>{"x"}, "present").required();
    v.value(std::optional<std::string>{}, "absent").required("absent is required");
    const std::optional<std::string> abc{"abc"};
    v.value(abc, "f").min_bytes(2, "short").max_bytes(5, "long").min_chars(2, "short").max_chars(5, "long");
    v.value(abc, "f").min_bytes(5, "short").max_bytes(2, "long");
    v.value(std::optional<std::string>{}, "g").min_bytes(100, "short");
    v.value(std::optional<int>{5}, "n").between(1, 10);
    v.value(std::optional<int>{5}, "n").between(6, 10);
    v.value(std::optional<int>{5}, "high").between(1, 3);
    v.value(std::optional<int>{1}, "atMin").between(1, 10);
    v.value(std::optional<int>{10}, "atMax").between(1, 10);
    v.value(std::optional<int>{}, "absent").between(1, 3);
    v.value(std::optional<std::string>{"b"}, "s").one_of({"a", "b", "c"});
    v.value(std::optional<std::string>{"b"}, "s").one_of({"x", "y"});
    v.value(std::optional<std::string>{}, "a").one_of({"x", "y"});
    v.value(std::optional<double>{0.5}, "d").between(0.0, 1.0);
    v.value(std::optional<double>{-0.1}, "d").between(0.0, 1.0);
    v.value(std::optional<double>{1.1}, "d").between(0.0, 1.0);
    expect_issue_codes(v, {"required", "too_small", "too_big", "too_small", "too_big", "one_of", "too_small", "too_big"});

    constexpr auto inf = std::numeric_limits<double>::infinity(), nan = std::numeric_limits<double>::quiet_NaN();
    constexpr auto u64_max = (std::numeric_limits<std::uint64_t>::max)(), i64_max_u = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
    constexpr auto i64_min = (std::numeric_limits<std::int64_t>::min)(), i64_max = (std::numeric_limits<std::int64_t>::max)();
    (void)i64_max_u;
    validator ok, bad;
    const auto r_ok = [&](auto val, auto lo, auto hi) {
        ok.value(std::optional{val}, "k").between(lo, hi);
    };
    const auto r_bad = [&](auto val, auto lo, auto hi) {
        bad.value(std::optional{val}, "k").between(lo, hi);
    };
    for (const int n : {1, 5, 10}) {
        r_ok(bounded_value{n}, value_bound{1}, value_bound{10});
    }
    ok.value(std::optional<bounded_value>{}, "k").between(value_bound{1}, value_bound{10});
    r_ok(std::uint64_t{5}, -1, 10);
    r_ok(std::int64_t{5}, 0U, 10U);
    r_ok(u64_max, 0, u64_max);
    r_ok(1, std::int64_t{-1}, std::uint64_t{10});
    r_ok(18446744073709549568.0, 0, u64_max);
    r_ok(-9223372036854775808.0, i64_min, 0);
    r_ok(std::uint64_t{9007199254740993ULL}, 9007199254740992.0, 9007199254740994.0);
    r_ok(-1, -1.5, -0.5);
    r_ok(0U, -0.5, 0.5);
    r_ok(1, 0.5, 1.5);
    r_ok(u64_max, -inf, inf);
    r_ok(nan, i64_min, u64_max);
    EXPECT_TRUE(ok.ok());

    validator prices;
    prices.value(ruvia::decimal("1.20"), "exact").between("1.2", std::string_view("1.200"));
    prices.value(ruvia::decimal("1.199999999999999999999999999"), "low").between("1.2", "2");
    prices.value(ruvia::decimal("1.200000000000000000000000001"), "high").between("1", "1.2");
    expect_issue_codes(prices, {"too_small", "too_big"});

    r_bad(bounded_value{0}, value_bound{1}, value_bound{10});
    r_bad(bounded_value{11}, value_bound{1}, value_bound{10});
    r_bad(std::int64_t{-1}, 0U, 10U);
    r_bad(std::uint64_t{5}, -10, -1);
    r_bad(u64_max, 0, i64_max);
    r_bad(18446744073709551616.0, 0, u64_max);
    r_bad(9223372036854775808.0, 0, i64_max);
    r_bad(-9223372036854775808.0, i64_min + 1, 0);
    r_bad(9007199254740992.0, 9007199254740993ULL, u64_max);
    r_bad(std::uint64_t{9007199254740993ULL}, 0.0, 9007199254740992.0);
    r_bad(0U, 0.5, 1.0);
    r_bad(0, -1.0, -0.5);
    r_bad(inf, 0, u64_max);
    r_bad(-inf, i64_min, 0);
    expect_issue_codes(bad, {"too_small", "too_big", "too_small", "too_big", "too_big", "too_big", "too_big", "too_small", "too_small", "too_big", "too_small", "too_big", "too_big", "too_small"});

    for (const auto body : {R"({"unsigned_limit":18446744073709549568})", R"({"signed_limit":9223372036854774784})", R"({"signed_limit":-9223372036854774784})", R"({"exact_minimum":9007199254740994})"}) {
        EXPECT_TRUE(ruvia::parse_json<precise_numeric_bounds>(body).has_value()) << body;
    }
    for (const auto& [body, code] : {std::pair{R"({"unsigned_limit":18446744073709551616})", "too_big"}, std::pair{R"({"signed_limit":9223372036854775808})", "too_big"}, std::pair{R"({"signed_limit":-9223372036854775808})", "too_small"}, std::pair{R"({"exact_minimum":9007199254740992})", "too_small"}}) {
        const auto rej = ruvia::parse_json<precise_numeric_bounds>(body);
        ASSERT_FALSE(rej.has_value());
        EXPECT_EQ(rej.error().issues()[0].code(), code);
    }
    for (const auto* good_mail : {R"({"mail":"user@example.com"})", R"({"mail":"first.last@sub.example.co.uk"})", R"({"mail":"用户@例子.测试"})"}) {
        EXPECT_TRUE(ruvia::parse_json<email_rule_model>(good_mail).has_value());
    }
    for (const auto* bad_mail : {R"({"mail":"a@.b"})", R"({"mail":"a@b.c."})", R"({"mail":"a@b..c"})", R"({"mail":"a@@b.c"})", R"({"mail":"a@b@c.d"})", R"({"mail":"@example.com"})", R"({"mail":"user@example"})"}) {
        expect_parse_issue(ruvia::parse_json<email_rule_model>(bad_mail), parse_code::validation_failed, "mail", "email");
    }
}

TEST(Ruvia, validator_patterns_diagnostics_utf8_truncation_and_value_semantics) {
    for (const auto& [val, hit] : {std::pair{"-", true}, std::pair{".", true}, std::pair{"/", true}, std::pair{"0", true}, std::pair{",", false}, std::pair{"1", false}, std::pair{"a", false}}) {
        check_character_class_rule<"pattern_lower">(val, hit);
        check_character_class_rule<"pattern_not_lower">(val, !hit);
    }
    for (const auto& [val, hit] : {std::pair{"A", true}, std::pair{"Z", true}, std::pair{"\\", true}, std::pair{"]", true}, std::pair{"@", false}, std::pair{"^", false}, std::pair{"a", false}}) {
        check_character_class_rule<"pattern_upper">(val, hit);
        check_character_class_rule<"pattern_not_upper">(val, !hit);
    }
    for (const auto& [val, hit] : {std::pair{"0", true}, std::pair{"9", true}, std::pair{"d", false}, std::pair{"00", false}}) {
        check_character_class_rule<"pattern_digits">(val, hit);
    }
    for (const auto& [val, hit] : {std::pair{"a", true}, std::pair{"-", true}, std::pair{"b", false}}) {
        check_character_class_rule<"pattern_tail">(val, hit);
    }
    for (const auto& [val, hit] : {std::pair{"a", true}, std::pair{"-", true}, std::pair{"z", true}, std::pair{"m", false}}) {
        check_character_class_rule<"pattern_escaped_dash">(val, hit);
    }

    bounded_pattern_rules pat;
    pat.set<"wide_class">(std::string(4096, 'b'));
    EXPECT_TRUE(ruvia::validate_model(pat).ok());
    pat.set<"wide_class">("ba");
    const auto vr = ruvia::validate_model(pat);
    pat.reset<"wide_class">().set<"backtracking">("aaab");
    auto ok_bt = ruvia::validate_model(pat);
    pat.set<"backtracking">(std::string(4096, 'a'));
    const auto fail_bt = ruvia::validate_model(pat);
    ASSERT_TRUE(vr.issues().size() == 1U && ok_bt.ok() && fail_bt.issues().size() == 1U);
    expect_issue(fail_bt.issues().front(), "backtracking", "pattern", "pattern match limit exceeded");

    static_assert(std::is_nothrow_move_constructible_v<ruvia::validation_issue>);
    EXPECT_TRUE(std::move(ok_bt).take_issues().empty() && ok_bt.ok());

    validator utf, bad_utf, orig;
    std::string long_msg(ruvia::max_validation_text_bytes - 1, 'x');
    long_msg += "中文";
    utf.add("field", "code", long_msg);
    bad_utf.add("字段\xFFsuffix", "invalid\xED\xA0\x80", "message\xE2\x82");
    EXPECT_EQ(utf.issues()[0].message(), std::string_view(long_msg).substr(0, ruvia::max_validation_text_bytes - 1));
    expect_issue(bad_utf.issues().front(), "字段", "invalid", "message");

    const std::string f128(128, 'f'), c96(96, 'c'), m256(256, 'm');
    orig.add(f128, c96, m256);
    orig.add("secondary", "invalid", "second issue");
    auto copied = orig, moved = std::move(orig);
    auto* alias = &moved;
    moved = *alias;
    moved = std::move(*alias);
    const auto taken = std::move(moved).take_issues();
    ASSERT_TRUE(orig.ok() && taken.size() == 2U);
    expect_issue(taken[0], f128, c96, m256);
    auto issue_copy = copied.issues().front();
    auto* ialias = &issue_copy;
    issue_copy = *ialias;
    issue_copy = std::move(*ialias);
    expect_issue(issue_copy, f128, c96, m256);

    lazy_path_envelope env;
    env.set<"label">("");
    for (int i = 0; i < 80; ++i) {
        env.ensure<"items">().emplace_back().set<"value">(-1);
    }
    env.ensure<"boxed">().emplace_back().set<"value">(-2);
    const auto many = ruvia::validate_model(env);
    ASSERT_EQ(many.issues().size(), 82U);
    EXPECT_EQ(many.issues().front().field(), "items[0].value");
    EXPECT_EQ(many.issues()[79].field(), "items[79].value");
    EXPECT_EQ(many.issues()[80].field(), "boxed[0].value");
    EXPECT_EQ(many.issues().back().field(), "field_name_longer_than_small_string_storage");

    constexpr std::string_view pfx = "items[0].";
    const std::string f_pfx(ruvia::max_validation_text_bytes - pfx.size() - 1, 'x');
    expect_parse_issue(ruvia::parse_json<lazy_path_envelope>(R"({"field_name_longer_than_small_string_storage":"ok","items":[{")" + f_pfx + "\xE9\x9B\xAA\":1}]}", {.limits_ = {.reject_unknown_fields_ = true}}), parse_code::invalid_format, std::string(pfx).append(f_pfx), "unknown_field");
}

TEST(Ruvia, zero_copy_take_self_aliasing_append_nested_validator_skip_and_single_pass_indexing) {
    std::string raw = R"({"mail":")" + std::string(160, 'm') + R"("})";
    const char* raw_ptr = raw.data();
    auto tok = ruvia::parse_json<ruvia::json_object>(std::move(raw)).value();
    EXPECT_EQ(tok.view().data(), raw_ptr);
    const std::string ext = std::move(tok).take_string();
    auto copy = ruvia::json_object::parse(ext).value();
    const std::string copied_json = std::move(copy).take_string();
    EXPECT_TRUE(ext.data() == raw_ptr && tok.view() == "{}" && copied_json == ext && copied_json.data() != ext.data());

    email_rule_model em;
    std::string addr = std::string(160, 'a') + "@example.com";
    const char* addr_ptr = addr.data();
    em.set<"mail">(std::move(addr));
    const auto taken_mail = std::move(em).take<"mail">();
    EXPECT_EQ(taken_mail.data(), addr_ptr);
    EXPECT_THROW((void)std::move(em).take<"mail">(), std::logic_error);

    // Self-aliasing and empty-buffer append_json_string / append_json_member_key.
    std::string s_out(200, 'a'), k_out(128, 'x'), empty_s, empty_k;
    s_out[10] = '"';
    s_out[20] = '\n';
    s_out.shrink_to_fit();
    const auto s_orig = s_out;
    ruvia::append_json_string(s_out, std::string_view(s_out));
    const auto s_dec = ruvia::json_value::parse(std::string_view(s_out).substr(s_orig.size())).value();
    EXPECT_EQ(s_dec.get<std::string>(), s_orig);
    k_out[9] = '\t';
    k_out.shrink_to_fit();
    const auto k_pfx = k_out;
    EXPECT_TRUE(ruvia::append_json_member_key(k_out, std::string_view(k_out).substr(9)) && k_out == k_pfx + R"(,"\t)" + k_pfx.substr(10) + R"(":)");
    ruvia::append_json_string(empty_s, std::string_view(empty_s.data(), 1));
    EXPECT_TRUE(empty_s == R"("\u0000")" && ruvia::append_json_member_key(empty_k, std::string_view(empty_k.data(), 1)) && empty_k == R"(,"\u0000":)");

    // Nested validators skip when outer parse fails; manual missing default validate_model does not throw.
    constexpr ruvia::json_parse_options strict{.limits_ = {.reject_unknown_fields_ = true}};
    for (const auto& [body, opts] : {std::pair{R"({"unknown":1,"count":1,"child":{"id":1}})", strict}, std::pair{R"({"unknown":1,"count":1,"items":[{"id":1}]})", strict}, std::pair{R"({"unknown":1,"count":1,"by_key":{"a":{"id":1}}})", strict}, std::pair{R"({"count":"bad","child":{"id":1}})", ruvia::json_parse_options{}}, std::pair{R"({"count":"bad","items":[{"id":1}]})", ruvia::json_parse_options{}}, std::pair{R"({"count":"bad","by_key":{"a":{"id":1}}})", ruvia::json_parse_options{}}}) {
        EXPECT_EQ(ruvia::parse_json<nested_default_validated_parent>(body, opts).error().code(), parse_code::invalid_format) << body;
    }
    nested_default_validated_child manual;
    manual.set<"id">(25);
    EXPECT_TRUE(ruvia::validate_model(manual).ok());
    EXPECT_EQ(manual.try_get<"limit">(), nullptr);
    manual.set<"limit">(10);
    const auto manual_v = ruvia::validate_model(manual);
    ASSERT_EQ(manual_v.issues().size(), 1U);
    expect_issue(manual_v.issues().front(), "id", "range", "id exceeds limit");
    const auto ok_parent = ruvia::parse_json<nested_default_validated_parent>(R"({"count":1,"child":{"id":5}})").value();
    EXPECT_EQ(ok_parent.get<"child">().get<"limit">(), 10);
    expect_parse_issue(ruvia::parse_json<nested_default_validated_parent>(R"({"count":1,"child":{"id":25}})"), parse_code::validation_failed, "child.id", "range", "id exceeds limit");
    expect_parse_issue(ruvia::parse_json<nested_default_validated_parent>(R"({"count":1,"items":[{"id":25}]})"), parse_code::validation_failed, "items[0].id", "range", "id exceeds limit");
    expect_parse_issue(ruvia::parse_json<nested_default_validated_parent>(R"({"count":1,"by_key":{"a":{"id":25}}})"), parse_code::validation_failed, "by_key.a.id", "range", "id exceeds limit");

    // Required tagged_variant skips first alternative's RUVIA_INITIAL when empty/malformed/other-case.
    throwing_variant_initial_calls = 0;
    required_throwing_variant_host host, host_moved(std::move(host));
    const auto ok_host = ruvia::parse_json<required_throwing_variant_host>(R"({"payload":{"kind":"second","code":42}})").value();
    EXPECT_TRUE(!host_moved.has_value<"payload">() && ruvia::parse_json<required_throwing_variant_host>(R"({"payload":123})").error().code() == parse_code::invalid_format && ok_host.get<"payload">().get<plain_leaf_variant_alt>().get<"code">() == 42 && throwing_variant_initial_calls == 0U);

    // Single-pass wide_single_pass_model -> json_object/json_value + embedded depth 63/64 limit.
    wide_single_pass_model wide;
    ruvia::model_map<std::int32_t> map;
    for (int i = 0; i < 10; ++i) {
        map.insert_or_assign("m" + std::to_string(i), i * 3);
    }
    map.insert_or_assign("es\"c\tkey", 99);
    wide.set<"f0">(-42).set<"f1">(true).set<"f2">("plain and \"escaped\"\n雪").set<"f3">(9007199254740993ULL).set<"f4">(ruvia::decimal("123.4500")).set<"f5">(ruvia::decimal("-0.0625")).set<"f6">(std::vector<std::byte>{std::byte{0xDE}, std::byte{0xAD}, std::byte{0x01}}).set<"f7">(ruvia::uuid("550e8400-e29b-41d4-a716-446655440000")).set<"f8">(indexed_codec_mode::beta).set<"f9">(std::move(map)).set<"f10">(ruvia::json_value::parse(" \n {\"inner\":[10,{\"\\u007a\":20}],\"w0\":0,\"w1\":1,\"w2\":2,\"w3\":3,\"w4\":4,\"w5\":5,\"w6\":6,\"w7\":7,\"w8\":8} \t ").value()).set<"f11">(std::numeric_limits<double>::infinity());
    const ruvia::json_object w_obj(wide);
    const ruvia::json_value w_val(wide);
    EXPECT_TRUE(w_obj.view() == ruvia::to_json(wide) && w_val.view() == w_obj.view() && w_obj.get<std::string>("k\"3").take_value() == "9007199254740993" && w_obj.get<indexed_codec_mode>("k\n8").take_value() == indexed_codec_mode::beta);
    expect_ptr(w_val, "/f9/es\"c\tkey", "99");
    expect_ptr(w_val, "/f10/inner/1/z", "20");
    expect_ptr(w_val, "/f11", "null");
    const auto w_rt = ruvia::from_json<wide_single_pass_model>(w_obj).value();
    EXPECT_TRUE(w_rt.get<"f8">() == indexed_codec_mode::beta && w_rt.get<"f9">().at("es\"c\tkey") == 99 && w_rt.is_null<"f11">());

    codec_dynamic deep_holder;
    deep_holder.set<"object">(ruvia::json_object{}).set<"value">(ruvia::json_value::parse(std::string(63, '[') + "0" + std::string(63, ']')).value());
    const ruvia::json_object at_limit(deep_holder);
    EXPECT_EQ(at_limit.view(), ruvia::to_json(deep_holder));
    deep_holder.set<"value">(ruvia::json_value::parse(std::string(64, '[') + "0" + std::string(64, ']')).value());
    EXPECT_THROW((void)ruvia::json_object(deep_holder), std::length_error);
    EXPECT_THROW((void)ruvia::json_value(deep_holder), std::length_error);

    // Mixed array positions & duplicate sorted keys across ownership changes + indexed from_json edge cases.
    constexpr std::string_view mix_wire = R"({"value":[0,1,2,3,4,5,6,7,8,{"z":[[9],[10],11,12,13],"a":1,"b":2,"c":3,"d":4,"e":5,"f":6,"g":7,"h":8},11],"object":{"a":1,"b":2,"c":3,"d":4,"e":5,"f":6,"g":7,"h":8,"\u0068":9,"i":10}})";
    const auto mix_src = ruvia::json_value::parse(mix_wire).value();
    EXPECT_FALSE(ruvia::from_json<codec_dynamic>(mix_src, {.limits_ = {.max_array_elements_ = 17}}));
    const ruvia::json_value rebuilt(ruvia::from_json<codec_dynamic>(mix_src, {.limits_ = {.max_array_elements_ = 18}}).value());
    EXPECT_EQ(rebuilt.view(), mix_wire);
    EXPECT_TRUE(rebuilt.visit_pointer("/value", [](const ruvia::json_value& val) {
        const auto cp = val.clone();
        expect_ptr(cp, "/9/z/1/0", "10");
        expect_ptr(cp, "/10", "11");
    }));
    EXPECT_TRUE(rebuilt.visit_pointer("/object", [](const ruvia::json_value& obj) {
        EXPECT_TRUE(obj.get<int>("h").status() == lookup_status::repeated && obj.get<int>("i").take_value() == 10);
    }));

    using tagged = ruvia::tagged_variant<"type", ruvia::tagged_case<"empty", codec_empty>, ruvia::tagged_case<"leaf", codec_leaf>>;
    EXPECT_TRUE(ruvia::from_json<codec_empty>(ruvia::json_object{}).has_value() && !ruvia::from_json<codec_empty>(ruvia::json_value{}).has_value());
    expect_parse_issue(ruvia::from_json<tagged>(ruvia::json_object{}), parse_code::invalid_format, "type", "required");
    const auto late_esc = ruvia::json_object::parse(R"({"wire\"id":77,"text":"ok","ty\u0070e":"le\u0061f"})").value();
    EXPECT_EQ(ruvia::from_json<tagged>(late_esc, strict).value(), ruvia::parse_json<tagged>(late_esc.view(), strict).value());
    expect_parse_issue(ruvia::from_json<tagged>(ruvia::json_object::parse(R"({"type":1,"wire\"id":77,"type":"leaf"})").value()), parse_code::invalid_format, "type", "duplicate");

    codec_dynamic extracted_owned;
    {
        std::string transient = R"({"value":{"nested":[1,2,3]},"object":{"\u006b":"retained"}})";
        extracted_owned = ruvia::from_json<codec_dynamic>(ruvia::json_object::parse(transient).value()).value();
        transient.assign(transient.size(), '!');
    }
    const auto arr_holder = ruvia::json_object::parse(R"({"value":[1,2,3],"object":{}})").value();
    EXPECT_TRUE(extracted_owned.get<"object">().get<std::string>("k").take_value() == "retained" && !ruvia::from_json<codec_dynamic>(arr_holder, {.limits_ = {.max_array_elements_ = 2}}).has_value() && ruvia::from_json<codec_dynamic>(arr_holder, {.limits_ = {.max_array_elements_ = 3}}).has_value());

    // from_json supports model containers/scalars and inherits coerce_scalars_ from the parsed token.
    const auto coerced_tok = ruvia::json_value::parse(R"([{"id":"7","label":99}])", {.coerce_scalars_ = true}).value();
    const auto coerced_items = ruvia::from_json<ruvia::model_array<nested_model_item>>(coerced_tok);
    ASSERT_TRUE(coerced_items.has_value());
    EXPECT_TRUE(coerced_items->size() == 1U && (*coerced_items)[0].get<"id">() == 7U && (*coerced_items)[0].get<"label">() == "99");

    // mutable_json(model) materializes an editable object directly.
    nested_model_item item_model;
    item_model.set<"id">(12).set<"label">("seed");
    ruvia::mutable_json editable_model(item_model);
    EXPECT_TRUE(editable_model.is_object() && editable_model.contains("id") && editable_model.erase("label"));
    editable_model.set("extra", std::string("ok"));
    EXPECT_EQ(editable_model.to_json_string(), R"({"id":12,"extra":"ok"})");
}

TEST(Ruvia, json_builder_serializes_request_and_response_payloads) {
    static_assert(ruvia::json_serializable<ruvia::mutable_json>);
    ruvia::test_app app;
    app.controller<json_builder_controller>();
    const auto object = ruvia::json_object::parse(" \n {\"id\":9007199254740993.0} \t").value();
    const auto response = app.dispatch(ruvia::test_request::post("/json/annotate").json(ruvia::mutable_json(object)));
    EXPECT_EQ(response.header("Content-Type"), "application/json");
    EXPECT_EQ(response.body(), R"({"id":9007199254740993.0,"accepted":true})");
}

TEST(Ruvia, from_json_tightens_duplicate_policy_for_indexed_dynamic_subtrees) {
    constexpr ruvia::json_parse_options strict{.reject_duplicate_keys_ = true};
    for (const auto wire : {R"({"value":[{"a":1,"\u0061":2}],"object":{}})", R"({"value":true,"object":{"nested":{"z":1,"a":2,"b":3,"c":4,"d":5,"e":6,"f":7,"g":8,"\u0061":9}}})"}) {
        const auto object = ruvia::json_object::parse(wire).value();
        const auto value = ruvia::json_value::parse(wire).value();
        EXPECT_TRUE(ruvia::from_json<codec_dynamic>(object).has_value());
        EXPECT_FALSE(ruvia::parse_json<codec_dynamic>(wire, strict).has_value());
        EXPECT_FALSE(ruvia::from_json<codec_dynamic>(object, strict).has_value());
        EXPECT_FALSE(ruvia::from_json<codec_dynamic>(value, strict).has_value());
    }

    std::string wide = R"({"value":true,"object":{"z":0)";
    for (int i = 0; i < 65; ++i) {
        wide.append(",\"k").append(std::to_string(i)).append("\":0");
    }
    const auto unique = ruvia::json_object::parse(wide + "}}").value();
    EXPECT_TRUE(ruvia::from_json<codec_dynamic>(unique, strict).has_value());
    const auto repeated = ruvia::json_object::parse(wide + R"(,"\u007a":1}})").value();
    EXPECT_FALSE(ruvia::from_json<codec_dynamic>(repeated, strict).has_value());
}

namespace {

RUVIA_MODEL(coerce_nested_item,
    RUVIA_REQUIRED_FIELD(key, std::string),
    RUVIA_REQUIRED_FIELD(count, std::int64_t),
    RUVIA_REQUIRED_FIELD(enabled, bool));

RUVIA_MODEL(coerce_test_model,
    RUVIA_REQUIRED_FIELD(name, std::string),
    RUVIA_REQUIRED_FIELD(flag_str, std::string),
    RUVIA_REQUIRED_FIELD(age, std::int64_t),
    RUVIA_REQUIRED_FIELD(flag_int, std::int64_t),
    RUVIA_REQUIRED_FIELD(ratio, double),
    RUVIA_REQUIRED_FIELD(active, bool),
    RUVIA_REQUIRED_FIELD(muted, bool),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::int64_t>),
    RUVIA_OPTIONAL_FIELD(nested, coerce_nested_item),
    RUVIA_OPTIONAL_FIELD(meta, ruvia::model_map<std::string>));

RUVIA_MODEL(bracket_filter_item,
    RUVIA_REQUIRED_FIELD(key, std::string),
    RUVIA_REQUIRED_FIELD(condition, std::string),
    RUVIA_OPTIONAL_FIELD(value, std::string));

RUVIA_MODEL(bracket_tls_config,
    RUVIA_REQUIRED_FIELD(sni, std::string),
    RUVIA_OPTIONAL_FIELD(allow_insecure, bool, RUVIA_DEFAULT_VALUE(false)));

RUVIA_MODEL(bracket_form_model,
    RUVIA_OPTIONAL_FIELD(filter, ruvia::model_array<bracket_filter_item>),
    RUVIA_OPTIONAL_FIELD(group_id, ruvia::model_array<std::int64_t>),
    RUVIA_OPTIONAL_FIELD(tls, bracket_tls_config),
    RUVIA_OPTIONAL_FIELD(meta, ruvia::model_map<std::string>));

RUVIA_MODEL(optional_array_model,
    RUVIA_REQUIRED_FIELD(nums, ruvia::model_array<std::optional<std::int32_t>>),
    RUVIA_OPTIONAL_FIELD(labels, ruvia::model_array<std::optional<std::string>>),
    RUVIA_OPTIONAL_FIELD(children, ruvia::model_array<std::optional<nested_model_item>>));

RUVIA_MODEL(form_binary_roundtrip_model,
    RUVIA_REQUIRED_FIELD(b64, std::vector<std::byte>, RUVIA_BYTES_BASE64),
    RUVIA_REQUIRED_FIELD(b64url, std::vector<std::byte>, RUVIA_BYTES_BASE64URL),
    RUVIA_REQUIRED_FIELD(hex, std::vector<std::byte>, RUVIA_BYTES_HEX));

using raw_json_branch = ruvia::tagged_variant<"kind", ruvia::tagged_case<"leaf", codec_leaf>, ruvia::tagged_case<"empty", codec_empty>>;
RUVIA_MODEL(raw_json_and_variant_model,
    RUVIA_REQUIRED_FIELD(payload, std::string, RUVIA_RAW_JSON),
    RUVIA_REQUIRED_FIELD(branch, raw_json_branch),
    RUVIA_OPTIONAL_FIELD(nums, ruvia::model_array<std::optional<std::int32_t>>));

}  // namespace

TEST(Ruvia, json_coerce_scalars_supports_safe_opt_in_conversion_and_rejects_invalid_values) {
    constexpr std::string_view wire = R"({
        "name": 42,
        "flag_str": true,
        "age": "123",
        "flag_int": true,
        "ratio": "3.25",
        "active": "1",
        "muted": 0,
        "tags": ["10", false, 30],
        "nested": {"key": 99, "count": "7", "enabled": "false"},
        "meta": {"a": 1, "b": false}
    })";
    // Strict by default.
    EXPECT_FALSE(ruvia::parse_json<coerce_test_model>(wire).has_value());

    constexpr ruvia::json_parse_options coerce{.coerce_scalars_ = true};
    const auto parsed = ruvia::parse_json<coerce_test_model>(wire, coerce);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message();
    EXPECT_EQ(parsed->get<"name">(), "42");
    EXPECT_EQ(parsed->get<"flag_str">(), "true");
    EXPECT_EQ(parsed->get<"age">(), 123);
    EXPECT_EQ(parsed->get<"flag_int">(), 1);
    EXPECT_DOUBLE_EQ(parsed->get<"ratio">(), 3.25);
    EXPECT_TRUE(parsed->get<"active">());
    EXPECT_FALSE(parsed->get<"muted">());
    ASSERT_TRUE(parsed->has_value<"tags">());
    ASSERT_EQ(parsed->get<"tags">().size(), 3U);
    EXPECT_EQ(parsed->get<"tags">()[0], 10);
    EXPECT_EQ(parsed->get<"tags">()[1], 0);
    EXPECT_EQ(parsed->get<"tags">()[2], 30);
    ASSERT_TRUE(parsed->has_value<"nested">());
    EXPECT_EQ(parsed->get<"nested">().get<"key">(), "99");
    EXPECT_EQ(parsed->get<"nested">().get<"count">(), 7);
    EXPECT_FALSE(parsed->get<"nested">().get<"enabled">());
    ASSERT_TRUE(parsed->has_value<"meta">());
    EXPECT_EQ(parsed->get<"meta">().at("a"), "1");
    EXPECT_EQ(parsed->get<"meta">().at("b"), "false");

    // Indexed from_json also honors explicit coerce_scalars_.
    const auto obj = ruvia::json_object::parse(wire).value();
    EXPECT_FALSE(ruvia::from_json<coerce_test_model>(obj).has_value());
    const auto from_indexed = ruvia::from_json<coerce_test_model>(obj, coerce);
    ASSERT_TRUE(from_indexed.has_value());
    EXPECT_EQ(*from_indexed, *parsed);

    // Invalid coercions still fail with invalid_type.
    expect_parse_issue(ruvia::parse_json<coerce_test_model>(R"({"name":"a","flag_str":"b","age":"12abc","flag_int":1,"ratio":1.0,"active":true,"muted":false})", coerce), parse_code::invalid_format, "age", "invalid_type");
    expect_parse_issue(ruvia::parse_json<coerce_test_model>(R"({"name":"a","flag_str":"b","age":"1.5","flag_int":1,"ratio":1.0,"active":true,"muted":false})", coerce), parse_code::invalid_format, "age", "invalid_type");
    expect_parse_issue(ruvia::parse_json<coerce_test_model>(R"({"name":"a","flag_str":"b","age":1,"flag_int":1,"ratio":"NaN","active":true,"muted":false})", coerce), parse_code::invalid_format, "ratio", "invalid_type");
    expect_parse_issue(ruvia::parse_json<coerce_test_model>(R"({"name":"a","flag_str":"b","age":1,"flag_int":1,"ratio":1.0,"active":"yes","muted":false})", coerce), parse_code::invalid_format, "active", "invalid_type");
    expect_parse_issue(ruvia::parse_json<coerce_test_model>(R"({"name":"a","flag_str":"b","age":1,"flag_int":1,"ratio":1.0,"active":2,"muted":false})", coerce), parse_code::invalid_format, "active", "invalid_type");
}

TEST(Ruvia, form_bracket_notation_parses_nested_structures_and_enforces_budgets) {
    constexpr std::string_view body =
        "filter[0][key]=email&filter[0][condition]=like&filter[0][value]=alice%40example.com"
        "&filter[1][key]=status&filter[1][condition]=%3D"
        "&group_id[]=10&group_id[]=20"
        "&tls[sni]=a.example.com&tls[allow_insecure]=1"
        "&meta[env]=prod&meta[region]=us";

    // Disabled by default: bracketed keys are treated as unknown literal keys.
    EXPECT_FALSE(ruvia::parse_form<bracket_form_model>(body, {.limits_ = {.reject_unknown_fields_ = true}}).has_value());

    constexpr ruvia::form_parse_options bracket_opts{.limits_ = {.reject_unknown_fields_ = true}, .bracket_notation_ = true};
    const auto parsed = ruvia::parse_form<bracket_form_model>(body, bracket_opts);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message();
    ASSERT_TRUE(parsed->has_value<"filter">());
    ASSERT_EQ(parsed->get<"filter">().size(), 2U);
    EXPECT_EQ(parsed->get<"filter">()[0].get<"key">(), "email");
    EXPECT_EQ(parsed->get<"filter">()[0].get<"condition">(), "like");
    EXPECT_EQ(parsed->get<"filter">()[0].get<"value">(), "alice@example.com");
    EXPECT_EQ(parsed->get<"filter">()[1].get<"key">(), "status");
    EXPECT_EQ(parsed->get<"filter">()[1].get<"condition">(), "=");
    EXPECT_FALSE(parsed->get<"filter">()[1].has_value<"value">());
    ASSERT_TRUE(parsed->has_value<"group_id">());
    ASSERT_EQ(parsed->get<"group_id">().size(), 2U);
    EXPECT_EQ(parsed->get<"group_id">()[0], 10);
    EXPECT_EQ(parsed->get<"group_id">()[1], 20);
    ASSERT_TRUE(parsed->has_value<"tls">());
    EXPECT_EQ(parsed->get<"tls">().get<"sni">(), "a.example.com");
    EXPECT_TRUE(parsed->get<"tls">().get<"allow_insecure">());
    ASSERT_TRUE(parsed->has_value<"meta">());
    EXPECT_EQ(parsed->get<"meta">().at("env"), "prod");
    EXPECT_EQ(parsed->get<"meta">().at("region"), "us");

    for (const auto* mixed : {"meta[0]=zero&meta[name]=key&meta[01]=padded", "meta[name]=key&meta[01]=padded&meta[0]=zero"}) {
        const auto fields = ruvia::parse_form<bracket_form_model>(mixed, bracket_opts).value();
        const auto& meta = fields.get<"meta">();
        EXPECT_EQ(meta.at("0"), "zero");
        EXPECT_EQ(meta.at("01"), "padded");
        EXPECT_EQ(meta.at("name"), "key");
    }
    const auto numeric = ruvia::parse_form<bracket_form_model>("meta%5B999999%5D=a%2Bb", {.limits_ = {.max_array_elements_ = 1}, .bracket_notation_ = true}).value();
    EXPECT_EQ(numeric.get<"meta">().at("999999"), "a+b");
    expect_parse_issue(ruvia::parse_form<bracket_form_model>("group_id[3]=bad", bracket_opts), parse_code::invalid_format, "group_id[3]", "invalid_type");
    for (const auto* bad : {"group_id[01]=2", "group_id[-1]=3", "group_id[abc]=3", "meta[]=missing", "meta[a[b]]=bad", "extra=1&extra[name]=2", "extra[999999]=1"}) {
        expect_format_error_without_issues(ruvia::parse_form<bracket_form_model>(bad, {.bracket_notation_ = true}));
    }

    // Flat repeated keys remain compatible when bracket_notation_ is enabled.
    constexpr ruvia::form_parse_options two_items{.limits_ = {.max_array_elements_ = 2, .reject_unknown_fields_ = true}, .bracket_notation_ = true};
    expect_format_error_without_issues(ruvia::parse_form<bracket_form_model>("group_id=bad&group_id=3&group_id=4", two_items));
    const auto flat_arr = ruvia::parse_form<bracket_form_model>("group_id=3&group_id=4", two_items);
    ASSERT_TRUE(flat_arr.has_value());
    ASSERT_EQ(flat_arr->get<"group_id">().size(), 2U);
    EXPECT_EQ(flat_arr->get<"group_id">()[0], 3);
    EXPECT_EQ(flat_arr->get<"group_id">()[1], 4);

    // Fail-Closed on malformed syntax, conflicting path kinds, and sparse index overflow.
    EXPECT_FALSE(ruvia::parse_form<bracket_form_model>("[0]=bad", bracket_opts).has_value());
    EXPECT_FALSE(ruvia::parse_form<bracket_form_model>("tls[sni=bad", bracket_opts).has_value());
    EXPECT_FALSE(ruvia::parse_form<bracket_form_model>("tls=flat&tls[sni]=nested", bracket_opts).has_value());
    EXPECT_FALSE(ruvia::parse_form<bracket_form_model>("group_id[999999]=1", {.limits_ = {.max_array_elements_ = 16}, .bracket_notation_ = true}).has_value());
    expect_parse_issue(ruvia::parse_form<bracket_form_model>("tls[sni]=ok&tls[extra]=1", bracket_opts), parse_code::invalid_format, "tls.extra", "unknown_field");
}

TEST(Ruvia, model_array_optional_elements_json_roundtrip_and_mutable_json_unification) {
    constexpr std::string_view wire = R"({"nums":[1,null,3],"labels":["a",null,"b"],"children":[{"id":7,"label":"x"},null]})";
    const auto parsed = ruvia::parse_json<optional_array_model>(wire);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message();
    ASSERT_EQ(parsed->get<"nums">().size(), 3U);
    EXPECT_EQ(parsed->get<"nums">()[0], 1);
    EXPECT_FALSE(parsed->get<"nums">()[1].has_value());
    EXPECT_EQ(parsed->get<"nums">()[2], 3);
    ASSERT_EQ(parsed->get<"labels">().size(), 3U);
    EXPECT_EQ(parsed->get<"labels">()[0], "a");
    EXPECT_FALSE(parsed->get<"labels">()[1].has_value());
    EXPECT_EQ(parsed->get<"labels">()[2], "b");
    ASSERT_EQ(parsed->get<"children">().size(), 2U);
    ASSERT_TRUE(parsed->get<"children">()[0].has_value());
    EXPECT_EQ(parsed->get<"children">()[0]->get<"id">(), 7U);
    EXPECT_FALSE(parsed->get<"children">()[1].has_value());
    EXPECT_EQ(ruvia::to_json(*parsed), wire);

    // Indexed extraction via json_value::get<model_array<std::optional<T>>> also works cleanly.
    const auto root_tok = ruvia::json_value::parse(R"([10,null,20])").value();
    const auto opt_arr = root_tok.get<ruvia::model_array<std::optional<int>>>();
    ASSERT_TRUE(opt_arr.has_value());
    ASSERT_EQ(opt_arr->size(), 3U);
    EXPECT_EQ((*opt_arr)[0], 10);
    EXPECT_FALSE((*opt_arr)[1].has_value());
    EXPECT_EQ((*opt_arr)[2], 20);

    // mutable_json(model) uses unified model_json_access serializer: handles RUVIA_RAW_JSON, tagged_variant, and optional array elements.
    codec_leaf leaf;
    leaf.set<"id">(99U).set<"text">("hi");
    raw_json_and_variant_model rich;
    rich.set<"payload">(R"({"raw":[1,true]})");
    rich.set<"branch">(raw_json_branch(std::move(leaf)));
    rich.ensure<"nums">().push_back(std::optional<std::int32_t>{4});
    rich.ensure<"nums">().push_back(std::nullopt);
    ruvia::mutable_json mj(rich);
    const auto mj_obj = mj.to_json_object();
    const auto mj_val = mj.to_json_value();
    EXPECT_EQ(mj.to_json_string(), ruvia::to_json(rich));
    EXPECT_EQ(mj_obj.view(), ruvia::to_json(rich));
    EXPECT_EQ(mj_val.view(), ruvia::to_json(rich));
    EXPECT_EQ(mj.find("branch")->find("kind")->to_json_string(), R"("leaf")");
    EXPECT_EQ(mj.find("payload")->to_json_string(), R"({"raw":[1,true]})");
}

TEST(Ruvia, form_serializes_borrowed_text_spans_as_repeated_keys) {
    std::array<std::string_view, 3> tags{"a b", "", "+&"};
    span_form request;
    request.set<"tags">(tags);
    EXPECT_EQ(ruvia::to_form(request), "tags=a+b&tags=&tags=%2B%26");
    tags.back() = std::string_view("a\0b", 3);
    EXPECT_THROW((void)ruvia::to_form(request), std::invalid_argument);
}

TEST(Ruvia, form_serialization_uses_the_web_percent_encode_set_and_utf8) {
    accessor_surface_request request;
    request.set<"message">("aZ09*-._~ +&=%é");
    EXPECT_EQ(ruvia::to_form(request), "message=aZ09*-._%7E+%2B%26%3D%25%C3%A9");
    const auto parsed = ruvia::parse_form<accessor_surface_request>("message=%2a~+%2b");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->get<"message">(), "*~ +");

    request.set<"message">("\xFF");
    EXPECT_THROW((void)ruvia::to_form(request), std::invalid_argument);
    request.set<"message">(std::string("a\0b", 3));
    EXPECT_THROW((void)ruvia::to_form(request), std::invalid_argument);
    EXPECT_FALSE(ruvia::parse_form<accessor_surface_request>("message=a%00b").has_value());
}

TEST(Ruvia, form_roundtrip_encodes_binary_fields_without_json_quotes) {
    form_binary_roundtrip_model src;
    const std::vector<std::byte> sample{std::byte{0xFB}, std::byte{0xFF}, std::byte{0x01}};
    src.set<"b64">(sample).set<"b64url">(sample).set<"hex">(sample);
    const auto form_wire = ruvia::to_form(src);
    EXPECT_EQ(form_wire.find("%22"), std::string::npos) << form_wire;
    EXPECT_EQ(form_wire.find('"'), std::string::npos) << form_wire;
    const auto parsed = ruvia::parse_form<form_binary_roundtrip_model>(form_wire);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message() << " wire=" << form_wire;
    EXPECT_EQ(parsed->get<"b64">(), sample);
    EXPECT_EQ(parsed->get<"b64url">(), sample);
    EXPECT_EQ(parsed->get<"hex">(), sample);
}
