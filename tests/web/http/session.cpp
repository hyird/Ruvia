#include "ruvia/session.h"

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <asio/read_until.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/middleware.h"
#include "ruvia/routes.h"
#include "ruvia/security_middleware.h"
#include "ruvia/streaming.h"
#include "ruvia/test_app.h"
#include "ruvia/websocket.h"

namespace {

template <typename t>
concept session_allows_rvalue_payload = requires(t s) { std::move(s).payload(); };
template <typename t>
concept session_allows_lvalue_set_raw_owned = requires(t& s, std::string p) { s.set_raw_payload(std::move(p)); };
template <typename t>
concept session_allows_lvalue_set_entry_owned = requires(t& s, std::string v) { s.set("k", std::move(v)); };
template <typename p>
concept session_allows_rvalue_attributes = requires(p policy) { std::move(policy).cookie_attributes(ruvia::http_scheme::https); } ||
    requires(p policy) { std::move(policy).deletion_cookie_attributes(ruvia::http_scheme::https); };
template <typename p>
concept run_session_accepts_store_policy = requires(p&& pol, ruvia::session_store& st, ruvia::context& c, ruvia::next& n) { ruvia::run_session(std::forward<p>(pol), st, c, n); };
template <typename p>
concept run_session_accepts_resolver_policy = requires(p&& pol, ruvia::session_store_resolver res, ruvia::context& c, ruvia::next& n) { ruvia::run_session(std::forward<p>(pol), std::move(res), c, n); };

static_assert(!session_allows_rvalue_payload<ruvia::request_session> && session_allows_lvalue_set_raw_owned<ruvia::request_session> && session_allows_lvalue_set_entry_owned<ruvia::request_session>);
static_assert(!session_allows_rvalue_attributes<ruvia::session_cookie_policy>);
static_assert(run_session_accepts_store_policy<const ruvia::session_cookie_policy&> && run_session_accepts_store_policy<ruvia::session_cookie_policy> && std::is_copy_constructible_v<ruvia::session_middleware> && std::is_nothrow_move_constructible_v<ruvia::session_middleware>);
static_assert(run_session_accepts_resolver_policy<const ruvia::session_cookie_policy&> && run_session_accepts_resolver_policy<ruvia::session_cookie_policy>);

}  // namespace

namespace memory_session_test {

struct forward_csrf final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::csrf_middleware* mw_;
    explicit forward_csrf(ruvia::csrf_middleware* m) noexcept :
        mw_(m) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& n) {
        co_await mw_->invoke(c, n);
    }
};

struct csrf_accepted final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) {
        c.response().set(ruvia::response::text("accepted"));
        co_return;
    }
};

class memory_session_store final : public ruvia::session_store {
public:
    ruvia::task<std::optional<std::string>> load(std::string id, ruvia::operation_options) override {
        ++load_count_;
        const auto it = entries_.find(id);
        co_return it == entries_.end() ? std::nullopt : std::optional{it->second};
    }
    ruvia::task<bool> save(std::string id, std::string payload, std::chrono::seconds ttl, ruvia::operation_options) override {
        ++save_count_;
        last_ttl_ = ttl;
        co_return entries_.emplace(std::move(id), std::move(payload)).second;
    }
    ruvia::task<bool> update(std::string id, std::string payload, std::chrono::seconds ttl, ruvia::operation_options) override {
        ++update_count_;
        last_ttl_ = ttl;
        const auto it = entries_.find(id);
        if (it == entries_.end()) {
            co_return false;
        }
        it->second = std::move(payload);
        co_return true;
    }
    ruvia::task<bool> rotate(std::string old_id, std::string new_id, std::string payload, std::chrono::seconds ttl, ruvia::operation_options) override {
        ++rotate_count_;
        last_ttl_ = ttl;
        const auto it = entries_.find(old_id);
        if (it == entries_.end() || entries_.contains(new_id)) {
            co_return false;
        }
        entries_.erase(it);
        entries_.emplace(std::move(new_id), std::move(payload));
        co_return true;
    }
    ruvia::task<bool> destroy(std::string id, ruvia::operation_options) override {
        ++destroy_count_;
        co_return entries_.erase(id) > 0;
    }
    std::map<std::string, std::string> entries_{};
    std::chrono::seconds last_ttl_{0};
    std::size_t load_count_{0}, save_count_{0}, update_count_{0}, rotate_count_{0}, destroy_count_{0};
};

