#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/json_builder.h"
#include "ruvia/model_form.h"
#include "ruvia/model_json.h"
#include "ruvia/outbound_bytes.h"

namespace ruvia::test_model_ns {

enum class order_status : std::uint8_t { pending,
    paid,
    cancelled };

RUVIA_ENUM(order_status,
    RUVIA_ENUM_VALUE(order_status::pending, "pending"),
    RUVIA_ENUM_VALUE(order_status::paid, "paid"),
    RUVIA_ENUM_VALUE(order_status::cancelled, "cancelled"));

RUVIA_MODEL(scalar_and_rich_model,
    ruvia::validated,
    RUVIA_MODEL_NAMING(ruvia::naming_convention::camel_case),
    RUVIA_REQUIRED_FIELD(user_id, ruvia::uuid),
    RUVIA_REQUIRED_FIELD(active_flag, bool),
    RUVIA_REQUIRED_FIELD(small_count, std::int16_t),
    RUVIA_REQUIRED_FIELD(snowflake_id, std::int64_t, RUVIA_STRINGIFY_INT64),
    RUVIA_REQUIRED_FIELD(unit_price, ruvia::decimal),
    RUVIA_OPTIONAL_FIELD(tax_rate, ruvia::decimal, RUVIA_DECIMAL_NUMBER),
    RUVIA_REQUIRED_FIELD(status_code, order_status),
    RUVIA_REQUIRED_FIELD(created_at, ruvia::utc_milliseconds),
    RUVIA_REQUIRED_FIELD(birth_date, ruvia::civil_date),
    RUVIA_OPTIONAL_FIELD(raw_b64, std::vector<std::byte>, RUVIA_BYTES_BASE64),
    RUVIA_OPTIONAL_FIELD(raw_b64url, std::vector<std::byte>, RUVIA_BYTES_BASE64URL),
    RUVIA_OPTIONAL_FIELD(raw_hex, std::vector<std::byte>, RUVIA_BYTES_HEX),
    RUVIA_OPTIONAL_FIELD(page_size, std::uint32_t, RUVIA_DEFAULT_VALUE(20U)));

void validate(const scalar_and_rich_model& m, ruvia::validator& v) {
    v.field<"small_count">(m).gt(0, "must be positive").lt(1000, "must be < 1000");
}

RUVIA_MODEL(string_rules_model,
    ruvia::validated,
    RUVIA_REQUIRED_FIELD(display_name, std::string, RUVIA_ALIAS("legacy_name", "nick")),
    RUVIA_OPTIONAL_FIELD(external_ref, std::string),
    RUVIA_OPTIONAL_FIELD(tier, std::string),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>),
    RUVIA_OPTIONAL_FIELD(scores, ruvia::model_map<std::int32_t>));

void validate(const string_rules_model& m, ruvia::validator& v) {
    v.field<"display_name">(m).min_chars(2, "at least 2 chars").max_chars(4, "at most 4 chars").max_bytes(12, "at most 12 bytes");
    v.field<"external_ref">(m).uuid("must be uuid");
    v.field<"tier">(m).one_of({"free", "pro"}, "invalid tier");
    v.field<"tags">(m).not_empty("tags required").each([](auto& item) {
        item.min_bytes(2, "tag too short");
    });
    v.field<"scores">(m).not_empty("scores required").each([](auto& item) {
        item.min(0, "score must be >= 0");
    });
}

