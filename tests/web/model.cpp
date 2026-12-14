#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/model_form.h"
#include "ruvia/model_json.h"
#include "ruvia/outbound_bytes.h"

namespace ruvia::test_model_ns {

enum class order_status : std::uint8_t {
    pending,
    paid,
    cancelled,
};

RUVIA_ENUM(order_status,
    RUVIA_ENUM_VALUE(order_status::pending, "pending"),
    RUVIA_ENUM_VALUE(order_status::paid, "paid"),
    RUVIA_ENUM_VALUE(order_status::cancelled, "cancelled"));

RUVIA_MODEL(scalar_and_rich_model,
    RUVIA_MODEL_NAMING(ruvia::naming_convention::camel_case),
    RUVIA_REQUIRED_FIELD(user_id, ruvia::uuid),
    RUVIA_REQUIRED_FIELD(active_flag, bool),
    RUVIA_REQUIRED_FIELD(small_count, std::int16_t, RUVIA_GT(0, "must be positive"), RUVIA_LT(1000, "must be < 1000")),
    RUVIA_REQUIRED_FIELD(snowflake_id, std::int64_t, RUVIA_STRINGIFY_INT64),
    RUVIA_REQUIRED_FIELD(unit_price, ruvia::decimal),
    RUVIA_OPTIONAL_FIELD(tax_rate, ruvia::decimal, RUVIA_DECIMAL_NUMBER),
    RUVIA_REQUIRED_FIELD(status_code, order_status),
    RUVIA_REQUIRED_FIELD(created_at, ruvia::utc_milliseconds),
    RUVIA_REQUIRED_FIELD(birth_date, ruvia::civil_date),
    RUVIA_OPTIONAL_FIELD(raw_b64, ruvia::bytes, RUVIA_BYTES_BASE64),
    RUVIA_OPTIONAL_FIELD(raw_b64url, ruvia::bytes, RUVIA_BYTES_BASE64URL),
    RUVIA_OPTIONAL_FIELD(raw_hex, ruvia::bytes, RUVIA_BYTES_HEX),
    RUVIA_OPTIONAL_FIELD(page_size, std::uint32_t, RUVIA_DEFAULT(20U)));

RUVIA_MODEL(string_rules_model,
    RUVIA_REQUIRED_FIELD(display_name, ruvia::string,
        RUVIA_ALIAS("legacy_name", "nick"),
        RUVIA_MIN_CHARS(2, "at least 2 chars"),
        RUVIA_MAX_CHARS(4, "at most 4 chars"),
        RUVIA_MAX_BYTES(12, "at most 12 bytes")),
    RUVIA_OPTIONAL_FIELD(external_ref, ruvia::string, RUVIA_UUID("must be uuid")),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::array<ruvia::string>,
        RUVIA_NOT_EMPTY("tags required"),
        RUVIA_EACH(RUVIA_MIN_BYTES(2, "tag too short"))),
    RUVIA_OPTIONAL_FIELD(scores, ruvia::map<std::int32_t>,
        RUVIA_NOT_EMPTY("scores required"),
        RUVIA_EACH(RUVIA_MIN(0, "score must be >= 0"))));

inline void validate_range_order(const auto& m, auto& v) {
    if (m.template has_value<"min_val">() && m.template has_value<"max_val">()) {
        if (m.template get<"min_val">() > m.template get<"max_val">()) {
            v.add("max_val", "invalid_range", "max_val must be >= min_val");
        }
    }
}

RUVIA_MODEL(range_filter_model,
    RUVIA_MODEL_VALIDATE(validate_range_order),
    RUVIA_REQUIRED_FIELD(min_val, std::int32_t),
    RUVIA_REQUIRED_FIELD(max_val, std::int32_t));

RUVIA_MODEL(card_payment,
    RUVIA_REQUIRED_FIELD(last4, ruvia::string, RUVIA_MIN_BYTES(4, "4 digits"), RUVIA_MAX_BYTES(4, "4 digits")),
    RUVIA_REQUIRED_FIELD(amount, std::int64_t, RUVIA_GT(0, "positive")));

RUVIA_MODEL(bank_payment,
    RUVIA_REQUIRED_FIELD(iban, ruvia::string, RUVIA_NOT_EMPTY("iban required")));

using payment_method = ruvia::tagged_variant<"kind",
    ruvia::tagged_case<"card", card_payment>,
    ruvia::tagged_case<"bank", bank_payment>>;

RUVIA_MODEL(nested_child,
    RUVIA_REQUIRED_FIELD(age, std::int32_t, RUVIA_MIN(18, "adult only")));

RUVIA_MODEL(nested_parent,
    RUVIA_REQUIRED_FIELD(children, ruvia::array<nested_child>),
    RUVIA_OPTIONAL_FIELD(by_key, ruvia::map<nested_child>));

RUVIA_MODEL(form_array_model,
    RUVIA_REQUIRED_FIELD(id, ruvia::array<std::int32_t>),
    RUVIA_OPTIONAL_FIELD(tag, ruvia::array<ruvia::string>));

RUVIA_MODEL(uuid_text_model, RUVIA_REQUIRED_FIELD(value, ruvia::uuid));

RUVIA_MODEL(enabled_flags_model,
    RUVIA_REQUIRED_FIELD(flags, ruvia::array<bool>,
        RUVIA_MIN(char{2}, "at least two flags"),
        RUVIA_EACH(RUVIA_CUSTOM([](bool enabled) {
            return enabled;
        }, "flag must be enabled"))));

RUVIA_MODEL(plan_tier_model,
    RUVIA_REQUIRED_FIELD(tier, ruvia::string, RUVIA_ONE_OF("invalid tier", "free", "pro")));

RUVIA_MODEL(timestamp_model,
    RUVIA_REQUIRED_FIELD(at, ruvia::utc_microseconds));

}  // namespace ruvia::test_model_ns

TEST(RuviaHttpModel, boolean_arrays_preserve_bits_through_access_clone_and_json) {
    using flags = ruvia::array<bool>;

    auto parsed = ruvia::parse_json<flags>("[false,true]");
    ASSERT_TRUE(parsed.has_value());
    auto bits = std::move(parsed).value();
    bits.emplace_back(bits.front()) = true;
    auto copy = bits.clone();
    *(bits.begin() + 1) = false;
    bits.front() = true;
    bits.back() = false;
    EXPECT_EQ(ruvia::to_json(bits), "[true,false,false]");
    EXPECT_EQ(ruvia::to_json(copy), "[false,true,true]");
    bits = std::move(copy);
    EXPECT_EQ(std::move(bits).take_items(), (std::vector<bool>{false, true, true}));
}

