
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <asio/read.hpp>
#include <asio/ssl.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/middleware.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/server_connection.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"

namespace {

template <typename fn_type>
bool throws_invalid(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::invalid_argument&) {
        return true;
    }
}

}  // namespace

// Client TLS identities accept either file paths or in-memory PEM, never both at once.
TEST(Ruvia, client_tls_rejects_mixed_file_and_pem_identity) {
    EXPECT_TRUE(throws_invalid([] {
        ruvia::app().register_http_client({.alias_ = "tls-pem-identity", .base_url_ = "https://example.com", .tls_ = {.identity_ = ruvia::tls_identity_config{.certificate_chain_file_ = "client.pem", .private_key_file_ = "client.key", .certificate_chain_pem_ = "pem", .private_key_pem_ = "pem"}}});
    }));
}

TEST(Ruvia, app_workers_rejects_invalid_queue_capacity_at_configuration) {
    constexpr auto overflow = (std::numeric_limits<std::size_t>::max)() / 2 + 1;
    EXPECT_THROW(ruvia::app().set_workers({.worker_queue_capacity_ = 0}), std::invalid_argument);
    EXPECT_THROW(ruvia::app().set_workers({.worker_queue_capacity_ = overflow}), std::invalid_argument);
}

TEST(Ruvia, app_blocking_pool_rejects_overflow_at_configuration) {
    constexpr auto maximum = (std::numeric_limits<std::size_t>::max)();
    EXPECT_THROW(ruvia::app().set_blocking_pool({.thread_count_ = maximum / 64 + 1}), std::invalid_argument);
    EXPECT_THROW(ruvia::app().set_blocking_pool({.thread_count_ = 1, .queue_capacity_ = maximum}), std::invalid_argument);
}

TEST(Ruvia, app_document_root_rejects_invalid_static_options_at_configuration) {
    ruvia::static_root_publisher_config config;
    config.root_ = "public";
    config.static_options_.cache_control_ = " private";

    EXPECT_TRUE(throws_invalid([&config] {
        ruvia::app().set_static_root(std::move(config));
    }));
}

TEST(Ruvia, app_document_root_rejects_embedded_null_before_startup) {
    using namespace std::string_literals;
    ruvia::static_root_publisher_config config;
    config.root_ = "public\0other"s;
    EXPECT_THROW(ruvia::app().set_static_root(std::move(config)), std::invalid_argument);
}

TEST(Ruvia, app_document_root_rejects_disabled_refresh) {
    ruvia::static_root_publisher_config disabled_refresh;
    disabled_refresh.root_ = "public";
    disabled_refresh.refresh_interval_ = std::chrono::milliseconds::zero();
    EXPECT_TRUE(throws_invalid([&disabled_refresh] {
        ruvia::app().set_static_root(std::move(disabled_refresh));
    }));
}

TEST(Ruvia, app_compression_rejects_invalid_thresholds_at_configuration) {
    EXPECT_TRUE(throws_invalid([] {
        ruvia::app().set_server_config({.compression_ = ruvia::compression_config{.min_bytes_ = 1024, .sync_bytes_ = 512}});
    }));
    EXPECT_TRUE(throws_invalid([] {
        ruvia::app().set_server_config({.compression_ = ruvia::compression_config{.min_bytes_ = 1024, .sync_bytes_ = 2048, .max_bytes_ = 1024}});
    }));
}

// header_completion_timeout_ is a required deadline: the default bounds it at
// A non-positive header completion timeout is rejected at configuration.
TEST(Ruvia, app_server_rejects_non_positive_header_completion_timeout) {
    using namespace std::chrono_literals;
    EXPECT_FALSE(throws_invalid([] {
        ruvia::app().set_server_config({});
    }));
    EXPECT_TRUE(throws_invalid([] {
        ruvia::app().set_server_config({.header_completion_timeout_ = 0ms});
    }));
    EXPECT_TRUE(throws_invalid([] {
        ruvia::app().set_server_config({.header_completion_timeout_ = -1ms});
    }));
}

TEST(Ruvia, app_server_rejects_non_positive_write_completion_timeout) {
    using namespace std::chrono_literals;
    EXPECT_THROW(ruvia::app().set_server_config({.write_completion_timeout_ = 0ms}), std::invalid_argument);
}

namespace config_validation_retained_tests {

class testing_memory_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/testing-memory")
    RUVIA_ROUTES_BEGIN(testing_memory_controller)
    RUVIA_GET("/owned", owned);
    RUVIA_GET("/throw", throwing);
    RUVIA_GET("/cancel", cancelled);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> owned(ruvia::context&) {
        ruvia::http_response response;
        std::string body(256 * 1024, 'm');
        response.body(std::move(body));
        response.header("X-Owned", std::string(512, 'h'));
        co_return response;
    }

    ruvia::task<ruvia::http_response> throwing(ruvia::context&) {
        ruvia::http_response response;
        std::string body(256 * 1024, 'e');
        response.body(std::move(body));
        throw std::runtime_error("testing memory failure");
        co_return response;
    }

    ruvia::task<ruvia::http_response> cancelled(ruvia::context& c) {
        ruvia::http_response response;
        std::string body(256 * 1024, 'c');
        response.body(std::move(body));
        // Exercise explicit downstream cancellation without a request-level timer.
        ruvia::stop_source stop;
        stop.request_stop();
        const auto result_value = co_await ruvia::sleep_for(c.worker(), std::chrono::hours(1), stop.token());
        if (result_value != ruvia::sleep_status::cancelled) {
            throw std::logic_error("explicit cancellation did not stop the operation");
        }
        co_return response;
    }
};

TEST(Ruvia, testing_facade_retains_owned_response_memory_across_app_lifetime) {
    std::optional<ruvia::dispatch_response> retained;
    {
        ruvia::test_app app;
        app.controllers<testing_memory_controller>();

        retained.emplace(app.dispatch(ruvia::test_request::get("/testing-memory/owned")));
        EXPECT_EQ(retained->body().size(), std::size_t(256 * 1024));
        EXPECT_TRUE(retained->body().front() == 'm');

        const auto cancelled = app.dispatch(ruvia::test_request::get("/testing-memory/cancel"));
        EXPECT_EQ(cancelled.body(), std::string(256 * 1024, 'c'));

        const auto repeated = app.dispatch(ruvia::test_request::get("/testing-memory/owned"));
        EXPECT_EQ(repeated.body().size(), std::size_t(256 * 1024));
        EXPECT_TRUE(retained->body().front() == 'm');

        const auto failed = app.dispatch(ruvia::test_request::get("/testing-memory/throw"));
        EXPECT_TRUE(failed.status() == ruvia::http_status::internal_server_error);
    }
    EXPECT_EQ(retained->body().size(), std::size_t(256 * 1024));
    EXPECT_TRUE(retained->body().front() == 'm');
    EXPECT_EQ(retained->headers().header("x-owned"), std::string(512, 'h'));
}

}  // namespace config_validation_retained_tests

namespace {

std::filesystem::path write_temp_env(const std::filesystem::path& directory, std::string_view name, std::string_view contents) {
    const auto path = directory / name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    return path;
}

}  // namespace

TEST(Ruvia, dotenv_typed_lookup_does_not_hide_invalid_values) {
    const ruvia::test::scoped_temp_directory directory("ruvia_dotenv_typed");
    const auto path = write_temp_env(directory.path(), "ruvia_dotenv_typed.env", "PORT=8080\nBAD_PORT=not-a-port\nENABLED=maybe\nREAL=-1.25e1\nBAD_DOUBLE=nan\nBAD_INF=inf\nBAD_SUFFIX=1.25x\nBAD_RANGE=1e400\n");
    ruvia::env env;
    env.load_dotenv(path);

    EXPECT_TRUE(!env.get<std::uint16_t>("MISSING").has_value());
    EXPECT_EQ(env.get<std::uint16_t>("PORT").value_or(0), std::uint16_t{8080});
    EXPECT_EQ(env.get<float>("REAL"), -12.5F);
    EXPECT_THROW((void)env.get<double>("BAD_SUFFIX"), std::invalid_argument);
    EXPECT_THROW((void)env.get<double>("BAD_RANGE"), std::invalid_argument);
    EXPECT_TRUE(!env.empty());

    bool bad_port_threw = false;
    try {
        (void)env.get<std::uint16_t>("BAD_PORT");
    } catch (const std::invalid_argument& error) {
        bad_port_threw = (std::string_view(error.what()).find("BAD_PORT") != std::string_view::npos);
    }
    EXPECT_TRUE(bad_port_threw);

    bool bad_bool_threw = false;
    try {
        (void)env.get<bool>("ENABLED");
    } catch (const std::invalid_argument& error) {
        bad_bool_threw = (std::string_view(error.what()).find("ENABLED") != std::string_view::npos);
    }
    EXPECT_TRUE(bad_bool_threw);

    bool bad_double_threw = false;
    try {
        (void)env.get<double>("BAD_DOUBLE");
    } catch (const std::invalid_argument& error) {
        bad_double_threw = (std::string_view(error.what()).find("BAD_DOUBLE") != std::string_view::npos);
    }
    EXPECT_TRUE(bad_double_threw);

    bool bad_inf_threw = false;
    try {
        (void)env.get<double>("BAD_INF");
    } catch (const std::invalid_argument& error) {
        bad_inf_threw = (std::string_view(error.what()).find("BAD_INF") != std::string_view::npos);
    }
    EXPECT_TRUE(bad_inf_threw);
}

