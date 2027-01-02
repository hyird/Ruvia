#include <charconv>
#include <concepts>
#include <optional>
#include <system_error>
#include <utility>

#include "request_stream_fixture.h"
#include "route_test_state.h"
#include "ruvia/app.h"
#include "ruvia/http_error.h"
#include "ruvia/http_server.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/request_stream.h"
#include "ruvia/routes.h"
#include "ruvia/security_middleware.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "transport/inbound_buffer.h"

namespace public_router_test {
using namespace std::chrono_literals;
using namespace request_stream_test;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

struct limited_stream_body final {
    static constexpr std::size_t ruvia_request_body_limit_bytes = 4;
};
struct scoped_header final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        c.response().overrides().header("X-Router", "scoped");
        co_await next();
    }
};
struct unmatched_header final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        c.response().overrides().header("X-All-Routes", "present");
        co_await next();
    }
};
struct double_next final {
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) {
        co_await next();
        co_await next();
    }
};
struct lifetime final {
    unsigned live_{}, destroyed_{};
    bool fail_{};
};
struct counted_middleware final {
    explicit counted_middleware(std::shared_ptr<lifetime> s) :
        state_(std::move(s)) {
        if (state_->fail_) {
            throw std::runtime_error("constructor failure");
        }
        ++state_->live_;
    }
    ~counted_middleware() {
        --state_->live_;
        ++state_->destroyed_;
    }
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) {
        co_await next();
    }
    std::shared_ptr<lifetime> state_;
};
struct upgrade_marker final {
    std::string& calls_;
    char tag_;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        calls_.push_back(tag_);
        c.response().overrides().header("X-Upgrade-Middleware", "ran");
        co_await next();
    }
};
ruvia::task<void> check(ruvia::http_client& client, std::string_view method, std::string_view path, ruvia::http_status_code status, std::string_view body) {
    auto resp = unwrap_client(co_await client.executor().request(method, path).send());
    EXPECT_TRUE(resp.status() == status && co_await read_response_text(resp) == body) << method << " " << path;
}
ruvia::task<void> stop_after_delay(ruvia::worker_ref w, ruvia::stop_source* stop) {
    (void)co_await ruvia::sleep_for(w, 50ms);
    stop_on_foreign_thread(*stop);
}

ruvia::task<void> run_dispatch_and_client_aliases(asio::io_context& io, const ruvia::worker_ref& loop) {
    ruvia::test::tcp_port_reservation port(io);
    const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
    ruvia::http_client first(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}}), second(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}});
    ruvia::router routes(loop);
    unsigned errors = 0, conn_failures = 0;
    std::exception_ptr last_failure;
    struct dispatch_probe final {
        unsigned single_shot{};
        std::optional<ruvia::task<ruvia::http_response>> raw_file;
    } probe;
    routes.install(ruvia::bind_client(first, "one")).install(ruvia::bind_client(second, "two")).install(ruvia::bind_client(first));
    EXPECT_THROW(routes.install(ruvia::bind_client(second, "one")), std::invalid_argument);
    EXPECT_THROW(routes.install(ruvia::bind_client(first, "")), std::invalid_argument);
    routes.use_at<scoped_header>({.prefix_ = "/api"}).use<unmatched_header>().on_error([&](ruvia::context&, ruvia::http_error_view e) -> ruvia::task<ruvia::http_response> {
        ++errors;
        if (e.code() == "nested_failure") {
            throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "replacement");
        }
        co_return ruvia::response::text("router error", {.status_ = e.status()});
    });
    routes.on_not_found_at({.prefix_ = "/nested", .handler_ = [](ruvia::context& c) {
        return c.response().file({.path_ = ""});
    }});
    class dispatch_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/nested/file", &dispatch_controller::nested_file);
            r.get("/nested/recovery", &dispatch_controller::recovery);
            r.add("GET", "/api/:id", &dispatch_controller::parameter);
            auto literal_path = std::to_array("/api/literal");
            r.get(literal_path.data(), &dispatch_controller::literal);
            literal_path.front() = 'x';
            r.add("GET", "/api/files/*", &dispatch_controller::files);
            auto api_g = r.group("api/"), url_g = api_g.group("url/");
            url_g.get(":id", &dispatch_controller::url);
            r.add("POST", "/api/body", &dispatch_controller::read_body_text_handler, ruvia::body_limit{4});
            r.add<limited_stream_body>("POST", "/api/bounded-upload", &dispatch_controller::read_stream_text_handler);
            r.get("/api/stream/:id", &dispatch_controller::stream);
            r.post("/api/upload", &dispatch_controller::upload, ruvia::body_limit{4});
            r.add("GET", "/api/fail", &dispatch_controller::fail);
            r.get("/api/stream-fail", &dispatch_controller::stream_fail);
            r.get("/api/abort-fail", &dispatch_controller::abort_fail);
            r.get("/buffered-abort-fail", &dispatch_controller::buffered_abort_fail);
            r.get("/api/committed-fail", &dispatch_controller::committed_fail);
            r.add<double_next>("GET", "/api/twice", &dispatch_controller::twice);
            r.add("GET", "/api/limited", &dispatch_controller::parameter, ruvia::rate_limit({.max_requests_ = 1, .window_ = std::chrono::minutes(1)}));
            r.add("PROPFIND", "/extension", &dispatch_controller::parameter);
            r.add<limited_stream_body>("POST", "/outer-body", &dispatch_controller::outer_body);
            r.get("/one", &dispatch_controller::one);
            r.get("/two", &dispatch_controller::two);
            r.get("/relay", &dispatch_controller::relay);

            void (*empty_group)(ruvia::route_group<>&) = nullptr;
            EXPECT_THROW(r.group("/empty", empty_group), std::invalid_argument);
        }

    private:
        ruvia::task<ruvia::http_response> nested_file(ruvia::buffered_context& c) {
            auto& raw_file = c.state().get<dispatch_probe*>()->raw_file;
            // Starting the callback's file task inside the router must not grant
            // it the router's error handler. The not-found handler's own file does use it.
            const auto raw = co_await std::move(raw_file.value());
            EXPECT_EQ(raw.status(), ruvia::http_status::not_found);
            EXPECT_EQ(raw.header("content-type"), "application/problem+json");
            co_return co_await c.response().invoke_not_found();
        }
        ruvia::task<void> recovery(ruvia::stream_context& c) {
            const std::array headers{ruvia::http_header_view{"x-original", "discarded"}};
            (void)co_await c.response().send(co_await c.response().invoke_error({.status_ = ruvia::http_status::unsupported_media_type, .code_ = "nested_failure", .accepted_codings_ = "gzip"}, {.headers_ = headers}));
        }
        ruvia::task<ruvia::http_response> parameter(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.request().param("id").value_or("missing"));
        }
        ruvia::http_response literal(ruvia::buffered_context&) const {
            return ruvia::response::text("literal");
        }
        ruvia::task<ruvia::http_response> files(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.request().param("*").value());
        }
        ruvia::task<ruvia::http_response> url(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.url_for("/api/:id", {c.request().param("id").value()}));
        }
        ruvia::task<ruvia::http_response> read_body_text_handler(ruvia::buffered_context& c) {
            co_return ruvia::response::text(co_await c.body().read_text());
        }
        ruvia::task<ruvia::http_response> read_stream_text_handler(ruvia::buffered_context& c) {
            co_return ruvia::response::text(co_await read_all_text(c.body().stream()));
        }
        ruvia::task<void> stream(ruvia::stream_context& c) {
            if (auto writer = co_await c.response().stream().commit()) {
                co_await writer->write(c.request().param("id").value());
            }
        }
        ruvia::task<void> upload(ruvia::stream_context& c) {
            auto s = co_await read_all_text(c.body().stream());
            if (auto writer = co_await c.response().stream().commit()) {
                co_await writer->write(std::move(s));
            }
        }
        ruvia::task<ruvia::http_response> fail(ruvia::buffered_context&) {
            throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "conflict");
            co_return ruvia::http_response{};
        }
        ruvia::task<void> stream_fail(ruvia::stream_context&) {
            throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "conflict");
            co_return;
        }
        ruvia::task<void> abort_fail(ruvia::stream_context& c) {
            c.transport().abort();
            throw std::runtime_error("failure after abort");
            co_return;
        }
        ruvia::task<ruvia::http_response> buffered_abort_fail(ruvia::buffered_context& c) {
            c.transport().abort();
            throw std::runtime_error("failure after abort");
            co_return ruvia::http_response{};
        }
        ruvia::task<void> committed_fail(ruvia::stream_context& c) {
            if (auto writer = co_await c.response().stream().commit()) {
                co_await writer->write("partial");
                throw std::runtime_error("failure after commitment");
            }
        }
        ruvia::task<ruvia::http_response> twice(ruvia::buffered_context& c) {
            ++c.state().get<dispatch_probe*>()->single_shot;
            co_return ruvia::response::text("once");
        }
        ruvia::task<ruvia::http_response> outer_body(ruvia::buffered_context&) {
            co_return ruvia::response::text("left for the outer handler");
        }
        ruvia::task<ruvia::http_response> one(ruvia::buffered_context&) {
            co_return ruvia::response::text("one");
        }
        ruvia::task<ruvia::http_response> two(ruvia::buffered_context&) {
            co_return ruvia::response::text("two");
        }
        ruvia::task<ruvia::http_response> relay(ruvia::buffered_context& c) {
            auto a = unwrap_client(co_await ruvia::http(c, "one").get("/one").send());
            auto b = unwrap_client(co_await ruvia::http(c, "two").get("/two").send());
            co_return ruvia::response::text((co_await read_response_text(a)) + ":" + (co_await read_response_text(b)));
        }
    };
    routes.use(ruvia::test::provide_state{&probe}).controller<dispatch_controller>();
    routes.freeze();
    class late_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.add("GET", "/late", &late_controller::parameter);
        }

    private:
        ruvia::task<ruvia::http_response> parameter(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.request().param("id").value_or("missing"));
        }
    };
    EXPECT_THROW(routes.controller<late_controller>(),
        std::logic_error);
    EXPECT_THROW(routes.clear_routes(), std::logic_error);

    ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
        if (s.request().path() == "/nested/file") {
            probe.raw_file.emplace(s.response().file({.path_ = ""}));
        }
        co_await routes.dispatch(s);
        if (s.request().path() == "/outer-body") {
            EXPECT_EQ(co_await read_all_text(s.body().stream()), "four");
        }
    }, .connection_failure_ = [&](const ruvia::connection_failure_record& record) noexcept {
        last_failure = record.exception();
        ++conn_failures;
    }});
    server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
    std::exception_ptr err;
    try {
        co_await server.start();
        struct tc final {
            std::string_view m_, p_;
            ruvia::http_status_code st_;
            std::string_view body_;
        };
        for (const auto& c : std::array{tc{"GET", "/api/hello%20world", ruvia::http_status::ok, "hello world"}, tc{"GET", "/api/%6citeral", ruvia::http_status::ok, "literal"}, tc{"GET", "/api/files/a/b", ruvia::http_status::ok, "a/b"}, tc{"GET", "/api/url/a%2Fb", ruvia::http_status::ok, "/api/a%2Fb"}, tc{"GET", "/api/stream/value", ruvia::http_status::ok, "value"}, tc{"HEAD", "/api/value", ruvia::http_status::ok, ""}, tc{"HEAD", "/api/stream/value", ruvia::http_status::ok, ""}, tc{"GET", "/api/fail", ruvia::http_status::conflict, "router error"}, tc{"GET", "/api/stream-fail", ruvia::http_status::conflict, "router error"}, tc{"GET", "/api/limited", ruvia::http_status::ok, "missing"}, tc{"GET", "/api/limited", ruvia::http_status::too_many_requests, "router error"}, tc{"PROPFIND", "/extension", ruvia::http_status::ok, "missing"}, tc{"UNREGISTERED", "/extension", ruvia::http_status::not_implemented, "router error"}, tc{"GET", "/relay", ruvia::http_status::ok, "one:two"}}) {
            co_await check(first, c.m_, c.p_, c.st_, c.body_);
        }
        for (const auto method : {"OPTIONS", "PUT"}) {
            auto r = unwrap_client(co_await first.executor().request(method, "/api/stream/value").send());
            const auto allow = r.header("Allow").value_or("");
            EXPECT_TRUE(r.status() == (std::string_view(method) == "OPTIONS" ? ruvia::http_status::no_content : ruvia::http_status::method_not_allowed) && allow.find("GET") != std::string_view::npos && allow.find("HEAD") != std::string_view::npos && r.header("X-All-Routes") == "present" && !r.header("X-Router").has_value());
            (void)unwrap_client(co_await r.bytes());
        }
        for (const auto path : {"/api/body", "/api/upload", "/api/bounded-upload"}) {
            auto ok = unwrap_client(co_await first.executor().post(path).body("four").send());
            EXPECT_TRUE(ok.status() == ruvia::http_status::ok && ok.header("X-Router") == "scoped" && co_await read_response_text(ok) == "four");
            auto over = unwrap_client(co_await first.executor().post(path).body("large").send());
            EXPECT_TRUE(over.status() == ruvia::http_status::content_too_large && co_await read_response_text(over) == "router error");
        }
        co_await check(first, "GET", "/nested/file", ruvia::http_status::not_found, "router error");
        auto recovery = unwrap_client(co_await first.executor().get("/nested/recovery").send());
        EXPECT_EQ(recovery.status(), ruvia::http_status::conflict);
        EXPECT_FALSE(recovery.header("x-original").has_value());
        EXPECT_FALSE(recovery.header("accept-encoding").has_value());
        EXPECT_NE((co_await read_response_text(recovery)).find(R"("detail":"replacement")"), std::string::npos);
        auto outer = unwrap_client(co_await first.executor().post("/outer-body").body("four").send());
        EXPECT_EQ(co_await read_response_text(outer), "left for the outer handler");
        auto misuse = unwrap_client(co_await first.executor().get("/api/twice").send());
        EXPECT_TRUE(misuse.status() == ruvia::http_status::internal_server_error && (co_await read_response_text(misuse)).find("next_called_multiple_times") != std::string::npos && probe.single_shot == 1U);
        auto absent = unwrap_client(co_await first.executor().get("/apix/missing").send());
        EXPECT_TRUE(absent.status() == ruvia::http_status::not_found && !absent.header("X-Router").has_value() && errors >= 7U);
        (void)unwrap_client(co_await absent.bytes());
        auto cf = co_await first.executor().get("/api/committed-fail").send();
        EXPECT_TRUE((!cf || !(co_await cf->bytes()).has_value()) && conn_failures == 1U);
        const auto errors_before_abort = errors;
        for (const auto path : {"/api/abort-fail", "/buffered-abort-fail"}) {
            last_failure = nullptr;
            const auto result = co_await first.executor().get(path).configure({.allow_replay_ = false}).send();
            EXPECT_FALSE(result);
            if (!result) {
                EXPECT_EQ(result.error().code(), ruvia::make_error_code(ruvia::http_client_errc::io_error));
            }
            EXPECT_EQ(ruvia::exception_text(last_failure), "failure after abort");
        }
        EXPECT_EQ(errors, errors_before_abort);
        EXPECT_EQ(conn_failures, 3U);
    } catch (...) {
        err = std::current_exception();
    }
    co_await first.shutdown();
    co_await second.shutdown();
    co_await server.shutdown();
    if (err) {
        std::rethrow_exception(err);
    }
}

