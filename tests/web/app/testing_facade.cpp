#include <gtest/gtest.h>

// The public in-memory testing facade must dispatch through the production
// pipeline: controller macros, route params, query/cookie access, model
// bodies with their 415/400 split, global middleware, prefix and app-wide
// fallbacks, url_for, worker state, and the automatic HEAD fallback -- all
// without a socket. These tests use ONLY public headers, exactly like an
// application's own test suite would.

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_server.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/request_stream.h"
#include "ruvia/security_middleware.h"
#include "ruvia/server_observation.h"
#include "ruvia/session.h"
#include "ruvia/test_app.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_wait.h"
#include "worker_task_fixture.h"
RUVIA_MODEL(testing_facade_echo, RUVIA_OPTIONAL_FIELD(value, ruvia::model_string));

RUVIA_MODEL(testing_facade_report, RUVIA_REQUIRED_FIELD(path, ruvia::model_string), RUVIA_REQUIRED_FIELD(count, std::uint64_t), RUVIA_REQUIRED_FIELD(tags, ruvia::model_array<ruvia::model_string>));

namespace testing_facade_core_tests {

struct testing_facade_counter final {
    testing_facade_counter() = default;
    testing_facade_counter(const testing_facade_counter&) = delete;
    testing_facade_counter& operator=(const testing_facade_counter&) = delete;
    testing_facade_counter(testing_facade_counter&&) = delete;
    testing_facade_counter& operator=(testing_facade_counter&&) = delete;

    int count_{0};
};

std::filesystem::path& testing_facade_file_path() {
    static std::filesystem::path path;
    return path;
}

std::optional<ruvia::static_root_snapshot>& testing_facade_static_root() {
    static std::optional<ruvia::static_root_snapshot> root;
    return root;
}
struct testing_facade_startup_failure_state final {};

template <std::size_t index>
class testing_facade_startup_state final {
public:
    testing_facade_startup_state(std::array<int, 3>& retirement_order, int& retired) noexcept :
        retirement_order_(retirement_order),
        retired_(retired) {}

    testing_facade_startup_state(testing_facade_startup_state&&) = delete;
    testing_facade_startup_state(const testing_facade_startup_state&) = delete;
    testing_facade_startup_state& operator=(const testing_facade_startup_state&) = delete;
    testing_facade_startup_state& operator=(testing_facade_startup_state&&) = delete;

    ~testing_facade_startup_state() {
        retirement_order_[index] = ++retired_;
    }

private:
    std::array<int, 3>& retirement_order_;
    int& retired_;
};

class testing_facade_startup_error final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class testing_facade_throwing_middleware final {
public:
    explicit testing_facade_throwing_middleware(int* attempts) {
        ++*attempts;
        throw testing_facade_startup_error("testing facade middleware startup failed");
    }

    ruvia::task<void> invoke(ruvia::context&, ruvia::next&) {
        co_return;
    }
};

class testing_facade_stamp final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Test-Stamp", "on");
        c.edit_response().header("X-Middleware-Method", c.request().method());
    }
};

// Registered with constructor arguments rather than default constructed, so it
// is deliberately not default constructible: the descriptor must carry the
// registration arguments to every instance the router builds.
class testing_facade_configured_stamp final {
public:
    testing_facade_configured_stamp(std::string_view name, int level) noexcept :
        name_(name),
        level_(level) {}

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Test-Configured", name_);
        c.edit_response().header("X-Test-Level", level_ == 2 ? "two" : "other");
    }

private:
    std::string_view name_;
    int level_;
};

struct testing_facade_user final {
    std::string_view name_;
    int level_{0};
};

// The pattern request-scoped bindings exist for: a middleware computes a value,
// owns it in its own coroutine frame, and publishes it to everything downstream
// of its next() for exactly that scope.
class testing_facade_auth final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        const testing_facade_user user_value{.name_ = c.request().header("X-User").value_or("anonymous"), .level_ = 2};
        const auto binding = c.state().bind(user_value);
        co_await next_value();
    }
};

// Stamps a header so a response shows whether this middleware ran at all.
class testing_facade_scoped final {
public:
    explicit testing_facade_scoped(std::string_view tag) noexcept :
        tag_(tag) {}

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Test-Scope", tag_);
    }

private:
    std::string_view tag_;
};

// Declares itself meaningful on a request that matched no route, the way
// security_headers_middleware does.
class testing_facade_always final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Test-Always", "on");
    }
};
class testing_facade_const_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) const {
        co_await next_value();
        c.edit_response().header("X-Const-Middleware", "yes");
    }
};

// Rejects requests under /guarded before reaching the answer.
class testing_facade_unmatched_reject final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        if (c.request().path().starts_with("/guarded")) {
            throw ruvia::http_protocol_error(ruvia::http_status::unauthorized, ruvia::static_text{"unauthorized"}, "unauthorized");
        }
        co_await next_value();
    }
};

// Each replaces a complete downstream response after next(): one by failing,
// one by responding.
class testing_facade_deny_after final {
public:
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next_value) {
        co_await next_value();
        throw ruvia::http_protocol_error(ruvia::http_status::forbidden, ruvia::static_text{"forbidden"}, "forbidden");
    }
};

class testing_facade_replace_after final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.respond(c.text("denied"));
    }
};

class testing_facade_policy_stamp final {
public:
    explicit testing_facade_policy_stamp(bool after) noexcept :
        after_(after) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        if (!after_) {
            c.response_overrides().header("X-Policy", "retained");
        }
        co_await next_value();
        if (after_) {
            c.response_overrides().header("X-Policy", "retained");
        }
    }

private:
    bool after_;
};

// Replaces a downstream response through context metadata assigned after next().
class testing_facade_forbid_after final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        const std::array headers{ruvia::http_header_view{"X-Test-Denied", "after"}};
        c.respond(c.text("denied", {.status_ = ruvia::http_status::forbidden, .headers_ = headers}));
    }
};

// Post-processes a downstream response after next(), then fails.
class testing_facade_stamp_then_fail final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Test-After", "1");
        throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "conflict");
    }
};

int all_path_evaluations = 0;
int on_path_evaluations = 0;

std::string_view counted_all_path() {
    ++all_path_evaluations;
    return "/counted-all";
}

std::string_view counted_on_path() {
    ++on_path_evaluations;
    return "/counted-on";
}