TEST(Ruvia, dotenv_options_use_explicit_policies) {
    const ruvia::test::scoped_temp_directory directory("ruvia_dotenv_policy");
    const auto first = write_temp_env(directory.path(), "ruvia_dotenv_policy_first.env", "Z_OLD=old\nKEY=first\nB_OLD=kept\n");
    const auto second = write_temp_env(directory.path(), "ruvia_dotenv_policy_second.env", "ZZ_NEW=last\nKEY=second\nNEW=value\nA_NEW=first\n");
    const auto empty = write_temp_env(directory.path(), "empty.env", "# No assignments\n");
    const auto missing = directory.path() / "ruvia_dotenv_policy_missing.env";

    ruvia::env env;
    env.load_dotenv(missing);
    EXPECT_FALSE(env.loaded());
    EXPECT_TRUE(env.empty());
    EXPECT_EQ(env.get("KEY"), std::nullopt);

    env.load_dotenv(empty);
    EXPECT_TRUE(env.loaded());
    EXPECT_TRUE(env.empty());
    EXPECT_EQ(env.get("KEY"), std::nullopt);

    env.load_dotenv(first);
    EXPECT_EQ(env.get("KEY").value_or(""), std::string_view("first"));

    env.load_dotenv(second);
    EXPECT_EQ(env.get("KEY").value_or(""), std::string_view("first"));
    EXPECT_EQ(env.get("NEW").value_or(""), std::string_view("value"));
    EXPECT_EQ(env.get("A_NEW"), "first");
    EXPECT_EQ(env.get("B_OLD"), "kept");
    EXPECT_EQ(env.get("Z_OLD"), "old");
    EXPECT_EQ(env.get("ZZ_NEW"), "last");
    EXPECT_EQ(env.size(), 6U);

    env.load_dotenv(second, {.existing_variables_ = ruvia::dotenv_existing_variable_policy::override});
    EXPECT_EQ(env.get("KEY").value_or(""), std::string_view("second"));
    EXPECT_EQ(env.get("Z_OLD"), "old");
    EXPECT_EQ(env.size(), 6U);

    env.load_dotenv(empty, {.existing_variables_ = ruvia::dotenv_existing_variable_policy::override});
    EXPECT_EQ(env.get("KEY"), "second");
    EXPECT_EQ(env.size(), 6U);

    bool required_missing_threw = false;
    try {
        env.load_dotenv(missing, {.missing_file_ = ruvia::dotenv_missing_file_policy::require});
    } catch (const std::runtime_error&) {
        required_missing_threw = true;
    }
    EXPECT_TRUE(required_missing_threw);

    bool invalid_existing_policy_threw = false;
    try {
        env.load_dotenv(first, {.existing_variables_ = static_cast<ruvia::dotenv_existing_variable_policy>(0xFF)});
    } catch (const std::invalid_argument&) {
        invalid_existing_policy_threw = true;
    }
    EXPECT_TRUE(invalid_existing_policy_threw);

    bool invalid_missing_policy_threw = false;
    try {
        env.load_dotenv(first, {.missing_file_ = static_cast<ruvia::dotenv_missing_file_policy>(0xFF)});
    } catch (const std::invalid_argument&) {
        invalid_missing_policy_threw = true;
    }
    EXPECT_TRUE(invalid_missing_policy_threw);
}

TEST(Ruvia, dotenv_double_quoted_undefined_escapes_keep_backslash) {
    const ruvia::test::scoped_temp_directory directory("ruvia_dotenv_escapes");
    const auto path = write_temp_env(directory.path(), "ruvia_dotenv_escapes.env",
        R"(DOTENV_ESCAPE_DEFINED="a\nb\rc\td\"e\\f"
DOTENV_ESCAPE_UNDEFINED="\q\$x\'y\0 C:\Users"
DOTENV_ESCAPE_TRAILING="end\\"
DOTENV_ESCAPE_SINGLE='\n\q'
)");
    ruvia::env env;
    env.load_dotenv(path);
    EXPECT_EQ(env.get("DOTENV_ESCAPE_DEFINED").value_or(""), std::string_view("a\nb\rc\td\"e\\f"));
    EXPECT_EQ(env.get("DOTENV_ESCAPE_UNDEFINED").value_or(""), std::string_view(R"(\q\$x\'y\0 C:\Users)"));
    EXPECT_EQ(env.get("DOTENV_ESCAPE_TRAILING").value_or(""), std::string_view("end\\"));
    EXPECT_EQ(env.get("DOTENV_ESCAPE_SINGLE").value_or(""), std::string_view(R"(\n\q)"));
}

TEST(Ruvia, dotenv_duplicate_name_in_one_file_is_rejected) {
    const ruvia::test::scoped_temp_directory directory("ruvia_dotenv_duplicate");
    const auto earlier = write_temp_env(directory.path(), "ruvia_dotenv_duplicate_earlier.env", "DOTENV_DUP=earlier\n");
    const auto duplicate = write_temp_env(directory.path(), "ruvia_dotenv_duplicate.env", "DOTENV_DUP_OTHER=kept\nDOTENV_DUP=first\n\n# comment\nexport DOTENV_DUP = second\n");
    const auto utf8_path = [](const std::filesystem::path& path) {
        const auto text = path.u8string();
        return std::string(reinterpret_cast<const char*>(text.data()), text.size());
    };
    ruvia::env env;
    const auto failure = [&env, &duplicate](ruvia::dotenv_options options) {
        try {
            env.load_dotenv(duplicate, options);
        } catch (const std::invalid_argument& error) {
            return std::string(error.what());
        }
        return std::string{};
    };
    const auto expected = "invalid dotenv entry in " + utf8_path(duplicate) + ":5: duplicate variable name";

    // The whole file is rejected before any entry is applied, whichever policy
    // governs names that come from other sources.
    EXPECT_EQ(failure({}), expected);
    EXPECT_TRUE(!env.get("DOTENV_DUP").has_value());
    EXPECT_TRUE(!env.get("DOTENV_DUP_OTHER").has_value());

    env.load_dotenv(earlier);
    EXPECT_EQ(failure({.existing_variables_ = ruvia::dotenv_existing_variable_policy::override}), expected);
    EXPECT_EQ(env.get("DOTENV_DUP").value_or(""), std::string_view("earlier"));
    EXPECT_TRUE(!env.get("DOTENV_DUP_OTHER").has_value());
}

TEST(Ruvia, dotenv_errors_name_non_ascii_paths_in_utf8) {
    const ruvia::test::scoped_temp_directory temporary("ruvia-dotenv");
    const auto directory = temporary.path() / std::filesystem::path(u8"\u914d\u7f6e-\u0442\u0435\u0441\u0442-\U0001F4C1");
    std::filesystem::create_directory(directory);
    const auto missing = directory / "missing.env";
    const auto invalid = directory / "invalid.env";
    {
        std::ofstream out(invalid, std::ios::binary | std::ios::trunc);
        out << "KEY=\"unterminated\n";
    }
    const auto utf8_path = [](const std::filesystem::path& path) {
        const auto text = path.u8string();
        return std::string(reinterpret_cast<const char*>(text.data()), text.size());
    };
    ruvia::env env;
    const auto failure = [&env](const std::filesystem::path& path, ruvia::dotenv_options options) {
        try {
            env.load_dotenv(path, options);
        } catch (const std::exception& error) {
            return std::string(error.what());
        }
        return std::string{};
    };

    EXPECT_EQ(failure(missing, {.missing_file_ = ruvia::dotenv_missing_file_policy::require}), "dotenv file not found: " + utf8_path(missing));
    EXPECT_TRUE(failure(invalid, {}).starts_with("invalid dotenv entry in " + utf8_path(invalid) + ":1: "));
}

TEST(Ruvia, dotenv_preserves_utf8_values_and_escaped_characters) {
    const ruvia::test::scoped_temp_directory directory("ruvia_dotenv_utf8");
    const auto path = write_temp_env(directory.path(), "ruvia_dotenv_utf8_values.env",
        "DOTENV_UTF8_UNQUOTED=\xE4\xB8\xAD\xE6\x96\x87 # comment\n"
        "DOTENV_UTF8_SINGLE='caf\xC3\xA9'\n"
        "DOTENV_UTF8_DOUBLE=\"\xE4\xB8\xAD\\n\xE6\x96\x87\"\n"
        "DOTENV_UTF8_LITERAL_DOUBLE=\"caf\xC3\xA9\"\n"
        "DOTENV_UTF8_UNKNOWN_ESCAPE=\"\\\xC3\xA9\"\n");
    ruvia::env env;
    env.load_dotenv(path);

    EXPECT_EQ(env.get("DOTENV_UTF8_UNQUOTED").value_or(""), "\xE4\xB8\xAD\xE6\x96\x87");
    EXPECT_EQ(env.get("DOTENV_UTF8_SINGLE").value_or(""), "caf\xC3\xA9");
    EXPECT_EQ(env.get("DOTENV_UTF8_DOUBLE").value_or(""), "\xE4\xB8\xAD\n\xE6\x96\x87");
    EXPECT_EQ(env.get("DOTENV_UTF8_LITERAL_DOUBLE").value_or(""), "caf\xC3\xA9");
    EXPECT_EQ(env.get("DOTENV_UTF8_UNKNOWN_ESCAPE").value_or(""), "\\\xC3\xA9");
}

TEST(Ruvia, dotenv_invalid_utf8_rejects_all_entries_without_changing_prior_state) {
    const ruvia::test::scoped_temp_directory directory("ruvia_dotenv_utf8_invalid");
    const auto earlier = write_temp_env(directory.path(), "ruvia_dotenv_utf8_earlier.env", "DOTENV_UTF8_ROLLBACK=original\n");
    ruvia::env env;
    env.load_dotenv(earlier);
    const auto size = env.size();
    const auto loaded = env.loaded();
    constexpr std::string_view invalid_values[] = {
        "caf\xE9",
        "'caf\xE9'",
        "\"caf\xE9\"",
        "\"\\\xE9\"",
    };
    constexpr ruvia::dotenv_existing_variable_policy policies[] = {
        ruvia::dotenv_existing_variable_policy::preserve,
        ruvia::dotenv_existing_variable_policy::override,
    };
    for (const auto value : invalid_values) {
        const auto invalid = write_temp_env(directory.path(), "ruvia_dotenv_utf8_invalid.env", std::string("DOTENV_UTF8_ROLLBACK=changed\nDOTENV_UTF8_PARTIAL=not_committed\nDOTENV_UTF8_INVALID=") + std::string(value) + '\n');
        for (const auto policy : policies) {
            EXPECT_THROW(env.load_dotenv(invalid, {.existing_variables_ = policy}), std::invalid_argument);
            EXPECT_EQ(env.get("DOTENV_UTF8_ROLLBACK").value_or(""), "original");
            EXPECT_FALSE(env.get("DOTENV_UTF8_PARTIAL").has_value());
            EXPECT_FALSE(env.get("DOTENV_UTF8_INVALID").has_value());
            EXPECT_EQ(env.size(), size);
            EXPECT_EQ(env.loaded(), loaded);
        }
    }
}