RUVIA_MODEL(uniform_accessor_model,
    RUVIA_REQUIRED_FIELD(id, std::int64_t, RUVIA_READ_ONLY),
    RUVIA_OPTIONAL_FIELD(note, std::string, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(count, std::uint32_t, RUVIA_DEFAULT_VALUE(5U)));

RUVIA_MODEL(uniform_accessor_patch,
    RUVIA_OPTIONAL_FIELD(id, std::int64_t),
    RUVIA_OPTIONAL_FIELD(note, std::string, RUVIA_NULLABLE),
    RUVIA_OPTIONAL_FIELD(count, std::uint32_t));

RUVIA_MODEL(range_filter_model,
    ruvia::validated,
    RUVIA_REQUIRED_FIELD(min_val, std::int32_t),
    RUVIA_REQUIRED_FIELD(max_val, std::int32_t));

void validate(const range_filter_model& m, ruvia::validator& v) {
    if (m.get<"min_val">() > m.get<"max_val">()) {
        v.field<"max_val">(m).error("invalid_range", "max_val must be >= min_val");
    }
}

RUVIA_MODEL(card_payment,
    ruvia::validated,
    RUVIA_REQUIRED_FIELD(last4, std::string),
    RUVIA_REQUIRED_FIELD(amount, std::int64_t));

void validate(const card_payment& m, ruvia::validator& v) {
    v.field<"last4">(m).min_bytes(4, "4 digits").max_bytes(4, "4 digits");
    v.field<"amount">(m).gt(0, "positive");
}

RUVIA_MODEL(bank_payment, ruvia::validated, RUVIA_REQUIRED_FIELD(iban, std::string));

void validate(const bank_payment& m, ruvia::validator& v) {
    v.field<"iban">(m).not_empty("iban required");
}

using payment_method = ruvia::tagged_variant<"kind", ruvia::tagged_case<"card", card_payment>, ruvia::tagged_case<"bank", bank_payment>>;

RUVIA_MODEL(nested_child, ruvia::validated, RUVIA_REQUIRED_FIELD(age, std::int32_t));

void validate(const nested_child& m, ruvia::validator& v) {
    v.field<"age">(m).min(18, "adult only");
}
RUVIA_MODEL(nested_parent, RUVIA_REQUIRED_FIELD(children, ruvia::model_array<nested_child>), RUVIA_OPTIONAL_FIELD(by_key, ruvia::model_map<nested_child>));
RUVIA_MODEL(form_array_model, RUVIA_REQUIRED_FIELD(id, ruvia::model_array<std::int32_t>), RUVIA_OPTIONAL_FIELD(tag, ruvia::model_array<std::string>));
RUVIA_MODEL(uuid_text_model, RUVIA_REQUIRED_FIELD(value, ruvia::uuid));
RUVIA_MODEL(timestamp_model, RUVIA_REQUIRED_FIELD(at, ruvia::utc_microseconds));
RUVIA_MODEL(large_unsigned_bound_model, ruvia::validated, RUVIA_REQUIRED_FIELD(token, std::uint64_t));

void validate(const large_unsigned_bound_model& m, ruvia::validator& v) {
    v.field<"token">(m).min(10, "must be >= 10");
}
RUVIA_MODEL(form_security_model, RUVIA_REQUIRED_FIELD(title, std::string), RUVIA_OPTIONAL_FIELD(a, ruvia::model_array<std::string>));

RUVIA_MODEL(enabled_flags_model, ruvia::validated, RUVIA_REQUIRED_FIELD(flags, ruvia::model_array<bool>));

void validate(const enabled_flags_model& m, ruvia::validator& v) {
    v.field<"flags">(m).min(char{2}, "at least two flags").each([](auto& item) {
        item.custom([](bool enabled) {
            return enabled;
        }, "flag must be enabled");
    });
}

RUVIA_MODEL(named_tag_entry,
    RUVIA_REQUIRED_FIELD_NAME("kind", record_kind, std::string),
    RUVIA_OPTIONAL_FIELD(limit, std::int64_t, RUVIA_NULLABLE, RUVIA_DEFAULT_VALUE(7)),
    RUVIA_OPTIONAL_FIELD(title, std::string));

using named_tag_variant = ruvia::tagged_variant<"kind", ruvia::tagged_case<"note😀", named_tag_entry>>;
RUVIA_MODEL(variant_alpha, RUVIA_REQUIRED_FIELD(text, std::string));
using empty_key_variant = ruvia::tagged_variant<"", ruvia::tagged_case<"alpha", variant_alpha>>;

std::int32_t initial_rank_reads = 0;
inline std::int32_t next_initial_rank() noexcept {
    return ++initial_rank_reads;
}
RUVIA_MODEL(ranked_entry, RUVIA_REQUIRED_FIELD(title, std::string), RUVIA_OPTIONAL_FIELD(rank, std::int32_t, RUVIA_INITIAL_FN(next_initial_rank)));
using ranked_variant = ruvia::tagged_variant<"kind", ruvia::tagged_case<"ranked", ranked_entry>>;
RUVIA_MODEL(ranked_list, RUVIA_REQUIRED_FIELD(items, ruvia::model_array<ranked_variant>), RUVIA_REQUIRED_FIELD(total, std::int32_t));

struct nested_tag_node;
RUVIA_MODEL(nested_tag_branch, RUVIA_REQUIRED_FIELD(label, std::string), RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<nested_tag_node>));
RUVIA_MODEL(nested_tag_leaf, RUVIA_REQUIRED_FIELD(value, std::int64_t));
using nested_tag_variant = ruvia::tagged_variant<"kind", ruvia::tagged_case<"branch", nested_tag_branch>, ruvia::tagged_case<"leaf", nested_tag_leaf>>;
struct nested_tag_node final : ruvia::model_base<nested_tag_node, RUVIA_REQUIRED_FIELD(payload, nested_tag_variant)> {};

[[nodiscard]] constexpr std::uint32_t default_page_size() noexcept {
    return 20U;
}
struct signup_form final : ruvia::model_base<signup_form,
                               ruvia::validated,
                               ruvia::required_field<"email", std::string, ruvia::field_wire_name<"emailAddress">>,
                               ruvia::optional_field<"tags", ruvia::model_array<std::string>>,
                               ruvia::optional_field<"page", std::uint32_t, ruvia::field_default<default_page_size>>> {};

void validate(const signup_form& m, ruvia::validator& v) {
    v.field<"email">(m).email("bad email");
    v.field<"tags">(m).each([](auto& item) {
        item.min_bytes(2, "tag too short");
    });
}

}  // namespace ruvia::test_model_ns

using namespace ruvia::test_model_ns;

TEST(RuviaHttpModel, boolean_array_clone_mutation_and_promoted_validation_rules) {
    auto bits = ruvia::parse_json<ruvia::model_array<bool>>("[false,true]").value();
    bits.emplace_back(bits.front()) = true;
    auto copy = bits.clone();
    *(bits.begin() + 1) = false;
    bits.front() = true;
    bits.back() = false;
    EXPECT_EQ(ruvia::to_json(bits), "[true,false,false]");
    EXPECT_EQ(ruvia::to_json(copy), "[false,true,true]");
    bits = std::move(copy);
    EXPECT_EQ(std::move(bits).take_items(), (std::vector<bool>{false, true, true}));

    const auto good = ruvia::parse_form<enabled_flags_model>("flags=true&flags=true");
    ASSERT_TRUE(good.has_value());
    EXPECT_EQ(ruvia::to_json(good.value()), R"({"flags":[true,true]})");

    const auto short_flags = ruvia::parse_json<enabled_flags_model>(R"({"flags":[true]})");
    ASSERT_FALSE(short_flags.has_value());
    EXPECT_EQ(short_flags.error().issues()[0].code(), "too_small");

    const auto bad_flag = ruvia::parse_json<enabled_flags_model>(R"({"flags":[true,false]})");
    ASSERT_FALSE(bad_flag.has_value());
    EXPECT_EQ(bad_flag.error().issues()[0].field(), "flags[1]");
}