struct move_only_header_middleware final {
    explicit move_only_header_middleware(std::string v) :
        v_(std::make_unique<std::string>(std::move(v))) {}
    move_only_header_middleware(const move_only_header_middleware&) = delete;
    move_only_header_middleware(move_only_header_middleware&&) noexcept = default;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        c.response().overrides().header("X-Move-Only", *v_);
        co_await next();
    }
    std::unique_ptr<std::string> v_;
};
struct copyable_header_middleware final {
    std::string v_;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        c.response().overrides().header("X-Copyable", v_);
        co_await next();
    }
};
struct conditional_throw_copyable_middleware final {
    explicit conditional_throw_copyable_middleware(std::shared_ptr<bool> f) :
        fail_(std::move(f)) {}
    conditional_throw_copyable_middleware(const conditional_throw_copyable_middleware& o) :
        fail_(o.fail_) {
        if (*fail_) {
            throw std::runtime_error("copyable middleware failed during freeze");
        }
    }
    conditional_throw_copyable_middleware(conditional_throw_copyable_middleware&&) noexcept = default;
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) {
        co_await next();
    }
    std::shared_ptr<bool> fail_;
};

class items_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.add("GET", "/items/:id", &items_controller::parameter);
    }

private:
    ruvia::task<ruvia::http_response> parameter(ruvia::buffered_context& c) {
        co_return ruvia::response::text(c.request().param("id").value_or("missing"));
    }
};

using buffered_handler = ruvia::task<ruvia::http_response> (items_controller::*)(ruvia::buffered_context&);

template <typename m>
concept mw_value_accepted = requires(ruvia::application& a, ruvia::router& r, ruvia::routes& rt, ruvia::route_group<>& g, m&& v) { a.use(std::move(v)); a.use_at({.prefix_ = "/api"}, std::move(v)); r.use(std::move(v)); r.use_at({.prefix_ = "/api"}, std::move(v)); rt.use(std::move(v)); rt.get("/api", buffered_handler{}, std::move(v)); g.use(std::move(v)); g.get("/items", buffered_handler{}, std::move(v)); rt.group("/api", std::move(v)); rt.group("/api", std::move(v), [](ruvia::route_group<>&) {}); g.group("/v1", std::move(v)); g.group("/v1", std::move(v), [](ruvia::route_group<>&) {}); };
template <typename m>
concept any_mw_value_accepted = requires(ruvia::application& a, m&& v) { a.use(std::move(v)); } || requires(ruvia::router& r, m&& v) { r.use(std::move(v)); } || requires(ruvia::routes& rt, m&& v) { rt.use(std::move(v)); } || requires(ruvia::routes& rt, m&& v) { rt.get("/api", buffered_handler{}, std::move(v)); } || requires(ruvia::route_group<>& g, m&& v) { g.use(std::move(v)); } || requires(ruvia::route_group<>& g, m&& v) { g.get("/items", buffered_handler{}, std::move(v)); } || requires(ruvia::routes& rt, m&& v) { rt.group("/api", std::move(v)); } || requires(ruvia::route_group<>& g, m&& v) { g.group("/v1", std::move(v)); };
static_assert(!any_mw_value_accepted<move_only_header_middleware> && mw_value_accepted<conditional_throw_copyable_middleware>);

ruvia::task<void> run_live_route_predicates(asio::io_context& io, const ruvia::worker_ref& loop) {
    struct predicate_paths final {
        std::string_view admin = "console", subscription = "feed";
    } paths;
    ruvia::router routes(loop);
    class predicate_controller final {
    public:
        static void routes(ruvia::routes& r) {
            auto& filters = ruvia::test::registration_state<predicate_paths>::get();
            auto group = r.group("/:path", ruvia::where("path", [&filters](std::string_view value) {
                return value == filters.admin;
            }));
            group.get("/", &predicate_controller::admin);
            group.get("/items/:id", &predicate_controller::parameter);
            r.get("/:path", &predicate_controller::subscription, ruvia::where("path", [&filters](std::string_view value) {
                return value == filters.subscription;
            }));
        }

    private:
        ruvia::http_response admin(ruvia::buffered_context&) {
            return ruvia::response::text("admin");
        }
        ruvia::task<ruvia::http_response> parameter(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.request().param("id").value_or("missing"));
        }
        ruvia::http_response subscription(ruvia::buffered_context&) {
            return ruvia::response::text("subscription");
        }
    };
    {
        const ruvia::test::registration_state scope(paths);
        routes.controller<predicate_controller>();
    }
    routes.freeze();
    co_await with_h1_server(io, loop, {.request_stream_ = [&routes](ruvia::request_stream& stream) {
        return routes.dispatch(stream);
    }},
        {}, [&paths](ruvia::http_client& client, asio::ip::tcp::endpoint, ruvia::http_server&) -> ruvia::task<void> {
        co_await check(client, "GET", "/console", ruvia::http_status::ok, "admin");
        co_await check(client, "GET", "/feed", ruvia::http_status::ok, "subscription");
        co_await check(client, "GET", "/console/items/42", ruvia::http_status::ok, "42");
        paths.admin = "dashboard";
        paths.subscription = "updates";
        for (const auto path : {"/console", "/feed", "/console/items/42"}) {
            for (const auto method : {"GET", "HEAD", "POST", "OPTIONS"}) {
                auto response = unwrap_client(co_await client.executor().request(method, path).send());
                EXPECT_EQ(response.status(), ruvia::http_status::not_found) << method << " " << path;
                EXPECT_FALSE(response.header("Allow"));
                (void)unwrap_client(co_await response.bytes());
            }
        }
        co_await check(client, "GET", "/dashboard", ruvia::http_status::ok, "admin");
        co_await check(client, "GET", "/updates", ruvia::http_status::ok, "subscription");
        co_await check(client, "GET", "/dashboard/items/87", ruvia::http_status::ok, "87");
        for (const auto path : {"/dashboard", "/updates"}) {
            co_await check(client, "HEAD", path, ruvia::http_status::ok, "");
            for (const auto method : {"POST", "OPTIONS"}) {
                auto response = unwrap_client(co_await client.executor().request(method, path).send());
                EXPECT_EQ(response.status(), std::string_view(method) == "OPTIONS" ? ruvia::http_status::no_content : ruvia::http_status::method_not_allowed);
                EXPECT_EQ(response.header("Allow"), "GET, HEAD, OPTIONS");
                (void)unwrap_client(co_await response.bytes());
            }
        }
        paths.subscription = paths.admin;
        auto ambiguous = unwrap_client(co_await client.executor().get("/dashboard").send());
        EXPECT_EQ(ambiguous.status(), ruvia::http_status::internal_server_error);
        (void)unwrap_client(co_await ambiguous.bytes());
    });
}