class testing_facade_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/t")
    RUVIA_ROUTES_BEGIN(testing_facade_controller)
    RUVIA_GET("/hello", hello);
    RUVIA_ALL(counted_all_path(), hello);
    RUVIA_ON((::ruvia::http_known_method::put, ::ruvia::http_known_method::delete_), (counted_on_path()), hello);
    RUVIA_GET("/users/:id", user);
    RUVIA_GET("/empty//:id", user);
    RUVIA_GET("/slash-link", slash_link);
    RUVIA_GET("/tree/*", tree);
    RUVIA_GET("/dot-links", dot_links);
    RUVIA_GET("/head/:id", head_metadata, testing_facade_stamp);
    RUVIA_GET("/greet", greet);
    RUVIA_GET("/link", link);
    RUVIA_GET("/count", count);
    RUVIA_POST("/echo", echo, ruvia::json_body<testing_facade_echo>);
    RUVIA_GET("/boom", boom);
    RUVIA_GET("/whoami", whoami, testing_facade_auth);
    RUVIA_GET("/whoami-unbound", whoami_unbound);
    RUVIA_GET("/report", report);
    RUVIA_GET("/large", large);
    RUVIA_GET("/worker", worker);
    RUVIA_GET("/partial", partial);
    RUVIA_GET("/subrequest", subrequest);
    RUVIA_GET("/sub-json", sub_json);
    RUVIA_GET("/sub-file", sub_file);
    RUVIA_GET("/sub-static", sub_static);
    RUVIA_GET("/sub-static/:name", sub_static_named);
    RUVIA_POST("/sub-stream", sub_stream);
    RUVIA_GET("/sub-checks", sub_checks);
    RUVIA_GET("/sub-refused-file", sub_refused_file);
    RUVIA_GET("/typed/:id/:active", typed_inputs);
    RUVIA_GET("/captures/:literal/:escaped/:tail", captures);
    RUVIA_GET("/repeated/:id/:id", repeated_captures);
    RUVIA_POST("/json-array", json_array);
    RUVIA_GET("/const-handler", const_handler, testing_facade_const_middleware);
    RUVIA_GET("/conn-info", conn_info_handler);
    RUVIA_CONNECT("example.com:443", connect_authority);
    RUVIA_METHOD("PROPFIND", "/files", propfind);
    RUVIA_METHOD("PURGE", "/files", purge);
    RUVIA_GET("/session-clear", clear_session);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> boom(ruvia::context&) {
        throw std::runtime_error("boom");
        co_return ruvia::http_response{};
    }

    ruvia::task<ruvia::http_response> hello(ruvia::context& c) {
        co_return c.text("hello");
    }

    // Relays a subrequest named by the query as status and body; X-Test-Relayed
    // tells a relayed answer from a failure escaping dispatch().
    ruvia::task<ruvia::http_response> subrequest(ruvia::context& c) {
        std::string method(c.request().query("method").value_or("GET"));
        std::string target(c.request().query("target").value_or("/"));
        auto pending = c.dispatch({
            .method_ = method,
            .target_ = target,
        });
        method.assign("PUT");
        target.assign("/mutated");
        auto child = co_await std::move(pending);
        const std::array headers{ruvia::http_header_view{"X-Test-Relayed", "1"}};
        const auto address = reinterpret_cast<std::uintptr_t>(child.body().data());
        const auto size = child.body().size();
        auto response = c.text(std::move(child).take_body(), {.status_ = child.status(), .headers_ = headers});
        EXPECT_TRUE(child.body().empty());
        if (size >= 4096) {
            EXPECT_EQ(reinterpret_cast<std::uintptr_t>(response.body().data()), address);
        }
        co_return response;
    }

    ruvia::task<ruvia::http_response> sub_json(ruvia::context& c) {
        auto pending = [&c] {
            const std::string name("X-Test-Independent");
            const std::string value("retained");
            const std::array fields{
                ruvia::http_header_view{name, value},
                ruvia::http_header_view{"X-Empty", {}},
                ruvia::http_header_view{"Content-Type", "application/json"},
            };
            const auto json = ruvia::as_bytes(R"({"value":"from byte storage"})");
            return c.dispatch({.method_ = "POST", .target_ = "/t/echo", .headers_ = fields, .body_ = std::vector<std::byte>(json.begin(), json.end())});
        }();
        auto child = co_await std::move(pending);
        const auto status = child.status();
        co_return c.response_body(std::move(child).take_body(), {.status_ = status});
    }

    // A representation-specific answer whose metadata describes only its own body.
    ruvia::task<ruvia::http_response> partial(ruvia::context& c) {
        static const std::array headers{
            ruvia::http_header_view{"Content-Range", "bytes 0-3/10"},
            ruvia::http_header_view{"ETag", "\"v1\""},
            ruvia::http_header_view{"Cache-Control", "public, max-age=60"},
            ruvia::http_header_view{"Content-Type", "application/octet-stream"},
        };
        co_return c.response_body("abcd", {.status_ = ruvia::http_status::partial_content, .headers_ = headers});
    }

    ruvia::task<ruvia::http_response> user(ruvia::context& c) {
        co_return c.response_body(c.request().param("id").value_or("?"));
    }

    ruvia::task<ruvia::http_response> captures(ruvia::context& c) {
        const auto request = c.request();
        if (request.query("order") == "scalar") {
            EXPECT_EQ(request.param("literal"), "plain");
        }
        std::string body;
        for (const auto& field : request.param_fields()) {
            body.append(field.name()).append("=").append(field.value()).append(";");
        }
        body.append(request.param("escaped").value_or("?"));
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> repeated_captures(ruvia::context& c) {
        const auto request = c.request();
        const auto first = request.param("id");
        const auto typed = request.param<int>("id");
        const auto& fields = request.param_fields();
        EXPECT_EQ(first, "12");
        EXPECT_EQ(typed.value(), 12);
        EXPECT_EQ(fields.get("id"), first);
        EXPECT_EQ(request.param("id"), first);
        std::string body;
        for (const auto& field : fields) {
            body.append(field.name()).append("=").append(field.value()).append(";");
        }
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> head_metadata(ruvia::context& c) {
        const std::array headers{
            ruvia::http_header_view{"X-Handler-Method", c.request().method()},
            ruvia::http_header_view{"X-Route-Param", c.request().param("id").value_or("?")},
        };
        co_return c.text("payload", {.headers_ = headers});
    }

    ruvia::task<ruvia::http_response> greet(ruvia::context& c) {
        std::string reply;
        reply.append(c.request().query("name").value_or("nobody"));
        reply.push_back('/');
        reply.append(c.request().cookie("sid").value_or("no-sid"));
        co_return c.response_body(std::move(reply));
    }

    ruvia::task<ruvia::http_response> link(ruvia::context& c) {
        co_return c.response_body(c.url_for("/t/users/:id", {"9"}));
    }

    ruvia::task<ruvia::http_response> count(ruvia::context& c) {
        auto& counter = c.worker_state<testing_facade_counter>();
        ++counter.count_;
        std::string reply;
        reply.append(std::to_string(counter.count_));
        co_return c.response_body(std::move(reply));
    }

    ruvia::task<ruvia::http_response> echo(ruvia::context& c, const testing_facade_echo& body) {
        const auto value = body.get<"value">().has_value() ? body.get<"value">()->view() : std::string_view("missing");
        if (const auto independent = c.request().header("X-Test-Independent")) {
            std::string reply;
            reply.append(*independent);
            reply.push_back('/');
            reply.append(value);
            co_return c.response_body(std::move(reply));
        }
        co_return c.response_body(value);
    }

    ruvia::task<ruvia::http_response> propfind(ruvia::context& c) {
        co_return c.response_body(c.request().method());
    }

    ruvia::task<ruvia::http_response> purge(ruvia::context& c) {
        co_return c.response_body(std::string_view("purged"));
    }

    ruvia::task<ruvia::http_response> clear_session(ruvia::context& c) {
        ruvia::session(c).clear();
        co_return c.response_body("cleared");
    }

    ruvia::task<ruvia::http_response> whoami(ruvia::context& c) {
        const auto& user_value = c.state().get<testing_facade_user>();
        std::string reply;
        reply.append(user_value.name_);
        reply.push_back('/');
        reply.append(std::to_string(user_value.level_));
        co_return c.response_body(std::move(reply));
    }

    // Runtime-sized collections stay inside a statically declared response
    // schema; JSON output never bypasses the model boundary.
    ruvia::task<ruvia::http_response> report(ruvia::context& c) {
        const std::string_view tags[] = {"a\"quoted", "b"};
        testing_facade_report report;
        report.set<"path">(c.request().path());
        report.set<"count">(static_cast<std::uint64_t>(std::size(tags)));
        auto& report_tags = report.ensure<"tags">();
        report_tags.reserve(std::size(tags));
        for (const auto tag : tags) {
            report_tags.emplace_back(tag);
        }
        co_return c.json(report);
    }

    ruvia::task<ruvia::http_response> large(ruvia::context& c) {
        std::string body;
        const auto fill = c.request().query("fill").value_or("x");
        body.assign(1024 * 1024, fill.empty() ? 'x' : fill.front());
        co_return c.response_body(std::move(body));
    }

    ruvia::task<ruvia::http_response> worker(ruvia::context& c) {
        std::string state_value;
        state_value.append(c.worker().valid() ? "valid" : "invalid");
        state_value.push_back('/');
        state_value.append(c.worker().is_current() ? "current" : "foreign");
        co_return c.response_body(std::move(state_value));
    }

    // No auth middleware on this route, so nothing is bound and the lookup
    // throws std::logic_error.
    ruvia::task<ruvia::http_response> whoami_unbound(ruvia::context& c) {
        try {
            (void)c.state().get<testing_facade_user>();
            co_return c.response_body("bound");
        } catch (const std::logic_error&) {
            co_return c.response_body("unbound");
        }
    }
    ruvia::task<ruvia::http_response> typed_inputs(ruvia::context& c) const {
        const auto id_res = c.request().param<std::uint32_t>("id");
        if (!id_res) {
            co_return c.error_response(id_res.error());
        }
        const auto active_res = c.request().param<bool>("active");
        if (!active_res) {
            co_return c.error_response(active_res.error());
        }
        const auto page_res = c.request().query<std::int64_t>("page");
        if (!page_res) {
            co_return c.error_response(page_res.error());
        }
        const auto verbose_res = c.request().query<bool>("verbose");
        if (!verbose_res) {
            co_return c.error_response(verbose_res.error());
        }
        const auto id = id_res->value_or(0);
        const auto active = active_res->value_or(false);
        const auto page = page_res->value_or(1);
        const auto verbose = verbose_res->value_or(false);
        const testing_facade_user* optional_user = nullptr;
        try {
            optional_user = &c.state().get<testing_facade_user>();
        } catch (const std::logic_error&) {
        }
        const std::string_view span_args[] = {"12", "true"};
        std::string reply;
        reply.append(std::to_string(id));
        reply.push_back(':');
        reply.append(active ? "1" : "0");
        reply.push_back(':');
        reply.append(std::to_string(page));
        reply.push_back(':');
        reply.append(verbose ? "1" : "0");
        reply.push_back(':');
        reply.append(optional_user == nullptr ? "none" : optional_user->name_);
        reply.push_back(':');
        reply.append(c.url_for("/t/typed/:id/:active", std::span<const std::string_view>(span_args)));
        co_return c.text(std::move(reply));
    }

    ruvia::task<ruvia::http_response> json_array(ruvia::context& c) const {
        const auto raw = co_await c.read_body_text_view();
        auto parsed = ruvia::parse_json<ruvia::model_array<ruvia::model_string>>(raw);
        if (!parsed.has_value()) {
            co_return c.error_response({.status_ = ruvia::http_status::bad_request, .code_ = "invalid_json", .message_ = parsed.error().message(), .validation_issues_ = parsed.error().issues()});
        }
        auto items = std::move(*parsed);
        items.emplace_back("tail");
        co_return c.json(items);
    }

    ruvia::task<ruvia::http_response> const_handler(ruvia::context& c) const {
        const testing_facade_user* user_ptr = nullptr;
        try {
            user_ptr = &c.state().get<testing_facade_user>();
        } catch (const std::logic_error&) {
        }
        co_return c.text(user_ptr == nullptr ? "const-ok" : user_ptr->name_);
    }

    ruvia::task<ruvia::http_response> conn_info_handler(ruvia::context& c) const {
        std::string reply;
        reply.append(c.connection().remote().address().to_string());
        reply.push_back(':');
        reply.append(std::to_string(c.connection().remote().port().value()));
        reply.push_back('/');
        reply.append(c.connection().client().address().to_string());
        reply.push_back('/');
        reply.append(c.connection().via_trusted_proxy() ? "proxy" : "direct");
        reply.push_back('/');
        reply.append(c.connection().plain() != nullptr ? "plain" : "tls");
        co_return c.text(std::move(reply));
    }

    ruvia::task<ruvia::http_response> slash_link(ruvia::context& c) {
        co_return c.response_body(c.url_for("/t/empty//:id", {"456"}));
    }

    ruvia::task<ruvia::http_response> tree(ruvia::context& c) {
        co_return c.response_body(c.request().param("*").value_or("?"));
    }

    ruvia::task<ruvia::http_response> dot_links(ruvia::context& c) {
        const auto rejects = [&c](std::string_view pattern, std::string_view value) {
            try {
                (void)c.url_for(pattern, {value});
            } catch (const std::invalid_argument&) {
                return true;
            }
            return false;
        };
        static constexpr std::string_view cases[][2] = {{"/t/users/:id", "."}, {"/t/users/:id", ".."}, {"/t/tree/*", "."}, {"/t/tree/*", ".."}, {"/t/tree/*", "./a"}, {"/t/tree/*", "a/../b"}, {"/t/tree/*", "a/."}, {"/t/tree/*", "a\\b"}, {"example.com:443", "a"}};
        std::string reply;
        for (const auto& entry : cases) {
            reply.push_back(rejects(entry[0], entry[1]) ? 'x' : '-');
        }
        reply.push_back(' ');
        reply.append(c.url_for("/t/tree/*", {"a.b/..c/.d"}));
        // Below the root a leading '/' is an empty segment the matcher strips
        // again, so the value round-trips.
        reply.push_back(' ');
        reply.append(c.url_for("/t/tree/*", {"/a"}));
        co_return c.response_body(std::move(reply));
    }

    ruvia::task<void> connect_authority(ruvia::upgraded_context&, ruvia::http_tunnel&) {
        co_return;
    }

    ruvia::task<ruvia::http_response> sub_file(ruvia::context& c) {
        co_return co_await c.file({.path_ = testing_facade_file_path()});
    }

    ruvia::task<ruvia::http_response> sub_static(ruvia::context& c) {
        co_return co_await c.static_file(*testing_facade_static_root(), {.relative_path_ = "asset.txt"});
    }

    ruvia::task<ruvia::http_response> sub_static_named(ruvia::context& c) {
        co_return co_await c.static_file(*testing_facade_static_root(), {.relative_path_ = c.request().param("name").value_or("")});
    }

    ruvia::task<void> sub_stream(ruvia::context& c) {
        c.respond(c.text("stream"));
        co_return;
    }

    ruvia::task<ruvia::http_response> sub_checks(ruvia::context& c) {
        bool stream_rejected = false;
        try {
            (void)co_await c.dispatch({.method_ = "POST", .target_ = "/t/sub-stream", .body_ = "abc"});
        } catch (const std::logic_error&) {
            stream_rejected = true;
        }
        bool multipart_file_rejected = false;
        try {
            const ruvia::http_header_view range_headers[] = {{"Range", "bytes=0-1, 4-5"}};
            (void)co_await c.dispatch({
                .method_ = "GET",
                .target_ = "/t/sub-file",
                .headers_ = range_headers,
            });
        } catch (const std::logic_error&) {
            multipart_file_rejected = true;
        }
        // Connection-specific fields (RFC 9110 section 7.6.1) belong to the
        // protocol, like framing fields; a subrequest cannot supply them.
        bool connection_fields_rejected = true;
        for (const auto name : {"TE", "Keep-Alive", "Proxy-Connection", "Transfer-Encoding"}) {
            const ruvia::http_header_view connection_headers[] = {{name, "trailers"}};
            try {
                (void)co_await c.dispatch({
                    .method_ = "GET",
                    .target_ = "/t/hello",
                    .headers_ = connection_headers,
                });
                connection_fields_rejected = false;
            } catch (const std::invalid_argument&) {
            }
        }
        std::array<ruvia::http_header_view, 17> encoding_headers;
        encoding_headers.fill({"X-Test-Field", "present"});
        encoding_headers.back() = {"Accept-Encoding", "identity;q=0"};
        const auto not_acceptable = co_await c.dispatch({
            .method_ = "GET",
            .target_ = "/t/hello",
            .headers_ = encoding_headers,
        });
        std::string reply;
        reply.push_back(stream_rejected ? '1' : '0');
        reply.push_back(multipart_file_rejected ? '1' : '0');
        reply.push_back(not_acceptable.status() == ruvia::http_status::not_acceptable ? '1' : '0');
        reply.push_back(connection_fields_rejected ? '1' : '0');
        co_return c.response_body(std::move(reply));
    }

    // A refused coding turns the buffered /t/hello answer into a 406 from the
    // error handler, which this case's handler answers with a file: a shape
    // dispatch cannot deliver, whichever step produced it.
    ruvia::task<ruvia::http_response> sub_refused_file(ruvia::context& c) {
        const ruvia::http_header_view encoding_headers[] = {{"Accept-Encoding", "identity;q=0"}};
        try {
            const auto refused = co_await c.dispatch({
                .method_ = "GET",
                .target_ = "/t/hello",
                .headers_ = encoding_headers,
            });
            std::string reply("delivered:");
            reply.append(std::to_string(refused.body().size()));
            co_return c.response_body(std::move(reply));
        } catch (const std::logic_error&) {
            co_return c.response_body("rejected");
        }
    }
};

ruvia::task<ruvia::http_response> facade_not_found(ruvia::context& c) {
    co_return c.response_body("custom-miss", {.status_ = ruvia::http_status::not_found});
}

ruvia::task<ruvia::http_response> api_scoped_miss(ruvia::context& c) {
    co_return c.response_body("api-miss", {.status_ = ruvia::http_status::not_found});
}

ruvia::task<ruvia::http_response> facade_error(ruvia::context& c, ruvia::http_error_view error) {
    co_return c.response_body("custom-error", {.status_ = error.status()});
}

TEST(Ruvia, testing_facade_multi_route_paths_are_evaluated_once_per_registration) {
    const auto all_before = all_path_evaluations;
    const auto on_before = on_path_evaluations;
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    const auto all_response = app.dispatch(ruvia::test_request::get("/t/counted-all"));
    EXPECT_EQ(all_response.body(), std::string_view("hello"));
    const auto on_response = app.dispatch(ruvia::test_request::put("/t/counted-on"));
    EXPECT_EQ(on_response.body(), std::string_view("hello"));
    EXPECT_TRUE(all_path_evaluations > all_before);
    EXPECT_EQ(all_path_evaluations - all_before, on_path_evaluations - on_before);
}

TEST(Ruvia, testing_facade_dispatches_routes_params_query_and_cookies) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    const auto hello = app.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_TRUE(hello.status() == ruvia::http_status::ok);
    EXPECT_EQ(hello.body(), std::string_view("hello"));

    const auto user_value = app.dispatch(ruvia::test_request::get("/t/users/42"));
    EXPECT_EQ(user_value.body(), std::string_view("42"));

    const auto greet = app.dispatch(ruvia::test_request::get("/t/greet?name=ada").cookie("sid", "s-1"));
    EXPECT_EQ(greet.body(), std::string_view("ada/s-1"));

    const auto absolute = app.dispatch(ruvia::test_request::get("http://example.test/t/hello").set_header("Host", "stale.example"));
    EXPECT_TRUE(absolute.status() == ruvia::http_status::ok);
    EXPECT_EQ(absolute.body(), std::string_view("hello"));

    const auto server_wide_options = app.dispatch(ruvia::test_request::options("http://example.test").set_header("Host", "stale.example"));
    EXPECT_TRUE(server_wide_options.status() == ruvia::http_status::no_content);

    const auto link = app.dispatch(ruvia::test_request::get("/t/link"));
    EXPECT_EQ(link.body(), std::string_view("/t/users/9"));

    const auto worker_value = app.dispatch(ruvia::test_request::get("/t/worker"));
    EXPECT_EQ(worker_value.body(), std::string_view("valid/current"));

    // The automatic HEAD fallback answers with the GET status and no body.
    // Writer-synthesized framing headers (Content-Length, Date) are not part
    // of the in-memory dispatch product.
    const auto head = app.dispatch(ruvia::test_request::head("/t/hello"));
    EXPECT_TRUE(head.status() == ruvia::http_status::ok);
    EXPECT_TRUE(head.body().empty());
}

