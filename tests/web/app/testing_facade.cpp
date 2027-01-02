#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/error.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "route_test_state.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/http_client.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_server.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/request_state.h"
#include "ruvia/request_stream.h"
#include "ruvia/routes.h"
#include "ruvia/security_middleware.h"
#include "ruvia/server_observation.h"
#include "ruvia/session.h"
#include "ruvia/static_root.h"
#include "ruvia/test_app.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

RUVIA_MODEL(testing_facade_echo, RUVIA_OPTIONAL_FIELD(value, std::string));
RUVIA_MODEL(testing_facade_report, RUVIA_REQUIRED_FIELD(path, std::string), RUVIA_REQUIRED_FIELD(count, std::uint64_t), RUVIA_REQUIRED_FIELD(tags, ruvia::model_array<std::string>));

namespace {

std::string body_of(ruvia::test_app& app, const ruvia::test_request& req) {
    const auto r = app.dispatch(req);
    return std::string(r.body());
}

std::optional<std::string> header_of(ruvia::test_app& app, const ruvia::test_request& req, std::string_view name) {
    const auto r = app.dispatch(req);
    const auto v = r.header(name);
    return v ? std::optional<std::string>(*v) : std::nullopt;
}

}  // namespace

namespace testing_facade_core_tests {

struct facade_counter final {
    facade_counter() = default;
    facade_counter(const facade_counter&) = delete;
    int count_{0};
};
struct startup_fail_tag final {};
struct startup_error final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

template <std::size_t idx>
struct startup_state final {
    std::array<int, 3>& order_;
    int& retired_;
    startup_state(std::array<int, 3>& o, int& r) noexcept :
        order_(o),
        retired_(r) {}
    startup_state(const startup_state&) = delete;
    ~startup_state() {
        order_[idx] = ++retired_;
    }
};

struct throwing_mw final {
    explicit throwing_mw(int* attempts) {
        ++*attempts;
        throw startup_error("middleware startup failed");
    }
    ruvia::task<void> invoke(ruvia::context&, ruvia::next&) {
        co_return;
    }
};

template <bool on_unmatched = false>
struct header_mw final {
    static constexpr bool ruvia_runs_on_unmatched_requests = on_unmatched;
    std::string_view k_{"X-Test-Stamp"}, v_{"on"};
    bool stamp_method_{false};
    header_mw() = default;
    header_mw(std::string_view k, std::string_view v, bool m = false) noexcept :
        k_(k),
        v_(v),
        stamp_method_(m) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
        co_await next();
        c.response().edit().header(k_, v_);
        if (stamp_method_) {
            c.response().edit().header("X-Middleware-Method", c.request().method());
        }
    }
};
using stamp_mw = header_mw<false>;
using always_mw = header_mw<true>;

struct head_stamp_mw final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
        co_await next();
        c.response().edit().header("X-Test-Stamp", "on");
        c.response().edit().header("X-Middleware-Method", c.request().method());
    }
};

struct facade_user final {
    std::string_view name_;
    int level_{0};
};

struct auth_mw final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        const facade_user u{.name_ = c.request().header("X-User").value_or("anonymous"), .level_ = 2};
        const auto binding = c.state().bind(u);
        co_await next();
    }
};

struct unmatched_reject_mw final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        if (c.request().path().starts_with("/guarded")) {
            throw ruvia::http_protocol_error(ruvia::http_status::unauthorized, ruvia::static_text{"unauthorized"}, "unauthorized");
        }
        co_await next();
    }
};

enum class post_action : std::uint8_t { deny,
    replace,
    forbid_after,
    stamp_then_fail };

struct post_mw final {
    post_action act_;
    explicit post_mw(post_action a) noexcept :
        act_(a) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        co_await next();
        if (act_ == post_action::deny) {
            throw ruvia::http_protocol_error(ruvia::http_status::forbidden, ruvia::static_text{"forbidden"}, "forbidden");
        }
        if (act_ == post_action::replace) {
            c.response().set(ruvia::response::text("denied"));
        } else if (act_ == post_action::forbid_after) {
            const std::array h{ruvia::http_header_view{"X-Test-Denied", "after"}};
            c.response().set(ruvia::response::text("denied", {.status_ = ruvia::http_status::forbidden, .headers_ = h}));
        } else {
            c.response().edit().header("X-Test-After", "1");
            throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "conflict");
        }
    }
};

struct policy_stamp_mw final {
    bool after_;
    explicit policy_stamp_mw(bool a) noexcept :
        after_(a) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        if (!after_) {
            c.response().overrides().header("X-Policy", "retained");
        }
        co_await next();
        if (after_) {
            c.response().overrides().header("X-Policy", "retained");
        }
    }
};

struct noop_session_store final : ruvia::session_store {
    ruvia::task<std::optional<std::string>> load(std::string, ruvia::operation_options) override {
        co_return std::nullopt;
    }
    ruvia::task<bool> save(std::string, std::string, std::chrono::seconds, ruvia::operation_options) override {
        co_return true;
    }
    ruvia::task<bool> update(std::string, std::string, std::chrono::seconds, ruvia::operation_options) override {
        co_return true;
    }
    ruvia::task<bool> rotate(std::string, std::string, std::string, std::chrono::seconds, ruvia::operation_options) override {
        co_return true;
    }
    ruvia::task<bool> destroy(std::string, ruvia::operation_options) override {
        co_return true;
    }
};

std::filesystem::path& facade_file_path() {
    static std::filesystem::path path;
    return path;
}
std::optional<ruvia::static_root_snapshot>& facade_static_root() {
    static std::optional<ruvia::static_root_snapshot> root;
    return root;
}

int all_path_evals = 0, on_path_evals = 0;
std::string_view counted_all_path() {
    return ++all_path_evals, "/counted-all";
}
std::string_view counted_on_path() {
    return ++on_path_evals, "/counted-on";
}

class facade_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto g = r.group("/t");
        g.get("/hello", &facade_controller::hello);
        g.all(counted_all_path(), &facade_controller::hello);
        g.on({ruvia::http_known_method::put, ruvia::http_known_method::delete_}, counted_on_path(), &facade_controller::hello);
        g.get("/users/:id", &facade_controller::user);
        g.get("/empty//:id", &facade_controller::user);
        g.get("/slash-link", &facade_controller::slash_link);
        g.get("/tree/*", &facade_controller::tree);
        g.get("/dot-links", &facade_controller::dot_links);
        g.get("/head/:id", &facade_controller::head_metadata, head_stamp_mw{});
        g.get("/greet", &facade_controller::greet);
        g.get("/link", &facade_controller::link);
        g.get("/count", &facade_controller::count);
        g.post("/echo", &facade_controller::echo, ruvia::json_body<testing_facade_echo>{});
        g.get("/boom", &facade_controller::boom);
        g.get("/whoami", &facade_controller::whoami, auth_mw{});
        g.get("/whoami-unbound", &facade_controller::whoami_unbound);
        g.get("/report", &facade_controller::report);
        g.get("/large", &facade_controller::large);
        g.get("/worker", &facade_controller::worker);
        g.get("/partial", &facade_controller::partial);
        g.get("/subrequest", &facade_controller::subrequest);
        g.get("/sub-json", &facade_controller::sub_json);
        g.get("/sub-file", &facade_controller::sub_file);
        g.get("/sub-static", &facade_controller::sub_static);
        g.get("/sub-static/:name", &facade_controller::sub_static);
        g.post("/sub-stream", &facade_controller::sub_stream);
        g.get("/sub-checks", &facade_controller::sub_checks);
        g.get("/sub-refused-file", &facade_controller::sub_refused_file);
        g.get("/typed/:id/:active", &facade_controller::typed_inputs);
        g.get("/captures/:literal/:escaped/:tail", &facade_controller::captures);
        g.get("/repeated/:id/:id", &facade_controller::repeated_captures);
        g.post("/json-array", &facade_controller::json_array);
        g.get("/const-handler", &facade_controller::const_handler, stamp_mw{});
        g.get("/conn-info", &facade_controller::conn_info);
        r.connect("example.com:443", &facade_controller::connect_authority);
        g.add("PROPFIND", "/files", &facade_controller::method_echo);
        g.add("PURGE", "/files", &facade_controller::method_echo);
        g.get("/session-clear", &facade_controller::clear_session);
    }