ruvia::task<void> run_freeze_ambiguity_and_rollback(asio::io_context& io, const ruvia::worker_ref& loop) {
    const auto worker = loop;
    EXPECT_THROW((void)ruvia::where("id", nullptr), std::invalid_argument);
    class invalid_predicate_controller final {
    public:
        static void routes(ruvia::routes& r) {
            const auto path = ruvia::test::registration_state<std::string_view>::get();
            r.get(path, &invalid_predicate_controller::parameter, ruvia::where("id", [](std::string_view value) {
                return value == "allowed";
            }));
        }

    private:
        ruvia::task<ruvia::http_response> parameter(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.request().param("id").value_or("missing"));
        }
    };
    for (std::string_view path : {"/items", "/items/:other", "/items/:id/:id"}) {
        ruvia::router invalid(worker);
        {
            const ruvia::test::registration_state scope(path);
            invalid.controller<invalid_predicate_controller>();
        }
        EXPECT_THROW(invalid.freeze(), std::invalid_argument) << path;
    }
    class ambiguous_controller final {
    public:
        static void routes(ruvia::routes& r) {
            const auto other = ruvia::test::registration_state<std::string_view>::get();
            r.add("GET", "/items/:first", &ambiguous_controller::parameter);
            r.add("GET", other, &ambiguous_controller::parameter);
        }

    private:
        ruvia::task<ruvia::http_response> parameter(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.request().param("id").value_or("missing"));
        }
    };
    for (std::string_view other : {"/items/:second", "/%69tems/:first"}) {
        ruvia::router c(worker);
        {
            const ruvia::test::registration_state scope(other);
            c.controller<ambiguous_controller>();
        }
        EXPECT_THROW(c.freeze(), std::invalid_argument);
    }
    ruvia::router ext(worker);
    class local_items_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.add("PROPFIND", "/items/:id", &local_items_controller::parameter);
        }

    private:
        ruvia::task<ruvia::http_response> parameter(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.request().param("id").value_or("missing"));
        }
    };
    ext.controller<local_items_controller>();
    EXPECT_THROW(ext.freeze(), std::invalid_argument);

    auto first = std::make_shared<lifetime>(), second = std::make_shared<lifetime>();
    second->fail_ = true;
    {
        ruvia::router routes(worker);
        routes.use<counted_middleware>(first).use<counted_middleware>(second).controller<items_controller>();
        EXPECT_THROW(routes.freeze(), std::runtime_error);
        EXPECT_TRUE(first->live_ == 0U && first->destroyed_ == 1U && second->live_ == 0U);
        second->fail_ = false;
        routes.freeze();
        EXPECT_TRUE(first->live_ == 1U && second->live_ == 1U);
        EXPECT_THROW(routes.freeze(), std::logic_error);
    }
    EXPECT_TRUE(first->live_ == 0U && first->destroyed_ == 2U && second->live_ == 0U && second->destroyed_ == 1U);

    ruvia::router retry_routes(worker);
    auto fail_state = std::make_shared<bool>(true), fail_mw = std::make_shared<bool>(true);
    retry_routes.use_worker_state<int>([fail_state] {
        return *fail_state ? throw std::runtime_error("worker state failed") : 7;
    });
    class retry_controller final {
    public:
        static void routes(ruvia::routes& r) {
            const auto& failure = ruvia::test::registration_state<std::shared_ptr<bool>>::get();
            r.get("/copyable", &retry_controller::copyable, copyable_header_middleware{"preserved"});
            r.on({ruvia::http_known_method::get, ruvia::http_known_method::post}, "/second", &retry_controller::second, conditional_throw_copyable_middleware(failure));
            r.websocket("/retry", &retry_controller::echo_websocket, ruvia::websocket_route_config{.subprotocols_ = {"retry.v1"}, .require_subprotocol_ = true});
        }

    private:
        ruvia::task<ruvia::http_response> copyable(ruvia::buffered_context&) {
            co_return ruvia::response::text("ok");
        }
        ruvia::task<ruvia::http_response> second(ruvia::buffered_context&) {
            co_return ruvia::response::text("second");
        }
        ruvia::task<void> echo_websocket(ruvia::upgraded_context& c, ruvia::websocket& ws) {
            const auto room = c.request().param("room").value_or("missing");
            while (auto msg = unwrap_client(co_await ws.read())) {
                check_client(co_await ws.text(std::string(room).append(":").append(msg->text())));
            }
        }
    };
    {
        const ruvia::test::registration_state scope(fail_mw);
        retry_routes.controller<retry_controller>();
    }
    EXPECT_THROW(retry_routes.freeze(), std::runtime_error);
    *fail_state = false;
    EXPECT_THROW(retry_routes.freeze(), std::runtime_error);
    *fail_mw = false;
    retry_routes.freeze();
    co_await with_h1_server(io, loop, {.request_stream_ = [&](ruvia::request_stream& s) {
        return retry_routes.dispatch(s);
    }},
        {}, [](ruvia::http_client& client, asio::ip::tcp::endpoint, ruvia::http_server&) -> ruvia::task<void> {
        auto r = unwrap_client(co_await client.executor().get("/copyable").send());
        EXPECT_TRUE(r.status() == ruvia::http_status::ok && r.header("X-Copyable") == "preserved" && co_await read_response_text(r) == "ok");
        co_await check(client, "GET", "/second", ruvia::http_status::ok, "second");
        co_await check(client, "POST", "/second", ruvia::http_status::ok, "second");
        auto ws = unwrap_client(co_await client.executor().websocket("/retry").subprotocol("retry.v1").connect());
        EXPECT_EQ(ws.subprotocol(), "retry.v1");
        ruvia::http_client_test::check_client(co_await ws.close());
        EXPECT_FALSE(unwrap_client(co_await ws.read()).has_value());
    });
}

ruvia::task<void> run_cold_dispatch_cancellation(asio::io_context& io, const ruvia::worker_ref& loop) {
    const auto worker = loop;
    asio::ip::tcp::acceptor acc(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket peer(io);
    peer.connect(acc.local_endpoint());
    auto accepted = acc.accept();
    asio::write(peer, asio::buffer(std::string_view("GET /wait HTTP/1.1\r\nHost: localhost\r\n\r\n")));
    auto state = std::make_shared<lifetime>();
    struct cancellation_probe final {
        ruvia::worker_signal entered;
        bool cancelled{};
    } probe{ruvia::worker_signal(worker)};
    auto routes = std::make_unique<ruvia::router>(worker);
    class wait_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.add("GET", "/wait", &wait_controller::wait);
        }

    private:
        ruvia::task<ruvia::http_response> wait(ruvia::buffered_context& c) {
            auto& result = *c.state().get<cancellation_probe*>();
            result.entered.notify();
            result.cancelled = co_await ruvia::sleep_for(c.worker(), 1h, c.stop_token()) == ruvia::sleep_status::cancelled;
            co_return ruvia::response::text("cancelled");
        }
    };
    routes->use<counted_middleware>(state).use(ruvia::test::provide_state{&probe}).controller<wait_controller>();
    routes->freeze();
    ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
        auto pending = routes->dispatch(s);
        routes.reset();
        EXPECT_EQ(state->live_, 1U);
        co_await std::move(pending);
    }});
    co_await server.add_connection_service({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = acc.local_endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
    co_await server.start();
    co_await server.adopt({.address_ = "127.0.0.1", .port_ = acc.local_endpoint().port()}, accepted.release());
    co_await probe.entered.wait();
    EXPECT_TRUE(routes == nullptr && state->live_ == 1U);
    co_await server.shutdown();
    EXPECT_TRUE(probe.cancelled && state->live_ == 0U && state->destroyed_ == 1U);
}

ruvia::task<void> run_deferred_subrequest(asio::io_context& io, const ruvia::worker_ref& loop) {
    struct state final {
        std::optional<ruvia::task<ruvia::dispatch_response>> pending_;
        std::string label_{"router-state"};
    } probe;
    class controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/outer", &controller::outer);
            r.get("/inner", &controller::inner);
            r.get("/events", &controller::events);
            r.get("/deadline", &controller::deadline);
        }

    private:
        ruvia::task<ruvia::http_response> outer(ruvia::buffered_context& c) {
            c.worker_state<state>().pending_.emplace(c.dispatch({.method_ = "GET", .target_ = "/inner"}));
            co_return ruvia::response::text("outer");
        }
        ruvia::task<ruvia::http_response> inner(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.worker_state<state>().label_);
        }
        ruvia::http_response deadline(ruvia::buffered_context& c) {
            return ruvia::response::text(c.worker_services().handler_deadline().deadline() ? "bounded" : "unbounded");
        }
        ruvia::task<void> events(ruvia::stream_context& c) {
            auto pending = c.dispatch({.method_ = "GET", .target_ = "/deadline"});
            if (auto writer = co_await c.response().stream_sse().commit()) {
                const auto before = co_await std::move(pending);
                const auto after = co_await c.dispatch({.method_ = "GET", .target_ = "/deadline"});
                co_await writer->write({.data_ = before.body()});
                co_await writer->write({.data_ = after.body()});
            }
        }
    };
    ruvia::router routes(loop);
    routes.bind_worker_state(probe).controller<controller>();
    routes.freeze();
    co_await with_h1_server(io, loop, {.request_stream_ = [&routes, &probe](ruvia::request_stream& s) -> ruvia::task<void> {
        co_await routes.dispatch(s);
        if (s.request().path() == "/events") {
            co_return;
        }
        if (!probe.pending_) {
            ADD_FAILURE() << "missing subrequest";
            co_return;
        }
        const auto child = co_await std::move(*probe.pending_);
        s.response().overrides().header("X-Child", child.body());
    }},
        {.handler_timeout_ = 5s}, [](ruvia::http_client& client, asio::ip::tcp::endpoint, ruvia::http_server&) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/outer").send());
        EXPECT_EQ(response.header("X-Child"), "router-state");
        EXPECT_EQ(co_await read_response_text(response), "outer");
        auto events = unwrap_client(co_await client.executor().get("/events").send());
        EXPECT_EQ(co_await read_response_text(events), "data: bounded\n\ndata: unbounded\n\n");
    });
}

ruvia::task<void> dispatch_deferred(ruvia::router& dr, ruvia::request_stream& rs) {
    co_await dr.dispatch(rs);
    rs.response().overrides().remove_header("X-Temporary-Policy");
    rs.response().overrides().header("X-Published-Policy", "later");
}