TEST(Ruvia, testing_facade_head_fallback_preserves_request_method_and_route_params) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    const auto get = app.dispatch(ruvia::test_request::get("/t/head/42"));
    EXPECT_TRUE(get.status() == ruvia::http_status::ok);
    EXPECT_EQ(get.body(), std::string_view("payload"));
    EXPECT_EQ(get.header("X-Handler-Method").value_or(""), std::string_view("GET"));
    EXPECT_EQ(get.header("X-Middleware-Method").value_or(""), std::string_view("GET"));

    const auto head = app.dispatch(ruvia::test_request::head("/t/head/42"));
    EXPECT_TRUE(head.status() == ruvia::http_status::ok);
    EXPECT_TRUE(head.body().empty());
    EXPECT_EQ(head.header("X-Handler-Method").value_or(""), std::string_view("HEAD"));
    EXPECT_EQ(head.header("X-Middleware-Method").value_or(""), std::string_view("HEAD"));
    EXPECT_EQ(head.header("X-Route-Param").value_or(""), std::string_view("42"));
    EXPECT_EQ(head.header("X-Test-Stamp").value_or(""), std::string_view("on"));
}

TEST(Ruvia, testing_facade_rejects_invalid_request_line_targets) {
    ruvia::test_app app;

    EXPECT_TRUE(app.dispatch(ruvia::test_request::get("/bad path")).status() == ruvia::http_status::bad_request);
    EXPECT_TRUE(app.dispatch(ruvia::test_request::get("*")).status() == ruvia::http_status::bad_request);
    EXPECT_TRUE(app.dispatch(ruvia::test_request::get("/bad%zz")).status() == ruvia::http_status::bad_request);
    EXPECT_TRUE(app.dispatch(ruvia::test_request::method("BAD(METHOD", "/")).status() == ruvia::http_status::bad_request);
}

TEST(Ruvia, testing_facade_rejects_invalid_request_headers) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    EXPECT_TRUE(app.dispatch(ruvia::test_request::get("/t/hello").set_header("Bad Header", "x")).status() == ruvia::http_status::bad_request);
    EXPECT_TRUE(app.dispatch(ruvia::test_request::get("/t/hello").set_header("X-Bad", std::string_view("a\rb", 3))).status() == ruvia::http_status::bad_request);
    const auto independent = app.dispatch(ruvia::test_request::post("/t/echo").json(R"({"value":"body"})").append_header("Content-Length", "5").append_header("Content-Length", "6").append_header("Transfer-Encoding", "chunked").set_header("X-Test-Independent", "header"));
    EXPECT_TRUE(independent.status() == ruvia::http_status::ok);
    EXPECT_EQ(independent.body(), std::string_view("header/body"));

    auto many = ruvia::test_request::get("/t/hello");
    for (std::size_t i = 0; i < 80; ++i) {
        many.append_header("X-Test", "v");
    }
    EXPECT_TRUE(app.dispatch(many).status() == ruvia::http_status::ok);

    const std::string oversized_header_value(ruvia::max_http_header_bytes, 'x');
    EXPECT_TRUE(app.dispatch(ruvia::test_request::get("/t/hello").set_header("X-Big", oversized_header_value)).status() == ruvia::http_status::request_header_fields_too_large);
}

TEST(Ruvia, testing_facade_rejects_unsupported_expectation_before_dispatch) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    auto request = ruvia::test_request::post("/t/echo").json(R"({"value":"ready"})").set_header("Expect", "100-continue");
    const auto accepted = app.dispatch(request);
    ASSERT_EQ(accepted.status(), ruvia::http_status::ok);
    EXPECT_EQ(accepted.body(), "ready");

    request.append_header("eXpEcT", "preferred-report");
    const auto rejected = app.dispatch(request);
    EXPECT_EQ(rejected.status(), ruvia::http_status::expectation_failed);
    EXPECT_NE(rejected.body().find("unsupported_expectation"), std::string_view::npos);
}

TEST(Ruvia, testing_facade_runs_model_bodies_with_media_type_split) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    const auto ok = app.dispatch(ruvia::test_request::post("/t/echo").json(R"({"value":"hi"})"));
    EXPECT_TRUE(ok.status() == ruvia::http_status::ok);
    EXPECT_EQ(ok.body(), std::string_view("hi"));

    const auto wrong_type = app.dispatch(ruvia::test_request::post("/t/echo").body(R"({"value":"hi"})", "text/plain"));
    EXPECT_TRUE(wrong_type.status() == ruvia::http_status::unsupported_media_type);

    const auto bad_body = app.dispatch(ruvia::test_request::post("/t/echo").json("{not-json"));
    EXPECT_TRUE(bad_body.status() == ruvia::http_status::bad_request);
}

TEST(Ruvia, testing_facade_applies_app_level_configuration) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use<testing_facade_stamp>().on_not_found(&facade_not_found).on_not_found_at({.prefix_ = "/api", .handler_ = &api_scoped_miss});
    app.use_worker_state<testing_facade_counter>();

    // Global middleware wraps every matched route.
    const auto stamped = app.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_EQ(stamped.header("X-Test-Stamp").value_or(""), std::string_view("on"));

    // Worker state persists across requests on the same test_app.
    const auto first_count = app.dispatch(ruvia::test_request::get("/t/count"));
    EXPECT_EQ(first_count.body(), std::string_view("1"));
    const auto second_count = app.dispatch(ruvia::test_request::get("/t/count"));
    EXPECT_EQ(second_count.body(), std::string_view("2"));

    // Prefix fallback wins under its scope; the app-wide one covers the rest.
    const auto scoped_miss = app.dispatch(ruvia::test_request::get("/api/missing"));
    EXPECT_EQ(scoped_miss.body(), std::string_view("api-miss"));
    const auto global_miss = app.dispatch(ruvia::test_request::get("/nope"));
    EXPECT_EQ(global_miss.body(), std::string_view("custom-miss"));

    // 405 keeps flowing through the production fallback path too.
    const auto not_allowed = app.dispatch(ruvia::test_request::delete_("/t/hello"));
    EXPECT_TRUE(not_allowed.status() == ruvia::http_status::method_not_allowed);

    // The route table is sealed after the first request.
    bool sealed = false;
    try {
        app.use<testing_facade_stamp>();
    } catch (const std::logic_error&) {
        sealed = true;
    }
    EXPECT_TRUE(sealed);
}

TEST(Ruvia, testing_facade_retains_startup_failure_without_retrying) {
    struct startup_middleware final {
        startup_middleware(std::array<int, 3>& order, int& retired) noexcept :
            lifetime_(order, retired) {}

        ruvia::task<void> invoke(ruvia::context&, ruvia::next& next_value) {
            co_await next_value();
        }

        testing_facade_startup_state<2> lifetime_;
    };

    int factory_calls = 0;
    int retired = 0;
    std::array<int, 3> retirement_order{};
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use<startup_middleware>(std::ref(retirement_order), std::ref(retired));
    app.use_worker_state<testing_facade_startup_state<0>>([&retirement_order, &retired] {
        return testing_facade_startup_state<0>(retirement_order, retired);
    });
    app.use_worker_state<testing_facade_startup_state<1>>([&retirement_order, &retired] {
        return testing_facade_startup_state<1>(retirement_order, retired);
    });
    app.use_worker_state<testing_facade_startup_failure_state>([&factory_calls]() -> testing_facade_startup_failure_state {
        if (++factory_calls == 1) {
            throw std::runtime_error("testing facade startup failed");
        }
        return {};
    });

    for (int attempt_value = 0; attempt_value != 2; ++attempt_value) {
        bool threw = false;
        try {
            (void)app.dispatch(ruvia::test_request::get("/t/hello"));
        } catch (const std::runtime_error& error) {
            threw = true;
            EXPECT_EQ(std::string_view(error.what()), std::string_view("testing facade startup failed"));
        }
        EXPECT_TRUE(threw);
        EXPECT_EQ(retired, 3);
        EXPECT_EQ(retirement_order, (std::array{2, 1, 3}));
    }
    EXPECT_EQ(factory_calls, 1);

    bool sealed = false;
    try {
        app.use<testing_facade_stamp>();
    } catch (const std::logic_error&) {
        sealed = true;
    }
    EXPECT_TRUE(sealed);
}

TEST(Ruvia, testing_facade_retains_pre_worker_startup_failure_without_retrying) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    int constructor_calls = 0;
    app.use<testing_facade_throwing_middleware>(&constructor_calls);

    for (int attempt_value = 0; attempt_value != 2; ++attempt_value) {
        bool threw = false;
        try {
            (void)app.dispatch(ruvia::test_request::get("/t/hello"));
        } catch (const testing_facade_startup_error& error) {
            threw = true;
            EXPECT_EQ(std::string_view(error.what()), std::string_view("testing facade middleware startup failed"));
        }
        EXPECT_TRUE(threw);
    }
    EXPECT_EQ(constructor_calls, 1);

    bool sealed = false;
    try {
        app.use<testing_facade_stamp>();
    } catch (const std::logic_error&) {
        sealed = true;
    }
    EXPECT_TRUE(sealed);
}

TEST(Ruvia, testing_facade_copies_empty_middleware_values_instead_of_default_constructing) {
    struct stamp final {
        stamp() {
            throw testing_facade_startup_error("unexpected default construction");
        }
        explicit stamp(std::in_place_t) noexcept {}

        ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) const {
            co_await next_value();
            c.edit_response().header("X-Test-Value", "copied");
        }
    };

    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use_at({.prefix_ = "/t/hello"}, stamp(std::in_place));
    app.use<testing_facade_stamp>();
    const auto response = app.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_EQ(response.header("X-Test-Value").value_or(""), "copied");
    const auto other = app.dispatch(ruvia::test_request::get("/t/users/42"));
    EXPECT_FALSE(other.header("X-Test-Value").has_value());
    EXPECT_EQ(other.header("X-Test-Stamp").value_or(""), "on");
}

TEST(Ruvia, testing_facade_constructs_middleware_from_registration_arguments) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use<testing_facade_configured_stamp>("audit", 2);

    const auto first = app.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_EQ(first.header("X-Test-Configured").value_or(""), std::string_view("audit"));
    EXPECT_EQ(first.header("X-Test-Level").value_or(""), std::string_view("two"));

    // One instance serves every request, so the arguments must still be readable
    // after the first dispatch rather than having been consumed by it.
    const auto second = app.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_EQ(second.header("X-Test-Configured").value_or(""), std::string_view("audit"));

    // Separate registrations of the same type stay independent.
    ruvia::test_app other;
    other.controllers<testing_facade_controller>();
    other.use<testing_facade_configured_stamp>("other", 5);
    const auto distinct = other.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_EQ(distinct.header("X-Test-Configured").value_or(""), std::string_view("other"));
    EXPECT_EQ(distinct.header("X-Test-Level").value_or(""), std::string_view("other"));
}

TEST(Ruvia, testing_facade_runs_fallback_handlers_that_carry_state) {
    // A fallback handler used to be a plain function pointer, so anything it
    // needed had to be a global. It now accepts any callable, including one that
    // captures the collaborators the handler depends on.
    struct branding final {
        std::string label_{};
    };
    const branding branding_value{std::string("tenant-a")};

    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.on_not_found([branding_value](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        co_return c.text(std::string_view(branding_value.label_), {.status_ = ruvia::http_status::not_found});
    });
    app.on_error([branding_value](ruvia::context& c, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
        std::string body;
        body.append(branding_value.label_);
        body.append(":error");
        co_return c.text(std::move(body), {.status_ = error.status()});
    });

    const auto missed = app.dispatch(ruvia::test_request::get("/nowhere"));
    EXPECT_TRUE(missed.status() == ruvia::http_status::not_found);
    EXPECT_EQ(missed.body(), std::string_view("tenant-a"));

    // The captured state is still readable on a later request: the callable was
    // copied at registration, not borrowed from the caller's frame.
    const auto missed_again = app.dispatch(ruvia::test_request::get("/nowhere/else"));
    EXPECT_EQ(missed_again.body(), std::string_view("tenant-a"));

    const auto failed = app.dispatch(ruvia::test_request::get("/t/boom"));
    EXPECT_TRUE(failed.status() == ruvia::http_status::internal_server_error);
    EXPECT_EQ(failed.body(), std::string_view("tenant-a:error"));
}

