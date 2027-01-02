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
#include <memory>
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
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/server_connection.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "transport/inbound_buffer.h"
#include "worker_task_fixture.h"

namespace {

std::filesystem::path write_temp_env(const std::filesystem::path& dir, std::string_view name, std::string_view contents) {
    const auto p = dir / name;
    std::ofstream(p, std::ios::binary | std::ios::trunc).write(contents.data(), static_cast<std::streamsize>(contents.size()));
    return p;
}

std::string utf8_path(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

}  // namespace

TEST(Ruvia, app_configuration_rejects_invalid_tls_worker_pool_static_compression_and_timeout_options) {
    using namespace std::chrono_literals;
    using namespace std::string_literals;
    constexpr auto max_sz = (std::numeric_limits<std::size_t>::max)();
    auto& app = ruvia::app();

    EXPECT_THROW(app.install(ruvia::use_http_client({.alias_ = "tls-pem-identity", .base_url_ = "https://example.com", .tls_ = {.options_ = {.identity_ = ruvia::tls_identity_config{.source_ = ruvia::tls_identity_pem{.certificate_chain_pem_ = "pem"}}}}})), std::invalid_argument);
    EXPECT_THROW(app.set_workers({.worker_queue_capacity_ = 0}), std::invalid_argument);
    EXPECT_THROW(app.set_workers({.worker_queue_capacity_ = max_sz / 2 + 1}), std::invalid_argument);
    EXPECT_THROW(app.set_blocking_pool({.thread_count_ = max_sz / 64 + 1}), std::invalid_argument);
    EXPECT_THROW(app.set_blocking_pool({.thread_count_ = 1, .queue_capacity_ = max_sz}), std::invalid_argument);

    ruvia::static_root_publisher_config bad_cache{.root_ = "public"}, nul_root{.root_ = "public\0other"s}, no_refresh{.root_ = "public", .refresh_interval_ = 0ms};
    bad_cache.static_options_.cache_control_ = " private";
    EXPECT_THROW(app.set_static_root(std::move(bad_cache)), std::invalid_argument);
    EXPECT_THROW(app.set_static_root(std::move(nul_root)), std::invalid_argument);
    EXPECT_THROW(app.set_static_root(std::move(no_refresh)), std::invalid_argument);

    EXPECT_NO_THROW(app.set_server_config({}));
    EXPECT_THROW(app.set_server_config({.compression_ = ruvia::compression_config{.min_bytes_ = 1024, .sync_bytes_ = 512}}), std::invalid_argument);
    EXPECT_THROW(app.set_server_config({.compression_ = ruvia::compression_config{.min_bytes_ = 1024, .sync_bytes_ = 2048, .max_bytes_ = 1024}}), std::invalid_argument);
    EXPECT_THROW(app.set_server_config({.header_completion_timeout_ = 0ms}), std::invalid_argument);
    EXPECT_THROW(app.set_server_config({.header_completion_timeout_ = -1ms}), std::invalid_argument);
    EXPECT_THROW(app.set_server_config({.write_completion_timeout_ = 0ms}), std::invalid_argument);
    EXPECT_THROW(app.set_server_config({.handler_timeout_ = 0ms}), std::invalid_argument);
    EXPECT_THROW(app.set_server_config({.handler_timeout_ = -1ms}), std::invalid_argument);
}

namespace config_validation_retained_tests {

class testing_memory_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto g = r.group("/testing-memory");
        g.get("/owned", &testing_memory_controller::owned);
        g.get("/throw", &testing_memory_controller::throwing);
        g.get("/cancel", &testing_memory_controller::cancelled);
    }

private:
    ruvia::task<ruvia::http_response> owned(ruvia::buffered_context&) {
        ruvia::http_response r;
        r.body(std::string(256 * 1024, 'm'));
        r.header("X-Owned", std::string(512, 'h'));
        co_return r;
    }
    ruvia::task<ruvia::http_response> throwing(ruvia::buffered_context&) {
        ruvia::http_response r;
        r.body(std::string(256 * 1024, 'e'));
        throw std::runtime_error("testing memory failure");
        co_return r;
    }
    ruvia::task<ruvia::http_response> cancelled(ruvia::buffered_context& c) {
        ruvia::http_response r;
        r.body(std::string(256 * 1024, 'c'));
        ruvia::stop_source stop;
        stop.request_stop();
        if (co_await ruvia::sleep_for(c.worker(), std::chrono::hours(1), stop.token()) != ruvia::sleep_status::cancelled) {
            throw std::logic_error("explicit cancellation did not stop the operation");
        }
        co_return r;
    }
};

TEST(Ruvia, testing_facade_retains_owned_response_memory_across_app_lifetime) {
    std::optional<ruvia::dispatch_response> retained;
    {
        ruvia::test_app app;
        app.controller<testing_memory_controller>();
        retained.emplace(app.dispatch(ruvia::test_request::get("/testing-memory/owned")));
        const auto cancelled = app.dispatch(ruvia::test_request::get("/testing-memory/cancel")), repeated = app.dispatch(ruvia::test_request::get("/testing-memory/owned"));
        EXPECT_TRUE(cancelled.body() == std::string(256 * 1024, 'c') && repeated.body().size() == 256U * 1024U && app.dispatch(ruvia::test_request::get("/testing-memory/throw")).status() == ruvia::http_status::internal_server_error);
    }
    EXPECT_TRUE(retained->body().size() == 256U * 1024U && retained->body().front() == 'm' && retained->headers().header("x-owned") == std::string(512, 'h'));
}

}  // namespace config_validation_retained_tests

TEST(Ruvia, dotenv_typed_lookup_policies_escapes_utf8_and_instance_isolation) {
    const ruvia::test::scoped_temp_directory dir("ruvia_dotenv_core");
    const auto typed = write_temp_env(dir.path(), "typed.env", "PORT=8080\nBAD_PORT=not-a-port\nENABLED=maybe\nREAL=-1.25e1\nBAD_DOUBLE=nan\nBAD_INF=inf\nBAD_SUFFIX=1.25x\nBAD_RANGE=1e400\n");
    ruvia::env env;
    env.load_dotenv(typed);
    EXPECT_TRUE(!env.get<std::uint16_t>("MISSING").has_value() && env.get<std::uint16_t>("PORT") == 8080U && env.get<float>("REAL") == -12.5F && !env.empty());
    for (const auto key : {"BAD_SUFFIX", "BAD_RANGE", "BAD_DOUBLE", "BAD_INF"}) {
        EXPECT_THROW((void)env.get<double>(key), std::invalid_argument) << key;
    }
    EXPECT_THROW((void)env.get<std::uint16_t>("BAD_PORT"), std::invalid_argument);
    EXPECT_THROW((void)env.get<bool>("ENABLED"), std::invalid_argument);

    const auto first = write_temp_env(dir.path(), "first.env", "Z_OLD=old\x1A!\r\nKEY=first\r\nB_OLD=kept\r\n");
    const auto second = write_temp_env(dir.path(), "second.env", "ZZ_NEW=last\nKEY=second\nNEW=value\nA_NEW=first\n");
    const auto empty = write_temp_env(dir.path(), "empty.env", "# comment\n"), missing = dir.path() / "missing.env";
    ruvia::env pol, other;
    pol.load_dotenv(missing);
    EXPECT_TRUE(!pol.loaded() && pol.empty());
    pol.load_dotenv(empty);
    EXPECT_TRUE(pol.loaded() && pol.empty());
    pol.load_dotenv(first);
    EXPECT_EQ(pol.get("Z_OLD"), "old\x1A!");
    other.load_dotenv(second);
    pol.load_dotenv(second);
    EXPECT_TRUE(pol.get("KEY") == "first" && pol.get("NEW") == "value" && pol.size() == 6U && !other.get("B_OLD").has_value());
    pol.load_dotenv(second, {.existing_variables_ = ruvia::dotenv_existing_variable_policy::override});
    pol.load_dotenv(empty, {.existing_variables_ = ruvia::dotenv_existing_variable_policy::override});
    EXPECT_TRUE(pol.get("KEY") == "second" && pol.get("Z_OLD") == "old\x1A!" && pol.size() == 6U);
    EXPECT_THROW(pol.load_dotenv(missing, {.missing_file_ = ruvia::dotenv_missing_file_policy::require}), std::runtime_error);
    EXPECT_THROW(pol.load_dotenv(first, {.existing_variables_ = static_cast<ruvia::dotenv_existing_variable_policy>(0xFF)}), std::invalid_argument);
    EXPECT_THROW(pol.load_dotenv(first, {.missing_file_ = static_cast<ruvia::dotenv_missing_file_policy>(0xFF)}), std::invalid_argument);

    const auto esc = write_temp_env(dir.path(), "esc.env", "DEF=\"a\\nb\\rc\\td\\\"e\\\\f\"\nUNDEF=\"\\q\\$x\\'y\\0 C:\\Users\"\nTRAIL=\"end\\\\\"\nSINGLE='\\n\\q'\nU_PLAIN=\xE4\xB8\xAD\xE6\x96\x87 # comment\nU_SINGLE='caf\xC3\xA9'\nU_DOUBLE=\"\xE4\xB8\xAD\\n\xE6\x96\x87\"\nU_ESC=\"\\\xC3\xA9\"\n");
    ruvia::env uenv;
    uenv.load_dotenv(esc);
    for (const auto& [k, v] : {std::pair{"DEF", "a\nb\rc\td\"e\\f"}, std::pair{"UNDEF", R"(\q\$x\'y\0 C:\Users)"}, std::pair{"TRAIL", "end\\"}, std::pair{"SINGLE", R"(\n\q)"}, std::pair{"U_PLAIN", "\xE4\xB8\xAD\xE6\x96\x87"}, std::pair{"U_SINGLE", "caf\xC3\xA9"}, std::pair{"U_DOUBLE", "\xE4\xB8\xAD\n\xE6\x96\x87"}, std::pair{"U_ESC", "\\\xC3\xA9"}}) {
        EXPECT_EQ(uenv.get(k), v) << k;
    }
}

