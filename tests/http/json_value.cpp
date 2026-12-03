#include "ruvia/json_value.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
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
    EXPECT_EQ(ruvia::to_json(*nested), "{\"ok\":true}");

    const auto scalar = ruvia::json_value::parse("125").take_value();
    const auto num = scalar.get<std::uint32_t>();
    ASSERT_TRUE(num.has_value());
    EXPECT_EQ(*num, 125U);
}