ruvia::task<void> run_representation_policy_and_rate_limit(asio::io_context& io, const ruvia::worker_ref& loop) {
    const auto worker = loop;
    {
        ruvia::router inv(worker);
        EXPECT_THROW(inv.set_rate_limit({.rule_ = {.max_requests_ = 0, .window_ = 1s}}), std::invalid_argument);
        EXPECT_THROW(inv.set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = 1s}, .capacity_per_worker_ = 3}), std::invalid_argument);
    }
    static const std::string text_body(4096, 'r');
    struct router_error_tag final {
        std::string label_{"router-owned"};
    } tag;
    ruvia::router routes(worker), def_routes(worker);
    const ruvia::http_cors_policy_options open_cors{.allowed_origins_ = ruvia::cors_origins{}.any(), .allowed_headers_ = ruvia::cors_request_headers::reflect()};
    routes.bind_worker_state(tag).use<ruvia::cors_middleware>(open_cors).set_rate_limit({.rule_ = {.max_requests_ = 5, .window_ = 60s}, .capacity_per_worker_ = 64}).on_error([](ruvia::context& c, ruvia::http_error_view err) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::text(err.status() == ruvia::http_status::not_acceptable ? ("custom-406:" + c.worker_state<router_error_tag>().label_) : "router error", {.status_ = err.status()});
    });
    class text_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.add("GET", "/text", &text_controller::text);
            r.get("/stream", &text_controller::stream);
        }

    private:
        ruvia::task<ruvia::http_response> text(ruvia::buffered_context&) {
            co_return ruvia::response::text(text_body);
        }
        ruvia::task<void> stream(ruvia::stream_context& c) {
            static const std::array hdrs{ruvia::http_header_view{"Content-Type", "text/plain"}};
            if (auto writer = co_await c.response().stream({.headers_ = hdrs}).commit()) {
                co_await writer->write(std::string_view(text_body));
            }
        }
    };
    routes.controller<text_controller>();
    routes.freeze();
    EXPECT_THROW(routes.set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = 1s}}), std::logic_error);
    struct short_circuit_stream final {
        ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) const {
            c.response().overrides().header("X-Temporary-Policy", "earlier");
            c.response().set(ruvia::response::text("selected"));
            co_return;
        }
    };
    def_routes.use<ruvia::cors_middleware>(open_cors).on_not_found([](ruvia::context&) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::text("fallback");
    });
    class deferred_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/def/plain", &deferred_controller::buffered);
            r.options("/def/manual", &deferred_controller::buffered);
            r.add<scoped_header>("GET", "/def/middleware", &deferred_controller::buffered);
            r.add<short_circuit_stream>("GET", "/def/stream", &deferred_controller::stream);
        }

    private:
        ruvia::task<ruvia::http_response> buffered(ruvia::buffered_context& c) {
            c.response().overrides().header("X-Temporary-Policy", "earlier");
            co_return ruvia::response::text("selected");
        }
        ruvia::task<void> stream(ruvia::stream_context&) {
            ADD_FAILURE() << "middleware failed to short circuit";
            co_return;
        }
    };
    def_routes.controller<deferred_controller>();
    def_routes.freeze();
    co_await with_h1_server(
        io, loop, {.request_stream_ = [&](ruvia::request_stream& s) {
        return s.request().path().starts_with("/def/") ? dispatch_deferred(def_routes, s) : routes.dispatch(s);
    }},
        {.compression_ = ruvia::compression_config{.min_bytes_ = 16}}, [&](ruvia::http_client& client, asio::ip::tcp::endpoint, ruvia::http_server&) -> ruvia::task<void> {
        for (const auto path : {"/text", "/stream"}) {
            auto r = unwrap_client(co_await client.executor().get(path).set_header("Origin", "https://site.test").set_header("Accept-Encoding", "gzip").configure({.decode_content_ = false}).send());
            EXPECT_TRUE(r.status() == ruvia::http_status::ok && r.header("Content-Encoding") == "gzip" && r.header("Access-Control-Allow-Origin") == "*" && unwrap_client(co_await r.bytes()).size() < text_body.size()) << path;
        }
        auto pf = unwrap_client(co_await client.executor().request("OPTIONS", "/text").set_header("Origin", "https://site.test").set_header("Access-Control-Request-Method", "GET").send());
        EXPECT_TRUE(pf.status() == ruvia::http_status::no_content && pf.header("Access-Control-Allow-Origin") == "*" && pf.header("Access-Control-Allow-Methods") == "GET");
        (void)unwrap_client(co_await pf.bytes());
        co_await check(client, "GET", "/text", ruvia::http_status::ok, text_body);
        auto r406 = unwrap_client(co_await client.executor().get("/text").set_header("Accept-Encoding", "unknown-coding;q=1, gzip;q=0, deflate;q=0, br;q=0, zstd;q=0, identity;q=0").send());
        EXPECT_TRUE(r406.status() == ruvia::http_status::not_acceptable && co_await read_response_text(r406) == "custom-406:router-owned");
        auto lim = unwrap_client(co_await client.executor().get("/missing").send());
        EXPECT_TRUE(lim.status() == ruvia::http_status::too_many_requests && lim.header("Retry-After").has_value() && co_await read_response_text(lim) == "router error");
        for (const bool matched : {true, false}) {
            auto preflight = unwrap_client(co_await client.executor().request("OPTIONS", matched ? "/def/manual" : "/def/missing").set_header("Origin", "https://site.test").set_header("Access-Control-Request-Method", "PUT").send());
            EXPECT_EQ(preflight.status(), ruvia::http_status::ok);
            EXPECT_EQ(preflight.header("Access-Control-Allow-Origin").has_value(), matched);
            EXPECT_EQ(preflight.header("Access-Control-Allow-Methods") == "PUT", matched);
            EXPECT_EQ(co_await read_response_text(preflight), matched ? "selected" : "fallback");
        }
        for (const auto p : {"/def/plain", "/def/middleware", "/def/stream"}) {
            auto r = unwrap_client(co_await client.executor().get(p).send());
            EXPECT_TRUE(r.status() == ruvia::http_status::ok && !r.header("X-Temporary-Policy").has_value() && r.header("X-Published-Policy") == "later" && co_await read_response_text(r) == "selected") << p;
        }
    });
}

ruvia::task<void> run_upgrades(asio::io_context& io, const ruvia::worker_ref& loop) {
    std::string calls;
    unsigned errors = 0;
    ruvia::router routes(loop);
    routes.on_error([&errors](ruvia::context&, ruvia::http_error_view err) -> ruvia::task<ruvia::http_response> {
        ++errors;
        co_return ruvia::response::text("router error", {.status_ = err.status()});
    });
    class upgrade_controller final {
    public:
        static void routes(ruvia::routes& r) {
            auto& log = ruvia::test::registration_state<std::string>::get();
            upgrade_marker marker{log, 'W'};
            ruvia::websocket_route_config protos{.subprotocols_ = {"room.messaging.v2", "room.v1"}, .require_subprotocol_ = true};
            r.websocket("/ws/:room", &upgrade_controller::echo_websocket, marker, protos);
            protos = {};
            marker.tag_ = 'T';
            ruvia::http_tunnel_route_config tun_opts{};
            r.connect("ECHO.test:0443", &upgrade_controller::echo_tunnel_route, marker, tun_opts);
            tun_opts.datagrams_ = true;
            r.group("/.well-known", upgrade_marker{log, 'G'}, [&log](auto& g) {
                g.group("/masque", upgrade_marker{log, 'M'}, [&log](auto& n) {
                    n.connect_protocol("connect-udp", "/udp/:host/:port/", &upgrade_controller::echo_udp_route, upgrade_marker{log, 'U'});
                });
            });
        }

    private:
        ruvia::task<void> echo_websocket(ruvia::upgraded_context& c, ruvia::websocket& ws) {
            const auto room = c.request().param("room").value_or("missing");
            while (auto msg = unwrap_client(co_await ws.read())) {
                check_client(co_await ws.text(std::string(room).append(":").append(msg->text())));
            }
        }
        ruvia::task<void> echo_tunnel_route(ruvia::upgraded_context&, ruvia::http_tunnel& t) {
            co_await echo_tunnel(t);
        }
        ruvia::task<void> echo_udp_route(ruvia::upgraded_context& c, ruvia::http_tunnel& t) {
            EXPECT_EQ(c.request().param("host").value_or(""), "echo.test");
            auto ch = t.udp();
            while (auto dg = unwrap_client(co_await ch.read())) {
                check_client(co_await ch.write(dg->bytes()));
            }
            check_client(co_await ch.finish());
        }
    };
    {
        const ruvia::test::registration_state scope(calls);
        routes.controller<upgrade_controller>();
    }
    routes.freeze();

    (void)co_await with_multi_proto_server(
        io,
        loop,
        {.request_stream_ = [&](ruvia::request_stream& s) {
        return routes.dispatch(s);
    }},
        false, 10s, [&](ruvia::http_server&, std::uint16_t, ruvia::http_client& client, const client_target& tgt) -> ruvia::task<void> {
        calls.clear();
        auto ws = unwrap_client(co_await client.executor().websocket("/ws/lobby").subprotocol("room.v1").subprotocol("room.messaging.v2").connect());
        EXPECT_EQ(ws.subprotocol(), "room.messaging.v2") << tgt.label_;
        check_client(co_await ws.text("hello"));
        const auto msg = unwrap_client(co_await ws.read());
        EXPECT_TRUE(msg && msg->text() == "lobby:hello") << tgt.label_;
        check_client(co_await ws.close());
        EXPECT_FALSE(unwrap_client(co_await ws.read())) << tgt.label_;

        if (auto opened = unwrap_client(co_await client.executor().connect("echo.test:443").open()); auto* t = opened.tunnel()) {
            EXPECT_EQ(t->status().value(), 200) << tgt.label_;
            check_client(co_await t->stream().write(std::string_view("tunnel bytes")));
            check_client(co_await t->stream().finish());
            EXPECT_EQ(co_await read_all_text(t->stream()), "tunnel bytes") << tgt.label_;
        } else {
            ADD_FAILURE() << tgt.label_;
        }
        if (auto udp = unwrap_client(co_await client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open()); auto* t = udp.tunnel()) {
            auto ch = t->stream().udp();
            check_client(co_await ch.write(std::string_view("datagram")));
            const auto pkt = unwrap_client(co_await ch.read());
            EXPECT_TRUE(pkt && pkt->text() == "datagram") << tgt.label_;
            check_client(co_await ch.finish());
            EXPECT_FALSE(unwrap_client(co_await ch.read()).has_value()) << tgt.label_;
        } else {
            ADD_FAILURE() << tgt.label_;
        }
        EXPECT_EQ(calls, "WTGMU") << tgt.label_;
        auto ref = unwrap_client(co_await client.executor().connect("other.test:443").open());
        EXPECT_TRUE(ref.response() && !ref.response()->status().is_successful()) << tgt.label_;
        if (ref.response()) {
            (void)unwrap_client(co_await ref.response()->bytes());
        }
        const auto before = errors;
        co_await check(client, "GET", "/ws/lobby", ruvia::http_status::bad_request, "router error");
        EXPECT_EQ(errors, before + 1) << tgt.label_;
    });

    // Exact authorities take precedence even when the fallback was declared first.
    calls.clear();
    ruvia::router tunnels(loop);
    class tunnel_controller final {
    public:
        static void routes(ruvia::routes& r) {
            auto& log = ruvia::test::registration_state<std::string>::get();
            r.connect("*", &tunnel_controller::echo_tunnel_route, upgrade_marker{log, 'F'});
            r.connect("echo.test:443", &tunnel_controller::echo_tunnel_route, upgrade_marker{log, 'E'});
        }

    private:
        ruvia::task<void> echo_tunnel_route(ruvia::upgraded_context&, ruvia::http_tunnel& t) {
            co_await echo_tunnel(t);
        }
    };
    {
        const ruvia::test::registration_state scope(calls);
        tunnels.controller<tunnel_controller>();
    }
    tunnels.freeze();
    co_await with_h1_server(io, loop, {.request_stream_ = [&tunnels](ruvia::request_stream& stream) {
        return tunnels.dispatch(stream);
    }},
        {}, [](ruvia::http_client& client, asio::ip::tcp::endpoint, ruvia::http_server&) -> ruvia::task<void> {
        for (const std::string_view authority : {"echo.test:443", "other.test:443"}) {
            auto opened = unwrap_client(co_await client.executor().connect(authority).open());
            if (auto* tunnel = opened.tunnel()) {
                check_client(co_await tunnel->stream().write(authority));
                check_client(co_await tunnel->stream().finish());
                EXPECT_EQ(co_await read_all_text(tunnel->stream()), authority);
            } else {
                ADD_FAILURE() << authority;
            }
        }
    });
    EXPECT_EQ(calls, "EF");
}