TEST(Ruvia, dotenv_rejects_embedded_nul_without_applying_any_entry) {
    using namespace std::string_view_literals;
    const ruvia::test::scoped_temp_directory directory("ruvia_dotenv_nul");
    ruvia::env env;
    env.set("DOTENV_NUL_ROLLBACK", "original");
    for (const auto value : {"a\0b"sv, "'a\0b'"sv, "\"a\0b\""sv, "\"a\\\0b\""sv}) {
        const auto path = write_temp_env(directory.path(), "invalid.env", std::string("DOTENV_NUL_ROLLBACK=changed\nDOTENV_NUL_INVALID=") + std::string(value) + '\n');
        EXPECT_THROW(env.load_dotenv(path, {.existing_variables_ = ruvia::dotenv_existing_variable_policy::override}), std::invalid_argument);
        EXPECT_EQ(env.get("DOTENV_NUL_ROLLBACK"), "original"sv);
        EXPECT_FALSE(env.get("DOTENV_NUL_INVALID").has_value());
        EXPECT_THROW((void)ruvia::env::load(path), std::invalid_argument);
    }
}

TEST(Ruvia, independent_dotenv_instances_keep_values_and_policies_isolated) {
    const ruvia::test::scoped_temp_directory directory("ruvia_dotenv_isolation");
    const auto first = write_temp_env(directory.path(), "first.env", "PORT=8080\nMODE=first\n");
    const auto second = write_temp_env(directory.path(), "second.env", "PORT=9090\nENABLED=true\n");
    ruvia::env left;
    ruvia::env right;
    left.load_dotenv(first);
    right.load_dotenv(second);
    EXPECT_EQ(left.get<unsigned>("PORT"), 8080u);
    EXPECT_EQ(right.get<unsigned>("PORT"), 9090u);
    EXPECT_EQ(right.get<bool>("ENABLED"), true);
    EXPECT_FALSE(left.get("ENABLED").has_value());
    EXPECT_FALSE(right.get("MODE").has_value());
    left.load_dotenv(second);
    EXPECT_EQ(left.get<unsigned>("PORT"), 8080u);
    EXPECT_EQ(right.get<unsigned>("PORT"), 9090u);
    EXPECT_EQ(left.get<bool>("ENABLED"), true);
    left.load_dotenv(second, {.existing_variables_ = ruvia::dotenv_existing_variable_policy::override});
    EXPECT_EQ(left.get<unsigned>("PORT"), 9090u);
    EXPECT_EQ(right.get<unsigned>("PORT"), 9090u);
    EXPECT_EQ(left.get("MODE"), "first");
}

// Overlapping dynamic route shapes register and dispatch by the matcher's
// precedence (static before parameter before wildcard, with backtracking), and
// path-scoped middleware follows the request path the router matched rather
// than the route pattern. Public API only.

namespace config_validation_route_shape_tests {

// Stamps a header so a response shows whether this middleware ran at all.
class route_shapes_scope final {
public:
    explicit route_shapes_scope(std::string_view tag) noexcept :
        tag_(tag) {}

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Route-Scope", tag_);
    }

private:
    std::string_view tag_;
};

class route_shapes_trace final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Route-Trace", "on");
    }
};

// Violates the single-shot next() contract, so a response shows whether a
// conditionally scoped frame really ran under the same chain rules.
class route_shapes_double_next final {
public:
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next_value) {
        co_await next_value();
        co_await next_value();
    }
};

// Wraps unmatched requests but neither responds nor awaits next(): a chain
// that never finalizes the request.
class route_shapes_unfinished final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    ruvia::task<void> invoke(ruvia::context&, ruvia::next&) {
        co_return;
    }
};

class route_shapes_controller final {
public:
    RUVIA_ROUTES_BEGIN(route_shapes_controller)
    RUVIA_GET("/shapes/a/*", a_wildcard);
    RUVIA_GET("/shapes/:x/:y", pair);
    RUVIA_GET("/shapes/b/:z", b_param);
    RUVIA_GET("/shapes/w/:id", w_param);
    RUVIA_GET("/shapes/w/*", w_wildcard);
    RUVIA_GET("/:section/panel", panel);
    RUVIA_GET("/:section/panel/", panel_slash);
    RUVIA_GET("/admin/settings", settings);
    RUVIA_GET("/assets/*", asset);
    RUVIA_GET("/", only_static);
    RUVIA_GET("/slash/static", static_bare);
    RUVIA_GET("/slash/static/", static_slash);
    RUVIA_GET("/slash/:id", dynamic_bare);
    RUVIA_GET("/slash/:id/", dynamic_slash);
    RUVIA_GET("/only/:id", only_dynamic);
    RUVIA_GET("/only-static", only_static);
    RUVIA_GET("/slash-links", slash_links);
    RUVIA_ROUTES_END

private:
    static ruvia::task<ruvia::http_response> labelled(ruvia::context& c, std::string_view label, std::string_view first, std::string_view second = {}) {
        std::string body;
        body.append(label);
        body.push_back(':');
        body.append(first);
        if (!second.empty()) {
            body.push_back('/');
            body.append(second);
        }
        co_return c.response_body(std::move(body));
    }

    ruvia::task<ruvia::http_response> a_wildcard(ruvia::context& c) {
        return labelled(c, "a-wild", c.request().param("*").value_or("?"));
    }

    ruvia::task<ruvia::http_response> pair(ruvia::context& c) {
        return labelled(c, "pair", c.request().param("x").value_or("?"), c.request().param("y").value_or("?"));
    }

    ruvia::task<ruvia::http_response> b_param(ruvia::context& c) {
        return labelled(c, "b-param", c.request().param("z").value_or("?"));
    }

    ruvia::task<ruvia::http_response> w_param(ruvia::context& c) {
        return labelled(c, "w-param", c.request().param("id").value_or("?"));
    }

    ruvia::task<ruvia::http_response> w_wildcard(ruvia::context& c) {
        return labelled(c, "w-wild", c.request().param("*").value_or("?"));
    }

    ruvia::task<ruvia::http_response> panel(ruvia::context& c) {
        return labelled(c, "panel", c.request().param("section").value_or("?"));
    }

    ruvia::task<ruvia::http_response> panel_slash(ruvia::context& c) {
        return labelled(c, "panel-slash", c.request().param("section").value_or("?"));
    }

    ruvia::task<ruvia::http_response> settings(ruvia::context& c) {
        return labelled(c, "settings", "admin");
    }

    ruvia::task<ruvia::http_response> asset(ruvia::context& c) {
        return labelled(c, "asset", c.request().param("*").value_or("?"));
    }

    ruvia::task<ruvia::http_response> static_bare(ruvia::context& c) {
        return labelled(c, "static", "bare");
    }

    ruvia::task<ruvia::http_response> static_slash(ruvia::context& c) {
        return labelled(c, "static", "slash");
    }

    ruvia::task<ruvia::http_response> dynamic_bare(ruvia::context& c) {
        return labelled(c, "dyn", c.request().param("id").value_or("?"));
    }

    ruvia::task<ruvia::http_response> dynamic_slash(ruvia::context& c) {
        return labelled(c, "dyn-slash", c.request().param("id").value_or("?"));
    }

    ruvia::task<ruvia::http_response> only_dynamic(ruvia::context& c) {
        return labelled(c, "only", c.request().param("id").value_or("?"));
    }

    ruvia::task<ruvia::http_response> only_static(ruvia::context& c) {
        return labelled(c, "only", "static");
    }

    ruvia::task<ruvia::http_response> slash_links(ruvia::context& c) {
        std::string body;
        body.append(c.url_for("/"));
        body.push_back(' ');
        body.append(c.url_for("/slash/static/"));
        body.push_back(' ');
        body.append(c.url_for("/slash/:id/", {"7"}));
        body.push_back(' ');
        body.append(c.url_for("/slash/:id", {"7"}));
        try {
            (void)c.url_for("/", {"extra"});
            body.append(" bad");
        } catch (const std::invalid_argument&) {
            body.append(" rejected");
        }
        co_return c.response_body(std::move(body));
    }
};

// Refuses every request it guards, so a 403 shows the guarded route matched.
class route_shapes_deny final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) {
        co_await c.respond_error(ruvia::http_status::forbidden);
        co_return;
    }
};

// Literal routes guarded by route-level middleware beside parameter routes
// that would capture an encoded spelling of the same path, plus resources
// whose Allow sets the router must report completely.
class route_shapes_equivalence_controller final {
public:
    RUVIA_ROUTES_BEGIN(route_shapes_equivalence_controller)
    RUVIA_GET("/equiv/users/admin", guarded, route_shapes_deny);
    RUVIA_GET("/equiv/users/:id", user);
    RUVIA_GET("/equiv/users/admin/:tab", guarded, route_shapes_deny);
    RUVIA_GET("/equiv/users/:id/:tab", user);
    RUVIA_GET("/equiv/files/caf%C3%A9", guarded, route_shapes_deny);
    RUVIA_GET("/equiv/files/:name", file);
    RUVIA_GET("/equiv/stream", stream);
    RUVIA_GET("/equiv/colon/%3Aid", guarded, route_shapes_deny);
    RUVIA_GET("/equiv/colon/:id", user);
    RUVIA_GET("/equiv/star/%2A", guarded, route_shapes_deny);
    RUVIA_GET("/equiv/star/*", user);
    RUVIA_METHOD("EXT-A", "/equiv/many", user);
    RUVIA_METHOD("EXT-B", "/equiv/many", user);
    RUVIA_METHOD("EXT-C", "/equiv/many", user);
    RUVIA_METHOD("EXT-D", "/equiv/many", user);
    RUVIA_METHOD("EXT-E", "/equiv/many", user);
    RUVIA_METHOD("EXT-F", "/equiv/many", user);
    RUVIA_METHOD("EXT-G", "/equiv/many", user);
    RUVIA_METHOD("EXT-H", "/equiv/many", user);
    RUVIA_METHOD("EXT-I", "/equiv/many", user);
    RUVIA_METHOD("EXT-J", "/equiv/m%61ny", user);
    RUVIA_METHOD("Z-INDEX", "/indexed/z", guarded);
    RUVIA_METHOD("A-INDEX-TAIL", "/indexed/m", file);
    RUVIA_METHOD("A-INDEX", "/indexed/a%2Fb", user);
    RUVIA_METHOD("Z-INDEX", "/indexed/a/b", file);
    RUVIA_METHOD("A-INDEX", "/indexed/%61", guarded);
    RUVIA_METHOD("Z-INDEX", "/indexed/a%2fb", guarded);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> guarded(ruvia::context& c) {
        co_return c.response_body("guarded");
    }