TEST(Ruvia, dotenv_rejects_duplicates_invalid_utf8_embedded_nul_and_reports_utf8_paths) {
    using namespace std::string_view_literals;
    const ruvia::test::scoped_temp_directory dir("ruvia_dotenv_errors");
    const auto earlier = write_temp_env(dir.path(), "earlier.env", "DUP=earlier\n");
    const auto dup = write_temp_env(dir.path(), "dup.env", "OTHER=kept\nDUP=first\n\n# comment\nexport DUP = second\n");
    ruvia::env env;
    auto invalid_path = earlier.native();
    invalid_path.push_back(std::filesystem::path::value_type{});
    invalid_path += std::filesystem::path("suffix").native();
    EXPECT_THROW(env.load_dotenv(std::filesystem::path(invalid_path)), std::invalid_argument);
    EXPECT_FALSE(env.loaded());
    const auto error_text = [&env](const std::filesystem::path& p, ruvia::dotenv_options opts = {}) {
        try {
            env.load_dotenv(p, opts);
        } catch (const std::exception& e) {
            return std::string(e.what());
        }
        return std::string{};
    };
    const auto expected_dup = "invalid dotenv entry in " + utf8_path(dup) + ":5: duplicate variable name";
    EXPECT_TRUE(error_text(dup) == expected_dup && !env.get("DUP").has_value() && !env.get("OTHER").has_value());
    env.load_dotenv(earlier);
    EXPECT_TRUE(error_text(dup, {.existing_variables_ = ruvia::dotenv_existing_variable_policy::override}) == expected_dup && env.get("DUP") == "earlier" && !env.get("OTHER").has_value());

    const auto udir = dir.path() / std::filesystem::path(u8"\u914d\u7f6e-\u0442\u0435\u0441\u0442-\U0001F4C1");
    std::filesystem::create_directory(udir);
    const auto missing = udir / "missing.env", unterm = write_temp_env(udir, "invalid.env", "KEY=\"unterminated\n");
    EXPECT_TRUE(error_text(missing, {.missing_file_ = ruvia::dotenv_missing_file_policy::require}) == "dotenv file not found: " + utf8_path(missing) && error_text(unterm).starts_with("invalid dotenv entry in " + utf8_path(unterm) + ":1: "));

    env.set("ROLLBACK", "original");
    const auto prior_size = env.size();
    for (const auto bad : {"caf\xE9"sv, "'caf\xE9'"sv, "\"caf\xE9\""sv, "\"\\\xE9\""sv, "a\0b"sv, "'a\0b'"sv, "\"a\0b\""sv, "\"a\\\0b\""sv}) {
        const auto p = write_temp_env(dir.path(), "bad.env", std::string("ROLLBACK=changed\nPARTIAL=1\nBAD=") + std::string(bad) + '\n');
        for (const auto policy : {ruvia::dotenv_existing_variable_policy::preserve, ruvia::dotenv_existing_variable_policy::override}) {
            EXPECT_THROW(env.load_dotenv(p, {.existing_variables_ = policy}), std::invalid_argument);
            EXPECT_TRUE(env.get("ROLLBACK") == "original" && !env.get("PARTIAL").has_value() && env.size() == prior_size);
        }
        EXPECT_THROW((void)ruvia::env::load(p), std::invalid_argument);
    }
}

namespace config_validation_route_shape_tests {

struct route_shapes_hdr final {
    std::string_view k_, v_;
    route_shapes_hdr(std::string_view k, std::string_view v) noexcept :
        k_(k),
        v_(v) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        co_await next();
        c.response().edit().header(k_, v_);
    }
};
struct route_shapes_double_next final {
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) {
        co_await next();
        co_await next();
    }
};
struct route_shapes_unfinished final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context&, ruvia::next&) {
        co_return;
    }
};
struct route_shapes_deny final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) {
        co_await c.response().respond_error(ruvia::http_status::forbidden);
    }
};