TEST(RuviaHttpModel, timestamp_validation_compares_mixed_precisions_without_overflow) {
    constexpr auto low = ruvia::utc_seconds::min();
    constexpr auto high = ruvia::utc_milliseconds::max();
    constexpr ruvia::utc_microseconds epoch{};
    ruvia::validator valid;
    valid.value(low, "low").lt(epoch);
    valid.value(high, "high").gt(epoch);
    valid.value(epoch, "at").between(low, high);
    EXPECT_TRUE(valid.ok());

    ruvia::validator invalid;
    invalid.value(epoch, "at").max(low).min(high);
    ASSERT_EQ(invalid.issues().size(), 2U);
    EXPECT_EQ(invalid.issues()[0].code(), "too_big");
    EXPECT_EQ(invalid.issues()[1].code(), "too_small");
}

TEST(RuviaHttpModel, timestamp_precision_conversion_checks_before_scaling) {
    using namespace std::chrono;
    timestamp_model model;
    EXPECT_THROW((void)model.get_or<"at">(ruvia::utc_seconds::max()), std::out_of_range);
    const auto boundary = floor<seconds>(ruvia::utc_microseconds::max());
    model.set<"at">(boundary);
    EXPECT_THROW(model.set<"at">(boundary + seconds{1}), std::out_of_range);
    EXPECT_THROW(model.set<"at">(ruvia::utc_milliseconds::min()), std::out_of_range);
    EXPECT_EQ(model.get_or<"at">(ruvia::utc_seconds::max()), time_point_cast<microseconds>(boundary));

    ruvia::model_array<ruvia::utc_microseconds> items;
    EXPECT_THROW(items.push_back(ruvia::utc_seconds::max()), std::out_of_range);
    EXPECT_TRUE(items.empty());
}

TEST(RuviaHttpModel, rfc3339_and_civil_date_enforce_writable_year_bounds) {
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
    for (const int yr : {10000, -1}) {
        EXPECT_THROW((void)ruvia::to_json(year{yr} / 1 / 1), std::invalid_argument) << yr;
    }

    using ts = ruvia::utc_microseconds;
    EXPECT_FALSE(ruvia::parse_json<ts>(R"("0000-01-01T00:00:00+01:00")").has_value());
    EXPECT_FALSE(ruvia::parse_json<ts>(R"("9999-12-31T23:59:59-01:00")").has_value());
    EXPECT_EQ(ruvia::to_json(ruvia::parse_json<ts>(R"("0000-01-01T00:01:00+00:01")").value()), R"("0000-01-01T00:00:00.000000Z")");
    EXPECT_EQ(ruvia::to_json(ruvia::parse_json<ts>(R"("9999-12-31T23:58:59.999999-00:01")").value()), R"("9999-12-31T23:59:59.999999Z")");

    const auto form_fail = ruvia::parse_form<timestamp_model>("at=0000-01-01T00:00:00%2B01:00");
    ASSERT_FALSE(form_fail.has_value());
    EXPECT_EQ(form_fail.error().issues()[0].field(), "at");
}