    ruvia::task<ruvia::http_response> user(ruvia::context& c) {
        std::string body;
        body.append("user:");
        body.append(c.request().param("id").value_or("-"));
        co_return c.response_body(std::move(body));
    }

    ruvia::task<ruvia::http_response> file(ruvia::context& c) {
        std::string body;
        body.append("file:");
        body.append(c.request().param("name").value_or("-"));
        co_return c.response_body(std::move(body));
    }

    ruvia::task<void> stream(ruvia::context& c) {
        if (co_await c.stream().commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        co_await c.stream().write("chunk");
    }
};

[[nodiscard]] std::multiset<std::string_view> allow_methods(std::string_view value) {
    std::multiset<std::string_view> methods{};
    while (!value.empty()) {
        const auto comma = value.find(',');
        auto token = value.substr(0, comma);
        while (!token.empty() && (token.front() == ' ' || token.front() == '\t')) {
            token.remove_prefix(1);
        }
        while (!token.empty() && (token.back() == ' ' || token.back() == '\t')) {
            token.remove_suffix(1);
        }
        methods.insert(token);
        if (comma == std::string_view::npos) {
            break;
        }
        value.remove_prefix(comma + 1);
    }
    return methods;
}

// A non-200 answer reads as its own value so a mismatch is visible in the check.
[[nodiscard]] std::string body_of(ruvia::test_app& app, std::string_view path) {
    const auto response = app.dispatch(ruvia::test_request::get(path));
    if (response.status() != ruvia::http_status::ok) {
        return std::string("unexpected status");
    }
    return std::string(response.body());
}

[[nodiscard]] std::string scope_of(ruvia::test_app& app, std::string_view path) {
    const auto response = app.dispatch(ruvia::test_request::get(path));
    if (response.status() != ruvia::http_status::ok) {
        return std::string("unexpected status");
    }
    const auto scope = response.header("X-Route-Scope");
    return scope.has_value() ? std::string(*scope) : std::string("none");
}

ruvia::task<ruvia::http_response> route_shapes_api_miss(ruvia::context& c) {
    co_return c.response_body("api-miss", {.status_ = ruvia::http_status::not_found});
}

TEST(Ruvia, route_shapes_static_side_wins_over_parameter_pair) {
    // "/shapes/a/*" and "/shapes/b/:z" both overlap "/shapes/:x/:y"; the literal
    // branch is tried first and the parameter pair serves everything else.
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    EXPECT_EQ(body_of(app, "/shapes/a/b"), std::string("a-wild:b"));
    EXPECT_EQ(body_of(app, "/shapes/a/b/c"), std::string("a-wild:b/c"));
    EXPECT_EQ(body_of(app, "/shapes/a"), std::string("a-wild:"));
    EXPECT_EQ(body_of(app, "/shapes/b/q"), std::string("b-param:q"));
    EXPECT_EQ(body_of(app, "/shapes/c/d"), std::string("pair:c/d"));
}

TEST(Ruvia, route_shapes_parameter_wins_over_sibling_wildcard) {
    // A parameter is tried before the wildcard at the same node and the
    // wildcard takes over once the parameter branch fails.
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    EXPECT_EQ(body_of(app, "/shapes/w/1"), std::string("w-param:1"));
    EXPECT_EQ(body_of(app, "/shapes/w"), "w-wild:");
    EXPECT_EQ(body_of(app, "/shapes/w/1/2"), std::string("w-wild:1/2"));
    for (const std::string_view path : {"/shapes/w", "/shapes/w/1", "/shapes/w/1/2"}) {
        SCOPED_TRACE(path);
        const auto response = app.dispatch(ruvia::test_request::post(path));
        EXPECT_EQ(response.status(), ruvia::http_status::method_not_allowed);
        EXPECT_EQ(response.header("Allow"), "GET, HEAD, OPTIONS");
    }
}

TEST(Ruvia, route_shapes_scoped_middleware_follows_the_request_path) {
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    app.use_at<route_shapes_scope>({.prefix_ = "/admin"}, "admin");

    // One parameterized route serves paths on both sides of the scope.
    EXPECT_EQ(body_of(app, "/admin/panel"), std::string("panel:admin"));
    EXPECT_EQ(scope_of(app, "/admin/panel"), std::string("admin"));
    EXPECT_EQ(body_of(app, "/admin/panel/"), std::string("panel-slash:admin"));
    EXPECT_EQ(scope_of(app, "/admin/panel/"), std::string("admin"));
    EXPECT_EQ(body_of(app, "/other/panel"), std::string("panel:other"));
    EXPECT_EQ(scope_of(app, "/other/panel"), std::string("none"));
    // Whole segments only.
    EXPECT_EQ(scope_of(app, "/administrator/panel"), std::string("none"));
    // Scope segments compare percent-decoded, the form the handler reads its
    // parameter in, so an encoded spelling cannot step around the scope; an
    // encoded slash stays inside its segment.
    EXPECT_EQ(body_of(app, "/%61dmin/panel"), std::string("panel:admin"));
    EXPECT_EQ(scope_of(app, "/%61dmin/panel"), std::string("admin"));
    EXPECT_EQ(scope_of(app, "/admin%2Fx/panel"), std::string("none"));

    // A route entirely inside the scope and one entirely outside it.
    EXPECT_EQ(scope_of(app, "/admin/settings"), std::string("admin"));
    EXPECT_EQ(scope_of(app, "/shapes/c/d"), std::string("none"));
    // An encoded spelling of a static route is that route, under its scope.
    EXPECT_EQ(body_of(app, "/%61dmin/s%65ttings"), std::string("settings:admin"));
    EXPECT_EQ(scope_of(app, "/%61dmin/s%65ttings"), std::string("admin"));
}

TEST(Ruvia, route_shapes_scoped_middleware_checks_wildcard_captures) {
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    app.use_at<route_shapes_scope>({.prefix_ = "/assets/public"}, "public");

    EXPECT_EQ(scope_of(app, "/assets/public"), std::string("public"));
    EXPECT_EQ(scope_of(app, "/assets/public/app.js"), std::string("public"));
    EXPECT_EQ(scope_of(app, "/assets/private/key"), std::string("none"));
    EXPECT_EQ(scope_of(app, "/assets/publicity"), std::string("none"));
    EXPECT_EQ(scope_of(app, "/assets"), std::string("none"));
}

TEST(Ruvia, route_shapes_trailing_slash_is_a_distinct_path_for_every_route_kind) {
    // RFC 3986 path identity: "/a" and "/a/" name different resources, so
    // static and dynamic routes alike neither alias nor shadow each other.
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    EXPECT_EQ(body_of(app, "/slash/static"), std::string("static:bare"));
    EXPECT_EQ(body_of(app, "/slash/static/"), std::string("static:slash"));
    EXPECT_EQ(body_of(app, "/slash/42"), std::string("dyn:42"));
    EXPECT_EQ(body_of(app, "/slash/42/"), std::string("dyn-slash:42"));
    EXPECT_EQ(body_of(app, "/slash/42//"), std::string("unexpected status"));

    EXPECT_EQ(body_of(app, "/only/1"), std::string("only:1"));
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/only/1/")).status(), ruvia::http_status::not_found);
    EXPECT_EQ(body_of(app, "/only-static"), std::string("only:static"));
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/only-static/")).status(), ruvia::http_status::not_found);
}

TEST(Ruvia, route_shapes_url_for_keeps_the_registered_trailing_slash) {
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    const auto links = app.dispatch(ruvia::test_request::get("/slash-links"));
    EXPECT_EQ(links.status(), ruvia::http_status::ok);
    EXPECT_EQ(links.body(), "/ /slash/static/ /slash/7/ /slash/7 rejected");
    EXPECT_EQ(body_of(app, "/slash/7/"), std::string("dyn-slash:7"));
    EXPECT_EQ(body_of(app, "/slash/7"), std::string("dyn:7"));
}

TEST(Ruvia, route_shapes_non_http_absolute_target_is_rejected) {
    // A generic-scheme absolute-form target would carry a path no front proxy
    // routes like this server; it is a 400 before any route or scope runs.
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    app.use_at<route_shapes_scope>({.prefix_ = "/admin"}, "admin");
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("x:admin/panel")).status(), ruvia::http_status::bad_request);
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("x:/admin/panel")).status(), ruvia::http_status::bad_request);
}

TEST(Ruvia, route_shapes_dot_segments_match_no_route) {
    // "/assets/public/../private/key" resolves to a resource under
    // "/assets/private" although its raw segments sit outside that scope.
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    app.use_at<route_shapes_scope>({.prefix_ = "/assets/private"}, "private");
    for (const std::string_view path : {"/assets/public/../private/key", "/assets/public/%2E%2E/private/key", "/assets/./private/key", "/admin/panel/.", "/assets/%2e"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(path)).status(), ruvia::http_status::not_found);
    }
    // Dots inside a segment are ordinary names.
    EXPECT_EQ(body_of(app, "/assets/..key/.env"), std::string("asset:..key/.env"));
    EXPECT_EQ(scope_of(app, "/assets/private/key"), std::string("private"));
}