struct wire_session final {
    const ruvia::session_cookie_policy policy_{};
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        memory_session_store store;
        store.entries_.emplace(std::string(c.request().cookie("sid").value()), "active");
        auto* const cur = &store;
        const auto binding = c.state().bind(cur);
        co_await ruvia::run_session(policy_, store, c, next);
    }
};

struct revoke_loaded_session final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        ruvia::session(c).regenerate();
        c.state().get<memory_session_store*>()->entries_.clear();
        co_await next();
    }
};

class session_commit_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/mem-session/stream", &session_commit_controller::stream, wire_session{}, revoke_loaded_session{});
        r.websocket("/mem-session/websocket", &session_commit_controller::websocket, wire_session{}, revoke_loaded_session{});
    }

private:
    ruvia::task<void> stream(ruvia::stream_context& c) {
        if (auto w = co_await c.response().stream_text().commit()) {
            co_await w->write("stream opened");
        }
    }
    ruvia::task<void> websocket(ruvia::upgraded_context&, ruvia::websocket& s) {
        s.abort();
        co_return;
    }
};

class memory_session_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto group = r.group("/mem-session");
        group.get("/read", &memory_session_controller::read);
        group.post("/write", &memory_session_controller::write);
        group.post("/promote", &memory_session_controller::promote);
        group.post("/remove-entry", &memory_session_controller::remove_entry);
        group.post("/rotate", &memory_session_controller::rotate);
        group.post("/stale", &memory_session_controller::stale);
        group.post("/clear", &memory_session_controller::clear);
    }

private:
    ruvia::task<ruvia::http_response> read(ruvia::buffered_context& c) {
        const auto& s = ruvia::session(c);
        co_return ruvia::response::text(s.empty() ? "empty" : s.payload());
    }
    ruvia::task<ruvia::http_response> write(ruvia::buffered_context& c) {
        auto& s = ruvia::session(c);
        s.set_raw_payload(co_await c.body().read_text());
        EXPECT_TRUE(ruvia::session_cookie_policy::is_valid_id(s.id()));
        co_return ruvia::response::text("written");
    }
    ruvia::task<ruvia::http_response> promote(ruvia::buffered_context& c) {
        auto& s = ruvia::session(c);
        s.set_raw_payload(s.get("payload").value());
        co_return ruvia::response::text("promoted");
    }
    ruvia::task<ruvia::http_response> remove_entry(ruvia::buffered_context& c) {
        auto& s = ruvia::session(c);
        (void)s.size();
        if (s.remove("entry") && s.size() == 0) {
            EXPECT_TRUE(s.empty());
        }
        co_return ruvia::response::text(s.empty() ? "empty" : s.payload());
    }
    ruvia::task<ruvia::http_response> rotate(ruvia::buffered_context& c) {
        ruvia::session(c).regenerate();
        co_return ruvia::response::text("rotated");
    }
    ruvia::task<ruvia::http_response> stale(ruvia::buffered_context& c) {
        c.worker_state<std::shared_ptr<memory_session_store>>()->entries_.clear();
        ruvia::session(c).regenerate();
        co_return ruvia::response::text("stale");
    }
    ruvia::task<ruvia::http_response> clear(ruvia::buffered_context& c) {
        ruvia::session(c).clear();
        co_return ruvia::response::text("cleared");
    }
};

std::optional<std::string> set_cookie_header(const ruvia::dispatch_response& r, std::string_view name) {
    const std::string pfx = std::string(name) + "=";
    for (const auto& h : r.headers()) {
        if (h.name() == "Set-Cookie" && h.value().starts_with(pfx)) {
            return std::string(h.value());
        }
    }
    return std::nullopt;
}

