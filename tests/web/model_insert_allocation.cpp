#include <cstddef>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/json_codec.h"
#include "ruvia/log.h"
#include "ruvia/model_containers.h"

namespace {
thread_local std::optional<std::size_t> fail_after;
}  // namespace

extern "C" void* __real__Znwm(std::size_t);
extern "C" void* __wrap__Znwm(std::size_t bytes) {
    if (fail_after) {
        if (*fail_after == 0) {
            fail_after.reset();
            throw std::bad_alloc();
        }
        --*fail_after;
    }
    return __real__Znwm(bytes);
}

namespace {

// Recreate the container for each failure: a failed insert may have grown its index.
template <typename create_type, typename append_type, typename verify_type>
void check_retry(create_type create, append_type append, verify_type verify, std::size_t added = 1) {
    for (std::size_t index = 0;; ++index) {
        auto values = create();
        const auto original_size = values.size();
        bool failed = false;
        fail_after = index;
        try {
            append(values);
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        fail_after.reset();
        if (failed) {
            ASSERT_EQ(values.size(), original_size);
            ASSERT_TRUE(verify(values, false));
            append(values);
        }
        ASSERT_EQ(values.size(), original_size + added);
        EXPECT_TRUE(verify(values, true));
        if (!failed) {
            EXPECT_GT(index, 0U);
            return;
        }
    }
}

TEST(Ruvia, logger_copy_propagates_allocation_failure_and_preserves_source) {
    const std::string category(128, 'x');
    const ruvia::logger source({.category_ = category});
    std::optional<ruvia::logger> copy;
    bool failed = false;
    fail_after = 0;
    try {
        copy.emplace(source);
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    fail_after.reset();
    EXPECT_TRUE(failed);
    EXPECT_EQ(source.category(), category);
    copy.emplace(source);
    EXPECT_EQ(copy->category(), category);
}

TEST(Ruvia, json_text_allocation_failure_restores_the_prefix_for_retry) {
    const std::string text(120, '\t');
    std::string escaped;
    for (std::size_t i = 0; i < text.size(); ++i) {
        escaped += "\\t";
    }
    const auto check = [](auto append, const std::string& expected) {
        constexpr std::string_view prefix = "prefix";
        const auto create = [prefix] {
            return std::string(prefix);
        };
        const auto verify = [&](const std::string& output, bool inserted) {
            return inserted ? output == expected : output == prefix;
        };
        check_retry(create, append, verify, expected.size() - prefix.size());
    };
    check([&](std::string& output) {
        ruvia::append_json_string(output, text);
    }, "prefix\"" + escaped + "\"");
    check([&](std::string& output) {
        (void)ruvia::append_json_member_key(output, text);
    }, "prefix,\"" + escaped + "\":");
}

TEST(Ruvia, model_array_failed_append_preserves_the_source_element_for_retry) {
    const std::string text(96, 'x');
    const auto check = [&]<typename sequence_type>() {
        check_retry(
            [&] {
            sequence_type values;
            values.emplace_back(text);
            return values;
        },
            [](auto& values) {
            values.push_back(std::move(values.front()));
        },
            [&](const auto& values, bool) {
            return values.back().view() == text;
        });
    };
    check.template operator()<ruvia::model_array<ruvia::model_string>>();
    check.template operator()<ruvia::model_boxed_array<ruvia::model_string>>();
}

TEST(Ruvia, model_map_failed_insert_preserves_the_source_and_lookup_for_retry) {
    const std::string text(96, 'x');
    check_retry(
        [&] {
        ruvia::model_map<ruvia::model_string> values;
        for (int i = 0; i < 8; ++i) {
            values.insert_or_assign(std::to_string(i), text);
        }
        return values;
    },
        [](auto& values) {
        values.insert_or_assign("new", std::move(values.at("0")));
    },
        [&](const auto& values, bool inserted) {
        return values.contains("new") == inserted && values.at(inserted ? "new" : "0").view() == text;
    });
}

}  // namespace
