#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/context_response.h"
#include "ruvia/db_installer.h"
#include "ruvia/db_repository.h"
#include "ruvia/model_json.h"
#include "ruvia/test_app.h"
#include "website/controller.h"
#include "website/entity.h"
#include "website/model.h"

namespace {
using namespace ruvia;

TEST(Ruvia, website_header_and_json_binding_validate_before_controller) {
    test_app app;
    app.controller<website::controller>();
    auto request = test_request::post("/websites");
    const auto missing = app.dispatch(request.json(R"({"name":"","port":0})"));
    ASSERT_EQ(missing.status(), http_status::bad_request);
    EXPECT_NE(missing.body().find("X-Request-ID"), std::string_view::npos);
    EXPECT_EQ(missing.body().find("too_small"), std::string_view::npos);

    request.set_header("x-request-id", "req-1");
    const auto incomplete = app.dispatch(request.json(R"({"name":"Ruvia"})"));
    ASSERT_EQ(incomplete.status(), http_status::bad_request);
    EXPECT_NE(incomplete.body().find("port"), std::string_view::npos);
    EXPECT_NE(incomplete.body().find("required"), std::string_view::npos);
    const auto rejected = app.dispatch(request.json(R"({"name":"","port":0})"));
    ASSERT_EQ(rejected.status(), http_status::bad_request);
    EXPECT_NE(rejected.body().find("empty"), std::string_view::npos);
    EXPECT_NE(rejected.body().find("too_small"), std::string_view::npos);
    EXPECT_NE(rejected.body().find("网站名称不能为空"), std::string_view::npos);
    EXPECT_NE(rejected.body().find("端口必须在1至65535之间"), std::string_view::npos);

    website::create_input m;
    m.set<"name">("Ruvia").set<"port">(8080);
    EXPECT_TRUE(validate_model(m).ok());
    m.set<"name">(std::string(129, 'a'));
    const auto too_long = validate_model(m);
    ASSERT_EQ(too_long.issues().size(), 1U);
    EXPECT_EQ(too_long.issues().front().message(), "网站名称不能超过128个字符");
    m.set<"name">("Ruvia");
    m.set<"description">(std::string(1025, 'x')).set<"port">(65536);
    const auto result = validate_model(m);
    ASSERT_EQ(result.issues().size(), 2U);
    EXPECT_EQ(result.issues()[0].field(), "port");
    EXPECT_EQ(result.issues()[1].field(), "description");
    EXPECT_EQ(result.issues()[1].message(), "描述不能超过1024个字符");
    const auto invalid = app.dispatch(request.json(to_json(m)));
    EXPECT_EQ(invalid.status(), http_status::bad_request);
    for (const auto& issue : result.issues()) {
        EXPECT_NE(invalid.body().find(issue.field()), std::string_view::npos);
        EXPECT_NE(invalid.body().find(issue.code()), std::string_view::npos);
        EXPECT_NE(invalid.body().find(issue.message()), std::string_view::npos);
    }
}

TEST(Ruvia, website_live_insert_and_primary_key_conflict) {
    bool ran = false;
    for (const auto driver : test::database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "RUVIA_PG_PREPARED_PORT" : "RUVIA_MARIA_PREPARED_PORT", driver);
        if (!config) {
            continue;
        }
        ran = true;
        SCOPED_TRACE(static_cast<int>(driver));
        test_app app;
        class setup_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.post("/setup", &setup_controller::setup);
                r.get("/stored/:name", &setup_controller::stored);
            }

        private:
            task<http_response> setup(buffered_context& c) {
                (void)co_await db(c).execute("CREATE TEMPORARY TABLE websites (name VARCHAR(128) PRIMARY KEY, port INTEGER NOT NULL, description VARCHAR(1024))");
                co_return response::text("ready");
            }

            task<http_response> stored(buffered_context& c) {
                auto repo = db(c).repository<website::site>();
                auto record = co_await repo.find_by_id(c.request().param("name").value());
                if (!record) {
                    co_return response::error(http_status::not_found);
                }
                co_return response::json(*record);
            }
        };
        app.install(use_db(*config)).controller<website::controller>().controller<setup_controller>();
        ASSERT_EQ(app.dispatch(test_request::post("/setup")).status(), http_status::ok);
        auto request = test_request::post("/websites");
        request.set_header("X-Request-ID", "req-1");
        EXPECT_EQ(app.dispatch(request.json(R"({"name":"Ruvia","port":0})")).status(), http_status::bad_request);
        EXPECT_EQ(app.dispatch(test_request::get("/stored/Ruvia")).status(), http_status::not_found);
        const auto created = app.dispatch(request.json(R"({"name":"Ruvia","port":8080})"));
        ASSERT_EQ(created.status(), http_status::created) << created.body();
        EXPECT_EQ(created.body(), R"({"name":"Ruvia","port":8080})");
        const auto duplicate = app.dispatch(request.json(R"({"name":"Ruvia","port":1})"));
        EXPECT_EQ(duplicate.status(), http_status::conflict);
        EXPECT_NE(duplicate.body().find("网站名称已存在"), std::string_view::npos);
        const auto stored = app.dispatch(test_request::get("/stored/Ruvia"));
        EXPECT_EQ(stored.body(), R"({"name":"Ruvia","port":8080,"description":null})");
        EXPECT_EQ(app.dispatch(request.json(R"({"name":"docs","port":65535,"description":"官方网站"})")).status(), http_status::created);
        const auto docs = app.dispatch(test_request::get("/stored/docs"));
        EXPECT_EQ(docs.body(), R"({"name":"docs","port":65535,"description":"官方网站"})");
    }
    if (!ran) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT or RUVIA_MARIA_PREPARED_PORT";
    }
}

}  // namespace