private:
    ruvia::task<ruvia::http_response> boom(ruvia::buffered_context&) {
        throw std::runtime_error("boom");
        co_return ruvia::http_response{};
    }
    ruvia::task<ruvia::http_response> hello(ruvia::buffered_context&) {
        co_return ruvia::response::text("hello");
    }
    ruvia::task<ruvia::http_response> user(ruvia::buffered_context& c) {
        co_return ruvia::response::body(c.request().param("id").value_or("?"));
    }
    ruvia::task<ruvia::http_response> slash_link(ruvia::buffered_context& c) {
        co_return ruvia::response::body(c.url_for("/t/empty//:id", {"456"}));
    }
    ruvia::task<ruvia::http_response> tree(ruvia::buffered_context& c) {
        co_return ruvia::response::body(c.request().param("*").value_or("?"));
    }
    ruvia::task<ruvia::http_response> link(ruvia::buffered_context& c) {
        co_return ruvia::response::body(c.url_for("/t/users/:id", {"9"}));
    }
    ruvia::task<ruvia::http_response> method_echo(ruvia::buffered_context& c) {
        co_return ruvia::response::body(c.request().method());
    }
    ruvia::task<ruvia::http_response> clear_session(ruvia::buffered_context& c) {
        ruvia::session(c).clear();
        co_return ruvia::response::body("cleared");
    }
    ruvia::task<ruvia::http_response> count(ruvia::buffered_context& c) {
        co_return ruvia::response::body(std::to_string(++c.worker_state<facade_counter>().count_));
    }
    ruvia::task<ruvia::http_response> worker(ruvia::buffered_context& c) {
        co_return ruvia::response::body(std::string(c.worker().valid() ? "valid/" : "invalid/") + (c.worker().is_current() ? "current" : "foreign"));
    }
    ruvia::task<ruvia::http_response> greet(ruvia::buffered_context& c) {
        co_return ruvia::response::body(std::string(c.request().query("name").value_or("nobody")) + "/" + std::string(c.request().cookie("sid").value_or("no-sid")));
    }
    ruvia::task<ruvia::http_response> head_metadata(ruvia::buffered_context& c) {
        const std::array h{ruvia::http_header_view{"X-Handler-Method", c.request().method()}, ruvia::http_header_view{"X-Route-Param", c.request().param("id").value_or("?")}};
        co_return ruvia::response::text("payload", {.headers_ = h});
    }
    ruvia::task<ruvia::http_response> echo(ruvia::buffered_context& c, const testing_facade_echo& body) {
        const auto* v = body.try_get<"value">();
        const std::string_view val = v ? std::string_view(*v) : std::string_view("missing");
        const auto ind = c.request().header("X-Test-Independent");
        co_return ruvia::response::body(ind ? std::string(*ind) + "/" + std::string(val) : std::string(val));
    }
    ruvia::task<ruvia::http_response> whoami(ruvia::buffered_context& c) {
        const auto& u = c.state().get<facade_user>();
        co_return ruvia::response::body(std::string(u.name_) + "/" + std::to_string(u.level_));
    }
    ruvia::task<ruvia::http_response> whoami_unbound(ruvia::buffered_context& c) {
        try {
            (void)c.state().get<facade_user>();
            co_return ruvia::response::body("bound");
        } catch (const std::logic_error&) {
            co_return ruvia::response::body("unbound");
        }
    }
    ruvia::task<ruvia::http_response> report(ruvia::buffered_context& c) {
        testing_facade_report r;
        r.set<"path">(c.request().path()).set<"count">(2U);
        r.ensure<"tags">().emplace_back("a\"quoted");
        r.ensure<"tags">().emplace_back("b");
        co_return ruvia::response::json(r);
    }
    ruvia::task<ruvia::http_response> large(ruvia::buffered_context& c) {
        const auto fill = c.request().query("fill").value_or("x");
        co_return ruvia::response::body(std::string(1024 * 1024, fill.empty() ? 'x' : fill.front()));
    }
    ruvia::task<ruvia::http_response> partial(ruvia::buffered_context&) {
        static const std::array h{ruvia::http_header_view{"Content-Range", "bytes 0-3/10"}, ruvia::http_header_view{"ETag", "\"v1\""}, ruvia::http_header_view{"Cache-Control", "public, max-age=60"}, ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
        co_return ruvia::response::body("abcd", {.status_ = ruvia::http_status::partial_content, .headers_ = h});
    }
    ruvia::task<ruvia::http_response> subrequest(ruvia::buffered_context& c) {
        std::string method(c.request().query("method").value_or("GET")), target(c.request().query("target").value_or("/"));
        auto pending = c.dispatch({.method_ = method, .target_ = target});
        method = "PUT";
        target = "/mutated";
        auto child = co_await std::move(pending);
        const std::array h{ruvia::http_header_view{"X-Test-Relayed", "1"}};
        const auto addr = reinterpret_cast<std::uintptr_t>(child.body().data()), sz = child.body().size();
        auto resp = ruvia::response::text(std::move(child).take_body(), {.status_ = child.status(), .headers_ = h});
        EXPECT_TRUE(child.body().empty() && (sz < 4096 || reinterpret_cast<std::uintptr_t>(resp.body().data()) == addr));
        co_return resp;
    }
    ruvia::task<ruvia::http_response> sub_json(ruvia::buffered_context& c) {
        auto pending = [&c] {
            const std::array fields{ruvia::http_header_view{"X-Test-Independent", "retained"}, ruvia::http_header_view{"X-Empty", {}}, ruvia::http_header_view{"Content-Type", "application/json"}};
            const auto json = ruvia::as_bytes(R"({"value":"from byte storage"})");
            return c.dispatch({.method_ = "POST", .target_ = "/t/echo", .headers_ = fields, .body_ = std::vector<std::byte>(json.begin(), json.end())});
        }();
        auto child = co_await std::move(pending);
        const auto st = child.status();
        co_return ruvia::response::body(std::move(child).take_body(), {.status_ = st});
    }
    ruvia::task<ruvia::http_response> captures(ruvia::buffered_context& c) {
        const auto req = c.request();
        if (req.query("order") == "scalar") {
            EXPECT_EQ(req.param("literal"), "plain");
        }
        std::string body;
        for (const auto& f : req.param_fields()) {
            body.append(f.name()).append("=").append(f.value()).append(";");
        }
        co_return ruvia::response::text(body + std::string(req.param("escaped").value_or("?")));
    }
    ruvia::task<ruvia::http_response> repeated_captures(ruvia::buffered_context& c) {
        const auto req = c.request();
        EXPECT_TRUE(req.param("id") == "12" && req.param<int>("id").value() == 12 && req.param_fields().get("id") == "12");
        std::string body;
        for (const auto& f : req.param_fields()) {
            body.append(f.name()).append("=").append(f.value()).append(";");
        }
        co_return ruvia::response::text(std::move(body));
    }
    ruvia::task<ruvia::http_response> typed_inputs(ruvia::buffered_context& c) const {
        const auto id = c.request().param<std::uint32_t>("id"), page_u = c.request().param<std::uint32_t>("id");
        (void)page_u;
        const auto active = c.request().param<bool>("active");
        const auto page = c.request().query<std::int64_t>("page");
        const auto verbose = c.request().query<bool>("verbose");
        if (!id) {
            co_return ruvia::response::error(id.error());
        }
        if (!active) {
            co_return ruvia::response::error(active.error());
        }
        if (!page) {
            co_return ruvia::response::error(page.error());
        }
        if (!verbose) {
            co_return ruvia::response::error(verbose.error());
        }
        const std::string_view args[]{"12", "true"};
        co_return ruvia::response::text(std::to_string(id->value_or(0)) + ":" + (active->value_or(false) ? "1" : "0") + ":" + std::to_string(page->value_or(1)) + ":" + (verbose->value_or(false) ? "1" : "0") + ":none:" + c.url_for("/t/typed/:id/:active", std::span<const std::string_view>(args)));
    }
    ruvia::task<ruvia::http_response> json_array(ruvia::buffered_context& c) const {
        auto parsed = ruvia::parse_json<ruvia::model_array<std::string>>(co_await c.body().read_text());
        if (!parsed) {
            co_return ruvia::response::error({.status_ = ruvia::http_status::bad_request, .code_ = "invalid_json", .message_ = parsed.error().message(), .validation_issues_ = parsed.error().issues()});
        }
        parsed->emplace_back("tail");
        co_return ruvia::response::json(*parsed);
    }
    ruvia::task<ruvia::http_response> const_handler(ruvia::buffered_context&) const {
        co_return ruvia::response::text("const-ok");
    }
    ruvia::task<ruvia::http_response> conn_info(ruvia::buffered_context& c) const {
        const auto& ci = c.transport().connection();
        co_return ruvia::response::text(std::string(ci.remote().address().to_string()) + ":" + std::to_string(ci.remote().port().value()) + "/" + std::string(ci.client().address().to_string()) + (ci.via_trusted_proxy() ? "/proxy/" : "/direct/") + (ci.plain() != nullptr ? "plain" : "tls"));
    }
    ruvia::task<ruvia::http_response> dot_links(ruvia::buffered_context& c) {
        std::string reply;
        for (const auto& [pat, val] : {std::pair{"/t/users/:id", "."}, std::pair{"/t/users/:id", ".."}, std::pair{"/t/tree/*", "."}, std::pair{"/t/tree/*", ".."}, std::pair{"/t/tree/*", "./a"}, std::pair{"/t/tree/*", "a/../b"}, std::pair{"/t/tree/*", "a/."}, std::pair{"/t/tree/*", "a\\b"}, std::pair{"example.com:443", "a"}}) {
            bool rej = false;
            try {
                (void)c.url_for(pat, {val});
            } catch (const std::invalid_argument&) {
                rej = true;
            }
            reply.push_back(rej ? 'x' : '-');
        }
        co_return ruvia::response::body(reply + " " + c.url_for("/t/tree/*", {"a.b/..c/.d"}) + " " + c.url_for("/t/tree/*", {"/a"}));
    }
    ruvia::task<void> connect_authority(ruvia::upgraded_context&, ruvia::http_tunnel&) {
        co_return;
    }
    ruvia::task<ruvia::http_response> sub_file(ruvia::buffered_context& c) {
        co_return co_await c.response().file({.path_ = facade_file_path()});
    }
    ruvia::task<ruvia::http_response> sub_static(ruvia::buffered_context& c) {
        co_return co_await c.response().static_file(*facade_static_root(), {.relative_path_ = c.request().param("name").value_or("asset.txt")});
    }
    ruvia::task<void> sub_stream(ruvia::stream_context& c) {
        (void)co_await c.response().send(ruvia::response::text("stream"));
    }
    ruvia::task<ruvia::http_response> sub_checks(ruvia::buffered_context& c) {
        bool stream_rej = false, multi_rej = false, conn_rej = true;
        try {
            (void)co_await c.dispatch({.method_ = "POST", .target_ = "/t/sub-stream", .body_ = "abc"});
        } catch (const std::logic_error&) {
            stream_rej = true;
        }
        try {
            const ruvia::http_header_view rh[]{{"Range", "bytes=0-1, 4-5"}};
            (void)co_await c.dispatch({.method_ = "GET", .target_ = "/t/sub-file", .headers_ = rh});
        } catch (const std::logic_error&) {
            multi_rej = true;
        }
        for (const auto name : {"TE", "Keep-Alive", "Proxy-Connection", "Transfer-Encoding"}) {
            const ruvia::http_header_view ch[]{{name, "trailers"}};
            try {
                (void)co_await c.dispatch({.method_ = "GET", .target_ = "/t/hello", .headers_ = ch});
                conn_rej = false;
            } catch (const std::invalid_argument&) {
            }
        }
        std::array<ruvia::http_header_view, 17> eh;
        eh.fill({"X-Test-Field", "present"});
        eh.back() = {"Accept-Encoding", "identity;q=0"};
        const auto r406 = co_await c.dispatch({.method_ = "GET", .target_ = "/t/hello", .headers_ = eh});
        co_return ruvia::response::body(std::string{stream_rej ? '1' : '0', multi_rej ? '1' : '0', r406.status() == ruvia::http_status::not_acceptable ? '1' : '0', conn_rej ? '1' : '0'});
    }
    ruvia::task<ruvia::http_response> sub_refused_file(ruvia::buffered_context& c) {
        const ruvia::http_header_view eh[]{{"Accept-Encoding", "identity;q=0"}};
        try {
            (void)co_await c.dispatch({.method_ = "GET", .target_ = "/t/hello", .headers_ = eh});
            co_return ruvia::response::body("delivered");
        } catch (const std::logic_error&) {
            co_return ruvia::response::body("rejected");
        }
    }
};

ruvia::task<ruvia::http_response> facade_not_found(ruvia::context&) {
    co_return ruvia::response::body("custom-miss", {.status_ = ruvia::http_status::not_found});
}
ruvia::task<ruvia::http_response> api_scoped_miss(ruvia::context&) {
    co_return ruvia::response::body("api-miss", {.status_ = ruvia::http_status::not_found});
}
ruvia::task<ruvia::http_response> facade_error(ruvia::context&, ruvia::http_error_view err) {
    co_return ruvia::response::body("custom-error", {.status_ = err.status()});
}

struct limited_mw final {
    static constexpr std::size_t ruvia_request_body_limit_bytes = 16;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
        co_await next();
        c.response().edit().header("X-Limited", "yes");
    }
};

template <typename mw>
concept has_host_registration = requires(ruvia::test_app& app) { app.use<mw>(); } ||
    requires(ruvia::test_app& app, mw value) { app.use(value); } ||
    requires(ruvia::test_app& app) { app.use_at<mw>({.prefix_ = "/t"}); } ||
    requires(ruvia::test_app& app, mw value) { app.use_at({.prefix_ = "/t"}, value); };
static_assert(!has_host_registration<ruvia::json_body<testing_facade_echo>>);
static_assert(!has_host_registration<limited_mw>);
struct zero_limit final {
    static constexpr std::size_t ruvia_request_body_limit_bytes = 0;
};
static_assert(!ruvia::route_modifier<zero_limit>);