ruvia::task<void> run_buffered_body_operations(asio::io_context& io, const ruvia::worker_ref& loop) {
    struct body_probe final {
        unsigned phase = 0, rejected = 0, prestopped = 0, interruptions = 0, unexpected_route_calls = 0;
    } probe;
    std::size_t terminated_dispatches = 0;
    ruvia::router routes(loop);
    class body_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.add("POST", "/buffered", &body_controller::buffered);
            r.post("/reset-before-route", &body_controller::reset);
        }

    private:
        ruvia::task<ruvia::http_response> buffered(ruvia::buffered_context& c) {
            auto& counts = *c.state().get<body_probe*>();
            counts.rejected += throws_invalid_arg([&] {
                (void)c.body().read_text({.timeout_ = 0ms});
            }) + throws_invalid_arg([&] {
                (void)c.body().read_bytes({.timeout_ = -1ms});
            }) + throws_invalid_arg([&] {
                (void)c.body().discard({.timeout_ = 0ms});
            });
            ruvia::stop_source stopped, stop;
            stopped.request_stop();
            counts.prestopped += co_await fails_with_errc(c.body().read_text({.stop_token_ = stopped.token()}), std::errc::operation_canceled);
            counts.interruptions += co_await fails_with_errc(c.body().read_text({.timeout_ = 50ms}), std::errc::timed_out);
            counts.phase = 1;
            ruvia::task_group stopper(c.worker());
            stopper.spawn(stop_after_delay(c.worker(), &stop));
            counts.interruptions += co_await fails_with_errc(c.body().read_bytes({.stop_token_ = stop.token()}), std::errc::operation_canceled);
            co_await stopper.join();
            counts.phase = 2;
            if (c.request().raw_query().empty()) {
                co_return ruvia::response::text(co_await c.body().read_text());
            }
            // Switch lanes after two interrupted buffered reads. The staged
            // prefix must precede new bytes and not reappear in the remainder.
            const auto first = co_await c.body().stream().read_text();
            std::string body(first.value_or(""));
            body.append(co_await c.body().read_text());
            co_return ruvia::response::text(std::move(body));
        }
        ruvia::task<void> reset(ruvia::stream_context& c) {
            ++c.state().get<body_probe*>()->unexpected_route_calls;
            co_return;
        }
    };
    routes.use(ruvia::test::provide_state{&probe}).controller<body_controller>();
    routes.freeze();

    const auto target_count = co_await with_multi_proto_server(
        io,
        loop,
        {.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
        auto pending = routes.dispatch(s);
        if (s.request().path() == "/reset-before-route") {
            s.transport().reset_stream();
            EXPECT_THROW(co_await std::move(pending), std::logic_error);
            ++terminated_dispatches;
            co_return;
        }
        co_await std::move(pending);
    }},
        false,
        10s,
        [&](ruvia::http_server&, std::uint16_t, ruvia::http_client& client, const client_target& tgt) -> ruvia::task<void> {
        for (const auto target : {"/buffered", "/buffered?stream"}) {
            probe.phase = 0;
            auto ex = unwrap_client(co_await client.executor().post(target).upload({}));
            check_client(co_await ex.body().write("abc"));
            EXPECT_TRUE(co_await await_condition(client.worker(), [&] {
                return probe.phase == 1;
            })) << tgt.label_;
            check_client(co_await ex.body().write("def"));
            EXPECT_TRUE(co_await await_condition(client.worker(), [&] {
                return probe.phase == 2;
            })) << tgt.label_;
            check_client(co_await ex.body().write("ghi"));
            check_client(co_await ex.body().finish());
            auto resp = unwrap_client(co_await ex.response());
            EXPECT_TRUE(resp.status() == ruvia::http_status::ok && co_await read_response_text(resp) == "abcdefghi") << tgt.label_ << target;
        }
        EXPECT_FALSE((co_await client.executor().post("/reset-before-route").send()).has_value()) << tgt.label_;
    });
    EXPECT_TRUE(probe.rejected == 6U * target_count && probe.prestopped == 2U * target_count && probe.interruptions == 4U * target_count && terminated_dispatches == target_count && probe.unexpected_route_calls == 0U);
}

ruvia::task<void> run_connect_protocol_validation_and_body_quota_accounting(asio::io_context& io, const ruvia::worker_ref& loop) {
    struct chunk_progress final {
        ruvia::worker_signal chunk_read;
        bool c1_done = false, c2_done = false;
    } chunks{ruvia::worker_signal(loop)};
    ruvia::router routes(loop);
    {
        ruvia::router plain(loop);
        class datagram_controller final {
        public:
            static void routes(ruvia::routes& r) {
                const ruvia::http_tunnel_route_config datagrams{.datagrams_ = true};
                r.connect("echo.test:443", &datagram_controller::tunnel, scoped_header{}, datagrams);
            }

        private:
            ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel&) {
                ADD_FAILURE() << "invalid tunnel route invoked";
                co_return;
            }
        };
        plain.controller<datagram_controller>();
        EXPECT_THROW(plain.freeze(), std::invalid_argument);
    }
    class quota_controller final {
    public:
        static void routes(ruvia::routes& r) {
            auto grp = r.group("/g");
            for (const auto bad : {"", "websocket", "WebSocket"}) {
                EXPECT_THROW(r.connect_protocol(bad, "/t", &quota_controller::tunnel), std::invalid_argument);
            }
            EXPECT_THROW(grp.connect_protocol("", "/tunnel", &quota_controller::tunnel), std::invalid_argument);
            EXPECT_THROW(grp.connect_protocol("WebSocket", "/ws", &quota_controller::tunnel), std::invalid_argument);
            EXPECT_THROW(r.add("CONNECT", "/nope", &quota_controller::parameter), std::invalid_argument);

            r.post("/capped", &quota_controller::capped, ruvia::body_limit{100});
            r.post("/resume-at-eof", &quota_controller::read_body_text_handler, ruvia::body_limit{4});
            r.post("/stream-then-buffer", &quota_controller::stream_then_buffer);
            r.post("/stream-over-then-buffer", &quota_controller::stream_over_then_buffer);
        }

    private:
        ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel&) {
            ADD_FAILURE() << "invalid tunnel route invoked";
            co_return;
        }
        ruvia::task<ruvia::http_response> parameter(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.request().param("id").value_or("missing"));
        }
        ruvia::task<ruvia::http_response> capped(ruvia::buffered_context& c) {
            auto& progress = *c.state().get<chunk_progress*>();
            EXPECT_TRUE(co_await fails_with_errc(c.body().read_text({.timeout_ = 20ms}), std::errc::timed_out));
            progress.c1_done = true;
            progress.chunk_read.notify();
            (void)co_await read_all_text(c.body().stream());
            co_return ruvia::response::text("unreachable");
        }
        ruvia::task<ruvia::http_response> read_body_text_handler(ruvia::buffered_context& c) {
            co_return ruvia::response::text(co_await c.body().read_text());
        }
        ruvia::task<ruvia::http_response> stream_then_buffer(ruvia::buffered_context& c) {
            auto& progress = *c.state().get<chunk_progress*>();
            std::string pfx((co_await c.body().stream().read_text()).value_or(""));
            progress.c1_done = true;
            progress.chunk_read.notify();
            co_return ruvia::response::text(pfx + "|" + std::string(co_await c.body().read_text()));
        }
        ruvia::task<ruvia::http_response> stream_over_then_buffer(ruvia::buffered_context& c) {
            auto& progress = *c.state().get<chunk_progress*>();
            for (bool* flag : {&progress.c1_done, &progress.c2_done}) {
                (void)co_await c.body().stream().read_text();
                *flag = true;
                progress.chunk_read.notify();
            }
            co_return ruvia::response::text(std::string(co_await c.body().read_text()));
        }
    };
    routes.use(ruvia::test::provide_state{&chunks}).controller<quota_controller>();
    routes.freeze();
    class sealed_tunnel_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.connect_protocol("", "/ws", &sealed_tunnel_controller::tunnel);
        }

    private:
        ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel&) {
            ADD_FAILURE() << "invalid tunnel route invoked";
            co_return;
        }
    };
    EXPECT_THROW(routes.controller<sealed_tunnel_controller>(), std::logic_error);
    class sealed_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.on({}, "/sealed", &sealed_controller::parameter);
        }

    private:
        ruvia::task<ruvia::http_response> parameter(ruvia::buffered_context& c) {
            co_return ruvia::response::text(c.request().param("id").value_or("missing"));
        }
    };
    EXPECT_THROW(routes.controller<sealed_controller>(),
        std::logic_error);

    const auto chunk_wire = [](std::string_view s) {
        std::array<char, 16> hex{};
        const auto [end, ec] = std::to_chars(hex.data(), hex.data() + hex.size(), s.size(), 16);
        EXPECT_EQ(ec, std::errc{});
        return std::string(hex.data(), end).append("\r\n").append(s).append("\r\n");
    };
    const auto send_two_chunks = [&](asio::ip::tcp::endpoint ep, std::string_view path, std::string_view a, std::string_view b, bool wait2 = false) -> ruvia::task<std::string> {
        chunks.c1_done = chunks.c2_done = false;
        asio::ip::tcp::socket sock(io);
        co_await async_connect_raw(sock, ep);
        co_await async_write_raw(sock, "POST " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n" + chunk_wire(a));
        while (!chunks.c1_done) {
            co_await chunks.chunk_read.wait();
        }
        co_await async_write_raw(sock, chunk_wire(b) + (wait2 || b.empty() ? "" : "0\r\n\r\n"));
        if (wait2) {
            while (!chunks.c2_done) {
                co_await chunks.chunk_read.wait();
            }
            co_await async_write_raw(sock, "0\r\n\r\n");
        }
        auto reply = co_await async_read_eof(sock);
        std::error_code ec;
        sock.close(ec);
        co_return reply;
    };
    co_await with_h1_server(io, loop, {.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
        if (s.request().path() == "/resume-at-eof") {
            EXPECT_TRUE(co_await fails_with_errc(s.body().read_text({.timeout_ = 20ms}), std::errc::timed_out));
            chunks.c1_done = true;
            chunks.chunk_read.notify();
            (void)co_await s.body().read_text();
        }
        co_await routes.dispatch(s);
    }},
        {}, [&](ruvia::http_client&, asio::ip::tcp::endpoint ep, ruvia::http_server&) -> ruvia::task<void> {
        const auto resumed = co_await send_two_chunks(ep, "/resume-at-eof", "abcd", "");
        EXPECT_TRUE(resumed.starts_with("HTTP/1.1 200 ") && resumed.ends_with("\r\n\r\nabcd")) << resumed;
        EXPECT_TRUE((co_await send_two_chunks(ep, "/capped", std::string(60, 'a'), std::string(80, 'b'))).starts_with("HTTP/1.1 413 "));
    });
    ruvia::server_config cfg{};
    cfg.max_buffered_body_bytes_ = 16;
    cfg.max_stream_body_bytes_ = 128;
    co_await with_h1_server(io, loop, {.request_stream_ = [&](ruvia::request_stream& s) {
        return routes.dispatch(s);
    }},
        cfg, [&](ruvia::http_client&, asio::ip::tcp::endpoint ep, ruvia::http_server&) -> ruvia::task<void> {
        const auto exact = co_await send_two_chunks(ep, "/stream-then-buffer", "0123456789", "abcdef");
        EXPECT_TRUE(exact.starts_with("HTTP/1.1 200 ") && exact.ends_with("\r\n\r\n0123456789|abcdef")) << exact;
        EXPECT_TRUE((co_await send_two_chunks(ep, "/stream-then-buffer", "0123456789", "abcdefg")).starts_with("HTTP/1.1 413 "));
        EXPECT_TRUE((co_await send_two_chunks(ep, "/stream-over-then-buffer", "0123456789", "abcdefghij", true)).starts_with("HTTP/1.1 413 "));
    });
}