TEST(Ruvia, testing_facade_error_handler_throwing_validation_issues_keeps_its_status) {
    // Returning an error built via context::error() inside on_error keeps its
    // status and validation issues instead of being rewritten as a 500.
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.on_error([](ruvia::context& c, ruvia::http_error_view) -> ruvia::task<ruvia::http_response> {
        ruvia::validator checks;
        std::optional<std::string> absent;
        checks.required(absent, "email", "email is required");
        if (!checks.ok()) {
            co_return c.error_response({.status_ = ruvia::http_status::unprocessable_content, .code_ = "invalid_payload", .message_ = "payload failed validation", .validation_issues_ = checks.issues()});
        }
        co_return c.text("unreachable");
    });

    const auto failed = app.dispatch(ruvia::test_request::get("/t/boom"));
    EXPECT_EQ(failed.status(), ruvia::http_status::unprocessable_content);
    EXPECT_TRUE(failed.body().find("\"invalid_payload\"") != std::string_view::npos);
    EXPECT_TRUE(failed.body().find("payload failed validation") != std::string_view::npos);
    EXPECT_TRUE(failed.body().find("\"email\"") != std::string_view::npos);
    EXPECT_TRUE(failed.body().find("email is required") != std::string_view::npos);
    EXPECT_TRUE(failed.body().find("error_handler_failed") == std::string_view::npos);
}

TEST(Ruvia, testing_facade_error_responses_are_not_renegotiated_into_406) {
    // An error response is not a representation of the target resource, so a
    // refused coding must neither turn the 500 into a 406 nor run the error
    // handler a second time. A successful response still becomes a 406.
    int calls = 0;
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.on_error([counter = &calls](ruvia::context& c, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
        ++*counter;
        co_return c.text("err", {.status_ = error.status()});
    });

    // The test app configures no compression, so "gzip, identity;q=0" cannot be
    // satisfied either.
    for (const std::string_view refused : {std::string_view("identity;q=0, *;q=0"), std::string_view("gzip, identity;q=0")}) {
        calls = 0;
        const auto failed = app.dispatch(ruvia::test_request::get("/t/boom").set_header("Accept-Encoding", refused));
        EXPECT_EQ(failed.status(), ruvia::http_status::internal_server_error);
        EXPECT_EQ(failed.body(), std::string_view("err"));
        EXPECT_EQ(calls, 1);

        calls = 0;
        const auto refused_ok = app.dispatch(ruvia::test_request::get("/t/hello").set_header("Accept-Encoding", refused));
        EXPECT_EQ(refused_ok.status(), ruvia::http_status::not_acceptable);
        EXPECT_EQ(calls, 1);
    }
}

TEST(Ruvia, testing_facade_snapshots_fallback_prefix_before_moving_the_handler) {
    struct fallback final {
        explicit fallback(std::string& prefix) noexcept :
            prefix_(prefix) {}
        fallback(const fallback&) = default;
        fallback(fallback&& other) noexcept :
            prefix_(other.prefix_) {
            prefix_[1] = 'u';
        }

        ruvia::task<ruvia::http_response> operator()(ruvia::context& c) const {
            return api_scoped_miss(c);
        }

        ruvia::task<ruvia::http_response> operator()(ruvia::context& c, ruvia::http_error_view error) const {
            return facade_error(c, error);
        }

        std::string& prefix_;
    };

    std::string prefix = "/t/";
    const fallback handler(prefix);
    // Construct the parameter from a prvalue. MSVC can otherwise move the
    // inline target while forming the argument, before registration starts.
    const auto not_found_options = [&]() -> ruvia::scoped_not_found_handler_options {
        return {.prefix_ = prefix, .handler_ = handler};
    };
    const auto error_options = [&]() -> ruvia::scoped_error_handler_options {
        return {.prefix_ = prefix, .handler_ = handler};
    };
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.on_not_found_at(not_found_options());
    prefix = "/t/";
    app.on_error_at(error_options());
    prefix.clear();

    const auto missed = app.dispatch(ruvia::test_request::get("/t/missing"));
    EXPECT_EQ(missed.body(), "api-miss");
    const auto failed = app.dispatch(ruvia::test_request::get("/t/boom"));
    EXPECT_EQ(failed.body(), "custom-error");
    const auto outside = app.dispatch(ruvia::test_request::get("/u/missing"));
    EXPECT_NE(outside.body(), "api-miss");
    EXPECT_THROW(app.on_error_at({.prefix_ = "/other", .handler_ = &facade_error}), std::logic_error);
}

TEST(Ruvia, testing_facade_rejects_duplicate_normalized_fallback_prefixes) {
    ruvia::test_app not_found_app;
    EXPECT_THROW(not_found_app.on_not_found_at({.prefix_ = "/api", .handler_ = nullptr}), std::invalid_argument);
    not_found_app.on_not_found_at({.prefix_ = "/api", .handler_ = &api_scoped_miss});

    bool not_found_rejected = false;
    try {
        not_found_app.on_not_found_at({.prefix_ = "/api///", .handler_ = &api_scoped_miss});
    } catch (const std::invalid_argument& error) {
        not_found_rejected = std::string_view(error.what()) == "duplicate fallback prefix";
    }
    EXPECT_TRUE(not_found_rejected);

    ruvia::test_app error_app;
    error_app.on_error_at({.prefix_ = "/api/", .handler_ = &facade_error});

    bool error_rejected = false;
    try {
        error_app.on_error_at({.prefix_ = "/api", .handler_ = &facade_error});
    } catch (const std::invalid_argument& error) {
        error_rejected = std::string_view(error.what()) == "duplicate fallback prefix";
    }
    EXPECT_TRUE(error_rejected);

    bool malformed_rejected = false;
    try {
        error_app.on_not_found_at({.prefix_ = "api", .handler_ = &api_scoped_miss});
    } catch (const std::invalid_argument& error) {
        malformed_rejected = std::string_view(error.what()) == "fallback prefix must start with '/'";
    }
    EXPECT_TRUE(malformed_rejected);

    const auto rejects_malformed_prefixed_scope = [](std::string_view prefix) {
        ruvia::test_app app;
        try {
            app.on_not_found_at({.prefix_ = prefix, .handler_ = &api_scoped_miss});
        } catch (const std::invalid_argument& error) {
            return std::string_view(error.what()) == "fallback prefix must be an origin-form path without query";
        }
        return false;
    };
    EXPECT_TRUE(rejects_malformed_prefixed_scope("/api?debug=1"));
    EXPECT_TRUE(rejects_malformed_prefixed_scope("/bad path"));
    EXPECT_TRUE(rejects_malformed_prefixed_scope("/api#fragment"));
}

TEST(Ruvia, testing_facade_rejects_root_scopes_and_second_app_wide_fallbacks) {
    const auto rejected = [](auto&& registration) {
        try {
            registration();
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    // The prefix-less form is the only app-wide spelling; "/" would shadow it.
    EXPECT_TRUE(rejected([&app] {
        app.on_not_found_at({.prefix_ = "/", .handler_ = &api_scoped_miss});
    }));
    EXPECT_TRUE(rejected([&app] {
        app.on_error_at({.prefix_ = "//", .handler_ = &facade_error});
    }));
    EXPECT_TRUE(rejected([&app] {
        app.use_at<testing_facade_scoped>({.prefix_ = "/"}, "root");
    }));

    app.on_not_found(&facade_not_found);
    app.on_error(&facade_error);
    EXPECT_TRUE(rejected([&app] {
        app.on_not_found(&api_scoped_miss);
    }));
    EXPECT_TRUE(rejected([&app] {
        app.on_error(&facade_error);
    }));

    // Neither the rejected scopes nor the rejected replacement took effect.
    const auto missing = app.dispatch(ruvia::test_request::get("/nope"));
    EXPECT_EQ(missing.status(), ruvia::http_status::not_found);
    EXPECT_EQ(missing.body(), std::string_view("custom-miss"));
    const auto matched = app.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_EQ(matched.status(), ruvia::http_status::ok);
    EXPECT_TRUE(!matched.header("X-Test-Scope"));
}

TEST(Ruvia, testing_facade_rejects_empty_worker_factories_before_registering_the_type) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    using factory_type = testing_facade_counter (*)();
    EXPECT_THROW(app.use_worker_state<testing_facade_counter>(factory_type{}), std::invalid_argument);
    EXPECT_THROW(app.use_worker_state<testing_facade_counter>(std::function<testing_facade_counter()>{}), std::invalid_argument);
    app.use_worker_state<testing_facade_counter>([] {
        return testing_facade_counter{};
    });
    const auto response = app.dispatch(ruvia::test_request::get("/t/count"));
    EXPECT_EQ(response.body(), "1");
}

TEST(Ruvia, testing_facade_isolates_instances) {
    // Two TestApps own separate controller instances and worker state.
    ruvia::test_app first;
    first.controllers<testing_facade_controller>();
    first.use_worker_state<testing_facade_counter>();
    ruvia::test_app second;
    second.controllers<testing_facade_controller>();
    second.use_worker_state<testing_facade_counter>();

    const auto first_count = first.dispatch(ruvia::test_request::get("/t/count"));
    EXPECT_EQ(first_count.body(), std::string_view("1"));
    const auto second_count = second.dispatch(ruvia::test_request::get("/t/count"));
    EXPECT_EQ(second_count.body(), std::string_view("1"));
}

TEST(Ruvia, testing_facade_middleware_publishes_request_state_to_handler) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    const auto named = app.dispatch(ruvia::test_request::get("/t/whoami").set_header("X-User", "ada"));
    EXPECT_EQ(named.status(), ruvia::http_status::ok);
    EXPECT_EQ(named.body(), std::string_view("ada/2"));

    // A second request gets its own binding, not the previous one's value --
    // this is request scope, not worker scope.
    const auto anonymous = app.dispatch(ruvia::test_request::get("/t/whoami"));
    EXPECT_EQ(anonymous.body(), std::string_view("anonymous/2"));
}

TEST(Ruvia, testing_facade_request_state_is_absent_without_its_middleware) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    const auto response = app.dispatch(ruvia::test_request::get("/t/whoami-unbound").set_header("X-User", "ada"));
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
    EXPECT_EQ(response.body(), std::string_view("unbound"));
}

TEST(Ruvia, testing_facade_builds_a_runtime_sized_response_model) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    const auto response = app.dispatch(ruvia::test_request::get("/t/report"));
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
    EXPECT_EQ(response.body(), std::string_view(R"({"path":"/t/report","count":2,"tags":["a\"quoted","b"]})"));
    const auto content_type_value = response.header("Content-Type");
    EXPECT_TRUE(content_type_value.has_value());
    EXPECT_EQ(*content_type_value, std::string_view("application/json"));
}

template <typename middleware_type>
concept can_scope_type = requires(ruvia::test_app& app) { app.use_at<middleware_type>({.prefix_ = "/t"}); };

template <typename middleware_type>
concept can_scope_value = requires(ruvia::test_app& app, middleware_type value) { app.use_at({.prefix_ = "/t"}, value); };

static_assert(!can_scope_type<testing_facade_always> && !can_scope_value<testing_facade_always>);
static_assert(!can_scope_type<ruvia::json_body<testing_facade_echo>> && !can_scope_value<ruvia::json_body<testing_facade_echo>>);

TEST(Ruvia, testing_facade_path_scope_is_normalized_before_moving_aliased_inputs) {
    struct stamp final {
        std::array<char, sizeof("/t/users/42/")> path_ = std::to_array("/t/users/42/");

        stamp() = default;
        stamp(const stamp&) = default;
        stamp(stamp&& other) noexcept :
            path_(other.path_) {
            other.path_[sizeof("/t/users/") - 1] = '5';
        }

        ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) const {
            co_await next_value();
            c.edit_response().header("X-Test-Scope", "matched");
        }
    };

    for (const bool by_value : {false, true}) {
        SCOPED_TRACE(by_value);
        ruvia::test_app app;
        app.controllers<testing_facade_controller>();
        {
            stamp source;
            const ruvia::middleware_scope_options scope{.prefix_ = source.path_.data()};
            if (by_value) {
                app.use_at(scope, std::move(source));
            } else {
                app.use_at<stamp>(scope, std::move(source));
            }
        }
        app.use<testing_facade_stamp>();
        const auto matched = app.dispatch(ruvia::test_request::get("/t/users/42"));
        EXPECT_EQ(matched.header("X-Test-Scope").value_or(""), "matched");
        const auto other = app.dispatch(ruvia::test_request::get("/t/users/52"));
        EXPECT_FALSE(other.header("X-Test-Scope").has_value());
        EXPECT_EQ(other.header("X-Test-Stamp").value_or(""), "on");
    }
}