TEST(Ruvia, request_state_binds_object_identity_despite_overloaded_address_of) {
    struct state_value final {
        const state_value* operator&() const noexcept {
            return nullptr;
        }
    };
    ruvia::request_state state;
    const state_value outer{}, inner{};
    const auto outer_binding = state.bind(outer);
    {
        const auto inner_binding = state.bind(inner);
        EXPECT_EQ(state.try_get<state_value>(), std::addressof(inner));
    }
    EXPECT_EQ(state.try_get<state_value>(), std::addressof(outer));
}

TEST(Ruvia, testing_facade_executable_body_limit_tightens_group_admission) {
    ruvia::test_app app;
    class limited_controller final {
    public:
        static void routes(ruvia::routes& r) {
            auto group = r.group("/limited", ruvia::body_limit{32});
            group.post<limited_mw>("/body", &limited_controller::body);
        }

    private:
        ruvia::task<ruvia::http_response> body(ruvia::buffered_context& c) {
            co_return ruvia::response::body(co_await c.body().read_text());
        }
    };
    app.controller<limited_controller>();
    const auto accepted = app.dispatch(ruvia::test_request::post("/limited/body").body(std::string(16, 'a')));
    EXPECT_EQ(accepted.body(), std::string(16, 'a'));
    EXPECT_EQ(accepted.header("X-Limited"), "yes");
    const auto rejected = app.dispatch(ruvia::test_request::post("/limited/body").body(std::string(17, 'a')));
    EXPECT_EQ(rejected.status(), ruvia::http_status::content_too_large);
    EXPECT_FALSE(rejected.header("X-Limited").has_value());
}

struct trace_mw final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    std::string& trace_;
    char tag_;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
        trace_.push_back(tag_);
        if (tag_ == 'G' && c.request().query("stop") == "1") {
            c.response().set(ruvia::response::text("stopped"));
            co_return;
        }
        co_await next();
        if (c.exception() && c.response().current() != nullptr) {
            trace_.push_back('!');
        }
        trace_.push_back(tag_);
    }
};

TEST(Ruvia, testing_facade_scoped_middleware_unwinds_only_entered_layers) {
    std::string trace;
    ruvia::test_app app;
    {
        class trace_controller final {
        public:
            static void routes(ruvia::routes& r) {
                auto& trace = ruvia::test::registration_state<std::string>::get();
                auto group = r.group("/:area", trace_mw{trace, 'F'});
                group.use(trace_mw{trace, 'G'});
                group.get("/item", &trace_controller::item, trace_mw{trace, 'H'}, trace_mw{trace, 'I'}, trace_mw{trace, 'J'});
            }

        private:
            ruvia::http_response item(ruvia::buffered_context& c) {
                auto& trace = *c.state().get<std::string*>();
                trace.push_back('T');
                if (c.request().query("fail") == "1") {
                    throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "conflict");
                }
                return ruvia::response::text("done");
            }
        };
        const ruvia::test::registration_state scope(trace);
        app.use(ruvia::test::provide_state{&trace}).use(trace_mw{trace, 'A'}).use_at({.prefix_ = "/admin"}, trace_mw{trace, 'B'}).use_at({.prefix_ = "/admin"}, trace_mw{trace, 'C'}).use<stamp_mw>().use(trace_mw{trace, 'D'}).use_at({.prefix_ = "/unused"}, trace_mw{trace, 'X'}).use(trace_mw{trace, 'E'}).on_error(&facade_error).controller<trace_controller>();
    }
    const auto check = [&app, &trace](std::string_view path, ruvia::http_status_code status, std::string_view expected) {
        trace.clear();
        const auto response = app.dispatch(ruvia::test_request::get(path));
        EXPECT_EQ(response.status(), status) << path;
        EXPECT_EQ(trace, expected) << path;
    };
    check("/%61dmin/item", ruvia::http_status::ok, "ABCDEFGHIJTJIHGFEDCBA");
    check("/other/item", ruvia::http_status::ok, "ADEFGHIJTJIHGFEDA");
    check("/admin/item?stop=1", ruvia::http_status::ok, "ABCDEFGFEDCBA");
    check("/admin/item?fail=1", ruvia::http_status::conflict, "ABCDEFGHIJT!J!I!H!G!F!E!D!C!B!A");
    check("/admin/missing", ruvia::http_status::not_found, "ABCDEEDCBA");
    check("/other/missing", ruvia::http_status::not_found, "ADEEDA");
}

TEST(Ruvia, testing_facade_next_expires_on_return_and_rejects_second_await) {
    using borrowed_next = std::optional<std::reference_wrapper<ruvia::next>>;
    struct outer final {
        borrowed_next& inner_;
        ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) const {
            co_await next();
            auto expired = std::exchange(inner_, {});
            co_await expired.value().get()();
        }
    };
    struct inner final {
        borrowed_next& saved_;
        ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
            saved_.emplace(next);
            if (c.request().query("respond") == "1") {
                c.response().set(ruvia::response::text("selected"));
            }
            auto once = next();
            co_await std::move(once);
            if (c.request().query("repeat") == "1") {
                co_await std::move(once);
            }
        }
    };

    borrowed_next saved;
    int calls = 0;
    ruvia::test_app app;
    {
        class next_controller final {
        public:
            static void routes(ruvia::routes& r) {
                auto& saved = ruvia::test::registration_state<borrowed_next>::get();
                r.get("/next", &next_controller::once, inner{saved});
            }

        private:
            ruvia::http_response once(ruvia::buffered_context& c) {
                auto& calls = *c.state().get<int*>();
                ++calls;
                return ruvia::response::text("once");
            }
        };
        const ruvia::test::registration_state scope(saved);
        app.use(ruvia::test::provide_state{&calls}).use(outer{saved}).controller<next_controller>();
    }
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/next")), "once");
    const auto repeated = app.dispatch(ruvia::test_request::get("/next?repeat=1"));
    EXPECT_EQ(repeated.status(), ruvia::http_status::internal_server_error);
    EXPECT_NE(repeated.body().find("next_called_multiple_times"), std::string_view::npos);
    const auto after_response = app.dispatch(ruvia::test_request::get("/next?respond=1"));
    EXPECT_EQ(after_response.status(), ruvia::http_status::internal_server_error);
    EXPECT_NE(after_response.body().find("next_called_after_response"), std::string_view::npos);
    EXPECT_EQ(calls, 2);
}

TEST(Ruvia, testing_facade_routing_params_head_reverse_urls_captures_and_typed_inputs) {
    const auto all_before = all_path_evals, on_before = on_path_evals;
    ruvia::test_app app;
    app.controller<facade_controller>().set_trusted_proxies({.cidrs_ = {"10.0.0.0/8"}, .trust_x_forwarded_proto_ = true});

    for (const auto& [path, expected] : {std::pair{"/t/counted-all", "hello"}, std::pair{"/t/users/42", "42"}, std::pair{"/t/link", "/t/users/9"}, std::pair{"/t/worker", "valid/current"}, std::pair{"/t/whoami", "anonymous/2"}, std::pair{"/t/empty//42", "42"}, std::pair{"/t/dot-links", "xxxxxxxxx /t/tree/a.b/..c/.d /t/tree//a"}, std::pair{"/t/tree/a.b/..c/.d", "a.b/..c/.d"}, std::pair{"/t/tree//a", "/a"}, std::pair{"/t/tree/a%20b/c", "a b/c"}, std::pair{"/t/tree/public/%252E%252E/private", "public/%2E%2E/private"}, std::pair{"/t/users/a%2Fb", "a/b"}, std::pair{"/t/typed/42/true?page=-5&verbose=1", "42:1:-5:1:none:/t/typed/12/true"}, std::pair{"/t/conn-info", "127.0.0.1:0/127.0.0.1/direct/plain"}}) {
        EXPECT_EQ(body_of(app, ruvia::test_request::get(path)), expected) << path;
    }
    EXPECT_TRUE(body_of(app, ruvia::test_request::put("/t/counted-on")) == "hello" && all_path_evals > all_before && (all_path_evals - all_before) == (on_path_evals - on_before));
    auto cookies = ruvia::test_request::get("/t/greet").cookie("sid", "first").append_header("cOoKiE", "sid=second").cookie("sid", "third");
    EXPECT_EQ(body_of(app, cookies), "nobody/first");
    EXPECT_EQ(body_of(app, cookies.set_header("Cookie", "sid=replaced")), "nobody/replaced");
    EXPECT_TRUE(body_of(app, ruvia::test_request::get("/t/greet?name=ada").cookie("sid", "s-1")) == "ada/s-1" && body_of(app, ruvia::test_request::get("http://example.test/t/hello").set_header("Host", "stale.example")) == "hello" && app.dispatch(ruvia::test_request::options("http://example.test").set_header("Host", "stale.example")).status() == ruvia::http_status::no_content && body_of(app, ruvia::test_request::method("PROPFIND", "/t/files")) == "PROPFIND" && body_of(app, ruvia::test_request::method("PURGE", "/t/files")) == "PURGE" && body_of(app, ruvia::test_request::get("/t/whoami").set_header("X-User", "ada")) == "ada/2" && body_of(app, ruvia::test_request::get("/t/whoami-unbound").set_header("X-User", "ada")) == "unbound");

    const auto rep = app.dispatch(ruvia::test_request::get("/t/report"));
    const auto rep_parsed = rep.json<testing_facade_report>();
    ASSERT_TRUE(rep.ok() && rep_parsed.has_value());
    EXPECT_TRUE(rep_parsed->get<"path">() == "/t/report" && rep_parsed->get<"count">() == 2U);
    const auto head = app.dispatch(ruvia::test_request::head("/t/head/42"));
    EXPECT_TRUE(rep.body() == R"({"path":"/t/report","count":2,"tags":["a\"quoted","b"]})" && rep.header("Content-Type") == "application/json");
    EXPECT_TRUE(head.status() == ruvia::http_status::ok && head.body().empty() && head.header("X-Handler-Method") == "HEAD" && head.header("X-Middleware-Method") == "HEAD" && head.header("X-Route-Param") == "42" && head.header("X-Test-Stamp") == "on");

    for (const auto p : {"/t/empty/42", "/t/empty///42", "/t/users//"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(p)).status(), ruvia::http_status::not_found);
    }
    const auto slink = body_of(app, ruvia::test_request::get("/t/slash-link"));
    EXPECT_TRUE(slink == "/t/empty//456" && body_of(app, ruvia::test_request::get(slink)) == "456");
    for (const auto p : {"/t/tree/secret%2Fkey.txt", "/t/tree/x%2F..%2Fsecret", "/t/tree/a%5Cb", "/t/typed/not-an-int/true", "/t/typed/42/true?page=abc"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(p)).status(), ruvia::http_status::bad_request) << p;
    }
    for (const std::string_view ord : {"?order=scalar", "?order=fields"}) {
        for (const std::string_view cap : {"a-b", "a%2Fb"}) {
            EXPECT_EQ(body_of(app, ruvia::test_request::get("/t/captures/plain/" + std::string(cap) + "/end" + std::string(ord))), cap == "a-b" ? "literal=plain;escaped=a-b;tail=end;a-b" : "literal=plain;escaped=a/b;tail=end;a/b");
        }
    }
    for (const auto p : {"/t/repeated/12/34", "/t/repeated/%31%32/34", "/t/repeated/12/%33%34", "/t/repeated/%31%32/%33%34"}) {
        EXPECT_EQ(body_of(app, ruvia::test_request::get(p)), "id=12;id=34;");
    }
    const auto cr = app.dispatch(ruvia::test_request::get("/t/const-handler"));
    ruvia::model_array<std::string> items;
    items.emplace_back("first");
    EXPECT_TRUE(cr.body() == "const-ok" && cr.header("X-Test-Stamp") == "on" && body_of(app, ruvia::test_request::post("/t/json-array").json(items)) == R"(["first","tail"])" && body_of(app, ruvia::test_request::get("/t/conn-info").remote("10.1.2.3", 12345).set_header("X-Forwarded-For", "203.0.113.9")) == "10.1.2.3:12345/203.0.113.9/proxy/plain");
}