TEST(RuviaHttpModel, native_scalars_camel_case_uuid_decimal_enum_chrono_and_bytes_roundtrip) {
    using namespace std::chrono;
    constexpr std::string_view json_in = R"({"userId":"550E8400-E29B-41D4-A716-446655440000","activeFlag":true,"smallCount":42,"snowflakeId":"9007199254740993","unitPrice":"12345.6789","taxRate":0.075,"statusCode":"paid","createdAt":"2026-05-01T10:30:00.250+02:00","birthDate":"1995-12-31","rawB64":"+/8=","rawB64url":"-_8","rawHex":"01aBfF"})";
    const auto m = ruvia::parse_json<scalar_and_rich_model>(json_in).value();
    EXPECT_EQ(m.get<"user_id">().to_string(), "550e8400-e29b-41d4-a716-446655440000");
    EXPECT_EQ(m.get<"user_id">().version(), 4);
    EXPECT_TRUE(m.get<"active_flag">());
    EXPECT_EQ(m.get<"small_count">(), 42);
    EXPECT_EQ(m.get<"snowflake_id">(), 9007199254740993LL);
    EXPECT_EQ(m.get<"unit_price">(), ruvia::decimal("12345.6789"));
    ASSERT_NE(m.try_get<"tax_rate">(), nullptr);
    EXPECT_EQ(*m.try_get<"tax_rate">(), ruvia::decimal("0.0750"));
    EXPECT_EQ(m.get<"status_code">(), order_status::paid);
    EXPECT_EQ(m.get<"birth_date">(), (year{1995} / 12 / 31));
    EXPECT_EQ(m.get<"created_at">(), sys_days{year{2026} / 5 / 1} + 8h + 30min + 250ms);
    EXPECT_EQ(m.get<"page_size">(), 20U);

    ASSERT_TRUE(m.has_value<"raw_b64">());
    const auto& raw = m.get<"raw_b64">();
    ASSERT_EQ(raw.size(), 2U);
    EXPECT_EQ(raw[0], std::byte{0xFB});
    EXPECT_EQ(m.get<"raw_b64url">(), raw);
    EXPECT_EQ(m.get<"raw_hex">()[1], std::byte{0xAB});

    auto cloned = m.clone();
    const auto out_json = ruvia::to_json(cloned);
    for (const auto field : {R"("snowflakeId":"9007199254740993")", R"("unitPrice":"12345.6789")", R"("taxRate":0.075)", R"("createdAt":"2026-05-01T08:30:00.250Z")", R"("rawB64":"+/8=")", R"("rawB64url":"-_8")", R"("rawHex":"01abff")"}) {
        EXPECT_NE(out_json.find(field), std::string::npos) << field;
    }
    EXPECT_EQ(ruvia::mutable_json(m).to_json_string(), out_json);
    const auto encoded = ruvia::to_form(m);
    const auto from_form = ruvia::parse_form<scalar_and_rich_model>(encoded).value();
    EXPECT_EQ(from_form.get<"raw_b64">(), raw);
    EXPECT_EQ(from_form.get<"raw_b64url">(), raw);
    EXPECT_EQ(from_form.get<"raw_hex">(), m.get<"raw_hex">());
    const auto reparsed = ruvia::parse_json<scalar_and_rich_model>(out_json).value();
    EXPECT_EQ(reparsed.get<"snowflake_id">(), 9007199254740993LL);
    EXPECT_EQ(ruvia::outbound_bytes(std::move(cloned).take<"raw_b64">()).size(), 2U);

    // RFC 9562 UUIDv7, nil, and max vectors across JSON and form.
    struct uuid_vec final {
        std::string_view input_;
        std::string_view canonical_;
        bool is_nil_;
    };
    constexpr uuid_vec vectors[]{
        {"00000000-0000-0000-0000-000000000000", "00000000-0000-0000-0000-000000000000", true},
        {"FFFFFFFF-FFFF-FFFF-FFFF-FFFFFFFFFFFF", "ffffffff-ffff-ffff-ffff-ffffffffffff", false},
        {"017F22E2-79B0-7CC3-98C4-DC0C0C07398F", "017f22e2-79b0-7cc3-98c4-dc0c0c07398f", false}
    };
    for (const auto& [input, canonical, is_nil] : vectors) {
        SCOPED_TRACE(input);
        const auto u = ruvia::uuid::try_parse(input).value();
        EXPECT_EQ(u.to_string(), canonical);
        EXPECT_EQ(u.is_nil(), is_nil);
        const std::string expected_scalar = "\"" + std::string(canonical) + '"';
        EXPECT_EQ(ruvia::to_json(ruvia::parse_json<ruvia::uuid>("\"" + std::string(input) + '"').value()), expected_scalar);
        const auto form = ruvia::parse_form<uuid_text_model>("value=" + std::string(input)).value();
        const auto json = ruvia::to_json(form);
        EXPECT_EQ(json, R"({"value":)" + expected_scalar + '}');
        const auto from_json = ruvia::parse_json<uuid_text_model>(json).value();
        const auto form_again = ruvia::parse_form<uuid_text_model>("value=" + from_json.get<"value">().to_string()).value();
        EXPECT_EQ(form_again.get<"value">(), u);
    }
    EXPECT_EQ(ruvia::uuid::try_parse(vectors[2].input_)->version(), 7);

    // Decimal scale comparison and large uint64 bound.
    EXPECT_LT(ruvia::decimal::try_parse("0.0000000000000000000000000001").value(), ruvia::decimal::try_parse("9999999999999999999999999999").value());
    const auto big_u64 = ruvia::parse_json<large_unsigned_bound_model>(R"({"token": 18446744073709551615})").value();
    EXPECT_EQ(big_u64.get<"token">(), (std::numeric_limits<std::uint64_t>::max)());
}

TEST(RuviaHttpModel, utf8_rules_aliases_one_of_cross_field_and_macro_free_validation) {
    const auto ok = ruvia::parse_json<string_rules_model>(R"({"nick":"你好","external_ref":"550e8400-e29b-41d4-a716-446655440000","tier":"pro","tags":["go","c++"],"scores":{"alice":10,"bob":0}})").value();
    EXPECT_EQ(ok.get<"display_name">(), "你好");
    EXPECT_EQ(ok.get<"tier">(), "pro");
    EXPECT_EQ(*ok.get<"scores">().find("alice"), 10);

    for (const auto& [input, field, code, message] : {
             std::tuple{R"({"display_name":"你"})", "display_name", "too_small", "at least 2 chars"},
             std::tuple{R"({"display_name":"😀😀😀😀"})", "display_name", "too_big", "at most 12 bytes"},
             std::tuple{R"({"display_name":"abcd","tier":"enterprise"})", "tier", "one_of", "invalid tier"}
         }) {
        SCOPED_TRACE(input);
        const auto result = ruvia::parse_json<string_rules_model>(input);
        ASSERT_FALSE(result.has_value());
        ASSERT_EQ(result.error().issues().size(), 1U);
        EXPECT_EQ(result.error().issues()[0], ruvia::validation_issue({.field_ = field, .code_ = code, .message_ = message}));
    }

    const auto bad_elems = ruvia::parse_json<string_rules_model>(R"({"display_name":"abcd","external_ref":"not-a-uuid","tags":["ok","x"],"scores":{"alice":5,"mallory":-1}})");
    ASSERT_FALSE(bad_elems.has_value());
    ASSERT_EQ(bad_elems.error().issues().size(), 3U);
    EXPECT_EQ(bad_elems.error().issues()[0].field(), "external_ref");
    EXPECT_EQ(bad_elems.error().issues()[0].code(), "uuid");
    EXPECT_EQ(bad_elems.error().issues()[1].field(), "tags[1]");
    EXPECT_EQ(bad_elems.error().issues()[2].field(), "scores.mallory");

    const auto bad_range = ruvia::parse_json<range_filter_model>(R"({"min_val":50,"max_val":10})");
    ASSERT_FALSE(bad_range.has_value());
    EXPECT_EQ(bad_range.error().issues()[0].field(), "max_val");
    EXPECT_EQ(bad_range.error().issues()[0].code(), "invalid_range");

    range_filter_model incomplete;
    incomplete.set<"min_val">(1);
    EXPECT_THROW((void)ruvia::to_json(incomplete), std::logic_error);

    // Macro-free model_base and direct value validation produce identical diagnostics.
    auto form = ruvia::parse_json<signup_form>(R"({"emailAddress":"a@b.co"})").value();
    EXPECT_EQ(form.get<"email">(), "a@b.co");
    EXPECT_EQ(form.get<"page">(), 20U);
    const auto rejected = ruvia::parse_json<signup_form>(R"({"emailAddress":"a@b"})");
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().issues()[0], ruvia::validation_issue({.field_ = "emailAddress", .code_ = "email", .message_ = "bad email"}));

    form.ensure<"tags">().emplace_back("ok");
    form.ensure<"tags">().emplace_back("x");
    const auto model_checks = ruvia::validate_model(form);
    ruvia::validator direct_checks;
    direct_checks.value(form.try_get<"tags">(), "tags").each([](auto& item) {
        item.min_bytes(2, "tag too short");
    });
    EXPECT_EQ(model_checks.issues(), (std::vector{ruvia::validation_issue({.field_ = "tags[1]", .code_ = "too_small", .message_ = "tag too short"})}));
    EXPECT_EQ(direct_checks.issues(), model_checks.issues());
    ruvia::validator text_checks;
    text_checks.value(std::string_view("abc7"), "token").pattern<"^[a-z]+\\d?$">();
    EXPECT_TRUE(text_checks.ok());
    text_checks.value(std::string_view("a@b"), "emailAddress").email("bad email");
    ASSERT_EQ(text_checks.issues().size(), 1U);
    EXPECT_EQ(text_checks.issues().front(), rejected.error().issues().front());
}