TEST(Ruvia, route_shapes_conditional_frames_keep_chain_order_and_neighbours) {
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    app.use<route_shapes_trace>();
    app.use_at<route_shapes_scope>({.prefix_ = "/admin"}, "admin");

    // The app-wide frame after a skipped conditional frame still runs.
    const auto outside = app.dispatch(ruvia::test_request::get("/other/panel"));
    EXPECT_EQ(outside.status(), ruvia::http_status::ok);
    EXPECT_TRUE(outside.header("X-Route-Trace").has_value());
    EXPECT_TRUE(!outside.header("X-Route-Scope").has_value());

    const auto inside = app.dispatch(ruvia::test_request::get("/admin/panel"));
    EXPECT_EQ(inside.status(), ruvia::http_status::ok);
    EXPECT_TRUE(inside.header("X-Route-Trace").has_value());
    EXPECT_TRUE(inside.header("X-Route-Scope").has_value());
}

TEST(Ruvia, route_shapes_conditional_frames_keep_single_shot_next) {
    ruvia::test_app app;
    app.controllers<route_shapes_controller>();
    app.use_at<route_shapes_double_next>({.prefix_ = "/admin"});

    const auto inside = app.dispatch(ruvia::test_request::get("/admin/panel"));
    EXPECT_EQ(inside.status(), ruvia::http_status::internal_server_error);
    const auto outside = app.dispatch(ruvia::test_request::get("/other/panel"));
    EXPECT_EQ(outside.status(), ruvia::http_status::ok);
    EXPECT_EQ(outside.body(), std::string_view("panel:other"));
}

TEST(Ruvia, route_shapes_error_responses_survive_an_unfinished_unmatched_chain) {
    ruvia::test_app app;
    app.use<route_shapes_unfinished>();

    // The 404 runs the unmatched chain, which never finalizes; it must still
    // yield a response rather than an exception escaping the server, and that
    // error response is not renegotiated into a 406 for the refused coding.
    const auto response = app.dispatch(ruvia::test_request::get("/missing").set_header("Accept-Encoding", "*;q=0"));
    EXPECT_EQ(response.status(), ruvia::http_status::internal_server_error);
}

TEST(Ruvia, route_shapes_fallback_prefixes_compare_percent_decoded) {
    ruvia::test_app app;
    app.on_not_found_at({.prefix_ = "/api", .handler_ = &route_shapes_api_miss});

    // An escaped spelling of a registered scope is the same scope.
    bool rejected = false;
    try {
        app.on_not_found_at({.prefix_ = "/%61pi/", .handler_ = &route_shapes_api_miss});
    } catch (const std::invalid_argument& error) {
        rejected = std::string_view(error.what()) == "duplicate fallback prefix";
    }
    EXPECT_TRUE(rejected);

    app.on_not_found_at({.prefix_ = "/%61pi/private", .handler_ = [](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        co_return c.response_body("private-miss", {.status_ = ruvia::http_status::not_found});
    }});
    app.on_not_found_at({.prefix_ = "/api%2Fprivate", .handler_ = [](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        co_return c.response_body("encoded-slash-miss", {.status_ = ruvia::http_status::not_found});
    }});

    const auto escaped = app.dispatch(ruvia::test_request::get("/%61pi/missing"));
    EXPECT_EQ(escaped.status(), ruvia::http_status::not_found);
    EXPECT_EQ(escaped.body(), std::string_view("api-miss"));

    const auto nested = app.dispatch(ruvia::test_request::get("/api/private/missing"));
    EXPECT_EQ(nested.body(), std::string_view("private-miss"));
    const auto encoded_slash = app.dispatch(ruvia::test_request::get("/api%2fprivate/missing"));
    EXPECT_EQ(encoded_slash.body(), std::string_view("encoded-slash-miss"));
}

TEST(Ruvia, route_shapes_encoded_spellings_select_the_literal_route_and_its_middleware) {
    // RFC 3986 6.2.2.2: "%61dmin" is "admin". A parameter route must not
    // capture an encoded spelling of a guarded literal route, neither a static
    // one nor a literal segment inside a dynamic one.
    ruvia::test_app app;
    app.controllers<route_shapes_equivalence_controller>();
    for (const std::string_view path : {"/equiv/users/admin", "/equiv/users/%61dmin", "/equiv/users/adm%69n", "/equiv/users/%61%64%6D%69%6E", "/equiv/users/admin/x", "/equiv/users/%61dmin/x", "/equiv/users/adm%69n/x"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(path)).status(), ruvia::http_status::forbidden);
    }
    // Other names still reach the parameter route, decoded.
    EXPECT_EQ(body_of(app, "/equiv/users/%41dmin"), std::string("user:Admin"));
    EXPECT_EQ(body_of(app, "/equiv/users/bob/x"), std::string("user:bob"));
    // An encoded slash stays inside its segment: it names no literal route.
    EXPECT_EQ(body_of(app, "/equiv/users/admin%2Fx"), std::string("user:admin/x"));
}

TEST(Ruvia, route_shapes_hex_case_does_not_change_the_route) {
    // RFC 3986 6.2.2.1: hex digits in a percent-encoding are case-insensitive.
    ruvia::test_app app;
    app.controllers<route_shapes_equivalence_controller>();
    for (const std::string_view path : {"/equiv/files/caf%C3%A9", "/equiv/files/caf%c3%a9", "/equiv/files/caf%C3%a9"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(path)).status(), ruvia::http_status::forbidden);
    }
    EXPECT_EQ(body_of(app, "/equiv/files/caf%C3%A8"), std::string("file:caf\xC3\xA8"));
}

TEST(Ruvia, route_shapes_encoded_colon_or_star_literal_is_not_a_parameter_or_wildcard) {
    // A literal segment starting with ':' or a literal '*' can only be spelled
    // encoded ("%3Aid", "%2A"); it is a route of its own beside the parameter
    // or wildcard sibling, not a duplicate registration of it.
    ruvia::test_app app;
    app.controllers<route_shapes_equivalence_controller>();
    for (const std::string_view path : {"/equiv/colon/%3Aid", "/equiv/colon/%3aid", "/equiv/star/%2A"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(path)).status(), ruvia::http_status::forbidden);
    }
    EXPECT_EQ(body_of(app, "/equiv/colon/42"), std::string("user:42"));
    EXPECT_EQ(body_of(app, "/equiv/star/x"), std::string("user:-"));
}

TEST(Ruvia, route_shapes_allow_names_every_extension_method_of_a_resource) {
    // RFC 9110 15.5.6: Allow lists the resource's supported methods, however
    // many extension methods it has and however each route spelled the path.
    const std::multiset<std::string_view> expected{{"OPTIONS", "EXT-A", "EXT-B", "EXT-C", "EXT-D", "EXT-E", "EXT-F", "EXT-G", "EXT-H", "EXT-I", "EXT-J"}};
    ruvia::test_app app;
    app.controllers<route_shapes_equivalence_controller>();
    const auto options = app.dispatch(ruvia::test_request::options("/equiv/many"));
    EXPECT_EQ(options.status(), ruvia::http_status::no_content);
    EXPECT_EQ(allow_methods(options.header("Allow").value_or("")), expected);
    const auto get = app.dispatch(ruvia::test_request::get("/equiv/m%61ny"));
    EXPECT_EQ(get.status(), ruvia::http_status::method_not_allowed);
    EXPECT_EQ(allow_methods(get.header("Allow").value_or("")), expected);
    const auto extension = app.dispatch(ruvia::test_request::method("EXT-J", "/equiv/many"));
    EXPECT_EQ(extension.status(), ruvia::http_status::ok);
}

TEST(Ruvia, route_shapes_response_stream_get_route_advertises_head) {
    // RFC 9110 9.1/9.3.2: a GET resource supports HEAD, streaming or not.
    ruvia::test_app app;
    app.controllers<route_shapes_equivalence_controller>();
    const auto options = app.dispatch(ruvia::test_request::options("/equiv/stream"));
    EXPECT_EQ(options.status(), ruvia::http_status::no_content);
    EXPECT_EQ(options.header("Allow").value_or(""), std::string_view("GET, HEAD, OPTIONS"));
    const auto post = app.dispatch(ruvia::test_request::post("/equiv/stream"));
    EXPECT_EQ(post.status(), ruvia::http_status::method_not_allowed);
    EXPECT_EQ(post.header("Allow").value_or(""), std::string_view("GET, HEAD, OPTIONS"));
}

TEST(Ruvia, extension_routes_keep_method_and_canonical_path_identity) {
    struct route_case final {
        std::string_view method_;
        std::string_view path_;
        std::string_view body_;
    };
    constexpr route_case cases[] = {{"A-INDEX", "/indexed/a%2fb", "user:-"}, {"Z-INDEX", "/indexed/a%2Fb", "guarded"}, {"Z-INDEX", "/indexed/a/b", "file:-"}, {"A-INDEX", "/indexed/a", "guarded"}, {"Z-INDEX", "/indexed/z", "guarded"}, {"A-INDEX-TAIL", "/indexed/m", "file:-"}};
    ruvia::test_app app;
    app.controllers<route_shapes_equivalence_controller>();
    for (const auto& item : cases) {
        SCOPED_TRACE(std::string(item.method_) + " " + std::string(item.path_));
        const auto response = app.dispatch(ruvia::test_request::method(item.method_, item.path_));
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.body(), item.body_);
    }
}