TEST(RuviaHttpModel, boolean_array_fields_validate_promoted_size_bounds_and_each_element) {
    using ruvia::test_model_ns::enabled_flags_model;
    const auto good = ruvia::parse_form<enabled_flags_model>("flags=true&flags=true");
    ASSERT_TRUE(good.has_value());
    EXPECT_EQ(ruvia::to_json(good.value()), R"({"flags":[true,true]})");

    const auto short_flags = ruvia::parse_json<enabled_flags_model>(R"({"flags":[true]})");
    ASSERT_FALSE(short_flags.has_value());
    ASSERT_EQ(short_flags.error().issues().size(), 1U);
    EXPECT_EQ(short_flags.error().issues()[0].code(), "too_small");

    const auto bad_flag = ruvia::parse_json<enabled_flags_model>(R"({"flags":[true,false]})");
    ASSERT_FALSE(bad_flag.has_value());
    ASSERT_EQ(bad_flag.error().issues().size(), 1U);
    EXPECT_EQ(bad_flag.error().issues()[0].field(), "flags[1]");
}

TEST(RuviaHttpModel, rfc3339_checks_year_range_before_scaling_to_microseconds) {
    using namespace std::chrono;
    constexpr auto first = sys_days{year{0} / January / 1};
    constexpr auto end = sys_days{year{10000} / January / 1};
    EXPECT_EQ(ruvia::to_json(ruvia::utc_seconds{first}), R"("0000-01-01T00:00:00Z")");
    EXPECT_EQ(ruvia::to_json(ruvia::civil_date{year{9} / January / 2}), R"("0009-01-02")");
    EXPECT_EQ(ruvia::to_json(end - milliseconds{1}), R"("9999-12-31T23:59:59.999Z")");
    EXPECT_THROW((void)ruvia::to_json(first - seconds{1}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::to_json(ruvia::utc_milliseconds{end}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::to_json(ruvia::utc_seconds::min()), std::invalid_argument);
    EXPECT_THROW((void)ruvia::to_json(ruvia::utc_seconds::max()), std::invalid_argument);
    EXPECT_THROW((void)ruvia::to_json(ruvia::utc_milliseconds::min()), std::invalid_argument);
    EXPECT_THROW((void)ruvia::to_json(ruvia::utc_milliseconds::max()), std::invalid_argument);
}

TEST(RuviaHttpModel, model_rfc3339_rejects_offsets_that_leave_the_writable_year_range) {
    using timestamp = ruvia::utc_microseconds;
    EXPECT_FALSE(ruvia::parse_json<timestamp>(R"("0000-01-01T00:00:00+01:00")").has_value());
    EXPECT_FALSE(ruvia::parse_json<timestamp>(R"("9999-12-31T23:59:59-01:00")").has_value());

    const auto first = ruvia::parse_json<timestamp>(R"("0000-01-01T00:01:00+00:01")");
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(ruvia::to_json(first.value()), R"("0000-01-01T00:00:00.000000Z")");
    const auto last = ruvia::parse_json<timestamp>(R"("9999-12-31T23:58:59.999999-00:01")");
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(ruvia::to_json(last.value()), R"("9999-12-31T23:59:59.999999Z")");

    using ruvia::test_model_ns::timestamp_model;
    const auto form_failure = ruvia::parse_form<timestamp_model>("at=0000-01-01T00:00:00%2B01:00");
    ASSERT_FALSE(form_failure.has_value());
    ASSERT_EQ(form_failure.error().issues().size(), 1U);
    EXPECT_EQ(form_failure.error().issues()[0].field(), "at");
}

TEST(RuviaHttpModel, native_scalars_camel_case_uuid_decimal_enum_chrono_and_bytes_roundtrip) {
    using namespace ruvia::test_model_ns;

    constexpr std::string_view json_in = R"({
        "userId": "550E8400-E29B-41D4-A716-446655440000",
        "activeFlag": true,
        "smallCount": 42,
        "snowflakeId": "9007199254740993",
        "unitPrice": "12345.6789",
        "taxRate": 0.075,
        "statusCode": "paid",
        "createdAt": "2026-05-01T10:30:00.250+02:00",
        "birthDate": "1995-12-31",
        "rawB64": "+/8=",
        "rawB64url": "-_8",
        "rawHex": "01aBfF"
    })";

    auto parsed = ruvia::parse_json<scalar_and_rich_model>(json_in);
    ASSERT_TRUE(parsed.has_value());
    const auto& m = parsed.value();
    EXPECT_EQ(m.get<"user_id">().to_string(), "550e8400-e29b-41d4-a716-446655440000");
    EXPECT_EQ(m.get<"user_id">().version(), 4);
    EXPECT_TRUE(m.get<"active_flag">());
    EXPECT_EQ(m.get<"small_count">(), 42);
    EXPECT_EQ(m.get<"snowflake_id">(), 9007199254740993LL);
    EXPECT_EQ(m.get<"unit_price">(), ruvia::decimal("12345.6789"));
    ASSERT_TRUE(m.optional<"tax_rate">().has_value());
    EXPECT_EQ(*m.optional<"tax_rate">(), ruvia::decimal("0.0750"));
    EXPECT_EQ(m.get<"status_code">(), order_status::paid);
    EXPECT_EQ(m.get<"birth_date">(), (std::chrono::year{1995} / 12 / 31));
    // 10:30:00.250+02:00 == 08:30:00.250Z
    const auto expected_tp = std::chrono::sys_days{std::chrono::year{2026} / 5 / 1} + std::chrono::hours{8} + std::chrono::minutes{30} + std::chrono::milliseconds{250};
    EXPECT_EQ(m.get<"created_at">(), expected_tp);
    // Defaulted optional field returns direct const uint32_t&!
    EXPECT_EQ(m.get<"page_size">(), 20U);

    ASSERT_TRUE(m.get<"raw_b64">().has_value());
    EXPECT_EQ(m.get<"raw_b64">()->size(), std::size_t{2});
    EXPECT_EQ((*m.get<"raw_b64">())[0], std::byte{0xFB});
    EXPECT_EQ((*m.get<"raw_b64">())[1], std::byte{0xFF});
    ASSERT_TRUE(m.get<"raw_b64url">().has_value());
    EXPECT_EQ(*m.get<"raw_b64url">(), *m.get<"raw_b64">());
    ASSERT_TRUE(m.get<"raw_hex">().has_value());
    EXPECT_EQ(m.get<"raw_hex">()->size(), std::size_t{3});
    EXPECT_EQ((*m.get<"raw_hex">())[1], std::byte{0xAB});

    // Deep clone + JSON serialization roundtrip
    auto cloned = m.clone();
    const std::string out_json = ruvia::to_json(cloned);
    EXPECT_NE(out_json.find(R"("snowflakeId":"9007199254740993")"), std::string::npos);
    EXPECT_NE(out_json.find(R"("unitPrice":"12345.6789")"), std::string::npos);
    EXPECT_NE(out_json.find(R"("taxRate":0.075)"), std::string::npos);
    EXPECT_NE(out_json.find(R"("createdAt":"2026-05-01T08:30:00.250Z")"), std::string::npos);
    EXPECT_NE(out_json.find(R"("rawB64":"+/8=")"), std::string::npos);
    EXPECT_NE(out_json.find(R"("rawB64url":"-_8")"), std::string::npos);
    EXPECT_NE(out_json.find(R"("rawHex":"01abff")"), std::string::npos);

    const auto reparsed = ruvia::parse_json<scalar_and_rich_model>(out_json);
    ASSERT_TRUE(reparsed.has_value());
    EXPECT_EQ(reparsed.value().get<"snowflake_id">(), 9007199254740993LL);

    // outbound_bytes zero-copy handoff from ruvia::bytes && and ruvia::string &&
    auto taken_b64 = std::move(cloned).take<"raw_b64">();
    ASSERT_TRUE(taken_b64.has_value());
    ruvia::outbound_bytes ob(std::move(*taken_b64));
    EXPECT_EQ(ob.size(), std::size_t{2});
}