TEST(Ruvia, testing_facade_unmatched_middleware_wraps_the_404_terminal) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use<testing_facade_always>();
    app.use<testing_facade_stamp>();

    // A matched route runs both, as before.
    const auto matched = app.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_EQ(matched.status(), ruvia::http_status::ok);
    EXPECT_TRUE(matched.header("X-Test-Always").has_value());
    EXPECT_TRUE(matched.header("X-Test-Stamp").has_value());

    // An unmatched one runs only what declared itself for unmatched requests.
    const auto missing = app.dispatch(ruvia::test_request::get("/nope"));
    EXPECT_EQ(missing.status(), ruvia::http_status::not_found);
    const auto always = missing.header("X-Test-Always");
    EXPECT_TRUE(always.has_value());
    EXPECT_EQ(*always, std::string_view("on"));
    EXPECT_TRUE(!missing.header("X-Test-Stamp").has_value());
}

TEST(Ruvia, testing_facade_unmatched_middleware_also_wraps_405_and_501) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use<testing_facade_always>();

    // Known method, wrong verb for an existing path.
    const auto wrong_method = app.dispatch(ruvia::test_request::post("/t/hello"));
    EXPECT_EQ(wrong_method.status(), ruvia::http_status::method_not_allowed);
    EXPECT_TRUE(wrong_method.header("X-Test-Always").has_value());
    // The Allow header the fallback sets must survive the chain.
    EXPECT_TRUE(wrong_method.header("Allow").has_value());

    // A token no route registered: the server does not know it, so 501.
    const auto unknown_method = app.dispatch(ruvia::test_request::method("FROBNICATE", "/t/hello"));
    EXPECT_EQ(unknown_method.status(), ruvia::http_status::not_implemented);
    EXPECT_TRUE(unknown_method.header("X-Test-Always").has_value());
}

TEST(Ruvia, testing_facade_replacement_responses_do_not_inherit_the_discarded_one) {
    // An error raised after next() describes itself, not the 206 it replaces:
    // no range, validator or cache policy of the discarded representation.
    {
        ruvia::test_app app;
        app.controllers<testing_facade_controller>();
        app.use_at<testing_facade_deny_after>({.prefix_ = "/t/partial"});
        const auto denied = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_EQ(denied.status(), ruvia::http_status::forbidden);
        EXPECT_EQ(denied.header("Content-Type").value_or(std::string_view{}), std::string_view("application/problem+json"));
        EXPECT_TRUE(!denied.header("Content-Range").has_value());
        EXPECT_TRUE(!denied.header("ETag").has_value());
        EXPECT_TRUE(!denied.header("Cache-Control").has_value());
    }
    // Likewise a response built and sent in its place.
    {
        ruvia::test_app app;
        app.controllers<testing_facade_controller>();
        app.use_at<testing_facade_replace_after>({.prefix_ = "/t/partial"});
        const auto replaced = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_EQ(replaced.status(), ruvia::http_status::ok);
        EXPECT_EQ(replaced.body(), std::string_view("denied"));
        EXPECT_EQ(replaced.header("Content-Type").value_or(std::string_view{}), std::string_view("text/plain; charset=UTF-8"));
        EXPECT_TRUE(!replaced.header("Content-Range").has_value());
        EXPECT_TRUE(!replaced.header("ETag").has_value());
        EXPECT_TRUE(!replaced.header("Cache-Control").has_value());
    }
}

TEST(Ruvia, testing_facade_explicit_policy_survives_replacement_before_and_after_next) {
    for (const bool after : {false, true}) {
        ruvia::test_app app;
        app.controllers<testing_facade_controller>();
        app.use<testing_facade_replace_after>();
        app.use<testing_facade_policy_stamp>(after);
        const auto response = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_EQ(response.body(), std::string_view("denied"));
        EXPECT_EQ(response.header("X-Policy"), std::string_view("retained"));
        EXPECT_TRUE(!response.header("Content-Range").has_value());
        EXPECT_TRUE(!response.header("ETag").has_value());
    }
}

TEST(Ruvia, testing_facade_metadata_set_after_a_final_response_is_kept) {
    // 后处理必须明确选择 edit_response；构造替换响应则写入独立 draft。
    {
        ruvia::test_app app;
        app.controllers<testing_facade_controller>();
        app.use_at<testing_facade_scoped>({.prefix_ = "/t/partial"}, "after");
        const auto stamped = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_EQ(stamped.status(), ruvia::http_status::partial_content);
        EXPECT_EQ(stamped.body(), std::string_view("abcd"));
        EXPECT_EQ(stamped.header("X-Test-Scope").value_or(std::string_view{}), std::string_view("after"));
        EXPECT_TRUE(stamped.header("Content-Range").has_value());
    }
    // A replacement built afterwards starts from that metadata, not from the
    // discarded response.
    {
        ruvia::test_app app;
        app.controllers<testing_facade_controller>();
        app.use_at<testing_facade_forbid_after>({.prefix_ = "/t/partial"});
        const auto denied = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_EQ(denied.status(), ruvia::http_status::forbidden);
        EXPECT_EQ(denied.body(), std::string_view("denied"));
        EXPECT_EQ(denied.header("X-Test-Denied").value_or(std::string_view{}), std::string_view("after"));
        EXPECT_EQ(denied.header("Content-Type").value_or(std::string_view{}), std::string_view("text/plain; charset=UTF-8"));
        EXPECT_TRUE(!denied.header("Content-Range").has_value());
        EXPECT_TRUE(!denied.header("ETag").has_value());
        EXPECT_TRUE(!denied.header("Cache-Control").has_value());
    }
    // A custom error handler answering a failure raised after next() keeps the
    // status it assigns through the context.
    {
        ruvia::test_app app;
        app.controllers<testing_facade_controller>();
        app.on_error(&facade_error);
        app.use_at<testing_facade_deny_after>({.prefix_ = "/t/partial"});
        const auto denied = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_EQ(denied.status(), ruvia::http_status::forbidden);
        EXPECT_EQ(denied.body(), std::string_view("custom-error"));
        EXPECT_TRUE(!denied.header("Content-Range").has_value());
        EXPECT_TRUE(!denied.header("ETag").has_value());
        EXPECT_TRUE(!denied.header("Cache-Control").has_value());
    }
    // 已选响应的后处理字段只属于该响应，不污染随后生成的错误表示。
    {
        ruvia::test_app app;
        app.controllers<testing_facade_controller>();
        app.on_error(&facade_error);
        app.use_at<testing_facade_stamp_then_fail>({.prefix_ = "/t/partial"});
        const auto failed = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_EQ(failed.status(), ruvia::http_status::conflict);
        EXPECT_EQ(failed.body(), std::string_view("custom-error"));
        EXPECT_TRUE(!failed.header("X-Test-After").has_value());
        EXPECT_TRUE(!failed.header("Content-Range").has_value());
        EXPECT_TRUE(!failed.header("ETag").has_value());
    }
}

TEST(Ruvia, testing_facade_failure_after_next_discards_selected_response_metadata) {
    // 默认错误响应与自定义错误处理器具有相同的明确归属规则。
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use_at<testing_facade_stamp_then_fail>({.prefix_ = "/t/partial"});
    const auto failed = app.dispatch(ruvia::test_request::get("/t/partial"));
    EXPECT_EQ(failed.status(), ruvia::http_status::conflict);
    EXPECT_TRUE(!failed.header("X-Test-After").has_value());
    EXPECT_TRUE(!failed.header("Content-Range").has_value());
}

TEST(Ruvia, testing_facade_subrequest_answers_like_a_network_request) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use<testing_facade_unmatched_reject>();

    const auto missing = app.dispatch(ruvia::test_request::get("/t/subrequest?target=/guarded/missing"));
    EXPECT_EQ(missing.status(), ruvia::http_status::unauthorized);
    EXPECT_TRUE(missing.header("X-Test-Relayed").has_value());
    const auto options = app.dispatch(ruvia::test_request::get("/t/subrequest?method=OPTIONS&target=/guarded/missing"));
    EXPECT_EQ(options.status(), ruvia::http_status::unauthorized);
    EXPECT_TRUE(options.header("X-Test-Relayed").has_value());

    // RFC 9110 9.3.2: HEAD answers with the GET metadata but no body.
    const auto head = app.dispatch(ruvia::test_request::get("/t/subrequest?method=HEAD&target=/t/hello"));
    EXPECT_EQ(head.status(), ruvia::http_status::ok);
    EXPECT_TRUE(head.body().empty());
    const auto get = app.dispatch(ruvia::test_request::get("/t/subrequest?target=/t/hello"));
    EXPECT_EQ(get.body(), std::string_view("hello"));
    const auto json = app.dispatch(ruvia::test_request::get("/t/sub-json"));
    EXPECT_EQ(json.status(), ruvia::http_status::ok);
    EXPECT_EQ(json.body(), "retained/from byte storage");
    const auto large = app.dispatch(ruvia::test_request::get("/t/subrequest?target=/t/large"));
    EXPECT_EQ(large.status(), ruvia::http_status::ok);
    EXPECT_EQ(large.body(), std::string(1024 * 1024, 'x'));

    // The same dispatch entry preserves route parameters and error handling
    // when reached through the public subrequest API.
    for (const auto target : {"/t/users/42", "/t/boom", "/missing"}) {
        const auto direct = app.dispatch(ruvia::test_request::get(target));
        const auto relayed = app.dispatch(ruvia::test_request::get(std::string("/t/subrequest?target=") + target));
        EXPECT_EQ(relayed.status(), direct.status());
        EXPECT_TRUE(relayed.header("X-Test-Relayed").has_value());
        EXPECT_EQ(relayed.body(), direct.body());
    }
}

TEST(Ruvia, testing_facade_unmatched_middleware_wraps_automatic_options_answers) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use<testing_facade_always>();

    // The per-resource OPTIONS answer and the server-wide OPTIONS * one are
    // unmatched answers too, so the same response layer covers them.
    const auto resource = app.dispatch(ruvia::test_request::options("/t/hello"));
    EXPECT_EQ(resource.status(), ruvia::http_status::no_content);
    EXPECT_TRUE(resource.header("Allow").has_value());
    EXPECT_TRUE(resource.header("X-Test-Always").has_value());

    const auto server = app.dispatch(ruvia::test_request::options("*"));
    EXPECT_EQ(server.status(), ruvia::http_status::no_content);
    // Methods differ per resource, so the server-wide answer carries no Allow.
    EXPECT_TRUE(!server.header("Allow").has_value());
    EXPECT_TRUE(server.header("X-Test-Always").has_value());
}

TEST(Ruvia, testing_facade_unmatched_middleware_runs_with_a_custom_not_found_handler) {
    ruvia::test_app app;
    app.use<testing_facade_always>();
    app.on_not_found(&facade_not_found);

    const auto missing = app.dispatch(ruvia::test_request::get("/nope"));
    EXPECT_EQ(missing.status(), ruvia::http_status::not_found);
    // The application's own fallback body still wins; the chain only wraps it.
    EXPECT_EQ(missing.body(), std::string_view("custom-miss"));
    EXPECT_TRUE(missing.header("X-Test-Always").has_value());
}

TEST(Ruvia, testing_facade_security_headers_reach_unmatched_requests) {
    // The concrete gap this exists to close: a 404 is an attacker-reachable URL
    // and needs the same content policy a matched route gets.
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.use<ruvia::security_headers_middleware>();

    const auto matched = app.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_TRUE(matched.header("Content-Security-Policy").has_value());

    const auto missing = app.dispatch(ruvia::test_request::get("/nope"));
    EXPECT_EQ(missing.status(), ruvia::http_status::not_found);
    const auto policy = missing.header("Content-Security-Policy");
    EXPECT_TRUE(policy.has_value());
    EXPECT_EQ(*policy, std::string_view("default-src 'self'"));
    EXPECT_TRUE(missing.header("X-Content-Type-Options").has_value());
    EXPECT_TRUE(missing.header("X-Frame-Options").has_value());
}

TEST(Ruvia, testing_facade_security_headers_own_configured_policy) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    {
        ruvia::security_headers_config config;
        config.frame_options_header_ = ruvia::default_security_header_policy::omit;
        config.xss_protection_header_ = ruvia::xss_protection_header_policy::omit;
        config.content_security_policy_ = "default-src 'none'";
        const std::string custom_value(80, 'v');
        config.custom_headers_ = {{"X-Custom-Security", custom_value}};
        app.use<ruvia::security_headers_middleware>(config);
    }

    const auto response = app.dispatch(ruvia::test_request::get("/t/hello"));
    EXPECT_EQ(response.header("Content-Security-Policy"), std::string_view("default-src 'none'"));
    EXPECT_TRUE(!response.header("X-Frame-Options").has_value());
    EXPECT_TRUE(!response.header("X-XSS-Protection").has_value());
    const std::string expected_custom_value(80, 'v');
    EXPECT_EQ(response.header("X-Custom-Security"), std::string_view(expected_custom_value));
}