TEST(RuviaHttpModel, projection_rejects_missing_required_values_and_defaults_unmapped_fields) {
    uniform_accessor_patch partial;
    EXPECT_THROW((void)ruvia::project_fields<uniform_accessor_model>(partial), std::invalid_argument);
    EXPECT_THROW((void)ruvia::project_fields_view<uniform_accessor_model>(partial), std::invalid_argument);
    EXPECT_THROW((void)ruvia::project_fields<uniform_accessor_model>(std::move(partial)), std::invalid_argument);

    RUVIA_MODEL(id_only, RUVIA_REQUIRED_FIELD(id, std::int64_t));
    id_only source;
    source.set<"id">(42);
    const auto projected = ruvia::project_fields<uniform_accessor_model>(source);
    EXPECT_EQ(projected.get<"id">(), 42);
    EXPECT_EQ(projected.get<"count">(), 5U);
    EXPECT_FALSE(projected.is_present<"count">());
    EXPECT_FALSE(projected.has_value<"note">());
}

TEST(RuviaHttpModel, uniform_accessors_and_read_only_patch_contract) {
    uniform_accessor_model m;
    static_assert(std::same_as<decltype(m.get<"id">()), const std::int64_t&>);
    static_assert(std::same_as<decltype(m.get<"note">()), const std::string&>);
    static_assert(std::same_as<decltype(m.get<"count">()), const std::uint32_t&>);
    static_assert(std::same_as<decltype(m.try_get<"id">()), const std::int64_t*>);
    static_assert(std::same_as<decltype(m.try_get<"note">()), const std::string*>);
    static_assert(std::same_as<decltype(m.try_get<"count">()), const std::uint32_t*>);
    static_assert(std::same_as<decltype(std::move(m).take<"note">()), std::string>);
    static_assert(std::same_as<decltype(std::move(m).try_take<"note">()), std::optional<std::string>>);

    EXPECT_EQ(m.try_get<"id">(), nullptr);
    EXPECT_EQ(m.try_get<"note">(), nullptr);
    EXPECT_THROW((void)m.get<"id">(), std::logic_error);
    EXPECT_THROW((void)m.get<"note">(), std::logic_error);
    EXPECT_EQ(m.get_or<"note">(std::string("none")), "none");
    EXPECT_FALSE(std::move(m).try_take<"note">().has_value());

    m.set<"id">(10).set<"note">(nullptr).set<"count">(7U);
    EXPECT_EQ(m.try_get<"note">(), nullptr);
    EXPECT_THROW((void)m.get<"note">(), std::logic_error);
    EXPECT_THROW((void)std::move(m).take<"note">(), std::logic_error);

    uniform_accessor_patch patch;
    patch.set<"id">(999).set<"note">("updated").set<"count">(42U);
    ruvia::apply_patch(m, patch);
    // RUVIA_READ_ONLY protects `id` from patch overwrite without needing DB headers.
    EXPECT_EQ(m.get<"id">(), 10);
    EXPECT_EQ(m.get<"note">(), "updated");
    EXPECT_EQ(m.get<"count">(), 42U);
    EXPECT_EQ(std::move(m).try_take<"note">(), std::optional<std::string>("updated"));
    EXPECT_FALSE(m.has_value<"note">());
}