TEST(Ruvia, testing_facade_request_validation_headers_expect_and_media_type_split) {
    ruvia::test_app app;
    app.controller<facade_controller>();
    EXPECT_TRUE(app.dispatch(ruvia::test_request::get("/bad path")).status() == ruvia::http_status::bad_request && app.dispatch(ruvia::test_request::method("BAD(METHOD", "/")).status() == ruvia::http_status::bad_request && app.dispatch(ruvia::test_request::get("/t/hello").set_header("Bad Header", "x")).status() == ruvia::http_status::bad_request && app.dispatch(ruvia::test_request::get("/t/hello").set_header("X-Big", std::string(ruvia::max_http_header_bytes, 'x'))).status() == ruvia::http_status::request_header_fields_too_large);

    const auto rejected_head = app.dispatch(ruvia::test_request::head("/t/hello").set_header("Bad Header", "x"));
    EXPECT_EQ(rejected_head.status(), ruvia::http_status::bad_request);
    EXPECT_TRUE(rejected_head.body().empty());
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/t/hello").https().set_header("Host", ".example.test")).status(), ruvia::http_status::misdirected_request);
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/t/greet?x=1").https().set_header("Host", "example.test").query("name", "A+B & C")), "A+B & C/no-sid");

    const auto ind = app.dispatch(ruvia::test_request::post("/t/echo").json(R"({"value":"body"})").append_header("Content-Length", "5").append_header("Content-Length", "6").append_header("Transfer-Encoding", "chunked").set_header("X-Test-Independent", "header"));
    auto many = ruvia::test_request::get("/t/hello");
    for (int i = 0; i < 80; ++i) {
        many.append_header("X-Test", "v");
    }
    const auto early = app.dispatch(ruvia::test_request::post("/t/echo").json(R"({"value":"unsafe"})").append_header("early-data", "").append_header("Early-Data", "0"));
    EXPECT_EQ(early.status(), ruvia::http_status::too_early);
    auto req = ruvia::test_request::post("/t/echo").json(R"({"value":"ready"})").set_header("Expect", "100-continue");
    EXPECT_TRUE(ind.status() == ruvia::http_status::ok && ind.body() == "header/body" && app.dispatch(many).status() == ruvia::http_status::ok && body_of(app, req) == "ready");
    req.append_header("eXpEcT", "preferred-report");
    const auto rej = app.dispatch(req);
    EXPECT_TRUE(rej.status() == ruvia::http_status::expectation_failed && rej.body().find("unsupported_expectation") != std::string_view::npos && body_of(app, ruvia::test_request::post("/t/echo").json(R"({"value":"hi"})")) == "hi" && app.dispatch(ruvia::test_request::post("/t/echo").body(R"({"value":"hi"})", "text/plain")).status() == ruvia::http_status::unsupported_media_type && app.dispatch(ruvia::test_request::post("/t/echo").json("{not-json")).status() == ruvia::http_status::bad_request);
}

TEST(Ruvia, testing_facade_app_config_startup_failures_fallbacks_and_scope_validation) {
    ruvia::test_app app, other;
    app.controller<facade_controller>().use<stamp_mw>().on_not_found(&facade_not_found).on_not_found_at({.prefix_ = "/api", .handler_ = &api_scoped_miss});
    EXPECT_THROW(app.use_worker_state<facade_counter>(static_cast<facade_counter (*)()>(nullptr)), std::invalid_argument);
    EXPECT_THROW(app.use_worker_state<facade_counter>(std::function<facade_counter()>{}), std::invalid_argument);
    app.use_worker_state<facade_counter>();
    other.controller<facade_controller>().use_worker_state<facade_counter>().use<stamp_mw>("X-Test-Configured", "other");
    EXPECT_TRUE(header_of(app, ruvia::test_request::get("/t/hello"), "X-Test-Stamp") == "on" && body_of(app, ruvia::test_request::get("/t/count")) == "1" && body_of(app, ruvia::test_request::get("/t/count")) == "2" && body_of(other, ruvia::test_request::get("/t/count")) == "1" && header_of(other, ruvia::test_request::get("/t/hello"), "X-Test-Configured") == "other" && body_of(app, ruvia::test_request::get("/api/missing")) == "api-miss" && body_of(app, ruvia::test_request::get("/nope")) == "custom-miss" && app.dispatch(ruvia::test_request::delete_("/t/hello")).status() == ruvia::http_status::method_not_allowed);
    EXPECT_THROW(app.use<stamp_mw>(), std::logic_error);

    // Worker startup failure retires in reverse order without retrying & seals app; pre-worker ctor failure retained.
    {
        struct start_mw final {
            startup_state<2> life_;
            start_mw(std::array<int, 3>& o, int& r) noexcept :
                life_(o, r) {}
            ruvia::task<void> invoke(ruvia::context&, ruvia::next& n) {
                co_await n();
            }
        };
        int calls = 0, retired = 0, ctor_calls = 0;
        std::array<int, 3> order{};
        ruvia::test_app failing, bad_ctor;
        failing.controller<facade_controller>().use<start_mw>(std::ref(order), std::ref(retired));
        failing.use_worker_state<startup_state<0>>([&] {
            return startup_state<0>(order, retired);
        });
        failing.use_worker_state<startup_state<1>>([&] {
            return startup_state<1>(order, retired);
        });
        failing.use_worker_state<startup_fail_tag>([&]() -> startup_fail_tag {
            if (++calls == 1) {
                throw std::runtime_error("startup failed");
            }
            return {};
        });
        bad_ctor.controller<facade_controller>().use<throwing_mw>(&ctor_calls);
        for (int i = 0; i < 2; ++i) {
            EXPECT_THROW((void)failing.dispatch(ruvia::test_request::get("/t/hello")), std::runtime_error);
            EXPECT_THROW((void)bad_ctor.dispatch(ruvia::test_request::get("/t/hello")), startup_error);
        }
        EXPECT_TRUE(retired == 3 && order == (std::array{2, 1, 3}) && calls == 1 && ctor_calls == 1);
        EXPECT_FALSE(failing.worker().accepting());
        EXPECT_FALSE(bad_ctor.worker().accepting());
        EXPECT_THROW(failing.use<stamp_mw>(), std::logic_error);
        EXPECT_THROW(bad_ctor.use<stamp_mw>(), std::logic_error);
    }

    // Empty middleware value copied (not default constructed) + configured middleware reusable across requests.
    {
        struct non_def_stamp final {
            non_def_stamp() {
                throw startup_error("unexpected default");
            }
            explicit non_def_stamp(std::in_place_t) noexcept {}
            ruvia::task<void> invoke(ruvia::context& c, ruvia::next& n) const {
                co_await n();
                c.response().edit().header("X-Test-Value", "copied");
            }
        };
        ruvia::test_app a;
        a.controller<facade_controller>().use_at({.prefix_ = "/t/hello"}, non_def_stamp(std::in_place)).use<stamp_mw>("X-Test-Configured", "audit");
        const auto r1 = a.dispatch(ruvia::test_request::get("/t/hello")), r2 = a.dispatch(ruvia::test_request::get("/t/users/42"));
        EXPECT_TRUE(r1.header("X-Test-Value") == "copied" && r1.header("X-Test-Configured") == "audit" && !r2.header("X-Test-Value").has_value() && r2.header("X-Test-Configured") == "audit");
    }

    // Stateful fallbacks, 422 validation issues in on_error, no 406 renegotiation on errors.
    {
        std::string brand = "tenant-a";
        ruvia::test_app a;
        a.controller<facade_controller>().on_not_found([brand](ruvia::context&) -> ruvia::task<ruvia::http_response> {
            co_return ruvia::response::text(brand, {.status_ = ruvia::http_status::not_found});
        });
        a.on_error([brand](ruvia::context& c, ruvia::http_error_view err) -> ruvia::task<ruvia::http_response> {
            if (c.request().query("validate") == "1") {
                ruvia::validator v;
                v.value(std::optional<std::string>{}, "email").required("email is required");
                co_return ruvia::response::error({.status_ = ruvia::http_status::unprocessable_content, .code_ = "invalid_payload", .message_ = "bad payload", .validation_issues_ = v.issues()});
            }
            co_return ruvia::response::text(brand + ":error", {.status_ = err.status()});
        });
        const auto v422 = a.dispatch(ruvia::test_request::get("/t/boom?validate=1"));
        EXPECT_TRUE(body_of(a, ruvia::test_request::get("/nowhere")) == "tenant-a" && body_of(a, ruvia::test_request::get("/t/boom")) == "tenant-a:error" && v422.status() == ruvia::http_status::unprocessable_content && v422.body().find("\"invalid_payload\"") != std::string_view::npos && v422.body().find("email is required") != std::string_view::npos);
        for (const auto enc : {"identity;q=0, *;q=0", "gzip, identity;q=0"}) {
            EXPECT_TRUE(a.dispatch(ruvia::test_request::get("/t/boom").set_header("Accept-Encoding", enc)).status() == ruvia::http_status::internal_server_error && a.dispatch(ruvia::test_request::get("/t/hello").set_header("Accept-Encoding", enc)).status() == ruvia::http_status::not_acceptable);
        }
    }

    // Prefix snapshotting before move, duplicate/malformed/root-scope rejections, aliased scope normalization.
    {
        struct moving_fb final {
            std::string& pfx_;
            explicit moving_fb(std::string& p) noexcept :
                pfx_(p) {}
            moving_fb(const moving_fb&) = default;
            moving_fb(moving_fb&& o) noexcept :
                pfx_(o.pfx_) {
                pfx_[1] = 'u';
            }
            ruvia::task<ruvia::http_response> operator()(ruvia::context& c) const {
                return api_scoped_miss(c);
            }
            ruvia::task<ruvia::http_response> operator()(ruvia::context& c, ruvia::http_error_view e) const {
                return facade_error(c, e);
            }
        };
        std::string pfx = "/t/";
        const moving_fb fb(pfx);
        // Construct the parameter from a prvalue so MSVC does not move the inline target before registration snapshots prefix_.
        const auto nf_opts = [&]() -> ruvia::scoped_not_found_handler_options {
            return {.prefix_ = pfx, .handler_ = fb};
        };
        const auto err_opts = [&]() -> ruvia::scoped_error_handler_options {
            return {.prefix_ = pfx, .handler_ = fb};
        };
        ruvia::test_app a;
        a.controller<facade_controller>();
        a.on_not_found_at(nf_opts());
        pfx = "/t/";
        a.on_error_at(err_opts());
        pfx.clear();
        EXPECT_TRUE(body_of(a, ruvia::test_request::get("/t/missing")) == "api-miss" && body_of(a, ruvia::test_request::get("/t/boom")) == "custom-error" && body_of(a, ruvia::test_request::get("/u/missing")) != "api-miss");
        EXPECT_THROW(a.on_error_at({.prefix_ = "/other", .handler_ = &facade_error}), std::logic_error);
    }
    {
        ruvia::test_app a;
        EXPECT_THROW(a.on_not_found_at({.prefix_ = "/api", .handler_ = nullptr}), std::invalid_argument);
        a.on_not_found_at({.prefix_ = "/api", .handler_ = &api_scoped_miss}).on_error_at({.prefix_ = "/api/", .handler_ = &facade_error});
        EXPECT_THROW(a.on_not_found_at({.prefix_ = "/api///", .handler_ = &api_scoped_miss}), std::invalid_argument);
        EXPECT_THROW(a.on_error_at({.prefix_ = "/api", .handler_ = &facade_error}), std::invalid_argument);
        for (const auto bad : {"api", "/api?debug=1", "/bad path", "/api#frag", "/", "//"}) {
            EXPECT_THROW(a.on_not_found_at({.prefix_ = bad, .handler_ = &api_scoped_miss}), std::invalid_argument) << bad;
        }
        EXPECT_THROW(a.on_error_at({.prefix_ = "//", .handler_ = &facade_error}), std::invalid_argument);
        EXPECT_THROW(a.use_at<stamp_mw>({.prefix_ = "/"}, "X-Test-Scope", "root"), std::invalid_argument);
        a.on_not_found(&facade_not_found).on_error(&facade_error);
        EXPECT_THROW(a.on_not_found(&api_scoped_miss), std::invalid_argument);
        EXPECT_THROW(a.on_error(&facade_error), std::invalid_argument);
        EXPECT_EQ(body_of(a, ruvia::test_request::get("/nope")), "custom-miss");
    }

    struct aliased_scope final {
        std::array<char, sizeof("/t/users/42/")> path_ = std::to_array("/t/users/42/");
        aliased_scope() = default;
        aliased_scope(const aliased_scope&) = default;
        aliased_scope(aliased_scope&& o) noexcept :
            path_(o.path_) {
            o.path_[sizeof("/t/users/") - 1] = '5';
        }
        ruvia::task<void> invoke(ruvia::context& c, ruvia::next& n) const {
            co_await n();
            c.response().edit().header("X-Test-Scope", "matched");
        }
    };
    for (const bool by_val : {false, true}) {
        ruvia::test_app a;
        a.controller<facade_controller>();
        aliased_scope src;
        const ruvia::middleware_scope_options sc{.prefix_ = src.path_.data()};
        by_val ? (void)a.use_at(sc, std::move(src)) : (void)a.use_at<aliased_scope>(sc, std::move(src));
        EXPECT_TRUE(header_of(a, ruvia::test_request::get("/t/users/42"), "X-Test-Scope") == "matched" && !header_of(a, ruvia::test_request::get("/t/users/52"), "X-Test-Scope").has_value());
    }
}

