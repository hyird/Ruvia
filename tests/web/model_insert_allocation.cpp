#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/context.h"
#include "ruvia/json_builder.h"
#include "ruvia/json_codec.h"
#include "ruvia/model_containers.h"
#include "ruvia/routes.h"
#include "ruvia/session.h"
#include "ruvia/static_root.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_capability.h"
#include "worker_task_fixture.h"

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

class session_allocation_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/session", &session_allocation_controller::write);
    }

private:
    ruvia::task<ruvia::http_response> write(ruvia::buffered_context& c) {
        auto& session = ruvia::session(c);
        std::string payload(64, 'x');
        fail_after = 0;
        try {
            session.set_raw_payload(std::move(payload));
        } catch (const std::bad_alloc&) {
            EXPECT_TRUE(session.id().empty());
            EXPECT_TRUE(session.empty());
            EXPECT_TRUE(session.payload().empty());
            co_return ruvia::response::text("rolled back");
        }
        fail_after.reset();
        co_return ruvia::response::text("unexpected write");
    }
};

TEST(Ruvia, capability_alias_assignment_retains_the_previous_index_on_allocation_failure) {
    const std::string alias(96, 'z');
    const ruvia::named_capability_index replacement{"api", alias};
    ruvia::named_capability_index index{"cache", "default"};
    bool failed = false;
    fail_after = 0;
    try {
        index = replacement;
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    fail_after.reset();
    ASSERT_TRUE(failed);
    EXPECT_EQ(index.find("cache"), 0U);
    EXPECT_EQ(index.find(), 1U);
    EXPECT_FALSE(index.find("api"));
    index = replacement;
    EXPECT_FALSE(index.find());
    EXPECT_EQ(index.find(alias), 1U);
}

TEST(Ruvia, session_failed_first_write_keeps_anonymous_payload_empty) {
    ruvia::test_app app;
    app.controller<session_allocation_controller>().use(ruvia::session_middleware(ruvia::session_store_resolver([](ruvia::context&) -> std::shared_ptr<ruvia::session_store> {
        ADD_FAILURE() << "a failed write must not access the store";
        return {};
    })));
    const auto response = app.dispatch(ruvia::test_request::get("/session"));
    EXPECT_EQ(response.body(), "rolled back");
    EXPECT_FALSE(response.header("Set-Cookie"));
}

TEST(Ruvia, document_root_refresh_propagates_allocation_failure_and_retains_snapshot) {
    const ruvia::test::scoped_temp_directory dir("ruvia-root-allocation");
    ruvia::static_root_publisher publisher({.root_ = dir.path()});
    const auto original = publisher.snapshot();
    bool failed = false;
    fail_after = 0;
    try {
        (void)publisher.refresh_now();
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    fail_after.reset();
    EXPECT_TRUE(failed);
    EXPECT_EQ(publisher.refresh_failures(), 1U);
    EXPECT_EQ(publisher.snapshot(), original);
    EXPECT_FALSE(publisher.refresh_now());
    EXPECT_EQ(publisher.refresh_failures(), 1U);
}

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
            return values.back() == text;
        });
    };
    check.template operator()<ruvia::model_array<std::string>>();
    check.template operator()<ruvia::model_boxed_array<std::string>>();
}

TEST(Ruvia, model_nullable_array_failed_resize_preserves_aliased_fill_for_retry) {
    const std::string text(96, 'x');
    check_retry(
        [&] {
        ruvia::model_array<std::optional<std::string>> values;
        values.emplace_back();
        values.emplace_back(text);
        return values;
    },
        [](auto& values) {
        values.resize(4, std::move(*values.back()));
    },
        [&](const auto& values, bool inserted) {
        return !values.front() && (inserted ? values[2] == text && values[3] == text : values.back() == text);
    },
        2);
}

TEST(Ruvia, mutable_json_failed_insert_preserves_the_source_object_for_retry) {
    check_retry(
        [] {
        ruvia::mutable_json::object_type members;
        members.insert_or_assign("source", ruvia::mutable_json::object().set("id", 42));
        return members;
    },
        [](auto& members) {
        members.insert_or_assign("target", std::move(members.at("source").as_object()));
    },
        [](const auto& members, bool inserted) {
        return members.contains("target") == inserted && members.at(inserted ? "target" : "source").to_json_string() == R"({"id":42})";
    });
}

TEST(Ruvia, model_map_failed_insert_preserves_the_source_and_lookup_for_retry) {
    const std::string text(96, 'x');
    check_retry(
        [&] {
        ruvia::model_map<std::string> values;
        for (int i = 0; i < 8; ++i) {
            values.insert_or_assign(std::to_string(i), text);
        }
        return values;
    },
        [](auto& values) {
        values.insert_or_assign("new", std::move(values.at("0")));
    },
        [&](const auto& values, bool inserted) {
        return values.contains("new") == inserted && values.at(inserted ? "new" : "0") == text;
    });
}

}  // namespace