ruvia::task<void> run_rejections_and_ignored_upgrade(asio::io_context& io, const ruvia::worker_ref& loop) {
    struct upload_probe final {
        ruvia::worker_signal sent;
        bool ready{};
    } upload{ruvia::worker_signal(loop)};
    ruvia::router routes(loop), limited_routes(loop);
    const auto on_err = [](ruvia::context&, ruvia::http_error_view e) -> ruvia::task<ruvia::http_response> {
        auto r = ruvia::response::text("router-error:" + std::string(e.code_.empty() ? "none" : e.code_), {.status_ = e.status_});
        r.header("X-Custom-Error", "router");
        co_return r;
    };
    class rejection_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/hello", &rejection_controller::hello);
            r.post("/small", &rejection_controller::read_body_text_handler, ruvia::body_limit{8});
            r.post("/prefetched", &rejection_controller::read_body_text_handler, ruvia::body_limit{4});
            r.post("/ignore-oversized", &rejection_controller::ignore_oversized);
            r.get("/bad-final", &rejection_controller::bad_final);
            r.websocket("/ws", &rejection_controller::websocket);
        }

    private:
        ruvia::task<ruvia::http_response> hello(ruvia::buffered_context&) {
            co_return ruvia::response::text("ok");
        }
        ruvia::task<ruvia::http_response> read_body_text_handler(ruvia::buffered_context& c) {
            co_return ruvia::response::text(co_await c.body().read_text());
        }
        ruvia::task<ruvia::http_response> ignore_oversized(ruvia::buffered_context& c) {
            auto& probe = *c.state().get<upload_probe*>();
            while (!probe.ready) {
                co_await probe.sent.wait();
            }
            co_return ruvia::response::text("ignored");
        }
        ruvia::task<ruvia::http_response> bad_final(ruvia::buffered_context&) {
            co_return ruvia::response::text("missing-upgrade", {.status_ = ruvia::http_status::upgrade_required});
        }
        ruvia::task<void> websocket(ruvia::upgraded_context&, ruvia::websocket&) {
            ADD_FAILURE() << "invalid websocket request upgraded";
            co_return;
        }
    };
    routes.use<unmatched_header>().on_error(on_err).use(ruvia::test::provide_state{&upload}).controller<rejection_controller>();
    class ping_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/ping", &ping_controller::ping);
        }

    private:
        ruvia::task<ruvia::http_response> ping(ruvia::buffered_context&) {
            co_return ruvia::response::text("pong");
        }
    };
    limited_routes.use<unmatched_header>().set_rate_limit({.rule_ = {.max_requests_ = 1, .window_ = 60s}, .capacity_per_worker_ = 64}).on_error(on_err).controller<ping_controller>();
    routes.freeze();
    limited_routes.freeze();

    ruvia::server_config cfg{};
    cfg.compression_ = ruvia::compression_config{.min_bytes_ = 1};
    cfg.max_stream_body_bytes_ = 32;
    co_await with_h1_server(
        io,
        loop,
        {.request_stream_ = [&](ruvia::request_stream& s) -> ruvia::task<void> {
        if (s.request().path() == "/prefetched") {
            (void)co_await s.body().read_text();
        }
        auto& selected = s.request().path() == "/ping" ? limited_routes : routes;
        co_await selected.dispatch(s);
    }},
        cfg, [&](ruvia::http_client&, asio::ip::tcp::endpoint ep, ruvia::http_server&) -> ruvia::task<void> {
        const auto exact = co_await raw_tcp_exchange(io, ep, "POST /prefetched HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n4\r\nabcd\r\n0\r\n\r\n");
        EXPECT_TRUE(exact.starts_with("HTTP/1.1 200 ") && exact.ends_with("\r\n\r\nabcd")) << exact;
        EXPECT_TRUE((co_await raw_tcp_exchange(io, ep, "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")).starts_with("HTTP/1.1 200 "));
        struct rc final {
            std::string_view head_, tail_, st_, extra_;
        };
        for (const auto ae : {"identity;q=0", "gzip, identity;q=0"}) {
            for (const auto& tc : std::array{
                     rc{"POST /small HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: ", "\r\nContent-Length: 20\r\nConnection: close\r\n\r\n", "HTTP/1.1 413 ", ""},
                     rc{"POST /prefetched HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: ", "\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n5\r\nabcde\r\n0\r\n\r\n", "HTTP/1.1 413 ", ""},
                     rc{"GET /ping HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: ", "\r\nConnection: close\r\n\r\n", "HTTP/1.1 429 ", ""},
                     rc{"GET /ws HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: ", "\r\nConnection: close\r\n\r\n", "HTTP/1.1 400 ", ""},
                     rc{"GET /ws HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: ", "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 12\r\n\r\n", "HTTP/1.1 400 ", "Sec-WebSocket-Version: 13\r\n"},
                 }) {
                const auto resp = co_await raw_tcp_exchange(io, ep, std::string(tc.head_) + ae + std::string(tc.tail_));
                EXPECT_TRUE(resp.starts_with(tc.st_) && resp.find("Content-Encoding:") == std::string::npos && resp.find("X-All-Routes: present\r\n") != std::string::npos && resp.find("X-Custom-Error: router\r\n") != std::string::npos && (tc.extra_.empty() || resp.find(tc.extra_) != std::string::npos)) << resp;
            }
        }
        const auto bf = co_await raw_tcp_exchange(io, ep, "GET /bad-final HTTP/1.1\r\nHost: localhost\r\nAccept-Encoding: identity;q=0\r\nConnection: close\r\n\r\n");
        EXPECT_TRUE(bf.starts_with("HTTP/1.1 500 ") && bf.find("Content-Encoding:") == std::string::npos && bf.find("X-Custom-Error: router\r\n") != std::string::npos) << bf;
        {
            asio::ip::tcp::socket sock(io);
            co_await async_connect_raw(sock, ep);
            co_await async_write_raw(sock, "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: custom/1\r\n\r\n");
            std::string r1;
            std::array<char, 512> buf{};
            while (r1.find("\r\n\r\nok") == std::string::npos) {
                const auto rd = co_await ruvia::async_asio<std::size_t>([&](auto h) {
                    sock.async_read_some(asio::buffer(buf), std::move(h));
                });
                if (!rd.ok()) {
                    throw std::system_error(rd.code(), "reading first keep-alive response");
                }
                r1.append(buf.data(), rd.value());
            }
            co_await async_write_raw(sock, "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
            const auto r2 = co_await async_read_eof(sock);
            EXPECT_TRUE(r1.starts_with("HTTP/1.1 200 ") && r1.find("Connection: close") == std::string::npos && r2.starts_with("HTTP/1.1 200 ") && r2.ends_with("\r\n\r\nok"));
        }
#if defined(RUVIA_ENABLE_HTTP2)
        const client_target h2_t{"http://127.0.0.1:" + std::to_string(ep.port()), {.http1_ = false}, ruvia::http_protocol_version::http2, "h2c"};
        co_await with_client_for_target(loop, h2_t, {}, 10s, [&](ruvia::http_client& h2, const client_target&) -> ruvia::task<void> {
            auto up = unwrap_client(co_await h2.executor().post("/ignore-oversized").set_header("Accept-Encoding", "identity;q=0").upload({}));
            {
                struct notify_handler final {
                    bool& ready_;
                    ruvia::worker_signal& sent_;
                    ~notify_handler() {
                        ready_ = true;
                        sent_.notify();
                    }
                } notify{upload.ready, upload.sent};
                auto sent = co_await up.body().write(std::string(64, 'x'));
                if (sent) {
                    sent = co_await up.body().finish();
                }
                // An early 413 can cancel the upload before its final frame.
                if (!sent && sent.error().code() != std::errc::operation_canceled) {
                    check_client(sent);
                }
                (void)co_await ruvia::sleep_for(loop, 20ms);
            }
            auto r = unwrap_client(co_await up.response());
            EXPECT_TRUE(r.status() == ruvia::http_status::content_too_large && r.header("X-All-Routes") == "present" && r.header("X-Custom-Error") == "router" && !r.header("Content-Encoding").has_value());
            check_client(co_await r.bytes());
        });
#endif
    });
}

}  // namespace public_router_test

namespace standalone_router_test {
RUVIA_MODEL(patch_item_input, ruvia::validated, RUVIA_REQUIRED_FIELD(title, std::string), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>));
void validate(const patch_item_input& m, ruvia::validator& v) {
    v.field<"title">(m).min_chars(2, "title requires at least 2 codepoints").max_bytes(32, "title exceeds byte ceiling");
}
class public_surface_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto api = r.group("/public-api-surface");
        api.get("/ping", &public_surface_controller::ping);
        api.get("/proxy", &public_surface_controller::proxy);
    }

private:
    ruvia::task<ruvia::http_response> ping(ruvia::buffered_context&) {
        co_return ruvia::response::text(ruvia::static_text("standalone-pong"));
    }
    ruvia::task<ruvia::http_response> proxy(ruvia::buffered_context& c) {
        auto up = ruvia::http_client_test::unwrap_client(co_await ruvia::http(c, "upstream").get("/backend").send());
        co_return ruvia::response::text(co_await request_stream_test::read_response_text(up));
    }
};

class error_503_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto api = r.group("/err503");
        api.get("/blocking", &error_503_controller::trigger);
        api.get("/buffer", &error_503_controller::trigger);
    }

private:
    ruvia::task<ruvia::http_response> trigger(ruvia::buffered_context&) {
        throw std::runtime_error("trigger");
        co_return ruvia::http_response{};
    }
};

ruvia::task<std::string> check_controller_on_router(ruvia::http_client* client) {
    auto resp = ruvia::http_client_test::unwrap_client(co_await client->executor("upstream").get("/public-api-surface/ping").send());
    auto text = co_await request_stream_test::read_response_text(resp);
    auto typed = ruvia::http_client_test::unwrap_client(co_await client->executor("upstream").get("/typed?title=received").send());
    EXPECT_TRUE(typed.status() == ruvia::http_status::ok && co_await request_stream_test::read_response_text(typed) == "received");
    co_await client->shutdown();
    co_return text;
}
}  // namespace standalone_router_test