TEST(RuviaHttpModel, rfc9562_uuid_text_roundtrips_through_json_and_form) {
    using ruvia::test_model_ns::uuid_text_model;

    // RFC 9562 §§5.9–5.10 and Appendix A.6 (UUIDv7 test vector).
    struct vector final {
        std::string_view input_{};
        std::string_view canonical_{};
        bool is_nil_{};
    };
    constexpr vector vectors[] = {
        {"00000000-0000-0000-0000-000000000000", "00000000-0000-0000-0000-000000000000", true},
        {"FFFFFFFF-FFFF-FFFF-FFFF-FFFFFFFFFFFF", "ffffffff-ffff-ffff-ffff-ffffffffffff", false},
        {"017F22E2-79B0-7CC3-98C4-DC0C0C07398F", "017f22e2-79b0-7cc3-98c4-dc0c0c07398f", false},
    };

    for (const auto& [input, canonical, is_nil] : vectors) {
        SCOPED_TRACE(input);
        const auto value = ruvia::uuid::try_parse(input);
        ASSERT_TRUE(value.has_value());
        EXPECT_EQ(value->to_string(), canonical);
        EXPECT_EQ(value->is_nil(), is_nil);

        const std::string expected_scalar = "\"" + std::string(canonical) + '"';
        const auto scalar = ruvia::parse_json<ruvia::uuid>("\"" + std::string(input) + '"');
        ASSERT_TRUE(scalar.has_value());
        EXPECT_EQ(scalar.value(), *value);
        EXPECT_EQ(ruvia::to_json(scalar.value()), expected_scalar);

        const auto form = ruvia::parse_form<uuid_text_model>("value=" + std::string(input));
        ASSERT_TRUE(form.has_value());
        EXPECT_EQ(form.value().get<"value">(), *value);
        const auto json = ruvia::to_json(form.value());
        EXPECT_EQ(json, R"({"value":)" + expected_scalar + '}');

        const auto from_json = ruvia::parse_json<uuid_text_model>(json);
        ASSERT_TRUE(from_json.has_value());
        const auto form_again = ruvia::parse_form<uuid_text_model>("value=" + from_json.value().get<"value">().to_string());
        ASSERT_TRUE(form_again.has_value());
        EXPECT_EQ(form_again.value().get<"value">(), *value);
    }

    const auto v7 = ruvia::uuid::try_parse(vectors[2].input_);
    ASSERT_TRUE(v7.has_value());
    EXPECT_EQ(v7->version(), 7);
}

TEST(RuviaHttpModel, utf8_chars_vs_bytes_aliases_each_rules_and_cross_field_validate) {
    using namespace ruvia::test_model_ns;

    // "你好" is 2 UTF-8 codepoints (passes MIN_CHARS(2)..MAX_CHARS(4)) and 6 UTF-8 bytes (passes MAX_BYTES(12)),
    // accepted via RUVIA_ALIAS("nick")!
    const auto ok = ruvia::parse_json<string_rules_model>(R"({
        "nick": "你好",
        "external_ref": "550e8400-e29b-41d4-a716-446655440000",
        "tags": ["go", "c++"],
        "scores": {"alice": 10, "bob": 0}
    })");
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(ok.value().get<"display_name">().view(), "你好");
    ASSERT_TRUE(ok.value().get<"scores">().has_value());
    ASSERT_NE(ok.value().get<"scores">()->find("alice"), nullptr);
    EXPECT_EQ(*ok.value().get<"scores">()->find("alice"), 10);

    // "你" is 3 bytes (>= 2 bytes!) but only 1 UTF-8 char -> fails MIN_CHARS(2)!
    const auto too_few_chars = ruvia::parse_json<string_rules_model>(R"({"display_name": "你"})");
    ASSERT_FALSE(too_few_chars.has_value());
    ASSERT_EQ(too_few_chars.error().issues().size(), std::size_t{1});
    EXPECT_EQ(too_few_chars.error().issues()[0].field(), "display_name");
    EXPECT_EQ(too_few_chars.error().issues()[0].message(), "at least 2 chars");

    // 4 4-byte emoji ("😀😀😀😀") = 4 chars (passes MAX_CHARS(4)) but 16 bytes -> fails MAX_BYTES(12)!
    const auto too_many_bytes = ruvia::parse_json<string_rules_model>(R"({"display_name": "😀😀😀😀"})");
    ASSERT_FALSE(too_many_bytes.has_value());
    ASSERT_EQ(too_many_bytes.error().issues().size(), std::size_t{1});
    EXPECT_EQ(too_many_bytes.error().issues()[0].message(), "at most 12 bytes");

    // Element rules RUVIA_EACH on array & map report exact indexed/keyed paths!
    const auto bad_elems = ruvia::parse_json<string_rules_model>(R"({
        "display_name": "abcd",
        "external_ref": "not-a-uuid",
        "tags": ["ok", "x"],
        "scores": {"alice": 5, "mallory": -1}
    })");
    ASSERT_FALSE(bad_elems.has_value());
    const auto& issues = bad_elems.error().issues();
    ASSERT_EQ(issues.size(), std::size_t{3});
    EXPECT_EQ(issues[0].field(), "external_ref");
    EXPECT_EQ(issues[0].code(), "uuid");
    EXPECT_EQ(issues[1].field(), "tags[1]");
    EXPECT_EQ(issues[2].field(), "scores.mallory");

    // Cross-field RUVIA_MODEL_VALIDATE
    const auto bad_range = ruvia::parse_json<range_filter_model>(R"({"min_val": 50, "max_val": 10})");
    ASSERT_FALSE(bad_range.has_value());
    ASSERT_EQ(bad_range.error().issues().size(), std::size_t{1});
    EXPECT_EQ(bad_range.error().issues()[0].field(), "max_val");
    EXPECT_EQ(bad_range.error().issues()[0].code(), "invalid_range");
}