class testing_facade_noop_session_store final : public ruvia::session_store {
public:
    ruvia::task<std::optional<std::string>> load(std::string, ruvia::operation_options) override {
        co_return std::nullopt;
    }
    ruvia::task<bool> save(std::string, std::string, std::chrono::seconds, ruvia::operation_options) override {
        co_return true;
    }
    ruvia::task<bool> rotate(std::string, std::string, std::string, std::chrono::seconds, ruvia::operation_options) override {
        co_return true;
    }
    ruvia::task<bool> destroy(std::string, ruvia::operation_options) override {
        co_return true;
    }
};

// Session Cookie 是显式请求级响应策略；外层替换或错误不会丢失已经持久化的 Cookie，
// 也不依赖 Cookie 在 next() 前还是后发布。
TEST(Ruvia, testing_facade_session_cookie_survives_response_replacement_after_next) {
    for (const bool error_after : {false, true}) {
        ruvia::test_app app;
        app.controllers<testing_facade_controller>();
        if (error_after) {
            app.use<testing_facade_deny_after>();
        } else {
            app.use<testing_facade_replace_after>();
        }
        app.use<ruvia::security_headers_middleware>(ruvia::security_headers_config{
            .custom_headers_ = {{"X-Session-Policy", "retained"}},
            .existing_headers_ = ruvia::security_header_conflict_policy::replace_existing,
        });
        {
            ruvia::session_config config;
            config.cookie_name_ = "ruvia_session";
            config.ttl_ = std::chrono::minutes(15);
            app.use<ruvia::session_middleware>(std::make_shared<testing_facade_noop_session_store>(), config);
        }

        const auto response = app.dispatch(ruvia::test_request::get("/t/session-clear"));
        EXPECT_EQ(response.status(), error_after ? ruvia::http_status::forbidden : ruvia::http_status::ok);
        EXPECT_EQ(response.header("X-Session-Policy"), "retained");
        if (!error_after) {
            EXPECT_EQ(response.body(), std::string_view("denied"));
        }
        const auto cookie = response.header("Set-Cookie");
        EXPECT_TRUE(cookie.has_value());
        if (cookie.has_value()) {
            EXPECT_TRUE(cookie->starts_with("ruvia_session=;"));
        }
    }
}

TEST(Ruvia, testing_facade_routes_an_extension_method_by_its_exact_token) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    const auto propfind = app.dispatch(ruvia::test_request::method("PROPFIND", "/t/files"));
    EXPECT_EQ(propfind.status(), ruvia::http_status::ok);
    // The handler sees the exact wire token, not a classification.
    EXPECT_EQ(propfind.body(), std::string_view("PROPFIND"));

    const auto purge = app.dispatch(ruvia::test_request::method("PURGE", "/t/files"));
    EXPECT_EQ(purge.status(), ruvia::http_status::ok);
    EXPECT_EQ(purge.body(), std::string_view("purged"));
}

TEST(Ruvia, testing_facade_dynamic_paths_preserve_empty_segments) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    const auto repeated = app.dispatch(ruvia::test_request::get("/t/empty//42"));
    EXPECT_EQ(repeated.status(), ruvia::http_status::ok);
    EXPECT_EQ(repeated.body(), "42");

    const auto missing_empty = app.dispatch(ruvia::test_request::get("/t/empty/42"));
    EXPECT_EQ(missing_empty.status(), ruvia::http_status::not_found);

    const auto extra_empty = app.dispatch(ruvia::test_request::get("/t/empty///42"));
    EXPECT_EQ(extra_empty.status(), ruvia::http_status::not_found);

    const auto empty_param = app.dispatch(ruvia::test_request::get("/t/users//"));
    EXPECT_EQ(empty_param.status(), ruvia::http_status::not_found);
}

TEST(Ruvia, testing_facade_reverse_routes_preserve_empty_segments) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    const auto link = app.dispatch(ruvia::test_request::get("/t/slash-link"));
    EXPECT_EQ(link.status(), ruvia::http_status::ok);
    EXPECT_EQ(link.body(), "/t/empty//456");

    const auto response = app.dispatch(ruvia::test_request::get(link.body()));
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
    EXPECT_EQ(response.body(), "456");
}

TEST(Ruvia, testing_facade_reverse_routes_reject_dot_segments) {
    // RFC 3986 5.2.4 resolvers rewrite "." and ".." segments to a different
    // resource, so url_for refuses to emit them; dots inside a segment stay.
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    const auto links = app.dispatch(ruvia::test_request::get("/t/dot-links"));
    EXPECT_EQ(links.status(), ruvia::http_status::ok);
    EXPECT_EQ(links.body(), "xxxxxxxxx /t/tree/a.b/..c/.d /t/tree//a");

    const auto tree = app.dispatch(ruvia::test_request::get("/t/tree/a.b/..c/.d"));
    EXPECT_EQ(tree.status(), ruvia::http_status::ok);
    EXPECT_EQ(tree.body(), "a.b/..c/.d");

    const auto leading = app.dispatch(ruvia::test_request::get("/t/tree//a"));
    EXPECT_EQ(leading.status(), ruvia::http_status::ok);
    EXPECT_EQ(leading.body(), "/a");
}

TEST(Ruvia, testing_facade_wildcard_capture_rejects_encoded_separators) {
    // Routing and path-scoped middleware split the wildcard tail on raw '/'
    // only, so a decoded "%2F" or "%5C" would forge a boundary they never saw.
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    const auto spaced = app.dispatch(ruvia::test_request::get("/t/tree/a%20b/c"));
    EXPECT_EQ(spaced.status(), ruvia::http_status::ok);
    EXPECT_EQ(spaced.body(), "a b/c");

    for (const auto* target : {"/t/tree/secret%2Fkey.txt", "/t/tree/x%2F..%2Fsecret", "/t/tree/a%5Cb"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(target)).status(), ruvia::http_status::bad_request);
    }

    // Decoded exactly once: a doubly encoded "%252E%252E" stays the literal
    // name "%2E%2E" that static_file looks up as is, never a ".." segment.
    const auto doubled = app.dispatch(ruvia::test_request::get("/t/tree/public/%252E%252E/private"));
    EXPECT_EQ(doubled.status(), ruvia::http_status::ok);
    EXPECT_EQ(doubled.body(), "public/%2E%2E/private");

    // A single named segment has no boundary to forge and still decodes.
    const auto named = app.dispatch(ruvia::test_request::get("/t/users/a%2Fb"));
    EXPECT_EQ(named.status(), ruvia::http_status::ok);
    EXPECT_EQ(named.body(), "a/b");
}

TEST(Ruvia, testing_facade_decodes_mixed_captures_regardless_of_lookup_order) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();

    for (const std::string_view order : {"?order=scalar", "?order=fields"}) {
        for (const std::string_view capture : {"a-b", "a%2Fb"}) {
            SCOPED_TRACE(order);
            SCOPED_TRACE(capture);
            const auto target = std::string("/t/captures/plain/").append(capture).append("/end").append(order);
            const auto response = app.dispatch(ruvia::test_request::get(target));
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_EQ(response.body(), capture == "a-b" ? "literal=plain;escaped=a-b;tail=end;a-b" : "literal=plain;escaped=a/b;tail=end;a/b");
        }
    }
}

TEST(Ruvia, testing_facade_repeated_route_parameters_keep_the_first_capture_across_lookups) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    for (const auto* target : {"/t/repeated/12/34", "/t/repeated/%31%32/34", "/t/repeated/12/%33%34", "/t/repeated/%31%32/%33%34"}) {
        SCOPED_TRACE(target);
        const auto response = app.dispatch(ruvia::test_request::get(target));
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.body(), "id=12;id=34;");
    }
}

TEST(Ruvia, testing_facade_subrequest_rejects_non_buffered_routes_protocol_fields_and_enforces_406) {
    const ruvia::test::scoped_temp_directory directory("ruvia_testing_facade_subrequest_file");
    const auto& dir = directory.path();
    testing_facade_file_path() = dir / "sample.bin";
    {
        std::ofstream out(testing_facade_file_path(), std::ios::binary | std::ios::trunc);
        out << "0123456789abcdef";
    }
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    const auto res = app.dispatch(ruvia::test_request::get("/t/sub-checks"));
    EXPECT_EQ(res.status(), ruvia::http_status::ok);
    EXPECT_EQ(res.body(), "1111");
}

TEST(Ruvia, testing_facade_subrequest_rejects_a_file_response_recovered_from_406) {
    const ruvia::test::scoped_temp_directory directory("ruvia_testing_facade_subrequest_406_file");
    const auto& dir = directory.path();
    testing_facade_file_path() = dir / "large.bin";
    // Larger than the inline-read limit, so the error handler's answer stays
    // a file body instead of being read into the response.
    const std::string large_payload(20000, 'L');
    {
        std::ofstream out(testing_facade_file_path(), std::ios::binary | std::ios::trunc);
        out.write(large_payload.data(), static_cast<std::streamsize>(large_payload.size()));
    }
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.on_error([](ruvia::context& c, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
        if (error.status() == ruvia::http_status::not_acceptable) {
            co_return co_await c.file({.path_ = testing_facade_file_path()});
        }
        co_return c.text("err", {.status_ = error.status()});
    });
    const auto res = app.dispatch(ruvia::test_request::get("/t/sub-refused-file"));
    EXPECT_EQ(res.status(), ruvia::http_status::ok);
    EXPECT_EQ(res.body(), "rejected");
}

TEST(Ruvia, testing_facade_reads_file_bodies_and_negotiates_precompressed_static_files) {
    const ruvia::test::scoped_temp_directory directory("ruvia_testing_facade_files");
    const auto& dir = directory.path();
    testing_facade_file_path() = dir / "large.bin";
    const std::string large_payload(20000, 'L');
    {
        std::ofstream out(testing_facade_file_path(), std::ios::binary | std::ios::trunc);
        out.write(large_payload.data(), static_cast<std::streamsize>(large_payload.size()));
    }
    {
        std::ofstream out(dir / "asset.txt", std::ios::binary | std::ios::trunc);
        out << "plain-asset-body";
    }
    {
        std::ofstream out(dir / "asset.txt.gz", std::ios::binary | std::ios::trunc);
        out << "gz-sidecar-bytes";
    }
    ruvia::static_root_options static_opts;
    static_opts.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    testing_facade_static_root().emplace(dir, std::move(static_opts));

    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    const auto full_file = app.dispatch(ruvia::test_request::get("/t/sub-file"));
    EXPECT_EQ(full_file.status(), ruvia::http_status::ok);
    EXPECT_EQ(full_file.body(), large_payload);

    const auto multi_range = app.dispatch(ruvia::test_request::get("/t/sub-file").set_header("Range", "bytes=0-1, 4-5"));
    EXPECT_EQ(multi_range.status(), ruvia::http_status::partial_content);
    EXPECT_TRUE(multi_range.body().find("LL") != std::string_view::npos);

    const auto direct_static = app.dispatch(ruvia::test_request::get("/t/sub-static"));
    EXPECT_EQ(direct_static.status(), ruvia::http_status::ok);
    EXPECT_EQ(direct_static.body(), "plain-asset-body");

    // A named parameter decodes "%2F" and "%5C" inside its one segment, so it
    // can carry a ".." no route or path scope saw; static_file rejects it
    // instead of resolving it back inside the root.
    const auto named_static = app.dispatch(ruvia::test_request::get("/t/sub-static/asset.txt"));
    EXPECT_EQ(named_static.status(), ruvia::http_status::ok);
    EXPECT_EQ(named_static.body(), "plain-asset-body");
    for (const auto* target : {"/t/sub-static/sub%2F..%2Fasset.txt", "/t/sub-static/sub%5C..%5Casset.txt", "/t/sub-static/.%2Fasset.txt"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(target)).status(), ruvia::http_status::forbidden);
    }
    testing_facade_static_root().reset();
}

TEST(Ruvia, testing_facade_supports_typed_params_queries_const_handlers_json_arrays_and_remote_info) {
    ruvia::test_app app;
    app.controllers<testing_facade_controller>();
    app.set_trusted_proxies({.cidrs_ = {"10.0.0.0/8"}, .trust_x_forwarded_proto_ = true});

    const auto typed = app.dispatch(ruvia::test_request::get("/t/typed/42/true?page=-5&verbose=1"));
    EXPECT_EQ(typed.status(), ruvia::http_status::ok);
    EXPECT_EQ(typed.body(), "42:1:-5:1:none:/t/typed/12/true");

    const auto bad_param = app.dispatch(ruvia::test_request::get("/t/typed/not-an-int/true"));
    EXPECT_EQ(bad_param.status(), ruvia::http_status::bad_request);

    const auto bad_query = app.dispatch(ruvia::test_request::get("/t/typed/42/true?page=abc"));
    EXPECT_EQ(bad_query.status(), ruvia::http_status::bad_request);

    const auto const_res = app.dispatch(ruvia::test_request::get("/t/const-handler"));
    EXPECT_EQ(const_res.status(), ruvia::http_status::ok);
    EXPECT_EQ(const_res.body(), "const-ok");
    EXPECT_EQ(const_res.header("X-Const-Middleware").value_or(""), "yes");

    ruvia::model_array<ruvia::model_string> input_items;
    input_items.emplace_back("first");
    const auto array_res = app.dispatch(ruvia::test_request::post("/t/json-array").json(input_items));
    EXPECT_EQ(array_res.status(), ruvia::http_status::ok);
    EXPECT_EQ(array_res.body(), R"(["first","tail"])");

    const auto direct_conn = app.dispatch(ruvia::test_request::get("/t/conn-info"));
    EXPECT_EQ(direct_conn.body(), "127.0.0.1:0/127.0.0.1/direct/plain");

    const auto proxied_conn = app.dispatch(ruvia::test_request::get("/t/conn-info").remote("10.1.2.3", 12345).set_header("X-Forwarded-For", "203.0.113.9"));
    EXPECT_EQ(proxied_conn.body(), "10.1.2.3:12345/203.0.113.9/proxy/plain");
}