TEST(RuviaHttpModel, tagged_variant_roundtrip_declared_empty_keys_self_move_and_nested_errors) {
    const auto card = ruvia::parse_json<payment_method>(R"({"amount":2500,"kind":"card","last4":"4242"})").value();
    EXPECT_TRUE(card.is<card_payment>());
    EXPECT_EQ(card.tag(), "card");
    EXPECT_EQ(card.get<card_payment>().get<"amount">(), 2500);
    EXPECT_EQ(ruvia::to_json(card), R"({"kind":"card","last4":"4242","amount":2500})");
    const auto unknown_tag = ruvia::parse_json<payment_method>(R"({"kind":"crypto"})");
    ASSERT_FALSE(unknown_tag.has_value());
    EXPECT_EQ(unknown_tag.error().issues()[0].code(), "one_of");

    // Self-move into active variant alternative preserves owned storage.
    variant_alpha initial{};
    initial.set<"text">(std::string("self-owned-payload-exceeding-sso-buffer"));
    empty_key_variant tagged(std::move(initial));
    tagged.emplace<variant_alpha>(std::move(*tagged.get_if<variant_alpha>()));
    EXPECT_EQ(tagged.get_if<variant_alpha>()->get<"text">(), "self-owned-payload-exceeding-sso-buffer");

    // Declared discriminator key + UTF-8 tag + null vs missing default + empty key.
    std::string source = R"({"kind":"note\uD83D\uDE00","title":"会议记录","limit":null})";
    auto owned_parsed = ruvia::parse_json<named_tag_variant>(source, {.limits_ = {.reject_unknown_fields_ = true}}).value();
    const auto& entry = owned_parsed.get<named_tag_entry>();
    EXPECT_EQ(entry.get<"record_kind">(), "note😀");
    EXPECT_TRUE(entry.is_present<"limit">() && entry.is_null<"limit">());
    auto owned = owned_parsed.clone();
    source.replace(source.find("会议记录"), std::string_view("会议记录").size(), "会议纪要");
    EXPECT_EQ(owned.get<named_tag_entry>().get<"title">(), "会议记录");
    const auto json = ruvia::to_json(owned);
    EXPECT_EQ(json, R"({"kind":"note😀","limit":null,"title":"会议记录"})");
    EXPECT_EQ(ruvia::parse_json<named_tag_variant>(json).value(), owned);
    EXPECT_EQ(ruvia::mutable_json(owned).to_json_string(), json);
    owned.get<named_tag_entry>().set<"record_kind">("wrong");
    EXPECT_THROW((void)ruvia::to_json(owned), std::invalid_argument);
    EXPECT_THROW((void)ruvia::mutable_json(owned), std::invalid_argument);
    EXPECT_THROW((void)ruvia::json_value::from(owned), std::invalid_argument);

    const auto defaulted_var = ruvia::parse_json<named_tag_variant>(R"({"kind":"note😀"})").value();
    const auto& defaulted = defaulted_var.get<named_tag_entry>();
    EXPECT_FALSE(defaulted.is_present<"limit">());
    EXPECT_EQ(defaulted.get<"limit">(), 7);
    EXPECT_FALSE(defaulted.has_value<"title">());

    constexpr std::string_view empty_key_json = R"({"":"alpha","text":"note"})";
    EXPECT_EQ(ruvia::to_json(ruvia::parse_json<empty_key_variant>(empty_key_json, {.limits_ = {.reject_unknown_fields_ = true}}).value()), empty_key_json);

    // Nested issues & strict unknown fields.
    const auto bad_nested = ruvia::parse_json<nested_parent>(R"({"children":[{"age":21},{"age":12}],"by_key":{"teen":{"age":15}}})");
    ASSERT_FALSE(bad_nested.has_value());
    ASSERT_EQ(bad_nested.error().issues().size(), 2U);
    EXPECT_EQ(bad_nested.error().issues()[0].field(), "children[1].age");
    EXPECT_EQ(bad_nested.error().issues()[1].field(), "by_key.teen.age");

    const auto unknown_res = ruvia::parse_json<range_filter_model>(R"({"extra_a":[1,2,{"deep":true}],"min_val":1,"extra_b":"skip","max_val":5})", {.limits_ = {.reject_unknown_fields_ = true}});
    ASSERT_FALSE(unknown_res.has_value());
    ASSERT_EQ(unknown_res.error().issues().size(), 2U);
    EXPECT_EQ(unknown_res.error().issues()[0].field(), "extra_a");
    EXPECT_EQ(unknown_res.error().issues()[1].field(), "extra_b");
}

TEST(RuviaHttpModel, tagged_variant_invalid_discriminators_and_monotonic_scan_budget) {
    initial_rank_reads = 0;
    for (const auto& [source, code] : {std::pair{"{}", "required"}, std::pair{R"({"kind":"ranked","kind":"ranked"})", "duplicate"}, std::pair{R"({"kind":42})", "invalid_type"}, std::pair{R"({"kind":"other"})", "one_of"}}) {
        const auto result = ruvia::parse_json<ranked_variant>(source);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code(), ruvia::model_parse_error::code_type::invalid_format);
        ASSERT_EQ(result.error().issues().size(), 1U);
        EXPECT_EQ(result.error().issues()[0].field(), "kind");
        EXPECT_EQ(result.error().issues()[0].code(), code);
    }
    const auto nested = ruvia::parse_json<ranked_list>(R"({"items":[{"kind":"other"},{"kind":42}],"total":"invalid"})");
    ASSERT_FALSE(nested.has_value());
    ASSERT_EQ(nested.error().issues().size(), 3U);
    EXPECT_EQ(nested.error().issues()[0].field(), "items[0].kind");
    EXPECT_EQ(nested.error().issues()[1].field(), "items[1].kind");
    EXPECT_EQ(nested.error().issues()[2].field(), "total");
    EXPECT_EQ(initial_rank_reads, 0);

    // Nested single-pass tagged_variant and monotonic max_scanned_tokens_.
    auto build_nested = [](int depth, bool disc_first) {
        std::string out = disc_first ? R"({"kind":"leaf","value":7})" : R"({"value":7,"kind":"leaf"})";
        for (int level = 0; level < depth; ++level) {
            out = disc_first ? (R"({"kind":"branch","label":"L)" + std::to_string(level) + R"(","children":[{"payload":)" + out + "}]}")
                             : (R"({"label":"L)" + std::to_string(level) + R"(","children":[{"payload":)" + out + R"(}],"kind":"branch"})");
        }
        return out;
    };
    const auto first_wire = build_nested(16, true);
    const auto last_wire = build_nested(16, false);
    EXPECT_EQ(ruvia::parse_json<nested_tag_variant>(first_wire).value(), ruvia::parse_json<nested_tag_variant>(last_wire).value());
    EXPECT_FALSE(ruvia::parse_json<nested_tag_variant>(last_wire, {.limits_ = {.max_scanned_tokens_ = 64}}).has_value());
    EXPECT_FALSE(ruvia::parse_json<nested_tag_variant>(first_wire, {.limits_ = {.max_scanned_tokens_ = 16}}).has_value());
}