TEST(RuviaHttpModel, tagged_variant_discriminated_union_and_bugfix_regressions) {
    using namespace ruvia::test_model_ns;

    const auto card = ruvia::parse_json<payment_method>(R"({"amount": 2500, "kind": "card", "last4": "4242"})");
    ASSERT_TRUE(card.has_value());
    EXPECT_TRUE(card.value().is<card_payment>());
    EXPECT_EQ(card.value().tag(), "card");
    EXPECT_EQ(card.value().get<card_payment>().get<"amount">(), 2500);
    EXPECT_EQ(ruvia::to_json(card.value()), R"({"kind":"card","last4":"4242","amount":2500})");

    const auto unknown_tag = ruvia::parse_json<payment_method>(R"({"kind": "crypto"})");
    ASSERT_FALSE(unknown_tag.has_value());
    ASSERT_FALSE(unknown_tag.error().issues().empty());
    EXPECT_EQ(unknown_tag.error().issues()[0].code(), "one_of");

    // Bugfix 1: to_json throws std::logic_error when a REQUIRED field is unset!
    range_filter_model incomplete;
    incomplete.set<"min_val">(1);
    EXPECT_THROW((void)ruvia::to_json(incomplete), std::logic_error);

    // Bugfix 2: Nested model validation error paths inside array & map!
    const auto bad_nested = ruvia::parse_json<nested_parent>(R"({
        "children": [{"age": 21}, {"age": 12}],
        "by_key": {"teen": {"age": 15}}
    })");
    ASSERT_FALSE(bad_nested.has_value());
    ASSERT_EQ(bad_nested.error().issues().size(), std::size_t{2});
    EXPECT_EQ(bad_nested.error().issues()[0].field(), "children[1].age");
    EXPECT_EQ(bad_nested.error().issues()[1].field(), "by_key.teen.age");

    // Bugfix 3: reject_unknown_fields_ collects ALL unknown fields across the object!
    const auto unknown_res = ruvia::parse_json<range_filter_model>(
        R"({"extra_a": [1, 2, {"deep": true}], "min_val": 1, "extra_b": "skip", "max_val": 5})",
        {.reject_unknown_fields_ = true});
    ASSERT_FALSE(unknown_res.has_value());
    ASSERT_EQ(unknown_res.error().issues().size(), std::size_t{2});
    EXPECT_EQ(unknown_res.error().issues()[0].field(), "extra_a");
    EXPECT_EQ(unknown_res.error().issues()[0].code(), "unknown_field");
    EXPECT_EQ(unknown_res.error().issues()[1].field(), "extra_b");
    EXPECT_EQ(unknown_res.error().issues()[1].code(), "unknown_field");

    constexpr std::string_view escaped_wire = R"("0123456789abcdef\"xy")";
    const auto escaped = ruvia::parse_json<ruvia::string>(escaped_wire);
    ASSERT_TRUE(escaped.has_value());
    EXPECT_EQ(escaped.value().view(), "0123456789abcdef\"xy");

    EXPECT_THROW((void)ruvia::parse_json<ruvia::string>(escaped_wire, {.max_representation_bytes_ = 0}), std::invalid_argument);
    const auto escaped_without_budget = ruvia::parse_json<ruvia::string>(
        escaped_wire, {.max_representation_bytes_ = 1});
    EXPECT_FALSE(escaped_without_budget.has_value());

    // parse_json owns string fields independently of the source buffer.
    std::string backing = R"({"display_name": "zero"})";
    const auto parsed_owned = ruvia::parse_json<string_rules_model>(backing);
    ASSERT_TRUE(parsed_owned.has_value());
    backing.replace(backing.find("zero"), 4, "muta");
    EXPECT_EQ(parsed_owned.value().get<"display_name">().view(), "zero");

    // Repeated-key array<T> in parse_form!
    const auto form = ruvia::parse_form<form_array_model>("id=10&tag=alpha&id=20&tag=beta&id=30");
    ASSERT_TRUE(form.has_value());
    ASSERT_EQ(form.value().get<"id">().size(), std::size_t{3});
    EXPECT_EQ(form.value().get<"id">()[0], 10);
    EXPECT_EQ(form.value().get<"id">()[1], 20);
    EXPECT_EQ(form.value().get<"id">()[2], 30);
    ASSERT_TRUE(form.value().get<"tag">().has_value());
    ASSERT_EQ(form.value().get<"tag">()->size(), std::size_t{2});
    EXPECT_EQ((*form.value().get<"tag">())[0].view(), "alpha");
    EXPECT_EQ((*form.value().get<"tag">())[1].view(), "beta");

    const auto wrong_item = ruvia::parse_form<form_array_model>("id=10&id=invalid");
    ASSERT_FALSE(wrong_item.has_value());
    ASSERT_EQ(wrong_item.error().issues().size(), 1U);
    EXPECT_EQ(wrong_item.error().issues()[0].field(), "id[1]");
    EXPECT_EQ(wrong_item.error().issues()[0].code(), "invalid_type");
}

namespace {

RUVIA_MODEL(large_unsigned_bound_model, RUVIA_REQUIRED_FIELD(token, std::uint64_t, RUVIA_MIN(10, "must be >= 10")));

RUVIA_MODEL(variant_alpha, RUVIA_REQUIRED_FIELD(text, ruvia::string));
RUVIA_MODEL(variant_beta, RUVIA_REQUIRED_FIELD(count, std::int64_t));

using test_tagged_union = ruvia::tagged_variant<
    "kind",
    ruvia::tagged_case<"alpha", variant_alpha>,
    ruvia::tagged_case<"beta", variant_beta>>;

RUVIA_MODEL(named_tag_entry,
    RUVIA_REQUIRED_FIELD_NAME("kind", record_kind, ruvia::string),
    RUVIA_OPTIONAL_FIELD(limit, std::int64_t, RUVIA_NULLABLE, RUVIA_DEFAULT(7)),
    RUVIA_OPTIONAL_FIELD(title, ruvia::string));

using named_tag_variant = ruvia::tagged_variant<"kind", ruvia::tagged_case<"note😀", named_tag_entry>>;
using empty_key_variant = ruvia::tagged_variant<"", ruvia::tagged_case<"alpha", variant_alpha>>;

std::int32_t initial_rank_reads = 0;

RUVIA_MODEL(ranked_entry,
    RUVIA_REQUIRED_FIELD(title, ruvia::string),
    RUVIA_OPTIONAL_FIELD(rank, std::int32_t, RUVIA_INITIAL(++initial_rank_reads)));

using ranked_variant = ruvia::tagged_variant<"kind", ruvia::tagged_case<"ranked", ranked_entry>>;

RUVIA_MODEL(ranked_list,
    RUVIA_REQUIRED_FIELD(items, ruvia::array<ranked_variant>),
    RUVIA_REQUIRED_FIELD(total, std::int32_t));

}  // namespace