namespace route_group_contract_test {
RUVIA_MODEL(group_order_input, ruvia::validated, RUVIA_REQUIRED_FIELD(sku, std::string), RUVIA_REQUIRED_FIELD(quantity, std::int32_t));
void validate(const group_order_input& m, ruvia::validator& v) {
    v.field<"sku">(m).min_chars(2, "sku requires at least 2 characters");
}
RUVIA_MODEL(group_other_model, RUVIA_REQUIRED_FIELD(tag, std::string));

using public_router_test::buffered_handler;
using public_router_test::items_controller;
using websocket_member = ruvia::task<void> (items_controller::*)(ruvia::upgraded_context&, ruvia::websocket&);
using tunnel_member = ruvia::task<void> (items_controller::*)(ruvia::upgraded_context&, ruvia::http_tunnel&);

using order_route_group = decltype(std::declval<ruvia::routes&>().group<ruvia::json_body<group_order_input>>("/v1"));
using valid_order_cb = void (*)(order_route_group&);
using wrong_order_cb = void (*)(ruvia::route_group<group_other_model>&);
using plain_cb = void (*)(ruvia::route_group<>&);

template <typename fn>
concept order_websocket = requires(order_route_group& group, fn&& handler) { group.websocket("/ws", std::forward<fn>(handler)); };
template <typename fn>
concept routes_tunnel = requires(ruvia::routes& routes, fn&& handler) { routes.connect("echo.test:443", std::forward<fn>(handler), public_router_test::scoped_header{}, ruvia::http_tunnel_route_config{}); };
template <typename g>
concept group_has_connect = requires(g& group) { group.connect("echo.test:443", tunnel_member{}); };

using order_ws_handler = ruvia::task<void>(ruvia::upgraded_context&, ruvia::websocket&, const group_order_input&);
using order_ws_member = order_ws_handler items_controller::*;
static_assert(order_websocket<order_ws_member>);
static_assert(!order_websocket<order_ws_handler*> && !order_websocket<ruvia::move_only_function<order_ws_handler>>);
static_assert(!order_websocket<ruvia::task<void> (items_controller::*)(const ruvia::upgraded_context&, ruvia::websocket&)>);
static_assert(!order_websocket<ruvia::task<void> (items_controller::*)(ruvia::upgraded_context&, ruvia::websocket&, group_order_input)>);
static_assert(routes_tunnel<tunnel_member>);
static_assert(!routes_tunnel<ruvia::task<void> (*)(ruvia::upgraded_context&, ruvia::http_tunnel&)>);
static_assert(!routes_tunnel<ruvia::task<void> (items_controller::*)(ruvia::upgraded_context&, const ruvia::http_tunnel&)>);
static_assert(!group_has_connect<ruvia::route_group<>> && !group_has_connect<order_route_group>);

template <typename g, typename fn>
concept g_get = requires(g&& x, fn&& f) { std::forward<g>(x).get("/o", std::forward<fn>(f)); };
template <typename g, typename fn>
concept g_post = requires(g&& x, fn&& f) { std::forward<g>(x).post("/o", std::forward<fn>(f)); };
template <typename g, typename fn>
concept g_delete = requires(g&& x, fn&& f) { std::forward<g>(x).delete_("/o", std::forward<fn>(f)); };
template <typename g, typename mod, typename fn>
concept g_post_mod = requires(g&& x, fn&& f) { std::forward<g>(x).template post<mod>("/o", std::forward<fn>(f)); };
template <typename r, typename mod, typename cb>
concept r_typed_grp = requires(r&& x, cb&& c) { std::forward<r>(x).template group<mod>("/v1", std::forward<cb>(c)); };
template <typename g>
concept g_all_ops = requires(g&& x) { std::forward<g>(x).get("/a", buffered_handler{}); std::forward<g>(x).post("/o", buffered_handler{}); std::forward<g>(x).websocket("/ws", websocket_member{}, public_router_test::scoped_header{}); std::forward<g>(x).group("/sub", plain_cb{}); };
template <typename g>
concept g_any_op = requires(g&& x) { std::forward<g>(x).get("/a", buffered_handler{}); } || requires(g&& x) { std::forward<g>(x).post("/o", buffered_handler{}); } || requires(g&& x) { std::forward<g>(x).websocket("/ws", websocket_member{}); } || requires(g&& x) { std::forward<g>(x).group("/sub"); };
template <typename r>
concept r_upgrade_mw = requires(r&& x) { std::forward<r>(x).websocket("/ws", websocket_member{}, public_router_test::scoped_header{}); std::forward<r>(x).connect("echo.test:443", tunnel_member{}, public_router_test::scoped_header{}); std::forward<r>(x).connect_protocol("connect-udp", "/udp", tunnel_member{}, public_router_test::scoped_header{}); };
template <typename r>
concept r_any_upgrade_mw = requires(r&& x) { std::forward<r>(x).websocket("/ws", websocket_member{}, public_router_test::scoped_header{}); } || requires(r&& x) { std::forward<r>(x).connect("echo.test:443", tunnel_member{}, public_router_test::scoped_header{}); } || requires(r&& x) { std::forward<r>(x).connect_protocol("connect-udp", "/udp", tunnel_member{}, public_router_test::scoped_header{}); };

static_assert(r_typed_grp<ruvia::routes&, ruvia::json_body<group_order_input>, valid_order_cb> && !r_typed_grp<ruvia::routes&, ruvia::json_body<group_order_input>, wrong_order_cb> && !r_typed_grp<ruvia::routes, ruvia::json_body<group_order_input>, valid_order_cb>);
static_assert(g_all_ops<ruvia::route_group<>&> && !g_any_op<ruvia::route_group<>> && r_upgrade_mw<ruvia::routes&> && !r_any_upgrade_mw<ruvia::routes>);

class order_controller final {
public:
    static void routes(ruvia::routes& r) {
        using wrong_model_handler = ruvia::task<ruvia::http_response> (order_controller::*)(ruvia::buffered_context&, const group_other_model&);
        // Auto JSON body binding: unambiguous single unbound JSON model on POST/PUT/PATCH succeeds;
        // GET/DELETE, 2+ unbound models, or second body model under an already body-bound group are rejected.
        static_assert(g_post<ruvia::routes&, decltype(&order_controller::handle_order)>);
        static_assert(!g_get<ruvia::routes&, decltype(&order_controller::handle_order)>);
        static_assert(!g_delete<ruvia::routes&, decltype(&order_controller::handle_order)>);
        static_assert(!g_post<ruvia::routes&, decltype(&order_controller::handle_combined)>);
        static_assert(g_post<order_route_group&, decltype(&order_controller::handle_order)> && g_post<order_route_group&, buffered_handler> && !g_post<order_route_group&, wrong_model_handler>);
        // Explicit models support subset & any-order injection.
        static_assert(g_post_mod<order_route_group&, ruvia::query_model<group_other_model>, decltype(&order_controller::handle_combined)> && g_post_mod<order_route_group&, ruvia::query_model<group_other_model>, decltype(&order_controller::handle_swapped)>);

        r.group<ruvia::json_body<group_order_input>>("/v1", [](auto& g) {
            static_assert(std::same_as<decltype(g), order_route_group&>);
            g.post("/orders", &order_controller::handle_order);
            g.template post<ruvia::query_model<group_other_model>>("/combined", &order_controller::handle_combined);
            g.template post<ruvia::query_model<group_other_model>>("/swapped", &order_controller::handle_swapped);
        });
        auto v2 = r.group<ruvia::json_body<group_order_input>>("/v2");
        v2.post("/orders", &order_controller::handle_v2);
        r.post("/auto-order", &order_controller::handle_order);
    }

private:
    ruvia::task<ruvia::http_response> handle_order(ruvia::buffered_context&, const group_order_input& in) {
        co_return ruvia::response::text(in.get<"sku">() + ":" + std::to_string(in.get<"quantity">()));
    }
    ruvia::task<ruvia::http_response> handle_combined(ruvia::buffered_context&, const group_order_input& o, const group_other_model& q) {
        co_return ruvia::response::text(o.get<"sku">() + ":" + std::to_string(o.get<"quantity">()) + ":" + q.get<"tag">());
    }
    ruvia::task<ruvia::http_response> handle_swapped(ruvia::buffered_context&, const group_other_model& q, const group_order_input& o) {
        co_return ruvia::response::text(q.get<"tag">() + ":" + o.get<"sku">() + ":" + std::to_string(o.get<"quantity">()));
    }
    ruvia::task<ruvia::http_response> handle_v2(ruvia::buffered_context&, const group_order_input& in) {
        co_return ruvia::response::text("v2:" + in.get<"sku">() + ":" + std::to_string(in.get<"quantity">()));
    }
};

ruvia::task<void> run_group_level_models(asio::io_context& io, const ruvia::worker_ref& loop) {
    ruvia::router routes(loop);
    routes.controller<order_controller>();
    routes.freeze();
    co_await request_stream_test::with_h1_server(io, loop, {.request_stream_ = [&](ruvia::request_stream& s) {
        return routes.dispatch(s);
    }},
        {}, [](ruvia::http_client& client, asio::ip::tcp::endpoint, ruvia::http_server&) -> ruvia::task<void> {
        struct pc final {
            std::string_view p_, ct_, body_, exp_;
            ruvia::http_status_code st_;
            bool exact_;
        };
        for (const auto& tc : std::array{
                 pc{"/v1/orders", "application/json", R"({"sku":"bk-9","quantity":3})", "bk-9:3", ruvia::http_status::ok, true},
                 pc{"/v1/combined?tag=rush", "application/json", R"({"sku":"bk-9","quantity":5})", "bk-9:5:rush", ruvia::http_status::ok, true},
                 pc{"/v1/swapped?tag=rush", "application/json", R"({"sku":"bk-9","quantity":5})", "rush:bk-9:5", ruvia::http_status::ok, true},
                 pc{"/v2/orders", "application/json", R"({"sku":"item-42","quantity":7})", "v2:item-42:7", ruvia::http_status::ok, true},
                 pc{"/auto-order", "application/json", R"({"sku":"auto-1","quantity":9})", "auto-1:9", ruvia::http_status::ok, true},
                 pc{"/auto-order", "text/plain", R"({"sku":"auto-1","quantity":9})", "", ruvia::http_status::unsupported_media_type, false},
                 pc{"/v1/orders", "application/json", R"({"sku":"x","quantity":1})", "validation_failed", ruvia::http_status::bad_request, false},
                 pc{"/v2/orders", "text/plain", R"({"sku":"item-42","quantity":7})", "", ruvia::http_status::unsupported_media_type, false},
             }) {
            auto r = ruvia::http_client_test::unwrap_client(co_await client.executor().post(tc.p_).set_header("Content-Type", tc.ct_).body(tc.body_).send());
            const auto text = co_await request_stream_test::read_response_text(r);
            EXPECT_TRUE(r.status() == tc.st_ && (tc.exact_ ? text == tc.exp_ : (tc.exp_.empty() || text.find(tc.exp_) != std::string::npos))) << tc.p_;
        }
    });
}
}  // namespace route_group_contract_test

TEST(Ruvia, public_router_dispatches_parameters_bodies_streams_methods_middleware_and_client_aliases) {
    request_stream_test::run_io_loop<&public_router_test::run_dispatch_and_client_aliases>();
}
TEST(Ruvia, public_router_uses_live_predicates_for_sibling_paths_groups_and_method_probes) {
    request_stream_test::run_io_loop<&public_router_test::run_live_route_predicates>();
}
TEST(Ruvia, public_router_freeze_rejects_ambiguity_and_rolls_back_lifetimes) {
    request_stream_test::run_io_loop<&public_router_test::run_freeze_ambiguity_and_rollback>();
}
TEST(Ruvia, public_router_retains_cold_dispatch_after_facade_destruction_and_joins_cancellation) {
    request_stream_test::run_io_loop<&public_router_test::run_cold_dispatch_cancellation>();
}
TEST(Ruvia, public_router_deferred_subrequest_keeps_its_routes_and_worker_state) {
    request_stream_test::run_io_loop<&public_router_test::run_deferred_subrequest>();
}
TEST(Ruvia, public_router_applies_host_representation_policies_rate_limit_and_406_recovery) {
    request_stream_test::run_io_loop<&public_router_test::run_representation_policy_and_rate_limit>();
}
TEST(Ruvia, public_router_routes_websocket_and_connect_upgrades_over_http1_and_http2) {
    request_stream_test::run_with_prep<&public_router_test::run_upgrades>();
}
TEST(Ruvia, public_router_buffered_body_reads_honour_their_operation) {
    request_stream_test::run_with_prep<&public_router_test::run_buffered_body_operations>();
}
TEST(Ruvia, route_group_binds_group_level_models_for_callback_and_named_groups) {
    request_stream_test::run_io_loop<&route_group_contract_test::run_group_level_models>();
}
TEST(Ruvia, router_connect_protocol_validation_and_body_quota_accounting) {
    request_stream_test::run_io_loop<&public_router_test::run_connect_protocol_validation_and_body_quota_accounting>();
}
TEST(Ruvia, router_rejections_and_ignored_upgrade_match_application_semantics) {
    request_stream_test::run_io_loop<&public_router_test::run_rejections_and_ignored_upgrade>();
}