TEST(Ruvia, extension_route_misses_distinguish_method_and_resource_identity) {
    struct miss_case final {
        std::string_view method_;
        std::string_view path_;
        ruvia::http_status_code status_;
    };
    const miss_case cases[] = {{"A-INDEX", "/0-indexed", ruvia::http_status::not_found}, {"A-INDEX", "/zz-indexed", ruvia::http_status::not_found}, {"A-INDEX", "/indexed/a%2fbb", ruvia::http_status::not_found}, {"A-INDEX", "/indexed/m", ruvia::http_status::method_not_allowed}, {"A-INDEX-", "/indexed/a", ruvia::http_status::not_implemented}, {"a-index", "/indexed/a", ruvia::http_status::not_implemented}, {"000-NOT-REGISTERED-INDEX", "/indexed/a", ruvia::http_status::not_implemented}, {"ZZZ-NOT-REGISTERED-INDEX", "/indexed/a", ruvia::http_status::not_implemented}};
    ruvia::test_app app;
    app.controllers<route_shapes_equivalence_controller>();
    for (const auto& item : cases) {
        SCOPED_TRACE(std::string(item.method_) + " " + std::string(item.path_));
        const auto response = app.dispatch(ruvia::test_request::method(item.method_, item.path_));
        EXPECT_EQ(response.status(), item.status_);
        if (item.status_ != ruvia::http_status::method_not_allowed) {
            EXPECT_FALSE(response.header("Allow").has_value());
        }
    }
}

TEST(Ruvia, extension_route_allow_groups_only_canonical_equivalent_paths) {
    ruvia::test_app app;
    app.controllers<route_shapes_equivalence_controller>();
    const auto encoded = app.dispatch(ruvia::test_request::options("/indexed/a%2Fb"));
    EXPECT_EQ(encoded.status(), ruvia::http_status::no_content);
    EXPECT_EQ(allow_methods(encoded.header("Allow").value_or("")), (std::multiset<std::string_view>{"OPTIONS", "A-INDEX", "Z-INDEX"}));
    const auto split = app.dispatch(ruvia::test_request::method("A-INDEX", "/indexed/a/b"));
    EXPECT_EQ(split.status(), ruvia::http_status::method_not_allowed);
    EXPECT_EQ(allow_methods(split.header("Allow").value_or("")), (std::multiset<std::string_view>{"OPTIONS", "Z-INDEX"}));
    const auto plain = app.dispatch(ruvia::test_request::options("/indexed/%61"));
    EXPECT_EQ(plain.status(), ruvia::http_status::no_content);
    EXPECT_EQ(allow_methods(plain.header("Allow").value_or("")), (std::multiset<std::string_view>{"OPTIONS", "A-INDEX"}));
}

}  // namespace config_validation_route_shape_tests

namespace proxy_listener_test {
using namespace std::chrono_literals;

struct runtime final {
    asio::io_context io_;
    ruvia::blocking_pool pool_{{.thread_count_ = 1}};
    ruvia::event_loop_attachment attachment_{ruvia::event_loop_attachment(io_, {.blocking_pool_ = &pool_})};
    ruvia::event_loop_ref loop_{attachment_.loop()};
    std::jthread thread_{[this] {
        attachment_.run();
    }};
    ~runtime() {
        attachment_.request_stop();
        thread_.join();
        pool_.join();
    }
};

ruvia::task<void> identify(ruvia::request_stream& stream) {
    const auto remote = stream.connection().endpoint_snapshot().remote();
    const auto text = remote.address().to_string();
    std::string body(text.data(), text.size());
    body += ":" + std::to_string(remote.port().value());
    body += ":" + std::string(stream.connection().client().address().to_string());
    body += stream.connection().via_trusted_proxy() ? ":trusted" : ":direct";
    if (co_await stream.stream().commit() == ruvia::stream_commit_result::body) {
        co_await stream.stream().write(body);
        co_await stream.stream().finish();
    }
}

ruvia::task<void> echo(ruvia::server_connection& connection) {
    while (auto bytes = co_await connection.read()) {
        co_await connection.write(*bytes);
    }
}

std::string head(std::uint16_t port, std::string_view forwarded = {}) {
    return "GET / HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\nConnection: close\r\n" + std::string(forwarded) + "\r\n";
}

std::string proxy_v2(bool local, std::uint16_t port) {
    std::string result("\r\n\r\n\0\r\nQUIT\n", 12);
    result.push_back(local ? '\x20' : '\x21');
    result.push_back('\x11');
    result.append("\0\x10", 2);  // IPv4 address block and a four-byte TLV.
    const std::array<unsigned char, 16> address{198, 51, 100, 23, 127, 0, 0, 1, 0x12, 0x34, static_cast<unsigned char>(port >> 8), static_cast<unsigned char>(port), 0xe0, 0, 1, 42};
    result.append(reinterpret_cast<const char*>(address.data()), address.size());
    return result;
}

ruvia::task<void> start(ruvia::http_server& server, ruvia::listen_config config) {
    server.append_listener(std::move(config));
    co_await server.start();
}

ruvia::task<void> configure_and_start_proxy_server(ruvia::http_server& server, ruvia::trusted_proxy_config trusted, ruvia::listen_config config) {
    server.set_trusted_proxies(std::move(trusted));
    server.append_listener(std::move(config));
    co_await server.start();
}

ruvia::task<void> adopt_read_prefix(ruvia::http_server& server, asio::ip::tcp::acceptor& acceptor, std::size_t bytes, std::optional<ruvia::ip_endpoint> remote = {}) {
    auto accepted = co_await ruvia::async_asio<asio::ip::tcp::socket>([&](auto handler) {
        acceptor.async_accept(std::move(handler));
    });
    if (accepted.code()) {
        throw std::system_error(accepted.code());
    }
    auto socket = std::move(accepted).take_value();
    std::vector<std::byte> prefix(bytes);
    const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
        asio::async_read(socket, asio::buffer(prefix), std::move(handler));
    });
    if (read.code()) {
        throw std::system_error(read.code());
    }
    server.adopt({.address_ = "127.0.0.1", .port_ = acceptor.local_endpoint().port()}, socket.release(), {.prefix_ = prefix, .remote_ = remote});
    // The prefix owner dies before the session starts reading it.
}
}  // namespace proxy_listener_test

TEST(Ruvia, proxy_listener_requires_preface_and_uses_source_for_every_peer_fact) {
    using namespace proxy_listener_test;
    runtime runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::mutex mutex;
    std::vector<ruvia::connection_endpoints> admitted;
    std::vector<std::string> logged;
    ruvia::http_server server(runtime.loop_, {.request_stream_ = &identify, .access_ = [&](const ruvia::access_log_record& record) noexcept {
        std::lock_guard lock(mutex);
        logged.emplace_back(record.remote_address().to_string());
    }, .connection_admission_ = [&](const ruvia::connection_event& event) noexcept {
        std::lock_guard lock(mutex);
        admitted.push_back(event.endpoint_snapshot());
        return true;
    }});
    ruvia::trusted_proxy_config trusted;
    trusted.cidrs_.emplace_back("203.0.113.0/24");
    runtime.loop_.submit(configure_and_start_proxy_server(server, std::move(trusted), {.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .proxy_protocol_ = true})).take_value().take_value();
    const auto request = head(port.endpoint().port(), "X-Forwarded-For: 192.0.2.77\r\n");
    auto response = ruvia::test::exchange(io, port.endpoint(), "PROXY TCP4 203.0.113.9 192.0.2.55 4567 9\r\n" + request);
    // The socket peer 127.0.0.1 is not trusted, so its claimed source cannot
    // grant forwarding trust.
    EXPECT_NE(response.find("203.0.113.9:4567:203.0.113.9:direct"), std::string::npos);
    response = ruvia::test::exchange(io, port.endpoint(), proxy_v2(false, port.endpoint().port()) + request);
    EXPECT_NE(response.find("198.51.100.23:4660:198.51.100.23:direct"), std::string::npos);
    response = ruvia::test::exchange(io, port.endpoint(), proxy_v2(true, port.endpoint().port()) + request);
    EXPECT_NE(response.find(":127.0.0.1:direct"), std::string::npos);
    {
        asio::ip::tcp::socket peer(io);
        peer.connect(port.endpoint());
        asio::write(peer, asio::buffer(request));
        std::error_code error;
        EXPECT_TRUE(ruvia::test::read_to_end(peer, error).empty());
        EXPECT_TRUE(error == asio::error::eof || error == asio::error::connection_reset);
    }
    runtime.loop_.submit(server.shutdown()).take_value().take_value();
    std::lock_guard lock(mutex);
    ASSERT_EQ(admitted.size(), 3u);
    EXPECT_EQ(admitted[0].remote(), ruvia::ip_endpoint(*ruvia::ip_address::try_parse("203.0.113.9"), 4567));
    EXPECT_EQ(admitted[1].remote(), ruvia::ip_endpoint(*ruvia::ip_address::try_parse("198.51.100.23"), 4660));
    EXPECT_EQ(admitted[2].remote().address(), *ruvia::ip_address::try_parse("127.0.0.1"));
    EXPECT_EQ(admitted[0].local(), ruvia::ip_endpoint(*ruvia::ip_address::try_parse("127.0.0.1"), port.endpoint().port()));
    EXPECT_EQ(logged, (std::vector<std::string>{"203.0.113.9", "198.51.100.23", "127.0.0.1"}));
}

TEST(Ruvia, adopted_proxy_prefix_validates_split_tlvs_before_http_dispatch) {
    using namespace proxy_listener_test;
    runtime runtime;
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(runtime.io_, {asio::ip::address_v4::loopback(), 0});
    const auto endpoint = acceptor.local_endpoint();
    ruvia::http_server server(runtime.loop_, {.request_stream_ = &identify});
    const auto setup = [](ruvia::http_server& target, std::uint16_t port) -> ruvia::task<void> {
        co_await target.add_connection_service({.address_ = "127.0.0.1", .http_ = port, .proxy_protocol_ = true});
        co_await target.start();
    };
    runtime.loop_.submit(setup(server, endpoint.port())).take_value().take_value();

    auto preface = proxy_v2(false, endpoint.port());
    preface.append("\x01\x00\x02h2", 5);
    preface[15] = static_cast<char>(preface.size() - 16);
    const auto request = head(endpoint.port());
    // Hand the socket off inside the final TLV's length and inside its value.
    for (const auto split : {preface.size() - 3, preface.size() - 1}) {
        auto adopted = runtime.loop_.submit(adopt_read_prefix(server, acceptor, split)).take_value();
        const auto response = ruvia::test::exchange(io, endpoint, preface + request);
        std::move(adopted).take_value();
        EXPECT_NE(response.find("198.51.100.23:4660"), std::string::npos);
    }

    // A TLV may not borrow the first byte of the following HTTP request.
    preface[preface.size() - 3] = '\x03';
    auto adopted = runtime.loop_.submit(adopt_read_prefix(server, acceptor, preface.size() - 3)).take_value();
    asio::ip::tcp::socket peer(io);
    peer.connect(endpoint);
    asio::write(peer, asio::buffer(preface + request));
    std::move(adopted).take_value();
    std::error_code error;
    EXPECT_TRUE(ruvia::test::read_to_end(peer, error).empty());
    EXPECT_TRUE(error == asio::error::eof || error == asio::error::connection_reset);
    runtime.loop_.submit(server.shutdown()).take_value().take_value();
}