TEST(RuviaHttpModel, json_document_ownership_and_representation_limit_agreement) {
    const std::string token = R"({"count":18446744073709551615,"title":"\uD83D\uDE00"})";
    const std::string input = " \t" + token + " \r\n";
    std::string moved_input = input;
    const auto* const transferred = moved_input.data();
    auto moved = ruvia::parse_json<ruvia::json_object>(std::move(moved_input)).value();
    const auto owned = ruvia::parse_json<ruvia::json_object>(input).value();
    const auto borrowed = ruvia::json_object_view::parse(token).value();
    EXPECT_EQ(ruvia::to_json(moved), token);
    EXPECT_EQ(moved, owned);
    EXPECT_EQ(moved.view(), borrowed.view());
    EXPECT_EQ(moved.view().data(), transferred);
    EXPECT_EQ(borrowed.view().data(), token.data());
    EXPECT_EQ(moved.get<std::uint64_t>("count").take_value(), (std::numeric_limits<std::uint64_t>::max)());
    EXPECT_EQ(moved.get<std::string>("title").take_value(), "😀");
    EXPECT_EQ(std::move(moved).take_string(), token);
    EXPECT_EQ(moved.view(), "{}");
    EXPECT_EQ(ruvia::to_json(ruvia::parse_json<ruvia::json_value>(std::string(" \t-0.0e1\n")).value()), "-0.0e1");

    const auto check_limit = []<typename token_type>(std::string_view wire) {
        std::size_t low = 1, high = 4096;
        while (low < high) {
            const auto mid = low + (high - low) / 2;
            if (ruvia::parse_json<token_type>(std::string(wire), {.limits_ = {.max_representation_bytes_ = mid}})) {
                high = mid;
            } else {
                low = mid + 1;
            }
        }
        const ruvia::json_parse_options limit{.limits_ = {.max_representation_bytes_ = low}};
        const auto accepted = ruvia::parse_json<token_type>(wire, limit).value();
        EXPECT_EQ(ruvia::parse_json<token_type>(std::string(wire), limit).value(), accepted);
        EXPECT_EQ(token_type::parse(wire, limit).value(), accepted);
        EXPECT_FALSE(ruvia::parse_json<token_type>(wire, {.limits_ = {.max_representation_bytes_ = low - 1}}));
        EXPECT_FALSE(token_type::parse(wire, {.limits_ = {.max_representation_bytes_ = low - 1}}));
    };
    check_limit.template operator()<ruvia::json_value>(" \t[1,[true,2],{}] \n");
    check_limit.template operator()<ruvia::json_object>(R"( {"id":1,"\u0062":[false]} )");
}

TEST(RuviaHttpModel, map_indexed_operations_erase_transitions_and_zero_quota_guards) {
    auto str_map = ruvia::parse_json<ruvia::model_map<std::string>>(R"({"alpha":"one","beta":"two","gamma":"three"})").value();
    EXPECT_TRUE(str_map.erase("beta"));
    EXPECT_FALSE(str_map.erase("beta"));
    EXPECT_EQ(str_map.size(), 2U);
    EXPECT_EQ(*str_map.find("alpha"), "one");
    EXPECT_EQ(*str_map.find("gamma"), "three");

    std::string body = "{";
    for (int i = 0; i < 150; ++i) {
        if (i != 0) {
            body.push_back(',');
        }
        body.append("\"key_").append(std::to_string(i)).append("\":").append(std::to_string(i * 3));
    }
    body.push_back('}');
    auto values = ruvia::parse_json<ruvia::model_map<std::int32_t>>(body).value();
    EXPECT_EQ(values.size(), 150U);

    ruvia::model_map<std::int32_t> reversed;
    for (int i = 149; i >= 0; --i) {
        const std::string key = "key_" + std::to_string(i);
        EXPECT_EQ(*values.find(key), i * 3);
        reversed.insert_or_assign(key, i * 3);
    }
    EXPECT_EQ(values, reversed);
    EXPECT_FALSE(ruvia::parse_json<ruvia::model_map<std::int32_t>>(body.substr(0, body.size() - 1) + R"(,"key_42":999})").has_value());

    for (int i = 0; i < 144; ++i) {
        EXPECT_TRUE(values.erase("key_" + std::to_string(i)));
    }
    EXPECT_EQ(values.size(), 6U);
    EXPECT_EQ(values.at("key_149"), 149 * 3);
    for (int i = 0; i < 20; ++i) {
        values.insert_or_assign("readded_" + std::to_string(i), i);
    }
    EXPECT_EQ(values.size(), 26U);
    EXPECT_EQ(values.at("readded_19"), 19);

    // Zero quotas throw std::invalid_argument across every parse/from_json entry point.
    using ruvia::form_parse_options;
    using ruvia::json_parse_options;
    using ruvia::model_parse_limits;
    constexpr std::string_view json = R"({"title":"ok"})";
    const auto obj_tok = ruvia::json_object::parse(json).value();
    const auto val_tok = ruvia::json_value::parse(json).value();
    for (const auto& lim : {model_parse_limits{.max_array_elements_ = 0}, model_parse_limits{.max_representation_bytes_ = 0}, model_parse_limits{.max_scanned_tokens_ = 0}}) {
        const json_parse_options bad_json{.limits_ = lim};
        const form_parse_options bad_form{.limits_ = lim};
        EXPECT_THROW((void)ruvia::parse_json<form_security_model>(json, bad_json), std::invalid_argument);
        EXPECT_THROW((void)ruvia::parse_form<form_security_model>("title=ok", bad_form), std::invalid_argument);
        EXPECT_THROW((void)ruvia::from_json<form_security_model>(obj_tok, bad_json), std::invalid_argument);
        EXPECT_THROW((void)ruvia::from_json<form_security_model>(val_tok, bad_json), std::invalid_argument);
        EXPECT_THROW((void)ruvia::json_value::parse("[1]", bad_json), std::invalid_argument);
        EXPECT_THROW((void)ruvia::json_object::parse(json, bad_json), std::invalid_argument);
    }
}