TEST(Ruvia, testing_facade_unmatched_security_headers_and_response_replacement_metadata) {
    {
        ruvia::test_app app;
        app.controller<facade_controller>().use<always_mw>("X-Test-Always", "on").use<stamp_mw>().use<ruvia::security_headers_middleware>();
        const auto ok = app.dispatch(ruvia::test_request::get("/t/hello")), m404 = app.dispatch(ruvia::test_request::get("/nope")), m405 = app.dispatch(ruvia::test_request::post("/t/hello")), m501 = app.dispatch(ruvia::test_request::method("FROBNICATE", "/t/hello")), opt = app.dispatch(ruvia::test_request::options("/t/hello")), star = app.dispatch(ruvia::test_request::options("*"));
        EXPECT_TRUE(ok.header("X-Test-Always") == "on" && ok.header("X-Test-Stamp") == "on" && ok.header("Content-Security-Policy") == "default-src 'self'");
        EXPECT_TRUE(m404.status() == ruvia::http_status::not_found && m404.header("X-Test-Always") == "on" && !m404.header("X-Test-Stamp").has_value() && m404.header("Content-Security-Policy") == "default-src 'self'" && m404.header("X-Content-Type-Options").has_value() && m404.header("X-Frame-Options").has_value());
        EXPECT_TRUE(m405.status() == ruvia::http_status::method_not_allowed && m405.header("X-Test-Always") == "on" && m405.header("Allow").has_value() && m501.status() == ruvia::http_status::not_implemented && m501.header("X-Test-Always") == "on" && opt.status() == ruvia::http_status::no_content && opt.header("Allow").has_value() && opt.header("X-Test-Always") == "on" && star.status() == ruvia::http_status::no_content && !star.header("Allow").has_value() && star.header("X-Test-Always") == "on");
    }
    {
        ruvia::test_app app;
        app.controller<facade_controller>().use<always_mw>("X-Test-Always", "on").on_not_found(&facade_not_found);
        const auto m = app.dispatch(ruvia::test_request::get("/nope"));
        EXPECT_TRUE(m.body() == "custom-miss" && m.header("X-Test-Always") == "on");
    }
    {
        ruvia::test_app app;
        app.controller<facade_controller>();
        ruvia::security_headers_config cfg{.frame_options_header_ = ruvia::default_security_header_policy::omit, .xss_protection_header_ = ruvia::xss_protection_header_policy::omit, .content_security_policy_ = "default-src 'none'", .custom_headers_ = {{"X-Custom-Security", std::string(80, 'v')}}};
        app.use<ruvia::security_headers_middleware>(cfg);
        const auto r = app.dispatch(ruvia::test_request::get("/t/hello"));
        EXPECT_TRUE(r.header("Content-Security-Policy") == "default-src 'none'" && !r.header("X-Frame-Options").has_value() && !r.header("X-XSS-Protection").has_value() && r.header("X-Custom-Security") == std::string(80, 'v'));
    }

    for (const auto& [act, with_err_handler, exp_status, exp_ct] : {std::tuple{post_action::deny, false, ruvia::http_status::forbidden, "application/problem+json"}, std::tuple{post_action::deny, true, ruvia::http_status::forbidden, ""}, std::tuple{post_action::replace, false, ruvia::http_status::ok, "text/plain; charset=UTF-8"}, std::tuple{post_action::forbid_after, false, ruvia::http_status::forbidden, "text/plain; charset=UTF-8"}, std::tuple{post_action::stamp_then_fail, false, ruvia::http_status::conflict, ""}, std::tuple{post_action::stamp_then_fail, true, ruvia::http_status::conflict, ""}}) {
        ruvia::test_app app;
        app.controller<facade_controller>().use_at<post_mw>({.prefix_ = "/t/partial"}, act);
        if (with_err_handler) {
            app.on_error(&facade_error);
        }
        const auto r = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_TRUE(r.status() == exp_status && !r.header("Content-Range").has_value() && !r.header("ETag").has_value() && !r.header("Cache-Control").has_value() && !r.header("X-Test-After").has_value() && (std::string_view(exp_ct).empty() || r.header("Content-Type") == exp_ct) && (act != post_action::forbid_after || r.header("X-Test-Denied") == "after"));
    }
    {
        ruvia::test_app app;
        app.controller<facade_controller>().use_at<stamp_mw>({.prefix_ = "/t/partial"}, "X-Test-Scope", "after");
        const auto r = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_TRUE(r.status() == ruvia::http_status::partial_content && r.header("X-Test-Scope") == "after" && r.header("Content-Range").has_value());
    }
    for (const bool after : {false, true}) {
        ruvia::test_app app;
        app.controller<facade_controller>().use<post_mw>(post_action::replace).use<policy_stamp_mw>(after);
        const auto r = app.dispatch(ruvia::test_request::get("/t/partial"));
        EXPECT_TRUE(r.body() == "denied" && r.header("X-Policy") == "retained" && !r.header("ETag").has_value());
    }
    for (const bool err_after : {false, true}) {
        ruvia::test_app app;
        app.controller<facade_controller>().use<post_mw>(err_after ? post_action::deny : post_action::replace).use<ruvia::security_headers_middleware>(ruvia::security_headers_config{.custom_headers_ = {{"X-Session-Policy", "retained"}}, .existing_headers_ = ruvia::security_header_conflict_policy::replace_existing});
        app.use<ruvia::session_middleware>(std::make_shared<noop_session_store>(), ruvia::session_config{.cookie_name_ = "ruvia_session", .ttl_ = std::chrono::minutes(15)});
        const auto r = app.dispatch(ruvia::test_request::get("/t/session-clear"));
        EXPECT_TRUE(r.status() == (err_after ? ruvia::http_status::forbidden : ruvia::http_status::ok) && r.header("X-Session-Policy") == "retained" && r.header("Set-Cookie").value_or("").starts_with("ruvia_session=;"));
    }
}

struct deadline_middleware final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
        using namespace std::chrono_literals;
        if (c.request().path() == "/before") {
            EXPECT_EQ(co_await ruvia::sleep_for(c.worker(), 2s, c.stop_token()), ruvia::sleep_status::cancelled);
        }
        co_await next();
        if (c.request().path() == "/after") {
            EXPECT_EQ(co_await ruvia::sleep_for(c.worker(), 2s, c.stop_token()), ruvia::sleep_status::cancelled);
        }
    }
};

TEST(Ruvia, testing_facade_handler_timeout_covers_middleware_and_rejects_late_success) {
    using namespace std::chrono_literals;
    ruvia::test_app app;
    app.set_server_config({.handler_timeout_ = 30ms}).use<deadline_middleware>().on_not_found([](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        EXPECT_NE(c.request().path(), "/before");
        if (c.request().path() == "/cpu") {
            std::this_thread::sleep_until(c.worker_services().handler_deadline().deadline().value());
        }
        co_return ruvia::response::text("success");
    });
    app.on_error([](ruvia::context&, ruvia::http_error_view) -> ruvia::task<ruvia::http_response> {
        ADD_FAILURE() << "handler expiry must not re-enter application error handling";
        co_return ruvia::response::text("recovered");
    });
    for (const auto path : {"/before", "/after", "/cpu"}) {
        const auto response = app.dispatch(ruvia::test_request::get(path));
        EXPECT_EQ(response.status(), ruvia::http_status::service_unavailable) << path;
        EXPECT_NE(response.body().find("handler_timeout"), std::string_view::npos) << path;
    }
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/next")), "success");
}