TEST(Ruvia, testing_facade_reuses_external_event_loop_and_pool) {
    EXPECT_THROW((void)ruvia::test_app(ruvia::event_loop_ref{}), std::invalid_argument);

    ruvia::worker_pool pool({.loop_count_ = 2});
    pool.start();
    const auto loop0 = pool.loop(0);
    const auto loop1 = pool.loop(1);

    {
        ruvia::test_app app_a(loop0);
        EXPECT_EQ(app_a.worker().id(), loop0.worker().id());
        app_a.controllers<testing_facade_controller>().use_worker_state<testing_facade_counter>();

        const auto worker_resp = app_a.dispatch(ruvia::test_request::get("/t/worker"));
        EXPECT_EQ(worker_resp.body(), "valid/current");
        const auto count_one = app_a.dispatch(ruvia::test_request::get("/t/count"));
        EXPECT_EQ(count_one.body(), "1");
        const auto count_two = app_a.dispatch(ruvia::test_request::get("/t/count"));
        EXPECT_EQ(count_two.body(), "2");
    }

    // Destroying app_a must leave the external loop running and reusable with fresh per-app state.
    EXPECT_TRUE(loop0.valid());
    EXPECT_TRUE(loop0.worker().accepting());

    {
        ruvia::test_app app_b(loop0);
        EXPECT_EQ(app_b.worker().id(), loop0.worker().id());
        app_b.controllers<testing_facade_controller>().use_worker_state<testing_facade_counter>();
        const auto count_fresh = app_b.dispatch(ruvia::test_request::get("/t/count"));
        EXPECT_EQ(count_fresh.body(), "1");
    }

    // A startup failure on an external loop must not tear down the shared loop.
    {
        ruvia::test_app failing(loop0);
        failing.controllers<testing_facade_controller>().use_worker_state<testing_facade_startup_failure_state>([]() -> testing_facade_startup_failure_state {
            throw testing_facade_startup_error("external loop startup failure");
        });
        EXPECT_THROW((void)failing.dispatch(ruvia::test_request::get("/t/hello")), testing_facade_startup_error);
    }

    // Constructing directly from an worker_pool reuses one of the pool's loops.
    {
        ruvia::test_app app_c(pool);
        const auto assigned_id = app_c.worker().id();
        EXPECT_TRUE(assigned_id == loop0.worker().id() || assigned_id == loop1.worker().id());
        app_c.controllers<testing_facade_controller>();
        const auto response = app_c.dispatch(ruvia::test_request::get("/t/hello"));
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.body(), "hello");
    }

    pool.request_stop();
    pool.join();
}

}  // namespace testing_facade_core_tests

namespace testing_facade_extension_tests {

struct custom_extension_events final {
    std::vector<std::string> log_{};
    std::string prefix_{"ext"};
};

struct custom_worker_registry final {
    custom_extension_events* events_{nullptr};
};

class testing_facade_extension_controller final {
public:
    RUVIA_ROUTES_BEGIN(testing_facade_extension_controller)
    RUVIA_GET("/t-ext/ping", ping);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> ping(ruvia::context& c) {
        const auto clients = c.worker_services().client_registries();
        auto* const registry = static_cast<custom_worker_registry*>(clients.capability_registry(ruvia::type_key<custom_worker_registry>()));
        if (registry == nullptr) {
            co_return c.text("missing", {.status_ = ruvia::http_status::service_unavailable});
        }
        registry->events_->log_.emplace_back("request");
        co_return c.text(registry->events_->prefix_ + ":ok");
    }
};

constexpr ruvia::erased_capability_ops custom_extension_ops{
    .destroy_ = [](void* raw) noexcept {
    const std::unique_ptr<custom_worker_registry> owner(static_cast<custom_worker_registry*>(raw));
    owner->events_->log_.emplace_back("destroy");
},
    .empty_ = [](const void*) noexcept {
    return false;
},
    .connect_ = [](void* raw) -> ruvia::task<void> {
    static_cast<custom_worker_registry*>(raw)->events_->log_.emplace_back("connect");
    co_return;
},
    .close_now_ = [](void* raw) noexcept {
    static_cast<custom_worker_registry*>(raw)->events_->log_.emplace_back("close_now");
},
    .join_ = [](void* raw) -> ruvia::task<void> {
    static_cast<custom_worker_registry*>(raw)->events_->log_.emplace_back("join");
    co_return;
},
};

TEST(Ruvia, testing_facade_supports_install_and_custom_worker_capability_extension) {
    auto shared_events = std::make_shared<custom_extension_events>();
    shared_events->prefix_ = "plugin";

    {
        ruvia::test_app app;
        app.controllers<testing_facade_extension_controller>().install([&shared_events](ruvia::test_app& host) {
            host.require_stopped();
            host.edit_capability_extension([&shared_events](std::vector<ruvia::worker_capability_extension>& extensions) {
                extensions.push_back(ruvia::worker_capability_extension{
                    .key_ = ruvia::type_key<custom_worker_registry>(),
                    .start_order_ = 5,
                    .app_config_ = shared_events,
                    .create_ = [](const ruvia::event_loop_ref&, const void* config, ruvia::worker_capability_extension::peer_lookup_type, void*) -> void* {
                    auto* const events = const_cast<custom_extension_events*>(static_cast<const custom_extension_events*>(config));
                    events->log_.emplace_back("create");
                    return std::make_unique<custom_worker_registry>(custom_worker_registry{events}).release();
                },
                    .ops_ = custom_extension_ops,
                });
            });
        });

        const auto response = app.dispatch(ruvia::test_request::get("/t-ext/ping"));
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response.body(), "plugin:ok");
        EXPECT_THROW(app.require_stopped(), std::logic_error);
    }

    const std::vector<std::string> expected{"create", "connect", "request", "close_now", "join", "destroy"};
    EXPECT_EQ(shared_events->log_, expected);
}

TEST(Ruvia, testing_facade_rolls_back_connected_extensions_when_later_connect_throws) {
    struct rollback_events final {
        std::vector<std::string> log_{};
    };
    struct first_instance final {
        rollback_events* events_{nullptr};
        ruvia::worker_ref worker_{};
    };
    struct second_instance final {
        rollback_events* events_{nullptr};
    };
    struct first_tag final {};
    struct second_tag final {};

    constexpr ruvia::erased_capability_ops first_ops{
        .destroy_ = [](void* raw) noexcept {
        const std::unique_ptr<first_instance> owner(static_cast<first_instance*>(raw));
        owner->events_->log_.emplace_back("destroy-1");
    },
        .empty_ = [](const void*) noexcept {
        return false;
    },
        .connect_ = [](void* raw) -> ruvia::task<void> {
        static_cast<first_instance*>(raw)->events_->log_.emplace_back("connect-1");
        co_return;
    },
        .close_now_ = [](void* raw) noexcept {
        static_cast<first_instance*>(raw)->events_->log_.emplace_back("close-1");
    },
        .join_ = [](void* raw) -> ruvia::task<void> {
        auto* const instance = static_cast<first_instance*>(raw);
        (void)co_await ruvia::sleep_for(instance->worker_, std::chrono::milliseconds(5));
        instance->events_->log_.emplace_back("join-1");
    },
    };

    constexpr ruvia::erased_capability_ops second_ops{
        .destroy_ = [](void* raw) noexcept {
        const std::unique_ptr<second_instance> owner(static_cast<second_instance*>(raw));
        owner->events_->log_.emplace_back("destroy-2");
    },
        .empty_ = [](const void*) noexcept {
        return false;
    },
        .connect_ = [](void* raw) -> ruvia::task<void> {
        static_cast<second_instance*>(raw)->events_->log_.emplace_back("connect-2");
        throw std::runtime_error("cap2 connect failed");
    },
        .close_now_ = [](void* raw) noexcept {
        static_cast<second_instance*>(raw)->events_->log_.emplace_back("close-2");
    },
        .join_ = [](void* raw) -> ruvia::task<void> {
        static_cast<second_instance*>(raw)->events_->log_.emplace_back("join-2");
        co_return;
    },
    };

    auto events = std::make_shared<rollback_events>();
    ruvia::test_app app;
    app.controllers<testing_facade_extension_controller>().edit_capability_extension([&events, first_ops, second_ops](std::vector<ruvia::worker_capability_extension>& extensions) {
        extensions.push_back(ruvia::worker_capability_extension{
            .key_ = ruvia::type_key<second_tag>(),
            .start_order_ = 2,
            .app_config_ = events,
            .create_ = [](const ruvia::event_loop_ref&, const void* config, ruvia::worker_capability_extension::peer_lookup_type, void*) -> void* {
            auto* const out = const_cast<rollback_events*>(static_cast<const rollback_events*>(config));
            out->log_.emplace_back("create-2");
            return std::make_unique<second_instance>(second_instance{out}).release();
        },
            .ops_ = second_ops,
        });
        extensions.push_back(ruvia::worker_capability_extension{
            .key_ = ruvia::type_key<first_tag>(),
            .start_order_ = 1,
            .app_config_ = events,
            .create_ = [](const ruvia::event_loop_ref& loop, const void* config, ruvia::worker_capability_extension::peer_lookup_type, void*) -> void* {
            auto* const out = const_cast<rollback_events*>(static_cast<const rollback_events*>(config));
            out->log_.emplace_back("create-1");
            return std::make_unique<first_instance>(first_instance{out, loop.worker()}).release();
        },
            .ops_ = first_ops,
        });
    });

    EXPECT_THROW((void)app.dispatch(ruvia::test_request::get("/t-ext/ping")), std::runtime_error);
    const std::vector<std::string> expected{"create-1", "create-2", "connect-1", "connect-2", "close-2", "close-1", "join-2", "join-1", "destroy-2", "destroy-1"};
    EXPECT_EQ(events->log_, expected);
}

class apply_rate_limit_headers_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
        co_await next();
        auto editor = c.edit_response();
        ruvia::apply_rate_limit_headers(editor, {.allowed_ = false, .limit_ = 10, .remaining_ = 0, .retry_after_ms_ = 1000, .reset_after_ms_ = 2000});
    }
};

class nested_group_ws_connect_and_rate_limit_controller final {
public:
    using single_request_limit = ruvia::rate_limit<1, 60000>;

    RUVIA_ROUTES_BEGIN(nested_group_ws_connect_and_rate_limit_controller)
    RUVIA_GROUP_BEGIN("/g1")
    RUVIA_GROUP_BEGIN("/g2")
    RUVIA_GET_WS("/ws", ws_handler, single_request_limit);
    RUVIA_GET_WS("/ws-cfg", ws_handler, (ruvia::websocket_route_config{}), single_request_limit);
    RUVIA_CONNECT("nested-tunnel.test:443", connect_handler, single_request_limit);
    RUVIA_GET("/limited", limited_handler, single_request_limit);
    RUVIA_GET("/headers", limit_headers, apply_rate_limit_headers_middleware);
    RUVIA_GROUP_END
    RUVIA_GROUP_END
    RUVIA_ROUTES_END

    ruvia::task<void> ws_handler(ruvia::upgraded_context&, ruvia::websocket&) {
        co_return;
    }

    ruvia::task<void> connect_handler(ruvia::upgraded_context&, ruvia::http_tunnel&) {
        co_return;
    }

    ruvia::task<ruvia::http_response> limited_handler(ruvia::context& c) {
        co_return c.text("ok");
    }

    ruvia::task<ruvia::http_response> limit_headers(ruvia::context& c) {
        const auto status = c.request().query("status").value_or("429") == "200" ? ruvia::http_status::ok : ruvia::http_status::too_many_requests;
        co_return c.text("rate-check", {.status_ = status});
    }
};