std::optional<std::string> set_cookie_val(const ruvia::dispatch_response& r, std::string_view name) {
    const auto hdr = set_cookie_header(r, name);
    if (!hdr) {
        return std::nullopt;
    }
    const auto rest = std::string_view(*hdr).substr(name.size() + 1);
    const auto semi = rest.find(';');
    return std::string(semi == std::string_view::npos ? rest : rest.substr(0, semi));
}

template <typename cb_t>
ruvia::dispatch_response with_loaded_session(std::shared_ptr<memory_session_store> store, std::string_view id, cb_t& cb) {
    ruvia::test_app app;
    app.controller<memory_session_controller>().use<ruvia::session_middleware>(std::move(store), ruvia::session_config{}).use<ruvia::test::context_callback<cb_t>>(&cb);
    return app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("sid", id));
}

TEST(Ruvia, csrf_rejects_repeated_token_cookie_or_header) {
    const auto dispatch = [](ruvia::csrf_middleware& csrf, const ruvia::test_request& req) {
        ruvia::test_app app;
        app.use<forward_csrf>(&csrf).use<csrf_accepted>();
        return app.dispatch(req);
    };
    ruvia::csrf_middleware csrf({.secret_ = ruvia::csrf_config::generate_secret()});
    const auto issued = dispatch(csrf, ruvia::test_request::get("/"));
    const auto tok = set_cookie_val(issued, "XSRF-TOKEN");
    ASSERT_TRUE(issued.status() == ruvia::http_status::ok && tok && !tok->empty());

    EXPECT_EQ(dispatch(csrf, ruvia::test_request::post("/").cookie("XSRF-TOKEN", *tok).set_header("X-XSRF-TOKEN", *tok)).status(), ruvia::http_status::ok);
    EXPECT_EQ(dispatch(csrf, ruvia::test_request::post("/").cookie("XSRF-TOKEN", *tok).cookie("XSRF-TOKEN", *tok).set_header("X-XSRF-TOKEN", *tok)).status(), ruvia::http_status::forbidden);
    EXPECT_EQ(dispatch(csrf, ruvia::test_request::post("/").append_header("Cookie", "XSRF-TOKEN=" + *tok).cookie("XSRF-TOKEN", *tok).set_header("X-XSRF-TOKEN", *tok)).status(), ruvia::http_status::forbidden);
    EXPECT_EQ(dispatch(csrf, ruvia::test_request::post("/").cookie("XSRF-TOKEN", *tok).append_header("X-XSRF-TOKEN", *tok).append_header("X-XSRF-TOKEN", *tok)).status(), ruvia::http_status::forbidden);
}

TEST(Ruvia, session_cookie_policy_move_transfers_the_attribute_snapshot) {
    ruvia::session_cookie_policy source({.cookie_name_ = "app", .path_ = "/account", .domain_ = "example.com"});
    const auto policy = std::move(source);
    const auto attrs = policy.cookie_attributes(ruvia::http_scheme::https);
    EXPECT_EQ(attrs.path_.view(), "/account");
    EXPECT_EQ(attrs.domain_.view(), "example.com");
    EXPECT_EQ(policy.cookie_name(), "app");
    EXPECT_TRUE(source.cookie_name().empty());
    EXPECT_EQ(source.ttl(), std::chrono::seconds::zero());
    const std::string id(48, 'a');
    EXPECT_THROW((void)source.verify_cookie_id(id), std::invalid_argument);
    EXPECT_THROW((void)source.format_cookie_value(id), std::invalid_argument);
    EXPECT_THROW((void)source.cookie_attributes(ruvia::http_scheme::http), std::invalid_argument);
    EXPECT_THROW((void)source.deletion_cookie_attributes(ruvia::http_scheme::http), std::invalid_argument);
}

TEST(Ruvia, run_session_rejects_empty_policy_before_returning_a_cold_task) {
    struct middleware final {
        ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
            memory_session_store store;
            ruvia::session_cookie_policy policy;
            auto pending = ruvia::run_session(std::move(policy), store, c, next);
            EXPECT_THROW((void)ruvia::run_session(policy, store, c, next), std::invalid_argument);
            co_await std::move(pending);
        }
    };
    ruvia::test_app app;
    app.controller<memory_session_controller>().use(middleware{});
    const auto response = app.dispatch(ruvia::test_request::get("/mem-session/read"));
    EXPECT_EQ(response.body(), "empty");
}