TEST(Ruvia, testing_facade_subrequest_deadline_can_only_tighten_and_never_cancels_parent) {
    using namespace std::chrono_literals;
    ruvia::test_app app;
    class interrupted_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/interrupted/:id", &interrupted_controller::show, ruvia::where("id", [](std::string_view) {
                ADD_FAILURE() << "interrupted subrequest evaluated a route predicate";
                return true;
            }));
        }

    private:
        ruvia::http_response show(ruvia::buffered_context&) {
            return ruvia::response::text("unexpected child");
        }
    };
    std::optional<std::chrono::steady_clock::time_point> parent;
    app.controller<interrupted_controller>().set_server_config({.handler_timeout_ = 2s}).on_not_found([&parent](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        const auto deadline = c.worker_services().handler_deadline().deadline();
        if (c.is_subrequest()) {
            if (c.request().path() == "/short") {
                EXPECT_LT(deadline, parent);
                EXPECT_EQ(co_await ruvia::sleep_for(c.worker(), 1s, c.stop_token()), ruvia::sleep_status::cancelled);
            } else {
                EXPECT_EQ(c.request().path(), "/inherited");
                EXPECT_EQ(deadline, parent);
            }
            co_return ruvia::response::text("child");
        }
        parent = deadline;
        const auto shorter = co_await c.dispatch({.method_ = "GET", .target_ = "/short", .timeout_ = 20ms});
        EXPECT_EQ(shorter.status(), ruvia::http_status::service_unavailable);
        EXPECT_NE(shorter.body().find("handler_timeout"), std::string_view::npos);
        const auto expired = co_await c.dispatch({.method_ = "GET", .target_ = "/interrupted/expired", .timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now())});
        EXPECT_EQ(expired.status(), ruvia::http_status::service_unavailable);
        EXPECT_NE(expired.body().find("handler_timeout"), std::string_view::npos);
        ruvia::stop_source stop;
        auto pending = c.dispatch({.method_ = "GET", .target_ = "/interrupted/cancelled", .stop_token_ = stop.token()});
        stop.request_stop();
        try {
            (void)co_await std::move(pending);
            ADD_FAILURE() << "cancelled subrequest returned a response";
        } catch (const std::system_error& error) {
            EXPECT_EQ(error.code(), asio::error::operation_aborted);
        }
        EXPECT_FALSE(c.stop_token().stop_requested());
        const auto inherited = co_await c.dispatch({.method_ = "GET", .target_ = "/inherited"});
        const auto wider = co_await c.dispatch({.method_ = "GET", .target_ = "/inherited", .timeout_ = 30s});
        EXPECT_TRUE(inherited.ok() && wider.ok() && inherited.body() == "child" && wider.body() == "child");
        co_return ruvia::response::text("parent");
    });
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/parent")), "parent");
}

TEST(Ruvia, testing_facade_handler_deadline_bounds_http_and_blocking_even_before_timer_delivery) {
    using namespace std::chrono_literals;
    ruvia::test_app app;
    const ruvia::http_client_config config{.base_url_ = "http://127.0.0.1"};
    ruvia::http_client borrowed(app.worker(), config);
    app.install(ruvia::use_http_client(config)).install(ruvia::bind_client(borrowed, "borrowed"));
    app.set_server_config({.handler_timeout_ = 20ms}).on_not_found([](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        ruvia::stop_source user;
        const ruvia::operation_options options{.timeout_ = 2s, .stop_token_ = user.token()};
        auto registered = ruvia::http(c).with_options(options).get("/").send();
        auto external = ruvia::http(c, "borrowed").with_options(options).get("/").send();
        auto queued = c.run_blocking([] {}, options);
        auto joined = c.run_blocking_joined([] {}, options);
        std::this_thread::sleep_until(c.worker_services().handler_deadline().deadline().value());
        for (auto* request : {&registered, &external}) {
            const auto result = co_await std::move(*request);
            EXPECT_TRUE(!result && result.error().code() == std::errc::timed_out);
        }
        EXPECT_EQ((co_await std::move(queued)).status(), ruvia::blocking_status::timed_out);
        EXPECT_EQ((co_await std::move(joined)).status(), ruvia::blocking_status::timed_out);
        EXPECT_EQ((co_await c.run_blocking([] {
            return 42;
        }, ruvia::blocking_cancellation::worker_only))
                      .take_value(),
            42);
        co_return ruvia::response::text("late");
    });
    const auto response = app.dispatch(ruvia::test_request::get("/outbound"));
    EXPECT_EQ(response.status(), ruvia::http_status::service_unavailable);
}

TEST(Ruvia, testing_facade_owns_static_root_options_before_first_dispatch_and_excludes_subrequests) {
    const ruvia::test::scoped_temp_directory dir("ruvia-facade-root");
    std::ofstream(dir.path() / "home.html", std::ios::binary) << "landing";
    std::string index = "home.html", extension = "html", mime = "text/custom", cache = "no-cache";
    ruvia::static_root_publisher publisher({
        .root_ = dir.path(),
        .static_options_ = {
            .cache_control_ = cache,
            .index_file_ = index,
            .mime_types_ = {{.extension_ = extension, .content_type_ = mime}},
            .spa_fallback_file_ = "home.html",
        },
    });
    index.front() = extension.front() = mime.front() = cache.front() = 'x';
    EXPECT_THROW((void)ruvia::static_root_publisher({.root_ = dir.path(), .static_options_ = {.index_file_ = "../bad"}}), std::invalid_argument);

    ruvia::test_app app;
    app.controller<facade_controller>().set_static_root(publisher);
    const auto page = app.dispatch(ruvia::test_request::get("/"));
    EXPECT_EQ(page.body(), "landing");
    EXPECT_EQ(page.header("Content-Type"), "text/custom");
    EXPECT_EQ(page.header("Cache-Control"), "no-cache");
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/dashboard")), "landing");
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/t/echo")).status(), ruvia::http_status::method_not_allowed);
    EXPECT_EQ(app.dispatch(ruvia::test_request::method("OPTIONS", "/dashboard")).status(), ruvia::http_status::not_found);
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/t/subrequest?target=/home.html")).status(), ruvia::http_status::not_found);
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/t/subrequest?target=/dashboard")).status(), ruvia::http_status::not_found);
    EXPECT_THROW(app.clear_static_root(), std::logic_error);
}

TEST(Ruvia, testing_facade_subrequests_files_and_static_file_traversal_guards) {
    const ruvia::test::scoped_temp_directory dir("ruvia_facade_files");
    facade_file_path() = dir.path() / "large.bin";
    const std::string large_payload(20000, 'L');
    std::ofstream(facade_file_path(), std::ios::binary) << large_payload;
    std::ofstream(dir.path() / "asset.txt", std::ios::binary) << "plain-asset-body";
    std::ofstream(dir.path() / "asset.txt.gz", std::ios::binary) << "gz-sidecar-bytes";
    facade_static_root().emplace(dir.path(), ruvia::static_root_options{.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});

    ruvia::test_app app;
    app.controller<facade_controller>().use<unmatched_reject_mw>();
    const auto marked = app.dispatch(ruvia::test_request::get("/t/sub-json").set_header("Early-Data", "1"));
    EXPECT_EQ(marked.status(), ruvia::http_status::too_early);
    const auto head = app.dispatch(ruvia::test_request::get("/t/subrequest?method=HEAD&target=/t/hello"));
    EXPECT_TRUE(app.dispatch(ruvia::test_request::get("/t/subrequest?target=/guarded/missing")).status() == ruvia::http_status::unauthorized && app.dispatch(ruvia::test_request::get("/t/subrequest?method=OPTIONS&target=/guarded/missing")).status() == ruvia::http_status::unauthorized && head.status() == ruvia::http_status::ok && head.body().empty() && body_of(app, ruvia::test_request::get("/t/sub-json")) == "retained/from byte storage" && body_of(app, ruvia::test_request::get("/t/subrequest?target=/t/large")) == std::string(1024 * 1024, 'x') && body_of(app, ruvia::test_request::get("/t/sub-checks")) == "1111");
    for (const auto target : {"/t/users/42", "/t/boom", "/missing"}) {
        const auto direct = app.dispatch(ruvia::test_request::get(target)), relayed = app.dispatch(ruvia::test_request::get(std::string("/t/subrequest?target=") + target));
        EXPECT_TRUE(relayed.status() == direct.status() && relayed.body() == direct.body() && relayed.header("X-Test-Relayed").has_value());
    }

    const auto mr = app.dispatch(ruvia::test_request::get("/t/sub-file").set_header("Range", "bytes=0-1, 4-5"));
    EXPECT_TRUE(body_of(app, ruvia::test_request::get("/t/sub-file")) == large_payload && mr.status() == ruvia::http_status::partial_content && mr.body().find("LL") != std::string_view::npos && body_of(app, ruvia::test_request::get("/t/sub-static")) == "plain-asset-body" && body_of(app, ruvia::test_request::get("/t/sub-static/asset.txt")) == "plain-asset-body");
    for (const auto p : {"/t/sub-static/sub%2F..%2Fasset.txt", "/t/sub-static/sub%5C..%5Casset.txt", "/t/sub-static/.%2Fasset.txt"}) {
        EXPECT_EQ(app.dispatch(ruvia::test_request::get(p)).status(), ruvia::http_status::forbidden) << p;
    }

    ruvia::test_app app406;
    app406.controller<facade_controller>().on_error([](ruvia::context& c, ruvia::http_error_view err) -> ruvia::task<ruvia::http_response> {
        if (err.status() == ruvia::http_status::not_acceptable) {
            co_return co_await c.response().file({.path_ = facade_file_path()});
        }
        co_return ruvia::response::text("err", {.status_ = err.status()});
    });
    EXPECT_EQ(body_of(app406, ruvia::test_request::get("/t/sub-refused-file")), "rejected");
    facade_static_root().reset();
}

TEST(Ruvia, testing_facade_rejects_worker_dispatch_before_sealing_or_posting) {
    ruvia::test_app app;
    const auto request = ruvia::test_request::get("/t/count");
    const auto reject = [&app, &request](const ruvia::worker_ref&) -> ruvia::task<void> {
        EXPECT_THROW((void)app.dispatch(request), std::logic_error);
        co_return;
    };
    // Invalid configuration must not be compiled by the rejected call.
    app.controller<facade_controller>().controller<facade_controller>();
    ruvia::test::run_on_loop(reject);
    app.clear_routes().controller<facade_controller>().use_worker_state<facade_counter>();
    EXPECT_EQ(body_of(app, request), "1");
    auto submitted = app.worker().submit(reject(app.worker()));
    ASSERT_TRUE(submitted.accepted());
    std::move(submitted).take_value().take_value();
    EXPECT_EQ(body_of(app, request), "2");
}