TEST(Ruvia, nested_groups_rate_limit_ws_connect_and_editor_429_cache_control) {
    ruvia::test_app app;
    app.controllers<nested_group_ws_connect_and_rate_limit_controller>();

    // Nested RUVIA_GROUP_BEGIN enforces rate_limit across buffered routes and
    // registers upgrade routes (non-buffered, so test_app resolves them instead of 404).
    const auto first_limited = app.dispatch(ruvia::test_request::get("/g1/g2/limited"));
    EXPECT_EQ(first_limited.status(), ruvia::http_status::ok);
    const auto second_limited = app.dispatch(ruvia::test_request::get("/g1/g2/limited"));
    EXPECT_EQ(second_limited.status(), ruvia::http_status::too_many_requests);
    EXPECT_EQ(second_limited.header("Cache-Control"), std::string_view("no-store"));

    const auto ws_match = app.dispatch(ruvia::test_request::get("/g1/g2/ws"));
    EXPECT_EQ(ws_match.status(), ruvia::http_status::internal_server_error);
    const auto ws_cfg_match = app.dispatch(ruvia::test_request::get("/g1/g2/ws-cfg"));
    EXPECT_EQ(ws_cfg_match.status(), ruvia::http_status::internal_server_error);
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/g1/g2/missing")).status(), ruvia::http_status::not_found);

    const auto limited_429 = app.dispatch(ruvia::test_request::get("/g1/g2/headers?status=429"));
    EXPECT_EQ(limited_429.status(), ruvia::http_status::too_many_requests);
    EXPECT_EQ(limited_429.header("Cache-Control"), std::string_view("no-store"));
    EXPECT_EQ(limited_429.header("Retry-After"), std::string_view("1"));
    EXPECT_EQ(limited_429.header("X-RateLimit-Limit"), std::string_view("10"));
    EXPECT_EQ(limited_429.header("X-RateLimit-Remaining"), std::string_view("0"));
    EXPECT_EQ(limited_429.header("X-RateLimit-Reset"), std::string_view("2"));

    const auto ok_200 = app.dispatch(ruvia::test_request::get("/g1/g2/headers?status=200"));
    EXPECT_EQ(ok_200.status(), ruvia::http_status::ok);
    EXPECT_FALSE(ok_200.header("Cache-Control").has_value());
    EXPECT_EQ(ok_200.header("Retry-After"), std::string_view("1"));
}

TEST(Ruvia, testing_facade_error_handler_coding_failure_replaces_route_rejection) {
    ruvia::test_app app;
    app.controllers<nested_group_ws_connect_and_rate_limit_controller>();
    int calls = 0;
    app.on_error([counter = &calls](ruvia::context& c, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
        ++*counter;
        EXPECT_EQ(error.status(), ruvia::http_status::too_many_requests);
        EXPECT_EQ(c.exception(), nullptr);
        (void)co_await c.read_body_text_view();
        co_return c.text("rate limited", {.status_ = error.status()});
    });

    const auto arrival = std::chrono::steady_clock::time_point{} + std::chrono::minutes(1);
    constexpr std::string_view path = "/g1/g2/limited";
    ASSERT_EQ(app.dispatch(ruvia::test_request::get(path).arrival(arrival)).status(), ruvia::http_status::ok);
    const auto unsupported = app.dispatch(ruvia::test_request::get(path).arrival(arrival).set_header("Content-Encoding", "example").body("sample"));
    EXPECT_EQ(unsupported.status(), ruvia::http_status::unsupported_media_type);
    EXPECT_EQ(unsupported.header("Accept-Encoding"), ruvia::http_supported_request_content_codings());
    EXPECT_NE(unsupported.body().find("\"unsupported_content_coding\""), std::string_view::npos);
    EXPECT_FALSE(unsupported.header("Retry-After").has_value());
    EXPECT_FALSE(unsupported.header("X-RateLimit-Limit").has_value());
    EXPECT_EQ(calls, 1);

    const auto limited = app.dispatch(ruvia::test_request::get(path).arrival(arrival));
    EXPECT_EQ(limited.status(), ruvia::http_status::too_many_requests);
    EXPECT_TRUE(limited.header("Retry-After").has_value());
    EXPECT_EQ(limited.header("X-RateLimit-Limit"), "1");
    EXPECT_EQ(limited.header("Cache-Control"), "no-store");
    EXPECT_EQ(calls, 2);
}

struct const_contract_worker_state final {
    int count_{42};
};

// const context& worker_services().worker_state<S>() returns const S&, and rvalue context::state() is deleted.
template <typename context_type>
concept allows_context_state = requires(context_type&& ctx) {
    std::forward<context_type>(ctx).state();
};

static_assert(std::same_as<decltype(std::declval<const ruvia::context&>().worker_services().worker_state<const_contract_worker_state>()), const const_contract_worker_state&>);
static_assert(std::same_as<decltype(std::declval<const ruvia::context&>().worker_state<const_contract_worker_state>()), const const_contract_worker_state&>);
static_assert(std::same_as<decltype(std::declval<ruvia::context&>().worker_services().worker_state<const_contract_worker_state>()), const_contract_worker_state&>);
static_assert(!std::is_assignable_v<decltype((std::declval<const ruvia::context&>().worker_services().worker_state<const_contract_worker_state>().count_)), int>);
static_assert(allows_context_state<ruvia::context&>);
static_assert(allows_context_state<const ruvia::context&>);
static_assert(!allows_context_state<ruvia::context>);
static_assert(!allows_context_state<const ruvia::context>);

class header_and_const_contract_controller final {
public:
    RUVIA_ROUTES_BEGIN(header_and_const_contract_controller)
    RUVIA_GET("/contract/headers", dump_headers);
    RUVIA_GET("/contract/const-state", read_const_state);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> dump_headers(ruvia::context& c) {
        std::string out;
        out.append("dup=").append(std::to_string(c.request().header_fields().count("x-dup")));
        for (const auto& entry : c.request().header_fields().entries()) {
            if (entry.name().starts_with("X-") || entry.name().starts_with("x-")) {
                out.push_back(';');
                out.append(entry.name()).append("=").append(entry.value());
            }
        }
        co_return c.text(std::move(out));
    }

    ruvia::task<ruvia::http_response> read_const_state(ruvia::context& c) {
        const ruvia::context& cc = c;
        const auto& state = cc.worker_services().worker_state<const_contract_worker_state>();
        co_return c.text(std::to_string(state.count_));
    }
};

TEST(Ruvia, test_request_set_header_replaces_first_and_erases_case_insensitive_duplicates_and_accepts_vector_lvalue) {
    ruvia::test_app app;
    app.controllers<header_and_const_contract_controller>().use_worker_state<const_contract_worker_state>();

    const auto duplicated = app.dispatch(
        ruvia::test_request::get("/contract/headers")
            .append_header("X-Dup", "1")
            .append_header("x-dup", "2"));
    EXPECT_EQ(duplicated.status(), ruvia::http_status::ok);
    EXPECT_EQ(duplicated.body(), "dup=2;X-Dup=1;x-dup=2");

    // set_header replaces the first matching occurrence in place and erases all subsequent case-insensitive duplicates.
    const auto deduplicated = app.dispatch(
        ruvia::test_request::get("/contract/headers")
            .append_header("X-Dup", "1")
            .append_header("x-dup", "2")
            .set_header("X-DUP", "only"));
    EXPECT_EQ(deduplicated.status(), ruvia::http_status::ok);
    EXPECT_EQ(deduplicated.body(), "dup=1;X-DUP=only");

    const auto in_place_order = app.dispatch(
        ruvia::test_request::get("/contract/headers")
            .append_header("X-Before", "0")
            .append_header("X-Dup", "1")
            .append_header("X-Middle", "m")
            .append_header("x-dup", "2")
            .set_header("X-DUP", "only"));
    EXPECT_EQ(in_place_order.status(), ruvia::http_status::ok);
    EXPECT_EQ(in_place_order.body(), "dup=1;X-Before=0;X-DUP=only;X-Middle=m");

    // append_headers accepts a named std::vector<http_header_view> lvalue on both lvalue and rvalue test_request.
    std::vector<ruvia::http_header_view> batch{
        {"X-Batch-One", "alpha"},
        {"X-Batch-Two", "beta"},
    };
    const auto batched_rvalue = app.dispatch(ruvia::test_request::get("/contract/headers").append_headers(batch));
    EXPECT_EQ(batched_rvalue.status(), ruvia::http_status::ok);
    EXPECT_EQ(batched_rvalue.body(), "dup=0;X-Batch-One=alpha;X-Batch-Two=beta");

    auto batched_lvalue = ruvia::test_request::get("/contract/headers");
    batched_lvalue.append_headers(batch);
    const auto batched_lvalue_resp = app.dispatch(batched_lvalue);
    EXPECT_EQ(batched_lvalue_resp.status(), ruvia::http_status::ok);
    EXPECT_EQ(batched_lvalue_resp.body(), "dup=0;X-Batch-One=alpha;X-Batch-Two=beta");

    const auto const_state = app.dispatch(ruvia::test_request::get("/contract/const-state"));
    EXPECT_EQ(const_state.status(), ruvia::http_status::ok);
    EXPECT_EQ(const_state.body(), "42");
}

TEST(Ruvia, outbound_io_lookup_returns_empty_category_without_dangling_on_temporary_miss) {
    ruvia::request_io_metrics metrics;
    metrics.record("db", 125);

    const auto hit = metrics.find(std::string("db"));
    EXPECT_EQ(hit.category_, "db");
    EXPECT_EQ(hit.count_, 1U);
    EXPECT_EQ(hit.duration_micros_, 125U);

    const auto miss = metrics.find(std::string("missing"));
    EXPECT_TRUE(miss.category_.empty());
    EXPECT_EQ(miss.category_.data(), nullptr);
    EXPECT_EQ(miss.count_, 0U);
    EXPECT_EQ(miss.duration_micros_, 0U);

    asio::io_context loop_io;
    auto attachment = ruvia::event_loop_attachment(loop_io);
    const auto loop = attachment.loop();
    std::jthread worker_thread([&attachment] {
        attachment.run();
    });

    asio::io_context client_io;
    ruvia::test::tcp_port_reservation port(client_io);
    bool access_called = false;
    ruvia::outbound_io_metric record_miss{.category_ = "non-empty", .count_ = 99, .duration_micros_ = 99};

    ruvia::http_server server(loop, {
                                        .request_stream_ = [](ruvia::request_stream& stream) -> ruvia::task<void> {
        stream.respond(stream.text("ok"));
        co_return;
    },
                                        .access_ = [&access_called, &record_miss](const ruvia::access_log_record& record) noexcept {
        access_called = true;
        record_miss = record.outbound_io(std::string("missing"));
    },
                                    });

    const auto start_server = [&server, listen_port = port.endpoint().port()]() -> ruvia::task<void> {
        server.append_listener({.address_ = "127.0.0.1", .http_ = listen_port, .dispatch_ = ruvia::listener_dispatch::request_stream});
        co_await server.start();
    };
    loop.submit(start_server()).take_value().take_value();

    const std::string raw_req = "GET / HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port.endpoint().port()) + "\r\nConnection: close\r\n\r\n";
    const auto raw_resp = ruvia::test::exchange(client_io, port.endpoint(), raw_req);
    EXPECT_NE(raw_resp.find("200 OK"), std::string::npos);

    loop.submit(server.shutdown()).take_value().take_value();
    attachment.request_stop();
    worker_thread.join();

    EXPECT_TRUE(access_called);
    EXPECT_TRUE(record_miss.category_.empty());
    EXPECT_EQ(record_miss.category_.data(), nullptr);
    EXPECT_EQ(record_miss.count_, 0U);
    EXPECT_EQ(record_miss.duration_micros_, 0U);
}

TEST(Ruvia, testing_facade_destroyed_after_external_loop_stops_retires_worker_state) {
    struct tracked_state final {
        explicit tracked_state(std::atomic<int>& destroyed) noexcept :
            destroyed_(&destroyed) {}
        tracked_state(tracked_state&& other) noexcept :
            destroyed_(std::exchange(other.destroyed_, nullptr)) {}
        tracked_state& operator=(tracked_state&&) = delete;
        ~tracked_state() {
            if (destroyed_ != nullptr) {
                destroyed_->fetch_add(1, std::memory_order_relaxed);
            }
        }
        std::atomic<int>* destroyed_;
    };

    std::atomic<int> destroyed{0};
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    std::jthread worker_thread([&attachment] {
        attachment.run();
    });

    {
        ruvia::test_app app(loop);
        app.controllers<testing_facade_core_tests::testing_facade_controller>();
        app.use_worker_state<tracked_state>([&destroyed] {
            return tracked_state(destroyed);
        });
        const auto response = app.dispatch(ruvia::test_request::get("/t/hello"));
        EXPECT_EQ(response.status(), ruvia::http_status::ok);

        // Sealed host must reject configuration mutation with logic_error before
        // validating malformed arguments such as prefix "/".
        EXPECT_THROW(app.use_at<testing_facade_core_tests::testing_facade_stamp>({.prefix_ = "/"}), std::logic_error);
        EXPECT_THROW(app.on_error_at({.prefix_ = "/", .handler_ = nullptr}), std::logic_error);

        attachment.request_stop();
        worker_thread.join();
    }
    EXPECT_EQ(destroyed.load(std::memory_order_relaxed), 1);
}

}  // namespace testing_facade_extension_tests