TEST(Ruvia, model_decimal_scale_overflow_uint64_bounds_tagged_variant_self_move_and_rfc3339_year_bounds) {
    const auto high_scale = ruvia::decimal::try_parse("0.0000000000000000000000000001");
    const auto large_int = ruvia::decimal::try_parse("9999999999999999999999999999");
    ASSERT_TRUE(high_scale.has_value());
    ASSERT_TRUE(large_int.has_value());
    EXPECT_LT(*high_scale, *large_int);
    EXPECT_GT(*large_int, *high_scale);

    const auto big_u64 = ruvia::parse_json<large_unsigned_bound_model>(R"({"token": 18446744073709551615})");
    ASSERT_TRUE(big_u64.has_value());
    EXPECT_EQ(big_u64.value().get<"token">(), (std::numeric_limits<std::uint64_t>::max)());

    variant_alpha initial{};
    initial.set<"text">(ruvia::string("self-owned-payload-exceeding-sso-buffer"));
    test_tagged_union tagged(std::move(initial));
    auto& current_alpha = tagged.get_if<variant_alpha>()->get<"text">();
    EXPECT_NE(current_alpha.view(), "");
    tagged.emplace<variant_alpha>(std::move(*tagged.get_if<variant_alpha>()));
    ASSERT_NE(tagged.get_if<variant_alpha>(), nullptr);
    EXPECT_EQ(tagged.get_if<variant_alpha>()->get<"text">().view(), "self-owned-payload-exceeding-sso-buffer");

    EXPECT_THROW((void)ruvia::to_json(ruvia::civil_date{std::chrono::year{10000}, std::chrono::January, std::chrono::day{1}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::to_json(ruvia::civil_date{std::chrono::year{-1}, std::chrono::January, std::chrono::day{1}}), std::invalid_argument);
}

TEST(RuviaHttpModel, tagged_variant_roundtrips_declared_and_empty_discriminator_keys) {
    std::string source = R"({"kind":"note\uD83D\uDE00","title":"会议记录","limit":null})";
    auto parsed = ruvia::parse_json<named_tag_variant>(source, {.reject_unknown_fields_ = true});
    ASSERT_TRUE(parsed.has_value());
    auto owned_parsed = std::move(parsed).value();
    const auto& entry = owned_parsed.get<named_tag_entry>();
    EXPECT_EQ(entry.get<"record_kind">().view(), "note😀");
    ASSERT_TRUE(entry.get<"title">().has_value());
    EXPECT_EQ(entry.get<"title">()->view(), "会议记录");
    EXPECT_TRUE(entry.is_present<"limit">());
    EXPECT_TRUE(entry.is_null<"limit">());

    auto owned = owned_parsed.clone();
    source.replace(source.find("会议记录"), std::string_view("会议记录").size(), "会议纪要");
    EXPECT_EQ(owned.get<named_tag_entry>().get<"title">()->view(), "会议记录");
    const auto json = ruvia::to_json(owned);
    EXPECT_EQ(json, R"({"kind":"note😀","limit":null,"title":"会议记录"})");
    std::string appended;
    ruvia::append_json(appended, owned);
    EXPECT_EQ(appended, json);
    const auto roundtrip = ruvia::parse_json<named_tag_variant>(json);
    ASSERT_TRUE(roundtrip.has_value());
    EXPECT_EQ(roundtrip.value(), owned);

    owned.get<named_tag_entry>().set<"record_kind">("wrong");
    EXPECT_THROW((void)ruvia::to_json(owned), std::invalid_argument);

    const auto missing = ruvia::parse_json<named_tag_variant>(R"({"kind":"note😀"})");
    ASSERT_TRUE(missing.has_value());
    const auto& defaulted = missing.value().get<named_tag_entry>();
    EXPECT_FALSE(defaulted.is_present<"limit">());
    EXPECT_EQ(defaulted.get<"limit">(), 7);
    EXPECT_FALSE(defaulted.has_value<"title">());

    constexpr std::string_view empty_key_json = R"({"":"alpha","text":"note"})";
    const auto empty_key = ruvia::parse_json<empty_key_variant>(empty_key_json, {.reject_unknown_fields_ = true});
    ASSERT_TRUE(empty_key.has_value());
    EXPECT_EQ(ruvia::to_json(empty_key.value()), empty_key_json);
}

TEST(RuviaHttpModel, tagged_variant_rejects_invalid_discriminator_without_constructing_branch) {
    initial_rank_reads = 0;
    for (const auto& [source, code] : {
             std::pair{"{}", "required"},
             std::pair{R"({"kind":"ranked","kind":"ranked"})", "duplicate"},
             std::pair{R"({"kind":42})", "invalid_type"},
             std::pair{R"({"kind":"other"})", "one_of"},
         }) {
        const auto result = ruvia::parse_json<ranked_variant>(source);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code(), ruvia::model_parse_error::code_type::invalid_format);
        ASSERT_EQ(result.error().issues().size(), 1U);
        EXPECT_EQ(result.error().issues().front().field(), "kind");
        EXPECT_EQ(result.error().issues().front().code(), code);
    }

    const auto nested = ruvia::parse_json<ranked_list>(R"({"items":[{"kind":"other"},{"kind":42}],"total":"invalid"})");
    ASSERT_FALSE(nested.has_value());
    const auto& issues = nested.error().issues();
    ASSERT_EQ(issues.size(), 3U);
    EXPECT_EQ(issues[0].field(), "items[0].kind");
    EXPECT_EQ(issues[1].field(), "items[1].kind");
    EXPECT_EQ(issues[2].field(), "total");
    EXPECT_EQ(initial_rank_reads, 0);
}

TEST(RuviaHttpModel, json_document_value_categories_preserve_the_same_token_and_ownership_contract) {
    const std::string token = R"({"count":18446744073709551615,"title":"\uD83D\uDE00"})";
    const std::string input = " \t" + token + " \r\n";
    std::string moved_input = input;
    const auto* const transferred_buffer = moved_input.data();
    auto parsed = ruvia::parse_json<ruvia::json_object>(std::move(moved_input));
    ASSERT_TRUE(parsed.has_value());
    auto moved = std::move(parsed).value();
    const auto owned = ruvia::parse_json<ruvia::json_object>(input);
    ASSERT_TRUE(owned.has_value());
    const auto borrowed = ruvia::json_object::parse(token);
    ASSERT_TRUE(borrowed.has_value());
    EXPECT_EQ(ruvia::to_json(moved), token);
    EXPECT_EQ(moved, owned.value());
    EXPECT_EQ(moved, borrowed.value());
    EXPECT_EQ(moved.view().data(), transferred_buffer);
    EXPECT_EQ(borrowed.value().view().data(), token.data());
    EXPECT_EQ(moved.get<std::uint64_t>("count").take_value(), (std::numeric_limits<std::uint64_t>::max)());
    const auto title = moved.get<ruvia::string>("title").take_value();
    ASSERT_TRUE(title.has_value());
    EXPECT_EQ(title->view(), "😀");
    EXPECT_EQ(std::move(moved).take_string(), token);
    EXPECT_EQ(moved.view(), "{}");

    constexpr ruvia::model_parse_options no_representation{.max_representation_bytes_ = 0};
    EXPECT_THROW((void)ruvia::parse_json<ruvia::json_object>(input, no_representation), std::invalid_argument);
    EXPECT_THROW((void)ruvia::parse_json<ruvia::json_object>(std::string(input), no_representation), std::invalid_argument);
    constexpr ruvia::model_parse_options tight_representation{.max_representation_bytes_ = 1};
    EXPECT_FALSE(ruvia::parse_json<ruvia::json_object>(input, tight_representation).has_value());
    EXPECT_FALSE(ruvia::parse_json<ruvia::json_object>(std::string(input), tight_representation).has_value());

    const auto scalar = ruvia::parse_json<ruvia::json_value>(std::string(" \t-0.0e1\n"));
    ASSERT_TRUE(scalar.has_value());
    EXPECT_EQ(ruvia::to_json(scalar.value()), "-0.0e1");
}

TEST(RuviaHttpModel, dynamic_json_ownership_modes_agree_at_the_representation_limit) {
    const auto check = []<typename token_type>(std::string_view input) {
        // Derive the acceptance boundary without pinning a particular STL layout.
        std::size_t low = 1;
        std::size_t high = 4096;
        while (low < high) {
            const auto mid = low + (high - low) / 2;
            if (ruvia::parse_json<token_type>(std::string(input), {.max_representation_bytes_ = mid})) {
                high = mid;
            } else {
                low = mid + 1;
            }
        }
        const ruvia::model_parse_options limit{.max_representation_bytes_ = low};
        const auto moved = ruvia::parse_json<token_type>(std::string(input), limit);
        const auto copied = ruvia::parse_json<token_type>(input, limit);
        ASSERT_TRUE(moved);
        ASSERT_TRUE(copied);
        EXPECT_EQ(*moved, *copied);
        EXPECT_FALSE(ruvia::parse_json<token_type>(input, {.max_representation_bytes_ = low - 1}));
    };
    check.template operator()<ruvia::json_value>(" \t[1,[true,2],{}] \n");
    check.template operator()<ruvia::json_object>(R"( {"id":1,"\u0062":[false]} )");
}

namespace ruvia::test_model_ns {

using short_tags_rule = ruvia::each_rule<ruvia::min_bytes_rule<2, "tag too short">>;

[[nodiscard]] constexpr std::uint32_t default_page_size() noexcept {
    return 20U;
}

struct signup_form final : ruvia::model_base<signup_form,
                               ruvia::required_field<"email", ruvia::string, ruvia::field_wire_name<"emailAddress">, ruvia::email_rule<"bad email">>,
                               ruvia::optional_field<"tags", ruvia::array<ruvia::string>, short_tags_rule>,
                               ruvia::optional_field<"page", std::uint32_t, ruvia::field_default<default_page_size>>> {};

}  // namespace ruvia::test_model_ns

TEST(RuviaHttpModel, macro_free_model_and_validator_check_report_the_same_rule_issues) {
    using ruvia::test_model_ns::short_tags_rule;
    using ruvia::test_model_ns::signup_form;

    const auto parsed = ruvia::parse_json<signup_form>(R"({"emailAddress":"a@b.co"})");
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().get<"email">().view(), "a@b.co");
    EXPECT_EQ(parsed.value().get<"page">(), 20U);

    const auto rejected = ruvia::parse_json<signup_form>(R"({"emailAddress":"a@b"})");
    ASSERT_FALSE(rejected.has_value());
    ASSERT_EQ(rejected.error().issues().size(), std::size_t{1});
    EXPECT_EQ(rejected.error().issues()[0], ruvia::validation_issue({.field_ = "emailAddress", .code_ = "email", .message_ = "bad email"}));

    std::vector<ruvia::string> tags;
    tags.emplace_back("ok");
    tags.emplace_back("x");
    signup_form form;
    form.set<"email">("a@b.co").set<"tags">(ruvia::array<ruvia::string>(std::move(tags)));
    ruvia::validator model_checks;
    ruvia::validate_model(form, model_checks);
    ruvia::validator direct_checks;
    direct_checks.check(form.get<"tags">(), "tags", short_tags_rule{});
    EXPECT_EQ(model_checks.issues(), (std::vector{ruvia::validation_issue({.field_ = "tags[1]", .code_ = "too_small", .message_ = "tag too short"})}));
    EXPECT_EQ(direct_checks.issues(), model_checks.issues());

    EXPECT_FALSE(ruvia::email_rule<"bad email">::accepts(std::string_view("a@b")));
    EXPECT_TRUE(ruvia::matches_pattern<"^[a-z]+\\d?$">("abc7"));
}