TEST(Ruvia, testing_facade_reuses_external_loop_pool_and_retires_state_after_loop_stop) {
    EXPECT_THROW((void)ruvia::test_app(ruvia::worker_ref{}), std::invalid_argument);
    ruvia::worker_pool pool({.worker_count_ = 2});
    pool.start();
    const auto loop0 = pool.worker(0), loop1 = pool.worker(1);
    {
        ruvia::test_app a(loop0);
        a.controller<facade_controller>().use_worker_state<facade_counter>();
        EXPECT_TRUE(a.worker().id() == loop0.id() && body_of(a, ruvia::test_request::get("/t/worker")) == "valid/current" && body_of(a, ruvia::test_request::get("/t/count")) == "1" && body_of(a, ruvia::test_request::get("/t/count")) == "2");
    }
    EXPECT_TRUE(loop0.valid() && loop0.accepting());
    {
        ruvia::test_app b(loop0), fail(loop0), c(pool);
        b.controller<facade_controller>().use_worker_state<facade_counter>();
        fail.controller<facade_controller>().use_worker_state<startup_fail_tag>([]() -> startup_fail_tag {
            throw startup_error("external fail");
        });
        c.controller<facade_controller>();
        EXPECT_TRUE(body_of(b, ruvia::test_request::get("/t/count")) == "1" && (c.worker().id() == loop0.id() || c.worker().id() == loop1.id()) && body_of(c, ruvia::test_request::get("/t/hello")) == "hello");
        EXPECT_THROW((void)fail.dispatch(ruvia::test_request::get("/t/hello")), startup_error);
        EXPECT_TRUE(loop0.accepting());
    }
    pool.request_stop();
    pool.join();

    struct tracked final {
        std::atomic<int>* d_;
        explicit tracked(std::atomic<int>& d) noexcept :
            d_(&d) {}
        tracked(tracked&& o) noexcept :
            d_(std::exchange(o.d_, nullptr)) {}
        ~tracked() {
            if (d_) {
                d_->fetch_add(1, std::memory_order_relaxed);
            }
        }
    };
    std::atomic<int> destroyed{0};
    asio::io_context io;
    auto att = ruvia::worker_attachment(io);
    std::jthread th([&att] {
        att.run();
    });
    {
        ruvia::test_app a(att.worker());
        a.controller<facade_controller>().use_worker_state<tracked>([&destroyed] {
            return tracked(destroyed);
        });
        EXPECT_EQ(a.dispatch(ruvia::test_request::get("/t/hello")).status(), ruvia::http_status::ok);
        EXPECT_THROW(a.use_at<stamp_mw>({.prefix_ = "/"}), std::logic_error);
        EXPECT_THROW(a.on_error_at({.prefix_ = "/", .handler_ = nullptr}), std::logic_error);
        att.request_stop();
        th.join();
    }
    EXPECT_EQ(destroyed.load(std::memory_order_relaxed), 1);
}

}  // namespace testing_facade_core_tests