TEST(Ruvia, standalone_router_mounts_routes_and_test_app_exposes_worker_loop) {
    using namespace standalone_router_test;
    ruvia::test::standalone_server_runner server([](ruvia::router& router) {
        class backend_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/backend", &backend_controller::backend);
                r.get<ruvia::query_model<patch_item_input>>("/typed", &backend_controller::typed);
            }

        private:
            ruvia::task<ruvia::http_response> backend(ruvia::buffered_context&) {
                co_return ruvia::response::text("from-standalone-router");
            }
            ruvia::task<ruvia::http_response> typed(ruvia::buffered_context&, const patch_item_input& in) {
                co_return ruvia::response::text(in.get<"title">());
            }
        };
        router.controller<public_surface_controller>().controller<backend_controller>();
    });
    ruvia::test_app app;
    EXPECT_TRUE(app.worker().valid());
    const std::string base_url = "http://127.0.0.1:" + std::to_string(server.endpoint().port());
    ruvia::http_client up(app.worker(), {.alias_ = "upstream", .base_url_ = base_url, .tls_ = {.mode_ = ruvia::http_client_tls_mode::disabled}});
    app.controller<public_surface_controller>().install(ruvia::bind_client(up, "upstream"));
    const auto ping = app.dispatch(ruvia::test_request::get("/public-api-surface/ping"));
    const auto proxy = app.dispatch(ruvia::test_request::get("/public-api-surface/proxy"));
    EXPECT_TRUE(ping.status() == ruvia::http_status::ok && ping.body() == "standalone-pong" && proxy.status() == ruvia::http_status::ok && proxy.body() == "from-standalone-router");
    auto sub = app.worker().submit(check_controller_on_router(&up)).take_value();
    while (!sub.ready()) {
        (void)app.dispatch(ruvia::test_request::get("/public-api-surface/ping"));
    }
    EXPECT_EQ(std::move(sub).take_value(), "standalone-pong");
}

TEST(Ruvia, router_on_error_maps_blocking_and_inbound_buffer_exceptions_to_503) {
    ruvia::test_app app;
    app.controller<standalone_router_test::error_503_controller>().on_error([](ruvia::context& c, ruvia::http_error_view) -> ruvia::task<ruvia::http_response> {
        if (c.request().path() == "/err503/blocking") {
            ruvia::stop_source stopped;
            stopped.request_stop();
            (co_await c.run_blocking([] {}, {.stop_token_ = stopped.token()})).take_value();
        }
        throw ruvia::inbound_buffer_limit_error();
        co_return ruvia::http_response{};
    });
    for (const auto [path, code] : std::array<std::pair<std::string_view, std::string_view>, 2>{{{"/err503/blocking", "blocking_pool_unavailable"}, {"/err503/buffer", "inbound_buffer_limit"}}}) {
        const auto r = app.dispatch(ruvia::test_request::get(path));
        EXPECT_TRUE(r.status() == ruvia::http_status::service_unavailable && r.body().find(code) != std::string_view::npos && r.body().find("error_handler_failed") == std::string_view::npos);
    }
}

namespace controller_lifecycle_test {
std::atomic<int> g_constructed{0};
std::atomic<int> g_destroyed{0};
std::atomic<int> g_destroy_thread_mismatches{0};

class tracked_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto g1 = r.group("/g1");
        g1.get("/a", &tracked_controller::ping_a);
        auto g2 = r.group("/g2");
        g2.get("/b", &tracked_controller::ping_b);
        r.on({ruvia::http_known_method::get, ruvia::http_known_method::post}, "/module", &tracked_controller::ping_b);
    }

private:
    struct instance_lifetime final {
        instance_lifetime() :
            owner_thread_(std::this_thread::get_id()) {
            g_constructed.fetch_add(1, std::memory_order_relaxed);
        }
        ~instance_lifetime() {
            if (std::this_thread::get_id() != owner_thread_) {
                g_destroy_thread_mismatches.fetch_add(1, std::memory_order_relaxed);
            }
            g_destroyed.fetch_add(1, std::memory_order_relaxed);
        }
        std::thread::id owner_thread_;
    } lifetime_;

    ruvia::task<ruvia::http_response> ping_a(ruvia::buffered_context&) {
        ++hits_;
        co_return ruvia::response::text(std::to_string(reinterpret_cast<std::uintptr_t>(this)) + ":" + std::to_string(hits_));
    }
    ruvia::task<ruvia::http_response> ping_b(ruvia::buffered_context&) {
        ++hits_;
        co_return ruvia::response::text(std::to_string(reinterpret_cast<std::uintptr_t>(this)) + ":" + std::to_string(hits_));
    }
    int hits_{0};
};
}  // namespace controller_lifecycle_test

TEST(Ruvia, controller_instances_are_shared_within_host_worker_and_isolated_across_hosts_and_workers) {
    using namespace controller_lifecycle_test;
    g_constructed.store(0);
    g_destroyed.store(0);
    g_destroy_thread_mismatches.store(0);

    {
        ruvia::test_app host_a;
        ruvia::test_app host_b;
        host_a.controller<tracked_controller>();
        host_b.controller<tracked_controller>();
        const auto a1 = host_a.dispatch(ruvia::test_request::get("/g1/a"));
        const auto a2 = host_a.dispatch(ruvia::test_request::get("/g2/b"));
        const auto a3 = host_a.dispatch(ruvia::test_request::post("/module"));
        const auto a4 = host_a.dispatch(ruvia::test_request::get("/module"));
        const auto b1 = host_b.dispatch(ruvia::test_request::get("/g1/a"));
        const auto parse_addr = [](std::string_view s) {
            return s.substr(0, s.find(':'));
        };
        const auto parse_hits = [](std::string_view s) {
            return s.substr(s.find(':') + 1);
        };
        EXPECT_EQ(a1.status(), ruvia::http_status::ok);
        EXPECT_EQ(a2.status(), ruvia::http_status::ok);
        EXPECT_EQ(b1.status(), ruvia::http_status::ok);
        EXPECT_EQ(parse_addr(a1.body()), parse_addr(a2.body()));
        EXPECT_EQ(parse_hits(a1.body()), "1");
        EXPECT_EQ(parse_hits(a2.body()), "2");
        EXPECT_EQ(parse_hits(a3.body()), "3");
        EXPECT_EQ(parse_hits(a4.body()), "4");
        EXPECT_NE(parse_addr(a1.body()), parse_addr(b1.body()));
        EXPECT_EQ(parse_hits(b1.body()), "1");
        EXPECT_EQ(g_constructed.load(), 2);
    }
    EXPECT_EQ(g_destroyed.load(), 2);
    EXPECT_EQ(g_destroy_thread_mismatches.load(), 0);

    // A later middleware factory can fail after the controller is live.
    // The failure must unwind on the worker before dispatch() returns.
    {
        ruvia::test_app failing;
        const auto lifetime = std::make_shared<public_router_test::lifetime>();
        lifetime->fail_ = true;
        failing.controller<tracked_controller>().use<public_router_test::counted_middleware>(lifetime);
        EXPECT_THROW((void)failing.dispatch(ruvia::test_request::get("/g1/a")), std::runtime_error);
        EXPECT_EQ(g_constructed.load(), 3);
        EXPECT_EQ(g_destroyed.load(), 3);
        EXPECT_EQ(g_destroy_thread_mismatches.load(), 0);
    }

    // Multi-worker http_server_group instantiates one controller per worker thread and destroys on the same worker thread.
    g_constructed.store(0);
    g_destroyed.store(0);
    g_destroy_thread_mismatches.store(0);
    {
        ruvia::worker_pool pool({.worker_count_ = 2});
        pool.start();
        asio::io_context probe_io;
        ruvia::test::tcp_port_reservation port(probe_io);
        const auto loop0 = pool.worker(0);
        std::array loops{loop0, pool.worker(1)};
        ruvia::http_server_group group(loops);
        group.controller<tracked_controller>();
        group.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port()}});
        loop0.submit(group.start(loop0)).take_value().take_value();
        const auto raw = ruvia::test::exchange(probe_io, port.endpoint(), "GET /g1/a HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        EXPECT_NE(raw.find("200 OK"), std::string::npos);
        EXPECT_EQ(g_constructed.load(), 2);
        loop0.submit(group.shutdown(loop0)).take_value().take_value();
        pool.request_stop();
        pool.join();
    }
    EXPECT_EQ(g_destroyed.load(), 2);
    EXPECT_EQ(g_destroy_thread_mismatches.load(), 0);

    // An explicit request-stream service never falls back to configured routes,
    // while standalone http_server supports combining routes + request_stream listeners.
    ruvia::test::run_on_loop([](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        asio::io_context probe_io;
        ruvia::test::tcp_port_reservation routes_port(probe_io), stream_port(probe_io);
        ruvia::http_server bad_server(loop);
        bad_server.controller<tracked_controller>().append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = stream_port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
        EXPECT_THROW(co_await bad_server.start(), std::invalid_argument);

        ruvia::http_server server(loop, {.request_stream_ = [](ruvia::request_stream& s) -> ruvia::task<void> {
            s.response().set(ruvia::response::text("raw-stream:" + std::string(s.request().path())));
            co_return;
        }});
        server.controller<tracked_controller>();
        server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = routes_port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::routes}});
        server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = stream_port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
        co_await server.start();
        const std::string routes_origin = "http://127.0.0.1:" + std::to_string(routes_port.endpoint().port());
        const std::string stream_origin = "http://127.0.0.1:" + std::to_string(stream_port.endpoint().port());
        ruvia::http_client routes_client(loop, ruvia::http_client_config{.base_url_ = routes_origin, .versions_ = {.http2_ = false}});
        ruvia::http_client stream_client(loop, ruvia::http_client_config{.base_url_ = stream_origin, .versions_ = {.http2_ = false}});
        auto r1 = ruvia::http_client_test::unwrap_client(co_await routes_client.executor().get("/g1/a").send());
        auto r2 = ruvia::http_client_test::unwrap_client(co_await routes_client.executor().get("/g2/b").send());
        auto r3 = ruvia::http_client_test::unwrap_client(co_await stream_client.executor().get("/ping").send());
        const auto b1 = co_await request_stream_test::read_response_text(r1);
        const auto b2 = co_await request_stream_test::read_response_text(r2);
        const auto b3 = co_await request_stream_test::read_response_text(r3);
        EXPECT_EQ(r1.status(), ruvia::http_status::ok);
        EXPECT_EQ(r2.status(), ruvia::http_status::ok);
        EXPECT_EQ(r3.status(), ruvia::http_status::ok);
        EXPECT_EQ(b1.substr(0, b1.find(':')), b2.substr(0, b2.find(':')));
        EXPECT_EQ(b2.substr(b2.find(':') + 1), "2");
        EXPECT_EQ(b3, "raw-stream:/ping");
        co_await routes_client.shutdown();
        co_await stream_client.shutdown();
        co_await server.shutdown();
    });
}