TEST(Ruvia, proxy_listener_requires_trusted_socket_peer_for_forwarding) {
    using namespace proxy_listener_test;
    for (const bool trust_socket_peer : {false, true}) {
        runtime runtime;
        asio::io_context io;
        ruvia::test::tcp_port_reservation port(io);
        ruvia::http_server server(runtime.loop_, {.request_stream_ = &identify});
        ruvia::trusted_proxy_config trusted;
        trusted.cidrs_.emplace_back("10.0.0.1/32");
        if (trust_socket_peer) {
            trusted.cidrs_.emplace_back("127.0.0.1/32");
        }
        runtime.loop_.submit(configure_and_start_proxy_server(server, std::move(trusted), {.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .proxy_protocol_ = true})).take_value().take_value();
        const auto response = ruvia::test::exchange(io, port.endpoint(), "PROXY TCP4 10.0.0.1 127.0.0.1 4567 " + std::to_string(port.endpoint().port()) + "\r\n" + head(port.endpoint().port(), "X-Forwarded-For: 1.2.3.4\r\n"));
        if (trust_socket_peer) {
            EXPECT_NE(response.find("10.0.0.1:4567:1.2.3.4:trusted"), std::string::npos) << response;
        } else {
            EXPECT_NE(response.find("10.0.0.1:4567:10.0.0.1:direct"), std::string::npos) << response;
        }
        runtime.loop_.submit(server.shutdown()).take_value().take_value();
    }
}

TEST(Ruvia, proxy_listener_bounds_header_completion_and_rejects_http3) {
    using namespace proxy_listener_test;
    runtime runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    ruvia::http_server server(runtime.loop_, {.request_stream_ = &identify}, {.request_header_timeout_ = 40ms, .header_completion_timeout_ = 60ms});
    runtime.loop_.submit(start(server, {.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .proxy_protocol_ = true})).take_value().take_value();
    asio::ip::tcp::socket peer(io);
    peer.connect(port.endpoint());
    asio::write(peer, asio::buffer("PROXY ", 6));
    const auto began = std::chrono::steady_clock::now();
    std::error_code error;
    EXPECT_TRUE(ruvia::test::read_to_end(peer, error).empty());
    EXPECT_TRUE(error == asio::error::eof || error == asio::error::connection_reset);
    EXPECT_LT(std::chrono::steady_clock::now() - began, 2s);
    runtime.loop_.submit(server.shutdown()).take_value().take_value();
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::http_server invalid(runtime.loop_, {.request_stream_ = &identify});
    EXPECT_THROW(runtime.loop_.submit(start(invalid, {.address_ = "127.0.0.1", .https_ = port.endpoint().port(), .http3_ = port.endpoint().port(), .proxy_protocol_ = true})).take_value().take_value(), std::invalid_argument);
    runtime.loop_.submit(invalid.shutdown()).take_value().take_value();
#endif
}

TEST(Ruvia, adopted_prefix_is_replayed_for_http_raw_and_tls_with_remote_override) {
    using namespace proxy_listener_test;
    runtime runtime;
    asio::io_context io;
    asio::ip::tcp::acceptor http(runtime.io_, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::acceptor raw(runtime.io_, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::acceptor tls(runtime.io_, {asio::ip::address_v4::loopback(), 0});
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::http_server http_server(runtime.loop_, {.request_stream_ = &identify});
    ruvia::http_server raw_server(runtime.loop_, {.connection_ = &echo});
    ruvia::http_server tls_server(runtime.loop_, {.request_stream_ = &identify});
    const auto setup = [](ruvia::http_server& http_srv, std::uint16_t http_port, ruvia::http_server& raw_srv, std::uint16_t raw_port, ruvia::http_server& tls_srv, std::uint16_t tls_port, const ruvia::test::tls_identity& tls_id) -> ruvia::task<void> {
        co_await http_srv.add_connection_service({.address_ = "127.0.0.1", .http_ = http_port});
        co_await raw_srv.add_connection_service({.address_ = "127.0.0.1", .http_ = raw_port});
        co_await tls_srv.add_connection_service({.address_ = "127.0.0.1", .https_ = tls_port, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = tls_id.ca_file_, .private_key_file_ = tls_id.private_key_file()}}}});
        co_await http_srv.start();
        co_await raw_srv.start();
        co_await tls_srv.start();
    };
    runtime.loop_.submit(setup(http_server, http.local_endpoint().port(), raw_server, raw.local_endpoint().port(), tls_server, tls.local_endpoint().port(), identity)).take_value().take_value();
    auto adopted = runtime.loop_.submit(adopt_read_prefix(http_server, http, 11, ruvia::ip_endpoint(*ruvia::ip_address::try_parse("192.0.2.123"), 444))).take_value();
    auto response = ruvia::test::exchange(io, http.local_endpoint(), head(http.local_endpoint().port()));
    std::move(adopted).take_value();
    EXPECT_NE(response.find("192.0.2.123:444:192.0.2.123:direct"), std::string::npos);
    auto raw_adopted = runtime.loop_.submit(adopt_read_prefix(raw_server, raw, 4)).take_value();
    asio::ip::tcp::socket peer(io);
    peer.connect(raw.local_endpoint());
    asio::write(peer, asio::buffer("prefix-and-tail", 15));
    peer.shutdown(asio::ip::tcp::socket::shutdown_send);
    EXPECT_EQ(ruvia::test::read_to_end(peer), "prefix-and-tail");
    std::move(raw_adopted).take_value();
    auto tls_adopted = runtime.loop_.submit(adopt_read_prefix(tls_server, tls, 7)).take_value();
    asio::ssl::context context(asio::ssl::context::tls_client);
    context.load_verify_file(identity.ca_file_.string());
    asio::ssl::stream<asio::ip::tcp::socket> secure(io, context);
    secure.set_verify_mode(asio::ssl::verify_peer);
    secure.lowest_layer().connect(tls.local_endpoint());
    secure.handshake(asio::ssl::stream_base::client);
    asio::write(secure, asio::buffer(head(tls.local_endpoint().port())));
    response = ruvia::test::read_to_end(secure);
    EXPECT_NE(response.find("127.0.0.1"), std::string::npos);
    std::move(tls_adopted).take_value();
    runtime.loop_.submit(http_server.shutdown()).take_value().take_value();
    runtime.loop_.submit(raw_server.shutdown()).take_value().take_value();
    runtime.loop_.submit(tls_server.shutdown()).take_value().take_value();
}

TEST(Ruvia, standalone_dispatch_rejects_missing_ambiguous_and_mismatched_callbacks) {
    using namespace proxy_listener_test;
    runtime runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    ruvia::http_server absent(runtime.loop_, {});
    ruvia::http_server ambiguous(runtime.loop_, {.request_stream_ = &identify, .connection_ = &echo});
    ruvia::http_server mismatch(runtime.loop_, {.request_stream_ = &identify});
    for (auto* server : {&absent, &ambiguous}) {
        EXPECT_THROW(runtime.loop_.submit(start(*server, {.address_ = "127.0.0.1", .http_ = port.endpoint().port()})).take_value().take_value(), std::invalid_argument);
        runtime.loop_.submit(server->shutdown()).take_value().take_value();
    }
    EXPECT_THROW(runtime.loop_.submit(start(mismatch, {.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::connection})).take_value().take_value(), std::invalid_argument);
    runtime.loop_.submit(mismatch.shutdown()).take_value().take_value();
}

TEST(Ruvia, proxy_source_is_the_router_rate_limit_key) {
    using namespace proxy_listener_test;
    runtime runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::unique_ptr<ruvia::http_server> server;
    const auto setup = [](ruvia::event_loop_ref server_loop, std::unique_ptr<ruvia::http_server>& target, std::uint16_t listen_port) -> ruvia::task<void> {
        auto routes = std::make_shared<ruvia::router>(server_loop.worker());
        routes->use<ruvia::rate_limit<1, 60000>>();
        routes->add("GET", "/", [](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            co_return context.text("allowed");
        });
        routes->freeze();
        target = std::make_unique<ruvia::http_server>(server_loop, ruvia::http_server_callbacks{.request_stream_ = [routes](ruvia::request_stream& stream) {
            return routes->dispatch(stream);
        }});
        co_await start(*target, {.address_ = "127.0.0.1", .http_ = listen_port, .proxy_protocol_ = true});
    };
    runtime.loop_.submit(setup(runtime.loop_, server, port.endpoint().port())).take_value().take_value();
    const auto request = [&](std::string_view source) {
        return ruvia::test::exchange(io, port.endpoint(), "PROXY TCP4 " + std::string(source) + " 127.0.0.1 4567 " + std::to_string(port.endpoint().port()) + "\r\n" + head(port.endpoint().port()));
    };
    EXPECT_TRUE(request("198.51.100.10").starts_with("HTTP/1.1 200"));
    EXPECT_TRUE(request("198.51.100.10").starts_with("HTTP/1.1 429"));
    EXPECT_TRUE(request("198.51.100.11").starts_with("HTTP/1.1 200"));
    runtime.loop_.submit(server->shutdown()).take_value().take_value();
}