TEST(Ruvia, session_middleware_lifecycle_csrf_buffered_conflict_and_factory) {
    auto store = std::make_shared<memory_session_store>();
    const ruvia::session_config cfg{.cookie_name_ = "mem_sid", .ttl_ = std::chrono::seconds(600), .secret_ = "0123456789abcdef0123456789abcdef"};
    ruvia::test_app app;
    app.controller<memory_session_controller>().bind_worker_state(store).use(ruvia::session_middleware(store, cfg)).use(ruvia::csrf_middleware({.secret_ = ruvia::csrf_config::generate_secret()}));

    // Initial GET + CSRF rejection + signed session creation + read + tampered cookie bypasses store.
    const auto init = app.dispatch(ruvia::test_request::get("/mem-session/read"));
    const auto csrf = set_cookie_val(init, "XSRF-TOKEN");
    ASSERT_TRUE(init.status() == ruvia::http_status::ok && init.body() == "empty" && !set_cookie_val(init, "mem_sid") && csrf && !csrf->empty() && store->save_count_ == 0U);
    EXPECT_EQ(app.dispatch(ruvia::test_request::post("/mem-session/write").body("alice", "text/plain")).status(), ruvia::http_status::forbidden);
    EXPECT_TRUE(store->entries_.empty());

    const auto authed = [&](std::string_view path, std::string_view sid = {}, std::string_view body = {}) {
        auto r = ruvia::test_request::post(path).cookie("XSRF-TOKEN", *csrf).set_header("X-XSRF-TOKEN", *csrf);
        if (!sid.empty()) {
            r.cookie("mem_sid", sid);
        }
        if (!body.empty()) {
            r.body(body, "text/plain");
        }
        return app.dispatch(r);
    };
    const auto created = authed("/mem-session/write", {}, "alice");
    const auto ck1 = set_cookie_val(created, "mem_sid");
    ASSERT_TRUE(created.status() == ruvia::http_status::ok && ck1 && store->save_count_ == 1U && store->last_ttl_ == std::chrono::seconds(600));
    const auto r1 = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *ck1));
    EXPECT_TRUE(r1.body() == "alice" && !set_cookie_val(r1, "mem_sid"));

    std::string tampered = *ck1;
    tampered.back() = tampered.back() == 'a' ? 'b' : 'a';
    const auto loads0 = store->load_count_;
    const auto rt = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", tampered));
    EXPECT_TRUE(rt.body() == "empty" && store->load_count_ == loads0);

    // In-place update on write (preserves session ID across concurrent requests), explicit regenerate rotates, 409 conflict on stale rotate, clear/expire.
    const auto ck2 = set_cookie_val(authed("/mem-session/write", *ck1, "alice-admin"), "mem_sid");
    ASSERT_TRUE(ck2 && *ck2 == *ck1 && store->update_count_ == 1U && store->rotate_count_ == 0U);
    const auto r2 = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *ck1));
    EXPECT_EQ(r2.body(), "alice-admin");

    const auto ck3 = set_cookie_val(authed("/mem-session/rotate", *ck2), "mem_sid");
    ASSERT_TRUE(ck3 && *ck3 != *ck2 && store->rotate_count_ == 1U);
    const auto stale_r1 = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *ck1));
    const auto r3 = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *ck3));
    EXPECT_TRUE(stale_r1.body() == "empty" && r3.body() == "alice-admin");

    const auto conflict = authed("/mem-session/stale", *ck3);
    EXPECT_TRUE(conflict.status() == ruvia::http_status::conflict && !set_cookie_val(conflict, "mem_sid"));

    const auto ck4 = set_cookie_val(authed("/mem-session/write", {}, "ephemeral"), "mem_sid");
    ASSERT_TRUE(ck4.has_value());
    const auto cleared = authed("/mem-session/clear", *ck4);
    const auto exp_hdr = set_cookie_header(cleared, "mem_sid");
    EXPECT_TRUE(cleared.body() == "cleared" && store->destroy_count_ == 1U && store->entries_.empty() && exp_hdr && exp_hdr->starts_with("mem_sid=;") && exp_hdr->find("Expires=Thu, 01 Jan 1970 00:00:00 GMT") != std::string::npos);
    const auto r4 = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *ck4));
    EXPECT_EQ(r4.body(), "empty");

    // Buffered conflict routes through on_error with c.exception() == nullptr.
    {
        auto s2 = std::make_shared<memory_session_store>();
        const auto id = ruvia::session_cookie_policy::generate_id();
        s2->entries_.emplace(id, "active");
        ruvia::test_app a2;
        a2.controller<memory_session_controller>().bind_worker_state(s2).use<ruvia::session_middleware>(s2, ruvia::session_config{}).on_error([](ruvia::context& c, ruvia::http_error_view e) -> ruvia::task<ruvia::http_response> {
            co_return ruvia::response::text(c.exception() ? std::string_view("unexpected") : e.code(), {.status_ = e.status()});
        });
        const auto r = a2.dispatch(ruvia::test_request::post("/mem-session/stale").cookie("sid", id));
        EXPECT_TRUE(r.status() == ruvia::http_status::conflict && r.body() == "session_conflict" && !r.header("Set-Cookie").has_value());
    }

    // Store & resolver validation.
    EXPECT_THROW((void)ruvia::session_middleware(std::shared_ptr<ruvia::session_store>{}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::session_middleware(ruvia::session_store_resolver{}), std::invalid_argument);
    {
        auto s3 = std::make_shared<memory_session_store>();
        std::size_t calls = 0;
        ruvia::test_app a3;
        a3.controller<memory_session_controller>().use(ruvia::session_middleware(ruvia::session_store_resolver([s3, &calls](ruvia::context&) -> std::shared_ptr<ruvia::session_store> {
            ++calls;
            return s3;
        }),
            ruvia::session_config{.cookie_name_ = "factory_sid"}));
        const auto w = a3.dispatch(ruvia::test_request::post("/mem-session/write").body("from-factory", "text/plain"));
        const auto sid = set_cookie_val(w, "factory_sid");
        ASSERT_TRUE(w.status() == ruvia::http_status::ok && calls == 1U && sid);
        const auto rf = a3.dispatch(ruvia::test_request::get("/mem-session/read").cookie("factory_sid", *sid));
        EXPECT_EQ(rf.body(), "from-factory");
    }
}

