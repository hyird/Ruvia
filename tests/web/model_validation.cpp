#include "model_validation.h"

#include <gtest/gtest.h>

namespace model_validation_test {

static void expect_order_errors(const auto& issues) {
    ASSERT_EQ(issues.size(), 3U);
    EXPECT_EQ(issues[0].field(), "groups.west[1].quantity");
    EXPECT_EQ(issues[0].message(), "minimum ten");
    EXPECT_EQ(issues[1].field(), "groups.west[1].quantity");
    EXPECT_EQ(issues[1].message(), "sold in pairs");
    EXPECT_EQ(issues[2].field(), "groups.west[2].quantity");
    EXPECT_EQ(issues[2].message(), "sold in pairs");
}

TEST(Ruvia, manual_validation_calls_separately_defined_rules_inside_map_of_arrays) {
    batch input;
    auto& orders = input.ensure<"groups">().insert_or_assign("west");
    const auto append = [&](bool wholesale, std::int32_t quantity) {
        auto& item = orders.emplace_back();
        item.set<"wholesale">(wholesale);
        item.set<"quantity">(quantity);
    };
    append(false, 3);
    append(true, 3);
    append(true, 11);
    const auto checks = ruvia::validate_model(input);
    expect_order_errors(checks.issues());
}

TEST(Ruvia, automatic_validation_calls_separately_defined_rules_inside_map_of_arrays) {
    const auto parsed = ruvia::parse_json<batch>(R"({"groups":{"west":[
        {"wholesale":false,"quantity":3},
        {"wholesale":true,"quantity":3},
        {"wholesale":true,"quantity":11}
    ]}})");
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code(), ruvia::model_parse_error::code_type::validation_failed);
    expect_order_errors(parsed.error().issues());
    EXPECT_TRUE(ruvia::parse_json<batch>(R"({"groups":{"west":[{"wholesale":true,"quantity":10}]}})").has_value());
}

}  // namespace model_validation_test