TEST(Ruvia, model_map_erase_works_on_parsed_json_strings) {
    constexpr std::string_view wire = R"({"alpha":"one","beta":"two","gamma":"three"})";
    auto parsed = ruvia::parse_json<ruvia::map<ruvia::string>>(wire);
    ASSERT_TRUE(parsed.has_value());
    auto values = std::move(parsed).value();
    EXPECT_TRUE(values.erase("beta"));
    EXPECT_FALSE(values.erase("beta"));
    EXPECT_EQ(values.size(), std::size_t{2});
    ASSERT_NE(values.find("alpha"), nullptr);
    EXPECT_EQ(values.find("alpha")->view(), "one");
    ASSERT_NE(values.find("gamma"), nullptr);
    EXPECT_EQ(values.find("gamma")->view(), "three");
}

TEST(RuviaHttpModel, one_of_rule_accepts_listed_values_and_rejects_others) {
    using ruvia::test_model_ns::plan_tier_model;

    for (const std::string_view allowed : {"free", "pro"}) {
        const auto parsed = ruvia::parse_json<plan_tier_model>(std::string(R"({"tier":")") + std::string(allowed) + R"("})");
        ASSERT_TRUE(parsed.has_value());
        EXPECT_EQ(parsed.value().get<"tier">().view(), allowed);
    }

    const auto rejected = ruvia::parse_json<plan_tier_model>(R"({"tier":"enterprise"})");
    ASSERT_FALSE(rejected.has_value());
    ASSERT_EQ(rejected.error().issues().size(), 1U);
    EXPECT_EQ(rejected.error().issues()[0].code(), "one_of");
    EXPECT_EQ(rejected.error().issues()[0].message(), "invalid tier");

    plan_tier_model direct;
    direct.set<"tier">("enterprise");
    ruvia::validator validator_sink;
    ruvia::validate_model(direct, validator_sink);
    ASSERT_FALSE(validator_sink.ok());
    ASSERT_EQ(validator_sink.issues().size(), 1U);
    EXPECT_EQ(validator_sink.issues()[0].code(), "one_of");
}

namespace {

struct nested_tag_node;
RUVIA_MODEL(nested_tag_branch,
    RUVIA_REQUIRED_FIELD(label, ruvia::string),
    RUVIA_OPTIONAL_FIELD(children, ruvia::boxed_array<nested_tag_node>));
RUVIA_MODEL(nested_tag_leaf,
    RUVIA_REQUIRED_FIELD(value, std::int64_t));

using nested_tag_variant = ruvia::tagged_variant<
    "kind",
    ruvia::tagged_case<"branch", nested_tag_branch>,
    ruvia::tagged_case<"leaf", nested_tag_leaf>>;

struct nested_tag_node final : ruvia::model_base<nested_tag_node,
                                   RUVIA_REQUIRED_FIELD(payload, nested_tag_variant)> {};

}  // namespace

TEST(RuviaHttpModel, nested_tagged_variant_single_pass_and_monotonic_scan_budget) {
    auto build_nested = [](int depth, bool discriminator_first) {
        std::string out = discriminator_first ? R"({"kind":"leaf","value":7})" : R"({"value":7,"kind":"leaf"})";
        for (int level = 0; level < depth; ++level) {
            if (discriminator_first) {
                out = std::string(R"({"kind":"branch","label":"L)") + std::to_string(level) + R"(","children":[{"payload":)" + out + "}]}";
            } else {
                out = std::string(R"({"label":"L)") + std::to_string(level) + R"(","children":[{"payload":)" + out + R"(}],"kind":"branch"})";
            }
        }
        return out;
    };

    const auto disc_first_wire = build_nested(16, true);
    const auto disc_last_wire = build_nested(16, false);

    const auto parsed_first = ruvia::parse_json<nested_tag_variant>(disc_first_wire);
    const auto parsed_last = ruvia::parse_json<nested_tag_variant>(disc_last_wire);
    ASSERT_TRUE(parsed_first.has_value());
    ASSERT_TRUE(parsed_last.has_value());
    EXPECT_EQ(parsed_first.value(), parsed_last.value());

    // Monotonic max_scanned_tokens_ must never be refunded by restore_elements when skipping subtrees.
    EXPECT_FALSE(ruvia::parse_json<nested_tag_variant>(disc_last_wire, {.max_scanned_tokens_ = 64}).has_value());
    EXPECT_FALSE(ruvia::parse_json<nested_tag_variant>(disc_first_wire, {.max_scanned_tokens_ = 16}).has_value());
}

TEST(RuviaHttpModel, map_large_indexed_operations_uniqueness_equality_and_erase_transitions) {
    std::string body = "{";
    for (int index = 0; index < 150; ++index) {
        if (index != 0) {
            body.push_back(',');
        }
        body.append("\"key_").append(std::to_string(index)).append("\":").append(std::to_string(index * 3));
    }
    body.push_back('}');

    auto parsed = ruvia::parse_json<ruvia::map<std::int32_t>>(body);
    ASSERT_TRUE(parsed.has_value());
    auto values = std::move(parsed).value();
    EXPECT_EQ(values.size(), std::size_t{150});

    ruvia::map<std::int32_t> reversed;
    for (int index = 149; index >= 0; --index) {
        const std::string key = "key_" + std::to_string(index);
        EXPECT_TRUE(values.contains(key));
        ASSERT_NE(values.find(key), nullptr);
        EXPECT_EQ(*values.find(key), index * 3);
        reversed.insert_or_assign(key, index * 3);
    }
    EXPECT_TRUE(values == reversed);

    // Duplicate key detection via hash index.
    EXPECT_FALSE(ruvia::parse_json<ruvia::map<std::int32_t>>(body.substr(0, body.size() - 1) + R"(,"key_42":999})").has_value());

    // Erase across >8 -> <=8 -> >8 hash-index transition preserves remaining values and insertion order.
    for (int index = 0; index < 144; ++index) {
        EXPECT_TRUE(values.erase("key_" + std::to_string(index)));
    }
    EXPECT_EQ(values.size(), std::size_t{6});
    for (int index = 144; index < 150; ++index) {
        EXPECT_EQ(values.at("key_" + std::to_string(index)), index * 3);
    }
    for (int index = 0; index < 20; ++index) {
        values.insert_or_assign("readded_" + std::to_string(index), index);
    }
    EXPECT_EQ(values.size(), std::size_t{26});
    EXPECT_EQ(values.at("readded_19"), 19);
    EXPECT_EQ(values.at("key_149"), 149 * 3);
}

namespace {

RUVIA_MODEL(form_security_model,
    RUVIA_REQUIRED_FIELD(title, ruvia::string),
    RUVIA_OPTIONAL_FIELD(a, ruvia::array<ruvia::string>));

}  // namespace

TEST(RuviaHttpModel, parse_form_rejects_unknown_fields_when_configured) {
    const auto permissive = ruvia::parse_form<form_security_model>("title=hello&extra_1=foo&extra%5F2=bar");
    ASSERT_TRUE(permissive.has_value());
    EXPECT_EQ(permissive.value().get<"title">().view(), "hello");

    const auto rejected = ruvia::parse_form<form_security_model>(
        "extra_1=foo&title=hello&extra%5F2=bar",
        {.reject_unknown_fields_ = true});
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code(), ruvia::model_parse_error::code_type::invalid_format);
    ASSERT_EQ(rejected.error().issues().size(), 2U);
    EXPECT_EQ(rejected.error().issues()[0].field(), "extra_1");
    EXPECT_EQ(rejected.error().issues()[0].code(), "unknown_field");
    EXPECT_EQ(rejected.error().issues()[1].field(), "extra_2");
    EXPECT_EQ(rejected.error().issues()[1].code(), "unknown_field");
}

TEST(RuviaHttpModel, parse_form_enforces_element_and_token_quotas_against_flood) {
    std::string flood = "title=ok";
    for (int index = 0; index < 8; ++index) {
        flood += "&a=";
    }

    const auto within_limit = ruvia::parse_form<form_security_model>(flood, {.max_array_elements_ = 8});
    ASSERT_TRUE(within_limit.has_value());
    ASSERT_TRUE(within_limit.value().get<"a">().has_value());
    EXPECT_EQ(within_limit.value().get<"a">()->size(), 8U);

    const auto over_element_limit = ruvia::parse_form<form_security_model>(flood, {.max_array_elements_ = 7});
    ASSERT_FALSE(over_element_limit.has_value());
    EXPECT_EQ(over_element_limit.error().code(), ruvia::model_parse_error::code_type::invalid_format);
    EXPECT_TRUE(over_element_limit.error().issues().empty());

    const auto over_token_limit = ruvia::parse_form<form_security_model>(flood, {.max_scanned_tokens_ = 8});
    ASSERT_FALSE(over_token_limit.has_value());
    EXPECT_EQ(over_token_limit.error().code(), ruvia::model_parse_error::code_type::invalid_format);
}

TEST(RuviaHttpModel, parse_form_rejects_malformed_utf8_and_embedded_nul_in_strings) {
    const std::string raw_nul_scalar("title=ab\0cd", 11);
    const std::string raw_bad_utf8_scalar = "title=ok\xFF";
    for (const std::string_view body : {
             std::string_view("title=hello%00world"),
             std::string_view(raw_nul_scalar),
             std::string_view("title=%FF"),
             std::string_view("title=%E4%BD"),
             std::string_view("title=%ED%A0%80"),
             std::string_view(raw_bad_utf8_scalar),
         }) {
        const auto result = ruvia::parse_form<form_security_model>(body);
        ASSERT_FALSE(result.has_value()) << body;
        EXPECT_EQ(result.error().code(), ruvia::model_parse_error::code_type::invalid_format);
        ASSERT_EQ(result.error().issues().size(), 1U);
        EXPECT_EQ(result.error().issues()[0].field(), "title");
        EXPECT_EQ(result.error().issues()[0].code(), "invalid_type");
    }

    for (const std::string_view body : {
             std::string_view("title=valid&a=first&a=bad%00nul"),
             std::string_view("title=valid&a=first&a=%C0%AF"),
         }) {
        const auto result = ruvia::parse_form<form_security_model>(body);
        ASSERT_FALSE(result.has_value()) << body;
        EXPECT_EQ(result.error().code(), ruvia::model_parse_error::code_type::invalid_format);
        ASSERT_EQ(result.error().issues().size(), 1U);
        EXPECT_EQ(result.error().issues()[0].field(), "a[1]");
        EXPECT_EQ(result.error().issues()[0].code(), "invalid_type");
    }
}

TEST(RuviaHttpModel, model_parse_options_zero_quotas_throw_invalid_argument) {
    const auto token = ruvia::json_object::parse(R"({"title":"ok"})").value();
    const auto val_token = ruvia::json_value::parse(R"({"title":"ok"})").value();
    for (const ruvia::model_parse_options bad_options : {
             ruvia::model_parse_options{.max_array_elements_ = 0},
             ruvia::model_parse_options{.max_representation_bytes_ = 0},
             ruvia::model_parse_options{.max_scanned_tokens_ = 0},
         }) {
        EXPECT_THROW((void)ruvia::parse_json<form_security_model>(R"({"title":"ok"})", bad_options), std::invalid_argument);
        EXPECT_THROW((void)ruvia::parse_form<form_security_model>("title=ok", bad_options), std::invalid_argument);
        EXPECT_THROW((void)ruvia::from_json<form_security_model>(token, bad_options), std::invalid_argument);
        EXPECT_THROW((void)ruvia::from_json<form_security_model>(val_token, bad_options), std::invalid_argument);
        EXPECT_THROW((void)ruvia::json_value::parse("[1]", bad_options), std::invalid_argument);
        EXPECT_THROW((void)ruvia::json_object::parse(R"({"title":"ok"})", bad_options), std::invalid_argument);
    }
}

TEST(RuviaHttpModel, parse_form_charges_decoded_octets_and_keeps_malformed_escapes_literal) {
    const ruvia::model_parse_options options{.max_representation_bytes_ = sizeof(form_security_model) + 512};
    std::string body = "%74itle=" + std::string(127, 'a') + "%E4%BD%A0";
    for (int i = 0; i < 280; ++i) {
        body.append("%41");
    }
    body.append("%%2B+%Q0%");
    const auto parsed = ruvia::parse_form<form_security_model>(body, options);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->get<"title">().view(), std::string(127, 'a') + "\xE4\xBD\xA0" + std::string(280, 'A') + "%+ %Q0%");

    // Only valid triplets shrink. A long run of literal '%' still counts
    // against the quota, even when the component also contains a real escape.
    const auto oversized = ruvia::parse_form<form_security_model>("title=%41" + std::string(700, '%'), options);
    ASSERT_FALSE(oversized.has_value());
    EXPECT_EQ(oversized.error().code(), ruvia::model_parse_error::code_type::invalid_format);
    EXPECT_TRUE(oversized.error().issues().empty());
}

TEST(RuviaHttpModel, parse_form_distinguishes_duplicate_scalars_from_failed_array_elements) {
    const auto parsed = ruvia::parse_form<form_security_model>("title=%00&title=ok&a=first&a=%FF&a=last");
    ASSERT_FALSE(parsed.has_value());
    const auto& issues = parsed.error().issues();
    ASSERT_EQ(issues.size(), 2U);
    EXPECT_TRUE(std::ranges::any_of(issues, [](const auto& issue) {
        return issue.field() == "title" && issue.code() == "duplicate";
    }));
    EXPECT_TRUE(std::ranges::any_of(issues, [](const auto& issue) {
        return issue.field() == "a[1]" && issue.code() == "invalid_type";
    }));
}

TEST(RuviaHttpModel, parse_form_decoded_byte_budget_blocks_plus_encoded_amplification) {
    const std::string plus_value = "+" + std::string(700, 'a');
    const ruvia::model_parse_options tight{.max_representation_bytes_ = sizeof(form_security_model) + 300};

    const auto over_string = ruvia::parse_form<form_security_model>("title=" + plus_value, tight);
    ASSERT_FALSE(over_string.has_value());
    EXPECT_EQ(over_string.error().code(), ruvia::model_parse_error::code_type::invalid_format);

    const auto over_name = ruvia::parse_form<form_security_model>("title=ok&" + plus_value + "=1", tight);
    ASSERT_FALSE(over_name.has_value());
    EXPECT_EQ(over_name.error().code(), ruvia::model_parse_error::code_type::invalid_format);

    const auto over_scalar = ruvia::parse_form<ruvia::test_model_ns::enabled_flags_model>("flags=" + plus_value, {.max_representation_bytes_ = sizeof(ruvia::test_model_ns::enabled_flags_model) + 300});
    ASSERT_FALSE(over_scalar.has_value());
}