TEST(RuviaHttpModel, parse_form_arrays_unknown_fields_duplicates_and_utf8_rejection) {
    const auto form = ruvia::parse_form<form_array_model>("id=10&tag=alpha&id=20&tag=beta&id=30").value();
    ASSERT_EQ(form.get<"id">().size(), 3U);
    EXPECT_EQ(form.get<"id">()[2], 30);
    EXPECT_EQ(form.get<"tag">()[1], "beta");

    const auto wrong_item = ruvia::parse_form<form_array_model>("id=10&id=invalid");
    ASSERT_FALSE(wrong_item.has_value());
    EXPECT_EQ(wrong_item.error().issues()[0].field(), "id[1]");
    EXPECT_EQ(wrong_item.error().issues()[0].code(), "invalid_type");

    const auto perm = ruvia::parse_form<form_security_model>("title=hello&extra_1=foo&extra%5F2=bar").value();
    EXPECT_EQ(perm.get<"title">(), "hello");
    const auto rejected = ruvia::parse_form<form_security_model>("extra_1=foo&title=hello&extra%5F2=bar", {.limits_ = {.reject_unknown_fields_ = true}});
    ASSERT_FALSE(rejected.has_value());
    ASSERT_EQ(rejected.error().issues().size(), 2U);
    EXPECT_EQ(rejected.error().issues()[0].field(), "extra_1");
    EXPECT_EQ(rejected.error().issues()[1].field(), "extra_2");

    using namespace std::string_view_literals;
    for (const auto& [body, field] : {
             std::pair{"title=hello%00world"sv, "title"}, std::pair{"title=ab\0cd"sv, "title"},
             std::pair{"title=%FF"sv, "title"}, std::pair{"title=%E4%BD"sv, "title"},
             std::pair{"title=%ED%A0%80"sv, "title"}, std::pair{"title=ok\xFF"sv, "title"},
             std::pair{"title=valid&a=first&a=bad%00nul"sv, "a[1]"}, std::pair{"title=valid&a=first&a=%C0%AF"sv, "a[1]"}
         }) {
        SCOPED_TRACE(body);
        const auto res = ruvia::parse_form<form_security_model>(body);
        ASSERT_FALSE(res.has_value());
        ASSERT_EQ(res.error().issues().size(), 1U);
        EXPECT_EQ(res.error().issues()[0].field(), field);
        EXPECT_EQ(res.error().issues()[0].code(), "invalid_type");
    }

    const auto mixed = ruvia::parse_form<form_security_model>("title=%00&title=ok&a=first&a=%FF&a=last");
    ASSERT_FALSE(mixed.has_value());
    ASSERT_EQ(mixed.error().issues().size(), 2U);
    for (const auto& [field, code] : {std::pair{"title", "duplicate"}, std::pair{"a[1]", "invalid_type"}}) {
        EXPECT_TRUE(std::ranges::any_of(mixed.error().issues(), [&](const auto& issue) {
            return issue.field() == field && issue.code() == code;
        })) << field;
    }
}

TEST(RuviaHttpModel, parse_form_enforces_element_token_and_decoded_byte_quotas) {
    constexpr std::string_view flood = "title=ok&a=&a=&a=&a=&a=&a=&a=&a=";
    const auto within_limit = ruvia::parse_form<form_security_model>(flood, {.limits_ = {.max_array_elements_ = 8}}).value();
    EXPECT_EQ(within_limit.get<"a">().size(), 8U);
    const auto over_elems = ruvia::parse_form<form_security_model>(flood, {.limits_ = {.max_array_elements_ = 7}});
    ASSERT_FALSE(over_elems.has_value());
    EXPECT_TRUE(over_elems.error().issues().empty());
    EXPECT_FALSE(ruvia::parse_form<form_security_model>(flood, {.limits_ = {.max_scanned_tokens_ = 8}}).has_value());

    const ruvia::form_parse_options opts{.limits_ = {.max_representation_bytes_ = sizeof(form_security_model) + 512}};
    std::string body = "%74itle=" + std::string(127, 'a') + "%E4%BD%A0";
    for (int i = 0; i < 280; ++i) {
        body.append("%41");
    }
    body.append("%%2B+%Q0%");
    const auto decoded_form = ruvia::parse_form<form_security_model>(body, opts).value();
    EXPECT_EQ(decoded_form.get<"title">(), std::string(127, 'a') + "\xE4\xBD\xA0" + std::string(280, 'A') + "%+ %Q0%");
    EXPECT_FALSE(ruvia::parse_form<form_security_model>("title=%41" + std::string(700, '%'), opts).has_value());

    const std::string plus_val = "+" + std::string(700, 'a');
    const ruvia::form_parse_options tight{.limits_ = {.max_representation_bytes_ = sizeof(form_security_model) + 300}};
    for (const auto& req : {"title=" + plus_val, "title=ok&" + plus_val + "=1"}) {
        EXPECT_FALSE(ruvia::parse_form<form_security_model>(req, tight).has_value()) << req;
    }
    EXPECT_FALSE(ruvia::parse_form<enabled_flags_model>("flags=" + plus_val, {.limits_ = {.max_representation_bytes_ = sizeof(enabled_flags_model) + 300}}).has_value());
}