TEST(Ruvia, session_rotation_conflict_blocks_stream_head_and_websocket_handshake) {
    asio::io_context io;
    ruvia::test::standalone_server_runner server([](ruvia::router& router) {
        router.controller<session_commit_controller>();
    });
    const auto stream_wire = ruvia::test::exchange(io, server.endpoint(), "GET /mem-session/stream HTTP/1.1\r\nHost: localhost\r\nCookie: sid=" + ruvia::session_cookie_policy::generate_id() + "\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(stream_wire.starts_with("HTTP/1.1 409 ") && stream_wire.find("session_conflict") != std::string::npos && stream_wire.find("stream opened") == std::string::npos && stream_wire.find("Set-Cookie:") == std::string::npos);

    {
        asio::ip::tcp::socket sock(io);
        sock.connect(server.endpoint());
        asio::write(sock, asio::buffer("GET /mem-session/websocket HTTP/1.1\r\nHost: localhost\r\nCookie: sid=" + ruvia::session_cookie_policy::generate_id() + "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"));
        std::string head;
        asio::read_until(sock, asio::dynamic_buffer(head), "\r\n\r\n");
        EXPECT_TRUE(head.starts_with("HTTP/1.1 409 ") && head.find("Sec-WebSocket-Accept:") == std::string::npos && head.find("Set-Cookie:") == std::string::npos);
    }
    server.finish();
}

TEST(Ruvia, session_dictionary_semantics_and_startup_config_validation) {
    // 1. Raw payload borrow from parsed entry, dictionary edits + single rotation after clear, same-value write rotates, duplicate decoded keys fail-closed.
    {
        const auto store = std::make_shared<memory_session_store>();
        const auto id = ruvia::session_cookie_policy::generate_id();
        const std::string pay(256, 's');
        store->entries_.emplace(id, "{\"payload\":\"" + pay + "\"}");
        ruvia::test_app app;
        app.controller<memory_session_controller>().use<ruvia::session_middleware>(store, ruvia::session_config{});
        const auto rot = set_cookie_val(app.dispatch(ruvia::test_request::post("/mem-session/promote").cookie("sid", id)), "sid");
        ASSERT_TRUE(rot.has_value());
        const auto fetched = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("sid", *rot));
        EXPECT_EQ(fetched.body(), pay);
    }
    {
        const auto store = std::make_shared<memory_session_store>();
        const auto id = ruvia::session_cookie_policy::generate_id();
        store->entries_.emplace(id, R"({"z":"literal","\u0062":"one\ntwo","a":"old"})");
        auto edit = [&id](ruvia::context& c) -> ruvia::task<void> {
            auto& s = ruvia::session(c);
            EXPECT_EQ(s.get("b"), "one\ntwo");
            s.set("a", s.get("z").value());
            const std::string first(s.payload());
            s.set("c", s.get("b").value());
            EXPECT_TRUE(s.remove("a") && s.get("z") == "literal");
            s.set_raw_payload(s.payload());
            EXPECT_TRUE(s.get("c") == "one\ntwo" && !s.contains("a"));
            s.set_raw_payload(first);
            EXPECT_TRUE(s.get("a") == "literal" && !s.contains("c"));
            s.clear();
            EXPECT_TRUE(s.id().empty());
            std::string val = "key and a transferred value longer than inline storage";
            const auto key = std::string_view(val).substr(0, 3);
            s.set(key, std::move(val));
            EXPECT_TRUE(ruvia::session_cookie_policy::is_valid_id(s.id()) && s.id() != id);
            const std::string after_clear_id(s.id());
            s.regenerate();
            EXPECT_TRUE(ruvia::session_cookie_policy::is_valid_id(s.id()) && s.id() != id && s.id() != after_clear_id);
            c.response().set(ruvia::response::text("edited"));
            co_return;
        };
        const auto resp = with_loaded_session(store, id, edit);
        const auto rot = set_cookie_val(resp, "sid");
        ASSERT_TRUE(resp.body() == "edited" && rot && *rot != id);
        EXPECT_TRUE(!store->entries_.contains(id) && store->rotate_count_ == 1U && store->entries_.at(*rot) == R"({"key":"key and a transferred value longer than inline storage"})");
    }
    {
        const auto store = std::make_shared<memory_session_store>();
        const auto id = ruvia::session_cookie_policy::generate_id();
        store->entries_.emplace(id, R"({"user":"alice"})");
        auto rw = [&id](ruvia::context& c) -> ruvia::task<void> {
            auto& s = ruvia::session(c);
            s.set("user", s.get("user").value());
            EXPECT_EQ(s.id(), id);
            c.response().set(ruvia::response::text("ok"));
            co_return;
        };
        const auto refreshed = set_cookie_val(with_loaded_session(store, id, rw), "sid");
        ASSERT_TRUE(refreshed && *refreshed == id && store->update_count_ == 1U && store->entries_.at(id) == R"({"user":"alice"})");
    }
    {
        const auto store = std::make_shared<memory_session_store>();
        const auto id = ruvia::session_cookie_policy::generate_id();
        constexpr std::string_view inv = R"({"z":"first","a":"other","\u007a":"second"})";
        store->entries_.emplace(id, inv);
        auto insp = [](ruvia::context& c) -> ruvia::task<void> {
            auto& s = ruvia::session(c);
            EXPECT_THROW((void)s.get("a"), std::logic_error);
            EXPECT_THROW(s.set("new", "v"), std::logic_error);
            c.response().set(ruvia::response::text(s.payload()));
            co_return;
        };
        const auto r = with_loaded_session(store, id, insp);
        EXPECT_TRUE(r.body() == inv && !r.header("Set-Cookie") && store->entries_.at(id) == inv);
    }

    // 2. empty()/size()/remove() semantics across empty map, last entry, multiple entries, and inline set+remove.
    {
        auto store = std::make_shared<memory_session_store>();
        const auto emp_id = ruvia::session_cookie_policy::generate_id(), last_id = ruvia::session_cookie_policy::generate_id(), two_id = ruvia::session_cookie_policy::generate_id();
        store->entries_.emplace(emp_id, "{}");
        store->entries_.emplace(last_id, R"({"entry":"value"})");
        store->entries_.emplace(two_id, R"({"entry":"value","keep":"ok"})");
        ruvia::test_app app;
        app.controller<memory_session_controller>().use<ruvia::session_middleware>(store, ruvia::session_config{});
        EXPECT_EQ(app.dispatch(ruvia::test_request::post("/mem-session/remove-entry")).take_body(), "empty");
        EXPECT_EQ(app.dispatch(ruvia::test_request::post("/mem-session/remove-entry").cookie("sid", emp_id)).take_body(), "{}");
        const auto cl = app.dispatch(ruvia::test_request::post("/mem-session/remove-entry").cookie("sid", last_id));
        EXPECT_TRUE(cl.body() == "empty" && !store->entries_.contains(last_id) && set_cookie_header(cl, "sid").value_or("").starts_with("sid=;"));
        EXPECT_EQ(app.dispatch(ruvia::test_request::post("/mem-session/remove-entry").cookie("sid", two_id)).take_body(), R"({"keep":"ok"})");

        auto check_inline = [](ruvia::context& c) -> ruvia::task<void> {
            auto& s = ruvia::session(c);
            s.set("only", "one");
            EXPECT_TRUE(s.size() == 1U && !s.empty() && s.remove("only") && s.size() == 0U && s.empty() && s.payload().empty());
            c.response().set(ruvia::response::text("ok"));
            co_return;
        };
        EXPECT_EQ(with_loaded_session(store, "missing", check_inline).status(), ruvia::http_status::ok);
    }

    // 3. Startup validation: secret length (>= 32B) and secure cookie attribute invariants.
    auto store = std::make_shared<memory_session_store>();
    for (const std::size_t len : {std::size_t{1}, std::size_t{16}, ruvia::min_hmac_sha256_secret_bytes - 1}) {
        const ruvia::session_config bad{.secret_ = std::string(len, 's')};
        EXPECT_THROW((void)ruvia::session_cookie_policy(bad), std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_middleware(store, bad), std::invalid_argument);
    }
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy({.secret_ = ""}));
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy({.secret_ = std::string(ruvia::min_hmac_sha256_secret_bytes, 's')}));

    for (const std::optional<bool> ins : {std::optional<bool>{false}, std::optional<bool>{std::nullopt}}) {
        EXPECT_THROW((void)ruvia::session_cookie_policy({.cookie_name_ = "__Host-sid", .secure_ = ins}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_cookie_policy({.cookie_name_ = "__Secure-sid", .secure_ = ins}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_cookie_policy({.same_site_ = ruvia::cookie_same_site::none, .secure_ = ins}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_cookie_policy({.secure_ = ins, .partitioned_ = ruvia::cookie_attribute_policy::emit}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_middleware(store, {.same_site_ = ruvia::cookie_same_site::none, .secure_ = ins}), std::invalid_argument);
    }
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy({.cookie_name_ = "__Host-sid", .path_ = "/", .secure_ = true}));
    EXPECT_THROW((void)ruvia::session_cookie_policy({.cookie_name_ = "__Host-sid", .path_ = "/sub", .secure_ = true}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::session_cookie_policy({.cookie_name_ = "__Host-sid", .domain_ = "example.test", .secure_ = true}), std::invalid_argument);
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy({.cookie_name_ = "__Secure-sid", .secure_ = true}));
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy({.same_site_ = ruvia::cookie_same_site::none, .secure_ = true}));
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy({.secure_ = true, .partitioned_ = ruvia::cookie_attribute_policy::emit}));
}

}  // namespace memory_session_test