class route_shapes_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/shapes/a/*", &route_shapes_controller::h<0>);
        r.get("/shapes/:x/:y", &route_shapes_controller::h<1>);
        r.get("/shapes/b/:z", &route_shapes_controller::h<2>);
        r.get("/shapes/w/:id", &route_shapes_controller::h<3>);
        r.get("/shapes/w/*", &route_shapes_controller::h<4>);
        r.get("/:section/panel", &route_shapes_controller::h<5>);
        r.get("/:section/panel/", &route_shapes_controller::h<6>);
        r.get("/admin/settings", &route_shapes_controller::h<7>);
        r.get("/assets/*", &route_shapes_controller::h<8>);
        r.get("/", &route_shapes_controller::h<14>);
        r.get("/slash/static", &route_shapes_controller::h<9>);
        r.get("/slash/static/", &route_shapes_controller::h<10>);
        r.get("/slash/:id", &route_shapes_controller::h<11>);
        r.get("/slash/:id/", &route_shapes_controller::h<12>);
        r.get("/only/:id", &route_shapes_controller::h<13>);
        r.get("/only-static", &route_shapes_controller::h<14>);
        r.get("/slash-links", &route_shapes_controller::slash_links);
    }

private:
    template <int id>
    ruvia::task<ruvia::http_response> h(ruvia::buffered_context& c) {
        constexpr std::array<std::array<std::string_view, 3>, 15> spec{{{"a-wild", "*", ""}, {"pair", "x", "y"}, {"b-param", "z", ""}, {"w-param", "id", ""}, {"w-wild", "*", ""}, {"panel", "section", ""}, {"panel-slash", "section", ""}, {"settings", "=admin", ""}, {"asset", "*", ""}, {"static", "=bare", ""}, {"static", "=slash", ""}, {"dyn", "id", ""}, {"dyn-slash", "id", ""}, {"only", "id", ""}, {"only", "=static", ""}}};
        const auto& [label, p1, p2] = spec[id];
        std::string body = std::string(label) + ":" + std::string(p1.starts_with('=') ? p1.substr(1) : c.request().param(p1).value_or("?"));
        if (!p2.empty()) {
            body.append("/").append(c.request().param(p2).value_or("?"));
        }
        co_return ruvia::response::body(std::move(body));
    }
    ruvia::task<ruvia::http_response> slash_links(ruvia::buffered_context& c) {
        std::string body = c.url_for("/") + " " + c.url_for("/slash/static/") + " " + c.url_for("/slash/:id/", {"7"}) + " " + c.url_for("/slash/:id", {"7"});
        try {
            (void)c.url_for("/", {"extra"});
            body.append(" bad");
        } catch (const std::invalid_argument&) {
            body.append(" rejected");
        }
        co_return ruvia::response::body(std::move(body));
    }
};

class route_shapes_equivalence_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/equiv/users/admin", &route_shapes_equivalence_controller::guarded, route_shapes_deny{});
        r.get("/equiv/users/:id", &route_shapes_equivalence_controller::user);
        r.get("/equiv/users/admin/:tab", &route_shapes_equivalence_controller::guarded, route_shapes_deny{});
        r.get("/equiv/users/:id/:tab", &route_shapes_equivalence_controller::user);
        r.get("/equiv/files/caf%C3%A9", &route_shapes_equivalence_controller::guarded, route_shapes_deny{});
        r.get("/equiv/files/:name", &route_shapes_equivalence_controller::file);
        r.get("/equiv/stream", &route_shapes_equivalence_controller::stream);
        r.get("/equiv/colon/%3Aid", &route_shapes_equivalence_controller::guarded, route_shapes_deny{});
        r.get("/equiv/colon/:id", &route_shapes_equivalence_controller::user);
        r.get("/equiv/star/%2A", &route_shapes_equivalence_controller::guarded, route_shapes_deny{});
        r.get("/equiv/star/*", &route_shapes_equivalence_controller::user);
        r.add("EXT-A", "/equiv/many", &route_shapes_equivalence_controller::user);
        r.add("EXT-B", "/equiv/many", &route_shapes_equivalence_controller::user);
        r.add("EXT-C", "/equiv/many", &route_shapes_equivalence_controller::user);
        r.add("EXT-D", "/equiv/many", &route_shapes_equivalence_controller::user);
        r.add("EXT-E", "/equiv/many", &route_shapes_equivalence_controller::user);
        r.add("EXT-F", "/equiv/many", &route_shapes_equivalence_controller::user);
        r.add("EXT-G", "/equiv/many", &route_shapes_equivalence_controller::user);
        r.add("EXT-H", "/equiv/many", &route_shapes_equivalence_controller::user);
        r.add("EXT-I", "/equiv/many", &route_shapes_equivalence_controller::user);
        r.add("EXT-J", "/equiv/m%61ny", &route_shapes_equivalence_controller::user);
        r.add("Z-INDEX", "/indexed/z", &route_shapes_equivalence_controller::guarded);
        r.add("A-INDEX-TAIL", "/indexed/m", &route_shapes_equivalence_controller::file);
        r.add("A-INDEX", "/indexed/a%2Fb", &route_shapes_equivalence_controller::user);
        r.add("Z-INDEX", "/indexed/a/b", &route_shapes_equivalence_controller::file);
        r.add("A-INDEX", "/indexed/%61", &route_shapes_equivalence_controller::guarded);
        r.add("Z-INDEX", "/indexed/a%2fb", &route_shapes_equivalence_controller::guarded);
    }

private:
    ruvia::task<ruvia::http_response> guarded(ruvia::buffered_context&) {
        co_return ruvia::response::body("guarded");
    }
    ruvia::task<ruvia::http_response> user(ruvia::buffered_context& c) {
        co_return ruvia::response::body("user:" + std::string(c.request().param("id").value_or("-")));
    }
    ruvia::task<ruvia::http_response> file(ruvia::buffered_context& c) {
        co_return ruvia::response::body("file:" + std::string(c.request().param("name").value_or("-")));
    }
    ruvia::task<void> stream(ruvia::stream_context& c) {
        if (auto writer = co_await c.response().stream().commit()) {
            co_await writer->write("chunk");
        }
    }
};

class constrained_routes_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/api/v1/user/order/detail", &constrained_routes_controller::ordinary);
        auto admin_group = r.group("/api/v1/:admin/order", ruvia::where("admin", constrained_routes_controller::admin));
        admin_group.post("/detail", &constrained_routes_controller::manage);
        admin_group.get("/fetch", &constrained_routes_controller::manage);
        admin_group.get("/items/:id", &constrained_routes_controller::manage, ruvia::where("id", constrained_routes_controller::item));
        r.get("/guarded-shapes/:admin", &constrained_routes_controller::manage, ruvia::where("admin", constrained_routes_controller::admin));
        r.get("/guarded-shapes/:other", &constrained_routes_controller::ordinary);
        r.get("/guarded-shapes/console", &constrained_routes_controller::ordinary);
        r.get("/guarded-tail/:admin/:id", &constrained_routes_controller::manage, ruvia::where("admin", constrained_routes_controller::admin), ruvia::where("id", constrained_routes_controller::item));
        r.get("/guarded-tail/:admin/*", &constrained_routes_controller::tail, ruvia::where("*", constrained_routes_controller::public_tail));
        r.get("/guarded-tail/*", &constrained_routes_controller::tail);
        r.get("/guard-test/*", &constrained_routes_controller::tail, ruvia::where("*", constrained_routes_controller::public_tail));
        r.get("/named-star/:*", &constrained_routes_controller::tail, ruvia::where("*", constrained_routes_controller::admin));
        r.get("/guard-failure/:admin", &constrained_routes_controller::manage, ruvia::where("admin", constrained_routes_controller::unavailable));
        r.get("/guard-failure/*", &constrained_routes_controller::tail);
    }

private:
    static bool admin(std::string_view value) {
        return value == "console" || value == "a/b+c";
    }
    static bool item(std::string_view value) {
        return value == "42";
    }
    static bool public_tail(std::string_view value) {
        return value.empty() || value.starts_with("public/");
    }
    static bool unavailable(std::string_view) {
        throw std::runtime_error("unavailable path configuration");
    }

    ruvia::http_response ordinary(ruvia::buffered_context&) {
        return ruvia::response::text("ordinary");
    }
    ruvia::http_response manage(ruvia::buffered_context& c) {
        return ruvia::response::text(c.request().param("admin").value());
    }
    ruvia::http_response tail(ruvia::buffered_context& c) {
        return ruvia::response::text(std::string(c.request().param("admin").value_or("-")).append(":").append(c.request().param("*").value()));
    }
};

TEST(Ruvia, route_predicates_filter_the_candidate_set_before_method_and_options_resolution) {
    ruvia::test_app app;
    app.controller<constrained_routes_controller>();
    const auto denied = app.dispatch(ruvia::test_request::post("/api/v1/user/order/detail"));
    EXPECT_EQ(denied.status(), ruvia::http_status::method_not_allowed);
    EXPECT_EQ(denied.header("Allow"), "GET, HEAD, OPTIONS");
    for (const auto method : {"GET", "HEAD", "POST", "OPTIONS"}) {
        const auto miss = app.dispatch(ruvia::test_request::method(method, "/api/v1/disabled-admin/order/fetch"));
        EXPECT_EQ(miss.status(), ruvia::http_status::not_found) << method;
        EXPECT_FALSE(miss.header("Allow")) << method;
    }
    const auto enabled = app.dispatch(ruvia::test_request::post("/api/v1/%63onsole/order/detail"));
    EXPECT_EQ(enabled.body(), "console");
    const auto options = app.dispatch(ruvia::test_request::options("/api/v1/console/order/detail"));
    EXPECT_EQ(options.status(), ruvia::http_status::no_content);
    EXPECT_EQ(options.header("Allow"), "POST, OPTIONS");
    const auto encoded = app.dispatch(ruvia::test_request::get("/api/v1/a%2Fb+c/order/items/%34%32"));
    EXPECT_EQ(encoded.body(), "a/b+c");
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/api/v1/console/order/items/43")).status(), ruvia::http_status::not_found);
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/api/v1/user/order/items/42")).status(), ruvia::http_status::not_found);
}

TEST(Ruvia, route_predicates_preserve_precedence_restore_captures_and_fail_closed_on_exceptions) {
    ruvia::test_app app;
    app.controller<constrained_routes_controller>();
    for (const auto& [path, body] : {
             std::pair{"/guarded-shapes/console", "ordinary"},
             std::pair{"/guarded-shapes/a%2Fb+c", "a/b+c"},
             std::pair{"/guarded-shapes/else", "ordinary"},
             std::pair{"/guarded-tail/console/42", "console"},
             std::pair{"/guarded-tail/console/43", "-:console/43"},
             std::pair{"/guarded-tail/tenant/%70ublic/file", "tenant:public/file"},
             std::pair{"/guarded-tail/tenant", "tenant:"},
             std::pair{"/guard-test", "-:"},
             std::pair{"/named-star/a%2Fb+c", "-:a/b+c"},
         }) {
        const auto response = app.dispatch(ruvia::test_request::get(path));
        EXPECT_EQ(response.body(), body) << path;
    }
    for (const auto path : {"/guard-test/public%2Ffile", "/guard-test/public/a%5Cb"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(path)).status(), ruvia::http_status::not_found);
    }
    for (const auto method : {"GET", "OPTIONS"}) {
        const auto error = app.dispatch(ruvia::test_request::method(method, "/guard-failure/value"));
        EXPECT_EQ(error.status(), ruvia::http_status::internal_server_error);
        EXPECT_FALSE(error.header("Allow"));
    }
}

std::multiset<std::string_view> allow_methods(std::string_view v) {
    std::multiset<std::string_view> methods;
    for (std::size_t comma = 0; !v.empty();) {
        comma = v.find(',');
        auto tok = v.substr(0, comma);
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) {
            tok.remove_prefix(1);
        }
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) {
            tok.remove_suffix(1);
        }
        methods.insert(tok);
        v = comma == std::string_view::npos ? std::string_view{} : v.substr(comma + 1);
    }
    return methods;
}

ruvia::task<ruvia::http_response> api_miss(ruvia::context&) {
    co_return ruvia::response::body("api-miss", {.status_ = ruvia::http_status::not_found});
}

TEST(Ruvia, route_shapes_precedence_trailing_slash_scopes_dot_segments_and_url_for) {
    ruvia::test_app app;
    app.controller<route_shapes_controller>().use<route_shapes_hdr>("X-Route-Trace", "on").use_at<route_shapes_hdr>({.prefix_ = "/admin"}, "X-Route-Scope", "admin").use_at<route_shapes_hdr>({.prefix_ = "/assets/public"}, "X-Route-Scope", "public").use_at<route_shapes_hdr>({.prefix_ = "/assets/private"}, "X-Route-Scope", "private");

    constexpr std::tuple<std::string_view, std::string_view, std::string_view> ok_cases[]{
        {"/shapes/a/b", "a-wild:b", ""}, {"/shapes/a/b/c", "a-wild:b/c", ""}, {"/shapes/a", "a-wild:", ""}, {"/shapes/b/q", "b-param:q", ""}, {"/shapes/c/d", "pair:c/d", ""}, {"/shapes/w/1", "w-param:1", ""}, {"/shapes/w", "w-wild:", ""}, {"/shapes/w/1/2", "w-wild:1/2", ""}, {"/admin/panel", "panel:admin", "admin"}, {"/admin/panel/", "panel-slash:admin", "admin"}, {"/other/panel", "panel:other", ""}, {"/administrator/panel", "panel:administrator", ""}, {"/%61dmin/panel", "panel:admin", "admin"}, {"/admin%2Fx/panel", "panel:admin/x", ""}, {"/admin/settings", "settings:admin", "admin"}, {"/%61dmin/s%65ttings", "settings:admin", "admin"}, {"/assets/public", "asset:public", "public"}, {"/assets/public/app.js", "asset:public/app.js", "public"}, {"/assets/private/key", "asset:private/key", "private"}, {"/assets/publicity", "asset:publicity", ""}, {"/assets", "asset:", ""}, {"/assets/..key/.env", "asset:..key/.env", ""}, {"/slash/static", "static:bare", ""}, {"/slash/static/", "static:slash", ""}, {"/slash/42", "dyn:42", ""}, {"/slash/42/", "dyn-slash:42", ""}, {"/only/1", "only:1", ""}, {"/only-static", "only:static", ""}, {"/slash-links", "/ /slash/static/ /slash/7/ /slash/7 rejected", ""}
    };
    for (const auto& [path, body, scope] : ok_cases) {
        const auto res = app.dispatch(ruvia::test_request::get(path));
        EXPECT_TRUE(res.status() == ruvia::http_status::ok && res.body() == body && res.header("X-Route-Scope").value_or("") == scope && res.header("X-Route-Trace") == "on") << path;
    }
    for (const auto path : {"/shapes/w", "/shapes/w/1", "/shapes/w/1/2"}) {
        const auto res = app.dispatch(ruvia::test_request::post(path));
        EXPECT_TRUE(res.status() == ruvia::http_status::method_not_allowed && res.header("Allow") == "GET, HEAD, OPTIONS");
    }
    for (const auto path : {"/slash/42//", "/only/1/", "/only-static/", "/assets/public/../private/key", "/assets/public/%2E%2E/private/key", "/assets/./private/key", "/admin/panel/.", "/assets/%2e"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(path)).status(), ruvia::http_status::not_found) << path;
    }
    for (const auto bad : {"x:admin/panel", "x:/admin/panel"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(bad)).status(), ruvia::http_status::bad_request) << bad;
    }

    const auto body_of = [](ruvia::test_app& a, std::string_view p) {
        const auto r = a.dispatch(ruvia::test_request::get(p));
        return std::string(r.body());
    };
    ruvia::test_app double_app, unfin_app, fb_app;
    double_app.controller<route_shapes_controller>().use_at<route_shapes_double_next>({.prefix_ = "/admin"});
    unfin_app.use<route_shapes_unfinished>();
    fb_app.on_not_found_at({.prefix_ = "/api", .handler_ = &api_miss});
    EXPECT_THROW(fb_app.on_not_found_at({.prefix_ = "/%61pi/", .handler_ = &api_miss}), std::invalid_argument);
    fb_app.on_not_found_at({.prefix_ = "/%61pi/private", .handler_ = [](ruvia::context&) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::body("private-miss", {.status_ = ruvia::http_status::not_found});
    }}).on_not_found_at({.prefix_ = "/api%2Fprivate", .handler_ = [](ruvia::context&) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::body("encoded-slash-miss", {.status_ = ruvia::http_status::not_found});
    }});
    EXPECT_TRUE(double_app.dispatch(ruvia::test_request::get("/admin/panel")).status() == ruvia::http_status::internal_server_error && body_of(double_app, "/other/panel") == "panel:other" && unfin_app.dispatch(ruvia::test_request::get("/missing").set_header("Accept-Encoding", "*;q=0")).status() == ruvia::http_status::internal_server_error && body_of(fb_app, "/%61pi/missing") == "api-miss" && body_of(fb_app, "/api/private/missing") == "private-miss" && body_of(fb_app, "/api%2fprivate/missing") == "encoded-slash-miss");
}

struct observe_unmatched_allow final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    std::optional<std::string>* observed_{nullptr};
    explicit observe_unmatched_allow(std::optional<std::string>* out) noexcept :
        observed_(out) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
        co_await next();
        if (const auto* r = c.response().current()) {
            if (const auto allow = r->header("Allow")) {
                *observed_ = std::string(*allow);
            } else {
                observed_->reset();
            }
        }
    }
};

TEST(Ruvia, route_405_exposes_methods_and_respects_the_final_response) {
    constexpr std::uint32_t stream_allowed = ruvia::http_known_method_bit(ruvia::http_known_method::get) | ruvia::http_known_method_bit(ruvia::http_known_method::head) | ruvia::http_known_method_bit(ruvia::http_known_method::options);
    ruvia::http_error_value saved;
    std::optional<std::string> unmatched_seen_allow;
    ruvia::test_app app;
    app.controller<route_shapes_equivalence_controller>()
        .use<observe_unmatched_allow>(&unmatched_seen_allow)
        .on_error([&saved](ruvia::context& c, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
        saved = error.to_owned();
        const auto policy = c.request().header("X-Method-Policy");
        if (policy == "hide" && error.allowed_methods().known_mask() == stream_allowed && error.allowed_methods().extensions().empty()) {
            co_return ruvia::response::error(ruvia::http_status::not_found);
        }
        auto response = ruvia::response::error(error);
        if (policy == "custom") {
            response.header("aLLoW", "GET");
        } else if (policy == "disabled") {
            c.response().overrides().header("Allow", "");
        }
        co_return response;
    });
    static_assert(![]<typename t>(t* = nullptr) {
        return requires(t overrides) { overrides.status(ruvia::http_status::not_found); };
    }.template operator()<ruvia::context_response_overrides>());
    const auto denied = app.dispatch(ruvia::test_request::post("/equiv/stream"));
    EXPECT_EQ(denied.status(), ruvia::http_status::method_not_allowed);
    EXPECT_EQ(denied.header("Allow"), "GET, HEAD, OPTIONS");
    EXPECT_EQ(unmatched_seen_allow, "GET, HEAD, OPTIONS");
    EXPECT_EQ(saved.allowed_methods().known_mask(), stream_allowed);
    EXPECT_TRUE(saved.allowed_methods().extensions().empty());
    const auto custom = app.dispatch(ruvia::test_request::post("/equiv/stream").set_header("X-Method-Policy", "custom"));
    EXPECT_EQ(custom.header("Allow"), "GET");
    const auto disabled = app.dispatch(ruvia::test_request::post("/equiv/stream").set_header("X-Method-Policy", "disabled"));
    EXPECT_EQ(disabled.header("Allow"), "");
    const auto hidden = app.dispatch(ruvia::test_request::post("/equiv/stream").set_header("X-Method-Policy", "hide"));
    EXPECT_EQ(hidden.status(), ruvia::http_status::not_found);
    EXPECT_FALSE(hidden.header("Allow"));
    const auto extension = app.dispatch(ruvia::test_request::get("/indexed/a%2Fb"));
    const auto saved_copy = saved;
    const auto allowed = saved_copy.view().allowed_methods();
    EXPECT_TRUE(allowed.contains(ruvia::http_known_method::options));
    EXPECT_TRUE(allowed.contains("A-INDEX"));
    EXPECT_FALSE(allowed.contains("a-index"));
    ASSERT_EQ(allowed.extensions().size(), 2U);
    EXPECT_EQ(allowed.extensions()[0], "A-INDEX");
    EXPECT_EQ(allowed.extensions()[1], "Z-INDEX");
    EXPECT_EQ(extension.header("Allow"), "OPTIONS, A-INDEX, Z-INDEX");
    const auto unknown = app.dispatch(ruvia::test_request::method("UNREGISTERED", "/equiv/stream"));
    EXPECT_EQ(unknown.status(), ruvia::http_status::not_implemented);
    EXPECT_FALSE(saved.has_allowed_methods());
    EXPECT_TRUE(allowed.contains("Z-INDEX"));
    EXPECT_FALSE(unknown.header("Allow"));
}

TEST(Ruvia, route_shapes_percent_encoding_equivalence_extension_methods_and_allow_sets) {
    ruvia::test_app app;
    app.controller<route_shapes_equivalence_controller>();

    for (const auto path : {"/equiv/users/admin", "/equiv/users/%61dmin", "/equiv/users/adm%69n", "/equiv/users/%61%64%6D%69%6E", "/equiv/users/admin/x", "/equiv/users/%61dmin/x", "/equiv/files/caf%C3%A9", "/equiv/files/caf%c3%a9", "/equiv/colon/%3Aid", "/equiv/colon/%3aid", "/equiv/star/%2A"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(path)).status(), ruvia::http_status::forbidden) << path;
    }
    for (const auto& [path, body] : {std::pair{"/equiv/users/%41dmin", "user:Admin"}, std::pair{"/equiv/users/bob/x", "user:bob"}, std::pair{"/equiv/users/admin%2Fx", "user:admin/x"}, std::pair{"/equiv/files/caf%C3%A8", "file:caf\xC3\xA8"}, std::pair{"/equiv/colon/42", "user:42"}, std::pair{"/equiv/star/x", "user:-"}}) {
        const auto res = app.dispatch(ruvia::test_request::get(path));
        EXPECT_TRUE(res.status() == ruvia::http_status::ok && res.body() == body) << path;
    }

    const auto allow_of = [&](const ruvia::test_request& req) {
        const auto r = app.dispatch(req);
        return std::string(r.header("Allow").value_or(""));
    };
    const std::multiset<std::string_view> many_expected{"OPTIONS", "EXT-A", "EXT-B", "EXT-C", "EXT-D", "EXT-E", "EXT-F", "EXT-G", "EXT-H", "EXT-I", "EXT-J"};
    const auto opt_many = allow_of(ruvia::test_request::options("/equiv/many")), a1 = allow_of(ruvia::test_request::options("/indexed/a%2Fb")), a2 = allow_of(ruvia::test_request::method("A-INDEX", "/indexed/a/b")), a3 = allow_of(ruvia::test_request::options("/indexed/%61"));
    const auto get_many = app.dispatch(ruvia::test_request::get("/equiv/m%61ny"));
    EXPECT_TRUE(allow_methods(opt_many) == many_expected && get_many.status() == ruvia::http_status::method_not_allowed && allow_methods(get_many.header("Allow").value_or("")) == many_expected && app.dispatch(ruvia::test_request::method("EXT-J", "/equiv/many")).status() == ruvia::http_status::ok && allow_of(ruvia::test_request::options("/equiv/stream")) == "GET, HEAD, OPTIONS" && allow_of(ruvia::test_request::post("/equiv/stream")) == "GET, HEAD, OPTIONS");

    for (const auto& [method, path, body] : {std::tuple{"A-INDEX", "/indexed/a%2fb", "user:-"}, std::tuple{"Z-INDEX", "/indexed/a%2Fb", "guarded"}, std::tuple{"Z-INDEX", "/indexed/a/b", "file:-"}, std::tuple{"A-INDEX", "/indexed/a", "guarded"}, std::tuple{"Z-INDEX", "/indexed/z", "guarded"}, std::tuple{"A-INDEX-TAIL", "/indexed/m", "file:-"}}) {
        const auto res = app.dispatch(ruvia::test_request::method(method, path));
        EXPECT_TRUE(res.status() == ruvia::http_status::ok && res.body() == body) << method << " " << path;
    }
    for (const auto& [method, path, st] : {std::tuple{"A-INDEX", "/0-indexed", ruvia::http_status::not_found}, std::tuple{"A-INDEX", "/zz-indexed", ruvia::http_status::not_found}, std::tuple{"A-INDEX", "/indexed/a%2fbb", ruvia::http_status::not_found}, std::tuple{"A-INDEX", "/indexed/m", ruvia::http_status::method_not_allowed}, std::tuple{"A-INDEX-", "/indexed/a", ruvia::http_status::not_implemented}, std::tuple{"a-index", "/indexed/a", ruvia::http_status::not_implemented}, std::tuple{"000-NOT-REGISTERED-INDEX", "/indexed/a", ruvia::http_status::not_implemented}, std::tuple{"ZZZ-NOT-REGISTERED-INDEX", "/indexed/a", ruvia::http_status::not_implemented}}) {
        const auto res = app.dispatch(ruvia::test_request::method(method, path));
        EXPECT_TRUE(res.status() == st && (st == ruvia::http_status::method_not_allowed || !res.header("Allow").has_value())) << method << " " << path;
    }
    EXPECT_TRUE(allow_methods(a1) == (std::multiset<std::string_view>{"OPTIONS", "A-INDEX", "Z-INDEX"}) && allow_methods(a2) == (std::multiset<std::string_view>{"OPTIONS", "Z-INDEX"}) && allow_methods(a3) == (std::multiset<std::string_view>{"OPTIONS", "A-INDEX"}));
}

}  // namespace config_validation_route_shape_tests

namespace proxy_listener_test {
using namespace std::chrono_literals;

struct runtime final {
    asio::io_context io_;
    ruvia::blocking_pool pool_{{.thread_count_ = 1}};
    ruvia::worker_attachment attachment_{ruvia::worker_attachment(io_, {.blocking_pool_ = &pool_})};
    ruvia::worker_ref loop_{attachment_.worker()};
    std::jthread thread_{[this] {
        attachment_.run();
    }};
    template <typename T>
    auto run(ruvia::task<T> t) {
        return loop_.submit(std::move(t)).take_value().take_value();
    }
    ~runtime() {
        attachment_.request_stop();
        thread_.join();
        pool_.join();
    }
};

ruvia::task<void> identify(ruvia::request_stream& stream) {
    const auto remote = stream.transport().connection().endpoint_snapshot().remote();
    const std::string body = std::string(remote.address().to_string()) + ":" + std::to_string(remote.port().value()) + ":" + std::string(stream.transport().connection().client().address().to_string()) + (stream.transport().connection().via_trusted_proxy() ? ":trusted" : ":direct");
    if (auto writer = co_await stream.response().stream().commit()) {
        co_await writer->write(body);
        co_await std::move(*writer).finish();
    }
}

ruvia::task<void> echo(ruvia::server_connection& c) {
    while (auto bytes = co_await c.read()) {
        co_await c.write(*bytes);
    }
}

std::string head(std::uint16_t port, std::string_view forwarded = {}) {
    return "GET / HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\nConnection: close\r\n" + std::string(forwarded) + "\r\n";
}

std::string proxy_v2(bool local, std::uint16_t port) {
    std::string res("\r\n\r\n\0\r\nQUIT\n", 12);
    res.push_back(local ? '\x20' : '\x21');
    res.push_back('\x11');
    res.append("\0\x10", 2);
    const std::array<unsigned char, 16> addr{198, 51, 100, 23, 127, 0, 0, 1, 0x12, 0x34, static_cast<unsigned char>(port >> 8), static_cast<unsigned char>(port), 0xe0, 0, 1, 42};
    return res.append(reinterpret_cast<const char*>(addr.data()), addr.size());
}

ruvia::task<void> start(ruvia::http_server& server, ruvia::listen_config cfg, std::optional<ruvia::trusted_proxy_config> trusted = std::nullopt) {
    if (trusted) {
        server.set_trusted_proxies(std::move(*trusted));
    }
    server.append_listener(std::move(cfg));
    co_await server.start();
}

ruvia::task<void> adopt_read_prefix(ruvia::http_server& server, asio::ip::tcp::acceptor& acc, std::size_t bytes, std::optional<ruvia::ip_endpoint> remote = {}) {
    auto accepted = co_await ruvia::async_asio<asio::ip::tcp::socket>([&](auto h) {
        acc.async_accept(std::move(h));
    });
    if (accepted.code()) {
        throw std::system_error(accepted.code());
    }
    auto socket = std::move(accepted).take_value();
    std::vector<std::byte> prefix(bytes);
    const auto read = co_await ruvia::async_asio<std::size_t>([&](auto h) {
        asio::async_read(socket, asio::buffer(prefix), std::move(h));
    });
    if (read.code()) {
        throw std::system_error(read.code());
    }
    co_await server.adopt({.address_ = "127.0.0.1", .port_ = acc.local_endpoint().port()}, socket.release(), {.prefix_ = prefix, .remote_ = remote});
}

void expect_closed_empty(asio::ip::tcp::socket& peer) {
    std::error_code ec;
    EXPECT_TRUE(ruvia::test::read_to_end(peer, ec).empty() && (ec == asio::error::eof || ec == asio::error::connection_reset));
}

}  // namespace proxy_listener_test

TEST(Ruvia, proxy_listener_preface_trust_timeout_http3_and_tls_preface) {
    using namespace proxy_listener_test;
    runtime rt;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::mutex mu;
    std::vector<ruvia::connection_endpoints> admitted;
    std::vector<std::string> logged;
    ruvia::http_server server(rt.loop_, {.request_stream_ = &identify, .access_ = [&](const ruvia::access_log_record& r) noexcept {
        std::lock_guard lk(mu);
        logged.emplace_back(r.remote_address().to_string());
    }, .connection_admission_ = [&](const ruvia::connection_event& e) noexcept {
        std::lock_guard lk(mu);
        admitted.push_back(e.endpoint_snapshot());
        return true;
    }});
    rt.run(start(server, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream, .proxy_protocol_ = true}}, ruvia::trusted_proxy_config{.cidrs_ = {"203.0.113.0/24"}}));

    const auto req = head(port.endpoint().port(), "X-Forwarded-For: 192.0.2.77\r\n");
    EXPECT_NE(ruvia::test::exchange(io, port.endpoint(), "PROXY TCP4 203.0.113.9 192.0.2.55 4567 9\r\n" + req).find("203.0.113.9:4567:203.0.113.9:direct"), std::string::npos);
    EXPECT_NE(ruvia::test::exchange(io, port.endpoint(), proxy_v2(false, port.endpoint().port()) + req).find("198.51.100.23:4660:198.51.100.23:direct"), std::string::npos);
    EXPECT_NE(ruvia::test::exchange(io, port.endpoint(), proxy_v2(true, port.endpoint().port()) + req).find(":127.0.0.1:direct"), std::string::npos);
    {
        asio::ip::tcp::socket peer(io);
        peer.connect(port.endpoint());
        asio::write(peer, asio::buffer(req));
        expect_closed_empty(peer);
    }
    rt.run(server.shutdown());
    ASSERT_EQ(admitted.size(), 3U);
    EXPECT_TRUE(admitted[0].remote() == ruvia::ip_endpoint(*ruvia::ip_address::try_parse("203.0.113.9"), 4567) && admitted[1].remote() == ruvia::ip_endpoint(*ruvia::ip_address::try_parse("198.51.100.23"), 4660) && logged == (std::vector<std::string>{"203.0.113.9", "198.51.100.23", "127.0.0.1"}));

    for (const bool trust_peer : {false, true}) {
        ruvia::test::tcp_port_reservation p(io);
        ruvia::http_server srv(rt.loop_, {.request_stream_ = &identify});
        ruvia::trusted_proxy_config tp{.cidrs_ = {"10.0.0.1/32"}};
        if (trust_peer) {
            tp.cidrs_.emplace_back("127.0.0.1/32");
        }
        rt.run(start(srv, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = p.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream, .proxy_protocol_ = true}}, std::move(tp)));
        const auto resp = ruvia::test::exchange(io, p.endpoint(), "PROXY TCP4 10.0.0.1 127.0.0.1 4567 " + std::to_string(p.endpoint().port()) + "\r\n" + head(p.endpoint().port(), "X-Forwarded-For: 1.2.3.4\r\n"));
        EXPECT_NE(resp.find(trust_peer ? "10.0.0.1:4567:1.2.3.4:trusted" : "10.0.0.1:4567:10.0.0.1:direct"), std::string::npos);
        rt.run(srv.shutdown());
    }

    {
        ruvia::test::tcp_port_reservation p(io);
        ruvia::http_server srv(rt.loop_, {.request_stream_ = &identify}, {.request_header_timeout_ = 40ms, .header_completion_timeout_ = 60ms});
        rt.run(start(srv, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = p.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream, .proxy_protocol_ = true}}));
        asio::ip::tcp::socket peer(io);
        peer.connect(p.endpoint());
        asio::write(peer, asio::buffer("PROXY ", 6));
        const auto began = std::chrono::steady_clock::now();
        expect_closed_empty(peer);
        EXPECT_LT(std::chrono::steady_clock::now() - began, 2s);
        rt.run(srv.shutdown());
    }

    {
        ruvia::test::tcp_port_reservation p(io);
        const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
        ruvia::http_server srv(rt.loop_, {.request_stream_ = &identify});
        rt.run(start(srv, {.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = p.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = id.private_key_file()}}}}}, .dispatch_ = ruvia::http_dispatch::request_stream, .transport_ = ruvia::proxy_protocol{}}}));
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        ctx.load_verify_file(id.ca_file_.string());
        asio::ssl::stream<asio::ip::tcp::socket> peer(io, ctx);
        peer.set_verify_mode(asio::ssl::verify_peer);
        peer.next_layer().connect(p.endpoint());
        asio::write(peer.next_layer(), asio::buffer("PROXY TCP6 2001:db8::123 ::1 9876 " + std::to_string(p.endpoint().port()) + "\r\n"));
        peer.handshake(asio::ssl::stream_base::client);
        asio::write(peer, asio::buffer(head(p.endpoint().port())));
        EXPECT_NE(ruvia::test::read_to_end(peer).find("2001:db8::123:9876:2001:db8::123:direct"), std::string::npos);
        rt.run(srv.shutdown());
    }
}

TEST(Ruvia, adopted_prefix_split_tlvs_http_raw_tls_and_inbound_budget_accounting) {
    using namespace proxy_listener_test;
    runtime rt;
    asio::io_context io;

    // Split TLVs across adopted PROXY prefix.
    {
        asio::ip::tcp::acceptor acc(rt.io_, {asio::ip::address_v4::loopback(), 0});
        const auto ep = acc.local_endpoint();
        ruvia::http_server srv(rt.loop_, {.request_stream_ = &identify});
        rt.run([](ruvia::http_server& s, std::uint16_t p) -> ruvia::task<void> {
            co_await s.add_connection_service({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = p, .dispatch_ = ruvia::http_dispatch::request_stream, .proxy_protocol_ = true}});
            co_await s.start();
        }(srv, ep.port()));
        auto preface = proxy_v2(false, ep.port());
        preface.append("\x01\x00\x02h2", 5);
        preface[15] = static_cast<char>(preface.size() - 16);
        const auto req = head(ep.port());
        for (const auto split : {preface.size() - 3, preface.size() - 1}) {
            auto adopted = rt.loop_.submit(adopt_read_prefix(srv, acc, split)).take_value();
            EXPECT_NE(ruvia::test::exchange(io, ep, preface + req).find("198.51.100.23:4660"), std::string::npos);
            std::move(adopted).take_value();
        }
        preface[preface.size() - 3] = '\x03';
        auto adopted = rt.loop_.submit(adopt_read_prefix(srv, acc, preface.size() - 3)).take_value();
        asio::ip::tcp::socket peer(io);
        peer.connect(ep);
        asio::write(peer, asio::buffer(preface + req));
        std::move(adopted).take_value();
        expect_closed_empty(peer);
        rt.run(srv.shutdown());
    }

    // Adopted prefix replay for HTTP (+remote override), raw connection, and TLS.
    {
        asio::ip::tcp::acceptor http(rt.io_, {asio::ip::address_v4::loopback(), 0}), raw(rt.io_, {asio::ip::address_v4::loopback(), 0}), tls(rt.io_, {asio::ip::address_v4::loopback(), 0});
        const ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
        ruvia::http_server h_srv(rt.loop_, {.request_stream_ = &identify}), r_srv(rt.loop_, {.connection_ = &echo}), t_srv(rt.loop_, {.request_stream_ = &identify});
        rt.run([](ruvia::http_server& hs, std::uint16_t hp, ruvia::http_server& rs, std::uint16_t rp, ruvia::http_server& ts, std::uint16_t tp, const ruvia::test::tls_identity& tid) -> ruvia::task<void> {
            co_await hs.add_connection_service({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = hp, .dispatch_ = ruvia::http_dispatch::request_stream}});
            co_await rs.add_connection_service({.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = rp}});
            co_await ts.add_connection_service({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = tp, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = tid.ca_file_, .private_key_file_ = tid.private_key_file()}}}}}, .dispatch_ = ruvia::http_dispatch::request_stream}});
            co_await hs.start();
            co_await rs.start();
            co_await ts.start();
        }(h_srv, http.local_endpoint().port(), r_srv, raw.local_endpoint().port(), t_srv, tls.local_endpoint().port(), id));

        auto a1 = rt.loop_.submit(adopt_read_prefix(h_srv, http, 11, ruvia::ip_endpoint(*ruvia::ip_address::try_parse("192.0.2.123"), 444))).take_value();
        EXPECT_NE(ruvia::test::exchange(io, http.local_endpoint(), head(http.local_endpoint().port())).find("192.0.2.123:444:192.0.2.123:direct"), std::string::npos);
        std::move(a1).take_value();

        auto a2 = rt.loop_.submit(adopt_read_prefix(r_srv, raw, 4)).take_value();
        asio::ip::tcp::socket peer(io);
        peer.connect(raw.local_endpoint());
        asio::write(peer, asio::buffer("prefix-and-tail", 15));
        peer.shutdown(asio::ip::tcp::socket::shutdown_send);
        EXPECT_EQ(ruvia::test::read_to_end(peer), "prefix-and-tail");
        std::move(a2).take_value();

        auto a3 = rt.loop_.submit(adopt_read_prefix(t_srv, tls, 7)).take_value();
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        ctx.load_verify_file(id.ca_file_.string());
        asio::ssl::stream<asio::ip::tcp::socket> sec(io, ctx);
        sec.set_verify_mode(asio::ssl::verify_peer);
        sec.lowest_layer().connect(tls.local_endpoint());
        sec.handshake(asio::ssl::stream_base::client);
        asio::write(sec, asio::buffer(head(tls.local_endpoint().port())));
        EXPECT_NE(ruvia::test::read_to_end(sec).find("127.0.0.1"), std::string::npos);
        std::move(a3).take_value();
        rt.run(h_srv.shutdown());
        rt.run(r_srv.shutdown());
        rt.run(t_srv.shutdown());
    }

    // Worker inbound buffer budget enforced on adopt() and released on close.
    {
        asio::ip::tcp::acceptor h_acc(rt.io_, {asio::ip::address_v4::loopback(), 0}), c_acc(rt.io_, {asio::ip::address_v4::loopback(), 0});
        ruvia::worker_signal entered(rt.loop_), release(rt.loop_);
        std::atomic<bool> hold{true};
        ruvia::http_server srv(rt.loop_, {.request_stream_ = &identify, .connection_ = [&](ruvia::server_connection& c) -> ruvia::task<void> {
            if (hold.exchange(false, std::memory_order_acq_rel)) {
                entered.notify();
                co_await release.wait();
            }
            if (co_await c.read()) {
                co_await c.write(std::string_view("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"));
            }
        }},
            {.max_inbound_buffer_bytes_per_worker_ = 16384});
        rt.run([](ruvia::http_server& s, std::uint16_t hp, std::uint16_t cp) -> ruvia::task<void> {
            co_await s.add_connection_service({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = hp, .dispatch_ = ruvia::http_dispatch::request_stream}});
            co_await s.add_connection_service({.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = cp}});
            co_await s.start();
        }(srv, h_acc.local_endpoint().port(), c_acc.local_endpoint().port()));
        const auto adopt = [](ruvia::http_server& s, ruvia::listener_endpoint ep, ruvia::native_socket fd, std::string b) -> ruvia::task<void> {
            co_await s.adopt(ep, fd, {.prefix_ = ruvia::as_bytes(std::string_view(b))});
        };
        const ruvia::listener_endpoint h_ep{.address_ = "127.0.0.1", .port_ = h_acc.local_endpoint().port()}, c_ep{.address_ = "127.0.0.1", .port_ = c_acc.local_endpoint().port()};

        asio::ip::tcp::socket p_rej(io), p_ok(io), p1(io), p2(io), p3(io);
        p_rej.connect(h_acc.local_endpoint());
        EXPECT_THROW(rt.run(adopt(srv, h_ep, h_acc.accept().release(), std::string(20000, 'X'))), ruvia::inbound_buffer_limit_error);
        expect_closed_empty(p_rej);

        p_ok.connect(h_acc.local_endpoint());
        rt.run(adopt(srv, h_ep, h_acc.accept().release(), "GET "));
        asio::write(p_ok, asio::buffer("/ HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(h_ep.port_.value()) + "\r\nConnection: close\r\n\r\n"));
        EXPECT_TRUE(ruvia::test::read_to_end(p_ok).starts_with("HTTP/1.1 200"));

        p1.connect(c_acc.local_endpoint());
        rt.run(adopt(srv, c_ep, c_acc.accept().release(), std::string(9000, 'A')));
        rt.run([](ruvia::worker_signal& sig) -> ruvia::task<void> {
            co_await sig.wait();
        }(entered));

        p2.connect(c_acc.local_endpoint());
        EXPECT_THROW(rt.run(adopt(srv, c_ep, c_acc.accept().release(), std::string(9000, 'A'))), ruvia::inbound_buffer_limit_error);
        expect_closed_empty(p2);

        rt.run([](ruvia::worker_signal& sig) -> ruvia::task<void> {
            sig.notify();
            co_return;
        }(release));
        EXPECT_TRUE(ruvia::test::read_to_end(p1).starts_with("HTTP/1.1 200"));
        rt.run(srv.wait_connections_closed(c_ep));

        p3.connect(c_acc.local_endpoint());
        rt.run(adopt(srv, c_ep, c_acc.accept().release(), std::string(9000, 'B')));
        EXPECT_TRUE(ruvia::test::read_to_end(p3).starts_with("HTTP/1.1 200"));
        rt.run(srv.shutdown());
    }
}

TEST(Ruvia, standalone_dispatch_proxy_rate_limit_and_cross_host_listener_validation) {
    using namespace proxy_listener_test;
    runtime rt;
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);

    ruvia::http_server absent(rt.loop_), with_stream(rt.loop_, {.request_stream_ = &identify});
    for (auto* s : {&absent, &with_stream}) {
        rt.run(start(*s, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port()}}));
        EXPECT_TRUE(ruvia::test::exchange(io, port.endpoint(), head(port.endpoint().port())).starts_with("HTTP/1.1 404 "));
        rt.run(s->shutdown());
    }
    ruvia::http_server raw_only(rt.loop_, {.connection_ = &echo}), mismatch(rt.loop_, {.request_stream_ = &identify});
    EXPECT_THROW(rt.run(start(raw_only, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}})), std::invalid_argument);
    rt.run(raw_only.shutdown());
    EXPECT_THROW(rt.run(start(mismatch, {.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = port.endpoint().port()}})), std::invalid_argument);
    rt.run(mismatch.shutdown());

    std::unique_ptr<ruvia::http_server> rl_srv;
    rt.run([](ruvia::worker_ref loop, std::unique_ptr<ruvia::http_server>& target, std::uint16_t p) -> ruvia::task<void> {
        auto routes = std::make_shared<ruvia::router>(loop);
        routes->use(ruvia::rate_limit({.max_requests_ = 1, .window_ = std::chrono::minutes(1)}));
        class route_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.add("GET", "/", &route_controller::allowed);
            }

        private:
            ruvia::task<ruvia::http_response> allowed(ruvia::buffered_context&) {
                co_return ruvia::response::text("allowed");
            }
        };
        routes->controller<route_controller>();
        routes->freeze();
        target = std::make_unique<ruvia::http_server>(loop, ruvia::http_server_callbacks{.request_stream_ = [routes](ruvia::request_stream& s) {
            return routes->dispatch(s);
        }});
        co_await start(*target, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = p, .dispatch_ = ruvia::http_dispatch::request_stream, .proxy_protocol_ = true}});
    }(rt.loop_, rl_srv, port.endpoint().port()));
    const auto rl_req = [&](std::string_view src) {
        return ruvia::test::exchange(io, port.endpoint(), "PROXY TCP4 " + std::string(src) + " 127.0.0.1 4567 " + std::to_string(port.endpoint().port()) + "\r\n" + head(port.endpoint().port()));
    };
    EXPECT_TRUE(rl_req("198.51.100.10").starts_with("HTTP/1.1 200") && rl_req("198.51.100.10").starts_with("HTTP/1.1 429") && rl_req("198.51.100.11").starts_with("HTTP/1.1 200"));
    rt.run(rl_srv->shutdown());

    const auto verify_host = [](auto& host, ruvia::http_dispatch mode) {
        const auto cfg = [mode](std::uint16_t p, std::string_view addr = "127.0.0.1") {
            return ruvia::listen_config{.address_ = addr, .service_ = ruvia::http_service{.port_ = p, .dispatch_ = mode}};
        };
        host.clear_listeners();
        host.append_listener(cfg(18081));
        EXPECT_THROW(host.append_listener(cfg(18081)), std::invalid_argument);
        host.append_listener(cfg(18082));
        EXPECT_THROW(host.set_listeners(std::initializer_list<ruvia::listen_config>{}), std::invalid_argument);
        EXPECT_THROW(host.set_listeners({cfg(18083), cfg(18083)}), std::invalid_argument);
        EXPECT_THROW(host.append_listener(cfg(18081)), std::invalid_argument);
        host.set_listeners({cfg(18083), cfg(18084)});
        EXPECT_THROW(host.append_listener(cfg(18083)), std::invalid_argument);
        host.append_listener(cfg(18081));
        host.append_listener(cfg(18083, "::1"));
        EXPECT_THROW(host.append_listener(cfg(18083, "0:0:0:0:0:0:0:1")), std::invalid_argument);
        host.clear_listeners();
    };
    verify_host(ruvia::app(), ruvia::http_dispatch::routes);
    ruvia::http_server srv(rt.loop_, {.request_stream_ = &identify});
    rt.run([](ruvia::http_server& s, const auto& check) -> ruvia::task<void> {
        check(s, ruvia::http_dispatch::request_stream);
        co_await s.start();
        co_await s.shutdown();
    }(srv, verify_host));
    const std::array<ruvia::worker_ref, 1> loops{rt.loop_};
    ruvia::http_server_group group(loops, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = &identify};
    });
    verify_host(group, ruvia::http_dispatch::request_stream);
    rt.run(group.start(rt.loop_));
    rt.run(group.shutdown(rt.loop_));
}