namespace testing_facade_extension_tests {

template <typename client, typename alias>
concept can_bind_client = requires(client&& value, alias&& name) {
    ruvia::bind_client(std::forward<client>(value), std::forward<alias>(name));
};

static_assert(can_bind_client<const ruvia::http_client&, std::string&>);
static_assert(!can_bind_client<ruvia::http_client&, std::string>);
static_assert(!can_bind_client<ruvia::http_client, std::string_view>);
static_assert(!can_bind_client<const ruvia::http_client, std::string_view>);

TEST(Ruvia, worker_capability_borrowing_shadows_only_the_bound_alias_and_worker) {
    ruvia::worker_pool pool({.worker_count_ = 2});
    ruvia::http_client local(pool.worker(0), {.base_url_ = "http://127.0.0.1"});
    ruvia::http_client foreign(pool.worker(1), {.base_url_ = "http://127.0.0.2"});
    pool.start();
    {
        ruvia::test_app app(pool.worker(0));
        std::string alias = "api";
        EXPECT_THROW(app.install(ruvia::bind_client(foreign, alias)), std::invalid_argument);
        app.install(ruvia::use_http_client({.alias_ = alias, .base_url_ = "http://127.0.0.3"}))
            .install(ruvia::use_http_client({.base_url_ = "http://127.0.0.4"}))
            .install(ruvia::bind_client(local, alias));
        alias = "changed";
        app.on_not_found([](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
            const auto api = ruvia::http(c, "api");
            const auto fallback = ruvia::http(c);
            co_return ruvia::response::text(std::string(api.host()).append("/").append(fallback.host()));
        });
        EXPECT_EQ(body_of(app, ruvia::test_request::get("/")), "127.0.0.1/127.0.0.4");
        EXPECT_THROW(app.install(ruvia::bind_client(local)), std::logic_error);
    }
    pool.worker(0).submit(local.shutdown()).take_value().take_value();
    pool.worker(1).submit(foreign.shutdown()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, worker_capability_index_rejects_ambiguous_names_and_preserves_registration_order) {
    EXPECT_THROW((void)ruvia::named_capability_index({"api", "", "cache"}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::named_capability_index({"api", "cache", "api"}), std::invalid_argument);
    std::string name = "z";
    ruvia::named_capability_index source{name, "default", "a"};
    name = "changed";
    auto index = std::move(source);
    EXPECT_FALSE(source.find());
    EXPECT_EQ(index.find("z"), 0U);
    EXPECT_EQ(index.find(), 1U);
    EXPECT_EQ(index.find("a"), 2U);
    EXPECT_FALSE(index.find(name));
    ruvia::named_capability_index other{"api"};
    EXPECT_FALSE(other.find());
    other = std::move(index);
    EXPECT_FALSE(index.find());
    EXPECT_EQ(other.find(), 1U);
    EXPECT_FALSE(other.find("api"));
}

struct ext_events final {
    std::vector<std::string> log_{};
    std::string prefix_{"ext"};
};
enum class ext_kind { request,
    provider,
    consumer };

template <ext_kind kind>
struct extension final {
    extension(ext_events& events, const ruvia::worker_capability_context& context, std::string suffix, bool fail = false) :
        events_(events),
        context_(context),
        suffix_(std::move(suffix)),
        fail_(fail) {
        events_.log_.push_back("create" + suffix_);
    }

    ~extension() {
        events_.log_.push_back("destroy" + suffix_);
    }

    ruvia::task<void> connect() {
        events_.log_.push_back("connect" + suffix_);
        if (fail_) {
            throw std::runtime_error("connect failed");
        }
        co_return;
    }

    void close_now() noexcept {
        events_.log_.push_back("close" + suffix_);
    }

    ruvia::task<void> join() {
        ruvia::worker_signal next_turn(context_.worker_);
        if (!context_.worker_.defer_cleanup([&next_turn] {
            next_turn.notify();
        })) {
            throw std::runtime_error("worker did not accept capability cleanup");
        }
        co_await next_turn.wait();
        EXPECT_TRUE(context_.worker_.is_current());
        events_.log_.push_back("join" + suffix_);
    }

    ext_events& events_;
    const ruvia::worker_capability_context& context_;
    std::string suffix_;
    bool fail_;
};

using ext_instance = extension<ext_kind::request>;
using provider = extension<ext_kind::provider>;
using consumer = extension<ext_kind::consumer>;

void register_dependent(ruvia::worker_capability_catalog& catalog, bool fail) {
    catalog.provide<consumer, provider>([fail](const ruvia::worker_capability_context& context, provider& upstream) {
        return std::make_unique<consumer>(upstream.events_, context, "-2", fail);
    });
}

void register_provider(ruvia::worker_capability_catalog& catalog, ext_events& events) {
    catalog.provide<provider>([&events](const ruvia::worker_capability_context& context) {
        return std::make_unique<provider>(events, context, "-1");
    });
}

TEST(Ruvia, worker_capability_plan_rejects_missing_and_cyclic_dependencies_and_pins_ordered_providers) {
    ext_events events;
    ruvia::worker_capability_catalog catalog;
    register_dependent(catalog, false);
    EXPECT_THROW((void)catalog.compile(), std::invalid_argument);
    catalog.provide<provider, consumer>([&events](const ruvia::worker_capability_context& context, consumer&) {
        return std::make_unique<provider>(events, context, "-cycle");
    });
    EXPECT_THROW((void)catalog.compile(), std::invalid_argument);
    register_provider(catalog, events);
    // The argument list deliberately reverses provider creation order.
    catalog.provide<consumer, ext_instance, provider>([](const ruvia::worker_capability_context& context, ext_instance& request, provider& upstream) {
        return std::make_unique<consumer>(upstream.events_, context, request.suffix_ + upstream.suffix_);
    });
    catalog.provide<ext_instance>([&events](const ruvia::worker_capability_context& context) {
        return std::make_unique<ext_instance>(events, context, "-2");
    });
    const auto plan = catalog.compile();
    catalog.erase<provider>();
    EXPECT_THROW((void)catalog.compile(), std::invalid_argument);
    ruvia::test::run_on_loop([&plan](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        ruvia::worker_capability_runtime runtime(loop, plan);
        EXPECT_FALSE(runtime.client_registries().attached());
        co_await runtime.start();
        const auto live = runtime.client_registries();
        EXPECT_NE(live.capability_registry<consumer>(), nullptr);
        runtime.close_now();
        EXPECT_FALSE(live.attached());
        EXPECT_EQ(live.capability_registry<provider>(), nullptr);
        co_await runtime.stop();
        EXPECT_FALSE(runtime.client_registries().attached());
    });
    EXPECT_EQ(events.log_, (std::vector<std::string>{"create-1", "create-2", "create-2-1", "connect-1", "connect-2", "connect-2-1", "close-2-1", "join-2-1", "close-2", "join-2", "close-1", "join-1", "destroy-2-1", "destroy-2", "destroy-1"}));
}

struct apply_rl_headers_mw final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) const {
        co_await next();
        auto ed = c.response().edit();
        ruvia::apply_rate_limit_headers(ed, {.allowed_ = false, .limit_ = 10, .remaining_ = 0, .retry_after_ms_ = 1000, .reset_after_ms_ = 2000});
    }
};

struct const_worker_state final {
    int count_{42};
};
template <typename ctx>
concept allows_context_state = requires(ctx&& c) { std::forward<ctx>(c).state(); };
static_assert(std::same_as<decltype(std::declval<const ruvia::context&>().worker_services().worker_state<const_worker_state>()), const const_worker_state&> && std::same_as<decltype(std::declval<const ruvia::context&>().worker_state<const_worker_state>()), const const_worker_state&> && std::same_as<decltype(std::declval<ruvia::context&>().worker_services().worker_state<const_worker_state>()), const_worker_state&> && !std::is_assignable_v<decltype((std::declval<const ruvia::context&>().worker_services().worker_state<const_worker_state>().count_)), int> && allows_context_state<ruvia::context&> && allows_context_state<const ruvia::context&> && !allows_context_state<ruvia::context> && !allows_context_state<const ruvia::context>);

class extension_and_contract_controller final {
public:
    static void routes(ruvia::routes& r) {
        const ruvia::rate_limit limit1({.max_requests_ = 1, .window_ = std::chrono::minutes(1)});
        r.get("/t-ext/ping", &extension_and_contract_controller::ping);
        r.get("/contract/headers", &extension_and_contract_controller::dump_headers);
        r.get("/contract/const-state", &extension_and_contract_controller::read_const_state);
        r.connect("nested-tunnel.test:443", &extension_and_contract_controller::conn_h, limit1);
        auto g1 = r.group("/g1");
        auto g2 = g1.group("/g2");
        g2.websocket("/ws", &extension_and_contract_controller::ws_h, limit1);
        g2.websocket("/ws-cfg", &extension_and_contract_controller::ws_h, ruvia::websocket_route_config{.subprotocols_ = {"chat", "echo"}}, limit1);
        g2.get("/limited", &extension_and_contract_controller::limited_h, limit1);
        g2.get("/headers", &extension_and_contract_controller::rl_headers_h, apply_rl_headers_mw{});
    }

private:
    ruvia::task<ruvia::http_response> ping(ruvia::buffered_context& c) {
        auto* reg = c.worker_services().client_registries().capability_registry<ext_instance>();
        if (!reg) {
            co_return ruvia::response::text("missing", {.status_ = ruvia::http_status::service_unavailable});
        }
        reg->events_.log_.emplace_back("request");
        co_return ruvia::response::text(reg->events_.prefix_ + ":ok");
    }
    ruvia::task<ruvia::http_response> dump_headers(ruvia::buffered_context& c) {
        std::string out = "dup=" + std::to_string(c.request().header_fields().count("x-dup"));
        for (const auto& e : c.request().header_fields().entries()) {
            if (e.name().starts_with("X-") || e.name().starts_with("x-")) {
                out.append(e.forwarded() ? ";forward:" : ";").append(e.name()).append("=").append(e.value());
            }
        }
        co_return ruvia::response::text(std::move(out));
    }
    ruvia::task<ruvia::http_response> read_const_state(ruvia::buffered_context& c) {
        const ruvia::buffered_context& cc = c;
        co_return ruvia::response::text(std::to_string(cc.worker_services().worker_state<const_worker_state>().count_));
    }
    ruvia::task<void> ws_h(ruvia::upgraded_context&, ruvia::websocket&) {
        co_return;
    }
    ruvia::task<void> conn_h(ruvia::upgraded_context&, ruvia::http_tunnel&) {
        co_return;
    }
    ruvia::task<ruvia::http_response> limited_h(ruvia::buffered_context&) {
        co_return ruvia::response::text("ok");
    }
    ruvia::task<ruvia::http_response> rl_headers_h(ruvia::buffered_context& c) {
        co_return ruvia::response::text("rate-check", {.status_ = c.request().query("status") == "200" ? ruvia::http_status::ok : ruvia::http_status::too_many_requests});
    }
};

template <typename host>
concept exposes_capability_plumbing = requires(host& h) { h.require_stopped(); };
static_assert(!exposes_capability_plumbing<ruvia::application> && !exposes_capability_plumbing<ruvia::test_app> && !exposes_capability_plumbing<ruvia::http_server> && !exposes_capability_plumbing<ruvia::http_server_group>);

TEST(Ruvia, testing_facade_joins_capabilities_when_external_worker_queue_is_full) {
    ruvia::worker_pool pool({.worker_count_ = 1, .queue_capacity_ = 1});
    pool.start();
    const auto worker = pool.worker(0);
    ext_events events;
    std::optional<ruvia::test_app> app(std::in_place, worker);
    app->controller<testing_facade_core_tests::facade_controller>().install([&events](ruvia::worker_capability_catalog& catalog) {
        register_provider(catalog, events);
    });
    EXPECT_EQ(body_of(*app, ruvia::test_request::get("/t/hello")), "hello");

    // Hold the sole admission reservation without blocking the worker.
    const auto status = worker.post_factory([&app]() -> ruvia::move_only_function<void()> {
        app.reset();
        return [] {};
    });
    ASSERT_EQ(status, ruvia::post_status::accepted);
    EXPECT_EQ(events.log_, (std::vector<std::string>{"create-1", "connect-1", "close-1", "join-1", "destroy-1"}));
    pool.join();
}

TEST(Ruvia, testing_facade_extensions_rollback_nested_groups_headers_and_outbound_io_metrics) {
    ext_events ev1, ev2;
    ev1.prefix_ = "plugin";
    {
        ruvia::test_app app;
        const auto stale = app.capabilities();
        app.install([](auto& host) {
            host.template controller<extension_and_contract_controller>();
        }).install([&ev1](ruvia::worker_capability_catalog& catalog) {
            catalog.provide<ext_instance>([&ev1](const ruvia::worker_capability_context& context) {
                return std::make_unique<ext_instance>(ev1, context, "");
            });
        });
        EXPECT_FALSE(app.try_set_capabilities(stale, {}));
        EXPECT_THROW(app.install([](ruvia::worker_capability_catalog& next) {
            next.erase<ext_instance>();
            throw std::invalid_argument("rejected bundle");
        }),
            std::invalid_argument);
        EXPECT_EQ(body_of(app, ruvia::test_request::get("/t-ext/ping")), "plugin:ok");
        EXPECT_THROW(app.install([](ruvia::worker_capability_catalog&) {}), std::logic_error);
        bool invoked = false;
        EXPECT_THROW(app.install([&invoked](ruvia::test_app& host) {
            invoked = true;
            host.clear_routes();
        }),
            std::logic_error);
        EXPECT_FALSE(invoked);
    }
    EXPECT_EQ(ev1.log_, (std::vector<std::string>{"create", "connect", "request", "close", "join", "destroy"}));

    ruvia::test_app rb_app;
    rb_app.controller<extension_and_contract_controller>();
    rb_app.install([&ev2](ruvia::worker_capability_catalog& catalog) {
        register_dependent(catalog, true);
        register_provider(catalog, ev2);
    });
    EXPECT_THROW((void)rb_app.dispatch(ruvia::test_request::get("/t-ext/ping")), std::runtime_error);
    EXPECT_EQ(ev2.log_, (std::vector<std::string>{"create-1", "create-2", "connect-1", "connect-2", "close-2", "close-1", "join-2", "join-1", "destroy-2", "destroy-1"}));

    // Nested groups, WS/CONNECT, rate-limit headers, coding error replacing 429, test_request headers.
    ruvia::test_app app;
    app.controller<extension_and_contract_controller>().use_worker_state<const_worker_state>();
    const auto h429 = app.dispatch(ruvia::test_request::get("/g1/g2/headers?status=429")), h200 = app.dispatch(ruvia::test_request::get("/g1/g2/headers?status=200"));
    EXPECT_TRUE(app.dispatch(ruvia::test_request::get("/g1/g2/ws")).status() == ruvia::http_status::internal_server_error && app.dispatch(ruvia::test_request::get("/g1/g2/ws-cfg")).status() == ruvia::http_status::internal_server_error && app.dispatch(ruvia::test_request::get("/g1/g2/missing")).status() == ruvia::http_status::not_found && h429.status() == ruvia::http_status::too_many_requests && h429.header("Cache-Control") == "no-store" && h429.header("Retry-After") == "1" && h429.header("X-RateLimit-Limit") == "10" && h429.header("X-RateLimit-Remaining") == "0" && h429.header("X-RateLimit-Reset") == "2" && h200.status() == ruvia::http_status::ok && !h200.header("Cache-Control").has_value() && h200.header("Retry-After") == "1");

    int err_calls = 0;
    ruvia::test_app rl_app;
    rl_app.controller<extension_and_contract_controller>().on_error([&err_calls](ruvia::context& c, ruvia::http_error_view err) -> ruvia::task<ruvia::http_response> {
        ++err_calls;
        EXPECT_TRUE(err.status() == ruvia::http_status::too_many_requests && c.exception() == nullptr);
        (void)co_await c.body().read_text();
        co_return ruvia::response::text("rate limited", {.status_ = err.status()});
    });
    const auto arrival = std::chrono::steady_clock::time_point{} + std::chrono::minutes(1);
    ASSERT_EQ(rl_app.dispatch(ruvia::test_request::get("/g1/g2/limited").arrival(arrival)).status(), ruvia::http_status::ok);
    const auto bad_enc = rl_app.dispatch(ruvia::test_request::get("/g1/g2/limited").arrival(arrival).set_header("Content-Encoding", "example").body("sample"));
    const auto lim = rl_app.dispatch(ruvia::test_request::get("/g1/g2/limited").arrival(arrival));
    EXPECT_TRUE(bad_enc.status() == ruvia::http_status::unsupported_media_type && bad_enc.header("Accept-Encoding") == ruvia::http_supported_request_content_codings() && !bad_enc.header("Retry-After").has_value() && lim.status() == ruvia::http_status::too_many_requests && lim.header("Cache-Control") == "no-store" && err_calls == 2);

    std::vector<ruvia::http_header> batch;
    batch.push_back(ruvia::http_header::forward("X-Dup", "alpha"));
    batch.emplace_back("X-Middle", "beta");
    auto lv = ruvia::test_request::get("/contract/headers");
    lv.set_header("X-Discard", "discard").headers(batch);
    ruvia::request_headers fields(batch);
    batch.clear();
    fields.append(fields);
    EXPECT_EQ(body_of(app, lv), "dup=1;forward:X-Dup=alpha;X-Middle=beta");
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/contract/headers").headers(fields)), "dup=2;forward:X-Dup=alpha;X-Middle=beta;forward:X-Dup=alpha;X-Middle=beta");
    fields.set("x-dup", "only");
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/contract/headers").headers(std::move(fields))), "dup=1;x-dup=only;X-Middle=beta;X-Middle=beta");
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/contract/headers").headers({{"X-Dup", "1"}}).append_header("x-dup", "2")), "dup=2;X-Dup=1;x-dup=2");
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/contract/headers").append_header("X-Before", "0").append_header("X-Dup", "1").append_header("X-Middle", "m").append_header("x-dup", "2").set_header("X-DUP", "only")), "dup=1;X-Before=0;X-DUP=only;X-Middle=m");
    EXPECT_EQ(body_of(app, ruvia::test_request::get("/contract/const-state")), "42");

    // Outbound I/O metrics lookup & access_log_record miss never dangle.
    ruvia::request_io_metrics metrics;
    metrics.record("db", 125);
    const auto hit = metrics.find(std::string("db")), miss = metrics.find(std::string("missing"));
    EXPECT_TRUE(hit.category_ == "db" && hit.count_ == 1U && hit.duration_micros_ == 125U && miss.category_.data() == nullptr && miss.count_ == 0U);

    asio::io_context loop_io, client_io;
    auto att = ruvia::worker_attachment(loop_io);
    const auto loop = att.worker();
    std::jthread wt([&att] {
        att.run();
    });
    ruvia::test::tcp_port_reservation port(client_io);
    bool access_called = false;
    ruvia::outbound_io_metric rec_miss{.category_ = "non-empty", .count_ = 99, .duration_micros_ = 99};
    ruvia::http_server srv(loop, {.request_stream_ = [](ruvia::request_stream& s) -> ruvia::task<void> {
        s.response().set(ruvia::response::text("ok"));
        co_return;
    }, .access_ = [&](const ruvia::access_log_record& r) noexcept {
        access_called = true;
        rec_miss = r.outbound_io(std::string("missing"));
    }});
    loop.submit([](ruvia::http_server& s, std::uint16_t p) -> ruvia::task<void> {
        s.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = p, .dispatch_ = ruvia::http_dispatch::request_stream}});
        co_await s.start();
    }(srv, port.endpoint().port()))
        .take_value()
        .take_value();
    EXPECT_NE(ruvia::test::exchange(client_io, port.endpoint(), "GET / HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port.endpoint().port()) + "\r\nConnection: close\r\n\r\n").find("200 OK"), std::string::npos);
    loop.submit(srv.shutdown()).take_value().take_value();
    att.request_stop();
    wt.join();
    EXPECT_TRUE(access_called && rec_miss.category_.data() == nullptr && rec_miss.count_ == 0U);
}

}  // namespace testing_facade_extension_tests