TEST(Ruvia, proxy_preface_precedes_tls_client_hello_and_preserves_effective_source) {
    using namespace proxy_listener_test;
    runtime runtime;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::http_server server(runtime.loop_, {.request_stream_ = &identify});
    runtime.loop_.submit(start(server, {.address_ = "127.0.0.1", .https_ = port.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .proxy_protocol_ = true})).take_value().take_value();
    asio::ssl::context context(asio::ssl::context::tls_client);
    context.load_verify_file(identity.ca_file_.string());
    asio::ssl::stream<asio::ip::tcp::socket> peer(io, context);
    peer.set_verify_mode(asio::ssl::verify_peer);
    peer.next_layer().connect(port.endpoint());
    const std::string preface = "PROXY TCP6 2001:db8::123 ::1 9876 " + std::to_string(port.endpoint().port()) + "\r\n";
    asio::write(peer.next_layer(), asio::buffer(preface));
    peer.handshake(asio::ssl::stream_base::client);
    asio::write(peer, asio::buffer(head(port.endpoint().port())));
    const auto response = ruvia::test::read_to_end(peer);
    EXPECT_NE(response.find("2001:db8::123:9876:2001:db8::123:direct"), std::string::npos);
    runtime.loop_.submit(server.shutdown()).take_value().take_value();
}

TEST(Ruvia, http_server_adopt_accounts_prefix_against_worker_inbound_budget) {
    using namespace proxy_listener_test;
    runtime runtime;
    const auto worker = runtime.loop_.worker();
    asio::io_context io;
    asio::ip::tcp::acceptor http_acceptor(runtime.io_, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::acceptor conn_acceptor(runtime.io_, {asio::ip::address_v4::loopback(), 0});
    const auto http_port = http_acceptor.local_endpoint().port();
    const auto conn_port = conn_acceptor.local_endpoint().port();

    ruvia::worker_signal first_entered(worker);
    ruvia::worker_signal release_first(worker);
    std::atomic<bool> hold_first{true};

    ruvia::http_server server(runtime.loop_, {.request_stream_ = &identify, .connection_ = [&](ruvia::server_connection& connection) -> ruvia::task<void> {
        if (hold_first.exchange(false, std::memory_order_acq_rel)) {
            first_entered.notify();
            co_await release_first.wait();
        }
        if (const auto chunk = co_await connection.read(); chunk.has_value()) {
            co_await connection.write(std::string_view("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"));
        }
    }},
        {.max_inbound_buffer_bytes_per_worker_ = 16384});

    const auto start_services = [](ruvia::http_server& target_server, std::uint16_t stream_port, std::uint16_t raw_port) -> ruvia::task<void> {
        co_await target_server.add_connection_service({.address_ = "127.0.0.1", .http_ = stream_port, .dispatch_ = ruvia::listener_dispatch::request_stream});
        co_await target_server.add_connection_service({.address_ = "127.0.0.1", .http_ = raw_port, .dispatch_ = ruvia::listener_dispatch::connection});
        co_await target_server.start();
    };
    runtime.loop_.submit(start_services(server, http_port, conn_port)).take_value().take_value();

    const auto adopt_prefix = [](ruvia::http_server& target_server, ruvia::listener_endpoint endpoint, ruvia::native_socket handle, std::string bytes) -> ruvia::task<void> {
        target_server.adopt(endpoint, handle, {.prefix_ = ruvia::as_bytes(std::string_view(bytes))});
        co_return;
    };
    const auto wait_signal = [](ruvia::worker_signal& signal) -> ruvia::task<void> {
        co_await signal.wait();
    };
    const auto notify_signal = [](ruvia::worker_signal& signal) -> ruvia::task<void> {
        signal.notify();
        co_return;
    };

    const ruvia::listener_endpoint http_target{.address_ = "127.0.0.1", .port_ = http_port};
    const ruvia::listener_endpoint conn_target{.address_ = "127.0.0.1", .port_ = conn_port};

    asio::ip::tcp::socket rejected_peer(io);
    rejected_peer.connect(http_acceptor.local_endpoint());
    auto rejected_accepted = http_acceptor.accept();
    EXPECT_THROW(runtime.loop_.submit(adopt_prefix(server, http_target, rejected_accepted.release(), std::string(20000, 'X'))).take_value().take_value(), ruvia::inbound_buffer_limit_error);
    std::error_code read_error;
    EXPECT_TRUE(ruvia::test::read_to_end(rejected_peer, read_error).empty());

    asio::ip::tcp::socket accepted_peer(io);
    accepted_peer.connect(http_acceptor.local_endpoint());
    auto accepted_socket = http_acceptor.accept();
    runtime.loop_.submit(adopt_prefix(server, http_target, accepted_socket.release(), "GET ")).take_value().take_value();
    asio::write(accepted_peer, asio::buffer("/ HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(http_port) + "\r\nConnection: close\r\n\r\n"));
    EXPECT_TRUE(ruvia::test::read_to_end(accepted_peer).starts_with("HTTP/1.1 200"));

    asio::ip::tcp::socket first_peer(io);
    first_peer.connect(conn_acceptor.local_endpoint());
    auto first_accepted = conn_acceptor.accept();
    const std::string held_prefix(9000, 'A');
    runtime.loop_.submit(adopt_prefix(server, conn_target, first_accepted.release(), held_prefix)).take_value().take_value();
    runtime.loop_.submit(wait_signal(first_entered)).take_value().take_value();

    asio::ip::tcp::socket second_peer(io);
    second_peer.connect(conn_acceptor.local_endpoint());
    auto second_accepted = conn_acceptor.accept();
    EXPECT_THROW(runtime.loop_.submit(adopt_prefix(server, conn_target, second_accepted.release(), held_prefix)).take_value().take_value(), ruvia::inbound_buffer_limit_error);
    EXPECT_TRUE(ruvia::test::read_to_end(second_peer, read_error).empty());

    runtime.loop_.submit(notify_signal(release_first)).take_value().take_value();
    EXPECT_TRUE(ruvia::test::read_to_end(first_peer).starts_with("HTTP/1.1 200"));
    runtime.loop_.submit(server.wait_connections_closed(conn_target)).take_value().take_value();

    asio::ip::tcp::socket third_peer(io);
    third_peer.connect(conn_acceptor.local_endpoint());
    auto third_accepted = conn_acceptor.accept();
    runtime.loop_.submit(adopt_prefix(server, conn_target, third_accepted.release(), std::string(9000, 'B'))).take_value().take_value();
    EXPECT_TRUE(ruvia::test::read_to_end(third_peer).starts_with("HTTP/1.1 200"));

    runtime.loop_.submit(server.shutdown()).take_value().take_value();
}

TEST(Ruvia, cross_host_listener_append_replace_and_clear_share_validation_semantics) {
    using namespace proxy_listener_test;
    const auto verify_host_listeners = [](auto& host, ruvia::listener_dispatch dispatch_mode) {
        const auto make_cfg = [dispatch_mode](std::uint16_t port) {
            return ruvia::listen_config{
                .address_ = "127.0.0.1",
                .http_ = port,
                .dispatch_ = dispatch_mode,
            };
        };
        host.clear_listeners();
        host.append_listener(make_cfg(18081));
        // Appending the same endpoint immediately throws without losing existing staged listeners.
        EXPECT_THROW(host.append_listener(make_cfg(18081)), std::invalid_argument);
        host.append_listener(make_cfg(18082));
        EXPECT_THROW(host.append_listener(make_cfg(18081)), std::invalid_argument);
        EXPECT_THROW(host.append_listener(make_cfg(18082)), std::invalid_argument);

        // Empty set_listeners is rejected atomically and preserves prior staged listeners.
        EXPECT_THROW(host.set_listeners(std::initializer_list<ruvia::listen_config>{}), std::invalid_argument);
        EXPECT_THROW(host.append_listener(make_cfg(18081)), std::invalid_argument);
        EXPECT_THROW(host.append_listener(make_cfg(18082)), std::invalid_argument);

        // Duplicate inside set_listeners is rejected atomically and preserves prior staged listeners.
        EXPECT_THROW(host.set_listeners({make_cfg(18083), make_cfg(18083)}), std::invalid_argument);
        EXPECT_THROW(host.append_listener(make_cfg(18081)), std::invalid_argument);
        EXPECT_THROW(host.append_listener(make_cfg(18082)), std::invalid_argument);

        // set_listeners atomically replaces the staged set with {18083, 18084}.
        host.set_listeners({make_cfg(18083), make_cfg(18084)});
        EXPECT_THROW(host.append_listener(make_cfg(18083)), std::invalid_argument);
        EXPECT_THROW(host.append_listener(make_cfg(18084)), std::invalid_argument);
        // Previously staged 18081 is no longer present, so appending it now succeeds.
        host.append_listener(make_cfg(18081));
        EXPECT_THROW(host.append_listener(make_cfg(18081)), std::invalid_argument);

        auto ipv6 = make_cfg(18083);
        ipv6.address_ = "::1";
        host.append_listener(ipv6);
        ipv6.address_ = "0:0:0:0:0:0:0:1";
        EXPECT_THROW(host.append_listener(ipv6), std::invalid_argument);

        // listen(nullptr) clears all unstarted listeners.
        host.clear_listeners();
        host.append_listener(make_cfg(18081));
        host.append_listener(make_cfg(18083));
        host.clear_listeners();
    };

    verify_host_listeners(ruvia::app(), ruvia::listener_dispatch::routes);

    runtime runtime;
    ruvia::http_server server(runtime.loop_, {.request_stream_ = &identify});
    const auto check_server = [&]() -> ruvia::task<void> {
        verify_host_listeners(server, ruvia::listener_dispatch::request_stream);
        co_await server.start();
        co_await server.shutdown();
    };
    runtime.loop_.submit(check_server()).take_value().take_value();

    const std::array<ruvia::event_loop_ref, 1> group_loops{runtime.loop_};
    ruvia::http_server_group group(group_loops, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = &identify};
    });
    verify_host_listeners(group, ruvia::listener_dispatch::request_stream);
    runtime.loop_.submit(group.start(runtime.loop_.worker())).take_value().take_value();
    runtime.loop_.submit(group.shutdown(runtime.loop_.worker())).take_value().take_value();
}
