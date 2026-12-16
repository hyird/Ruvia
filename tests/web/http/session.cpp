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
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
#include "ruvia/security_middleware.h"
#include "ruvia/streaming.h"
#include "ruvia/test_app.h"
#include "ruvia/websocket.h"

namespace session_tests {

class forward_csrf final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    explicit forward_csrf(ruvia::csrf_middleware* middleware_value) :
        middleware_(middleware_value) {}

    ruvia::task<void> invoke(ruvia::context& ctx, ruvia::next& next_step) {
        co_await middleware_->invoke(ctx, next_step);
    }

private:
    ruvia::csrf_middleware* middleware_;
};

class csrf_accepted final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    ruvia::task<void> invoke(ruvia::context& ctx, ruvia::next&) {
        ctx.respond(ctx.text("accepted"));
        co_return;
    }
};

}  // namespace session_tests

TEST(Ruvia, csrf_rejects_repeated_token_cookie_or_header) {
    const auto dispatch_with_csrf = [](ruvia::csrf_middleware& csrf, const ruvia::test_request& request) {
        ruvia::test_app app;
        app.use<session_tests::forward_csrf>(&csrf);
        app.use<session_tests::csrf_accepted>();
        return app.dispatch(request);
    };

    ruvia::csrf_middleware csrf;
    const auto issued = dispatch_with_csrf(csrf, ruvia::test_request::get("/"));
    ASSERT_EQ(issued.status(), ruvia::http_status::ok);
    const auto set_cookie = issued.header("Set-Cookie");
    ASSERT_TRUE(set_cookie.has_value());
    const auto eq = set_cookie->find('=');
    ASSERT_NE(eq, std::string_view::npos);
    const auto end = set_cookie->find(';', eq + 1);
    const std::string token(set_cookie->substr(eq + 1, end == std::string_view::npos ? std::string_view::npos : end - (eq + 1)));
    ASSERT_FALSE(token.empty());

    const auto run = [&](const ruvia::test_request& request) {
        return dispatch_with_csrf(csrf, request).status();
    };

    auto single = ruvia::test_request::post("/");
    single.cookie("XSRF-TOKEN", token).set_header("X-XSRF-TOKEN", token);
    EXPECT_EQ(run(single), ruvia::http_status::ok);

    // Both occurrences match the header, so only the repetition can reject.
    auto repeated_cookie = ruvia::test_request::post("/");
    repeated_cookie.cookie("XSRF-TOKEN", token).cookie("XSRF-TOKEN", token).set_header("X-XSRF-TOKEN", token);
    EXPECT_EQ(run(repeated_cookie), ruvia::http_status::forbidden);

    auto split_cookie = ruvia::test_request::post("/");
    split_cookie.append_header("Cookie", "XSRF-TOKEN=" + token).cookie("XSRF-TOKEN", token).set_header("X-XSRF-TOKEN", token);
    EXPECT_EQ(run(split_cookie), ruvia::http_status::forbidden);

    auto repeated_header = ruvia::test_request::post("/");
    repeated_header.cookie("XSRF-TOKEN", token).append_header("X-XSRF-TOKEN", token).append_header("X-XSRF-TOKEN", token);
    EXPECT_EQ(run(repeated_header), ruvia::http_status::forbidden);
}

namespace {

template <typename session_type>
concept session_allows_rvalue_payload = requires(session_type s) { std::move(s).payload(); };

template <typename session_type>
concept session_allows_lvalue_set_raw_owned = requires(session_type& s, std::string payload) { s.set_raw_payload(std::move(payload)); };

template <typename session_type>
concept session_allows_lvalue_set_entry_owned = requires(session_type& s, std::string value) { s.set("k", std::move(value)); };

template <typename policy_type>
concept run_session_accepts_store_policy = requires(policy_type&& policy, ruvia::session_store& store, ruvia::context& c, ruvia::next& n) {
    ruvia::run_session(std::forward<policy_type>(policy), store, c, n);
};

template <typename policy_type>
concept run_session_accepts_resolver_policy = requires(policy_type&& policy, ruvia::session_store_resolver resolver, ruvia::context& c, ruvia::next& n) {
    ruvia::run_session(std::forward<policy_type>(policy), std::move(resolver), c, n);
};

static_assert(!session_allows_rvalue_payload<ruvia::request_session>);
static_assert(session_allows_lvalue_set_raw_owned<ruvia::request_session>);
static_assert(session_allows_lvalue_set_entry_owned<ruvia::request_session>);
static_assert(run_session_accepts_store_policy<const ruvia::session_cookie_policy&>);
static_assert(!run_session_accepts_store_policy<ruvia::session_cookie_policy>);
static_assert(!run_session_accepts_store_policy<const ruvia::session_cookie_policy>);
static_assert(run_session_accepts_resolver_policy<const ruvia::session_cookie_policy&>);
static_assert(!run_session_accepts_resolver_policy<ruvia::session_cookie_policy>);
static_assert(!run_session_accepts_resolver_policy<const ruvia::session_cookie_policy>);

}  // namespace

namespace memory_session_test {

class memory_session_store final : public ruvia::session_store {
public:
    ruvia::task<std::optional<std::string>> load(std::string session_id, ruvia::operation_options) override {
        ++load_count_;
        const auto it = entries_.find(session_id);
        if (it == entries_.end()) {
            co_return std::nullopt;
        }
        co_return it->second;
    }

    ruvia::task<bool> save(std::string session_id, std::string payload, std::chrono::seconds ttl, ruvia::operation_options) override {
        ++save_count_;
        last_ttl_ = ttl;
        const auto [it, inserted] = entries_.emplace(std::move(session_id), std::move(payload));
        (void)it;
        co_return inserted;
    }

    ruvia::task<bool> rotate(std::string old_session_id, std::string new_session_id, std::string payload, std::chrono::seconds ttl, ruvia::operation_options) override {
        ++rotate_count_;
        last_ttl_ = ttl;
        const auto old_it = entries_.find(old_session_id);
        if (old_it == entries_.end() || entries_.contains(new_session_id)) {
            co_return false;
        }
        entries_.erase(old_it);
        entries_.emplace(std::move(new_session_id), std::move(payload));
        co_return true;
    }

    ruvia::task<bool> destroy(std::string session_id, ruvia::operation_options) override {
        ++destroy_count_;
        co_return entries_.erase(session_id) > 0;
    }

    std::map<std::string, std::string> entries_{};
    std::chrono::seconds last_ttl_{0};
    std::size_t load_count_{0};
    std::size_t save_count_{0};
    std::size_t rotate_count_{0};
    std::size_t destroy_count_{0};
};

class wire_session final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        memory_session_store store;
        store.entries_.emplace(std::string(c.request().cookie("sid").value()), "active");
        auto* const current = &store;
        const auto binding = c.state().bind(current);
        co_await ruvia::run_session(policy_, store, c, next);
    }

private:
    const ruvia::session_cookie_policy policy_{};
};

class revoke_loaded_session final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        ruvia::session(c).regenerate();
        c.state().get<memory_session_store*>()->entries_.clear();
        co_await next();
    }
};

class session_commit_routes final {
    RUVIA_ROUTES_BEGIN(session_commit_routes)
    RUVIA_GET("/mem-session/stream", stream, wire_session, revoke_loaded_session);
    RUVIA_GET_WS("/mem-session/websocket", websocket, wire_session, revoke_loaded_session);
    RUVIA_ROUTES_END

    ruvia::task<void> stream(ruvia::context& c) {
        auto& writer = c.stream_text();
        if (co_await writer.commit() == ruvia::stream_commit_result::body) {
            co_await writer.write("stream opened");
        }
    }

    ruvia::task<void> websocket(ruvia::upgraded_context&, ruvia::websocket& socket) {
        socket.abort();
        co_return;
    }
};

class memory_session_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/mem-session")
    RUVIA_ROUTES_BEGIN(memory_session_controller)
    RUVIA_GET("/read", read);
    RUVIA_POST("/write", write);
    RUVIA_POST("/promote", promote);
    RUVIA_POST("/remove-entry", remove_entry);
    RUVIA_POST("/rotate", rotate);
    RUVIA_POST("/stale", stale);
    RUVIA_POST("/clear", clear);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> read(ruvia::context& c) {
        const auto& current = ruvia::session(c);
        co_return c.text(current.empty() ? "empty" : current.payload());
    }

    ruvia::task<ruvia::http_response> write(ruvia::context& c) {
        const auto body = co_await c.read_body_text_view();
        ruvia::session(c).set_raw_payload(body);
        co_return c.text("written");
    }

    ruvia::task<ruvia::http_response> promote(ruvia::context& c) {
        auto& current = ruvia::session(c);
        current.set_raw_payload(current.get("payload").value());
        co_return c.text("promoted");
    }

    ruvia::task<ruvia::http_response> remove_entry(ruvia::context& c) {
        auto& current = ruvia::session(c);
        (void)current.size();
        const bool removed = current.remove("entry");
        if (removed && current.size() == 0) {
            EXPECT_TRUE(current.empty());
        }
        co_return c.text(current.empty() ? "empty" : current.payload());
    }

    ruvia::task<ruvia::http_response> rotate(ruvia::context& c) {
        ruvia::session(c).regenerate();
        co_return c.text("rotated");
    }

    ruvia::task<ruvia::http_response> stale(ruvia::context& c) {
        auto& store = c.worker_state<std::shared_ptr<memory_session_store>>();
        store->entries_.clear();
        ruvia::session(c).regenerate();
        co_return c.text("stale");
    }

    ruvia::task<ruvia::http_response> clear(ruvia::context& c) {
        ruvia::session(c).clear();
        co_return c.text("cleared");
    }
};

[[nodiscard]] std::optional<std::string> find_set_cookie_value(const ruvia::dispatch_response& response, std::string_view name) {
    const std::string prefix = std::string(name) + "=";
    for (const auto& header : response.headers()) {
        if (header.name() != std::string_view("Set-Cookie") || !header.value().starts_with(prefix)) {
            continue;
        }
        const auto rest = header.value().substr(prefix.size());
        const auto semicolon = rest.find(';');
        return std::string(semicolon == std::string_view::npos ? rest : rest.substr(0, semicolon));
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> find_set_cookie_header(const ruvia::dispatch_response& response, std::string_view name) {
    const std::string prefix = std::string(name) + "=";
    for (const auto& header : response.headers()) {
        if (header.name() == std::string_view("Set-Cookie") && header.value().starts_with(prefix)) {
            return std::string(header.value());
        }
    }
    return std::nullopt;
}

template <typename callback_type>
[[nodiscard]] ruvia::dispatch_response with_loaded_session(std::shared_ptr<memory_session_store> store, std::string_view id, callback_type& callback) {
    ruvia::test_app app;
    app.controllers<memory_session_controller>();
    app.use<ruvia::session_middleware>(std::move(store), ruvia::session_config{});
    app.use<ruvia::test::context_callback<callback_type>>(&callback);
    return app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("sid", id));
}

}  // namespace memory_session_test

TEST(Ruvia, session_middleware_custom_memory_store_lifecycle_and_csrf) {
    auto store = std::make_shared<memory_session_test::memory_session_store>();
    const ruvia::session_config config{
        .cookie_name_ = "mem_sid",
        .ttl_ = std::chrono::seconds(600),
        .secret_ = "0123456789abcdef0123456789abcdef",
    };

    ruvia::test_app app;
    app.controllers<memory_session_test::memory_session_controller>();
    app.use_worker_state<std::shared_ptr<memory_session_test::memory_session_store>>([store] {
        return store;
    });
    app.use<ruvia::session_middleware>(store, config);
    app.use<ruvia::csrf_middleware>();

    // Initial GET: empty session, no session Set-Cookie, CSRF issues XSRF-TOKEN.
    const auto initial = app.dispatch(ruvia::test_request::get("/mem-session/read"));
    EXPECT_EQ(initial.status(), ruvia::http_status::ok);
    EXPECT_EQ(initial.body(), "empty");
    EXPECT_FALSE(memory_session_test::find_set_cookie_value(initial, "mem_sid").has_value());
    const auto csrf_token = memory_session_test::find_set_cookie_value(initial, "XSRF-TOKEN");
    ASSERT_TRUE(csrf_token.has_value());
    EXPECT_FALSE(csrf_token->empty());
    EXPECT_EQ(store->save_count_, std::size_t{0});

    // POST without CSRF token is rejected before session write commits.
    const auto rejected_csrf = app.dispatch(ruvia::test_request::post("/mem-session/write").body("alice", "text/plain"));
    EXPECT_EQ(rejected_csrf.status(), ruvia::http_status::forbidden);
    EXPECT_EQ(store->save_count_, std::size_t{0});
    EXPECT_TRUE(store->entries_.empty());

    // Authenticated POST with matching CSRF token creates a new session at commit.
    const auto created = app.dispatch(ruvia::test_request::post("/mem-session/write").cookie("XSRF-TOKEN", *csrf_token).set_header("X-XSRF-TOKEN", *csrf_token).body("alice", "text/plain"));
    EXPECT_EQ(created.status(), ruvia::http_status::ok);
    EXPECT_EQ(created.body(), "written");
    const auto first_cookie = memory_session_test::find_set_cookie_value(created, "mem_sid");
    ASSERT_TRUE(first_cookie.has_value());
    EXPECT_EQ(store->save_count_, std::size_t{1});
    EXPECT_EQ(store->last_ttl_, std::chrono::seconds(600));
    EXPECT_EQ(store->entries_.size(), std::size_t{1});

    // Reading keeps the existing session ID without re-issuing a cookie.
    const auto read_first = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *first_cookie));
    EXPECT_EQ(read_first.status(), ruvia::http_status::ok);
    EXPECT_EQ(read_first.body(), "alice");
    EXPECT_FALSE(memory_session_test::find_set_cookie_value(read_first, "mem_sid").has_value());

    // Tampered signed cookie is rejected before hitting the store.
    std::string tampered = *first_cookie;
    tampered.back() = tampered.back() == 'a' ? 'b' : 'a';
    const auto loads_before_tamper = store->load_count_;
    const auto read_tampered = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", tampered));
    EXPECT_EQ(read_tampered.status(), ruvia::http_status::ok);
    EXPECT_EQ(read_tampered.body(), "empty");
    EXPECT_EQ(store->load_count_, loads_before_tamper);

    // Updating payload automatically rotates the session ID at commit.
    const auto updated = app.dispatch(ruvia::test_request::post("/mem-session/write").cookie("mem_sid", *first_cookie).cookie("XSRF-TOKEN", *csrf_token).set_header("X-XSRF-TOKEN", *csrf_token).body("alice-admin", "text/plain"));
    EXPECT_EQ(updated.status(), ruvia::http_status::ok);
    const auto second_cookie = memory_session_test::find_set_cookie_value(updated, "mem_sid");
    ASSERT_TRUE(second_cookie.has_value());
    EXPECT_NE(*second_cookie, *first_cookie);
    EXPECT_EQ(store->rotate_count_, std::size_t{1});
    EXPECT_EQ(store->entries_.size(), std::size_t{1});
    const auto read_stale_first = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *first_cookie));
    EXPECT_EQ(read_stale_first.body(), "empty");
    const auto read_second = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *second_cookie));
    EXPECT_EQ(read_second.body(), "alice-admin");

    // Explicit regenerate() rotates the ID while keeping the payload.
    const auto rotated = app.dispatch(ruvia::test_request::post("/mem-session/rotate").cookie("mem_sid", *second_cookie).cookie("XSRF-TOKEN", *csrf_token).set_header("X-XSRF-TOKEN", *csrf_token));
    EXPECT_EQ(rotated.status(), ruvia::http_status::ok);
    const auto third_cookie = memory_session_test::find_set_cookie_value(rotated, "mem_sid");
    ASSERT_TRUE(third_cookie.has_value());
    EXPECT_NE(*third_cookie, *second_cookie);
    EXPECT_EQ(store->rotate_count_, std::size_t{2});
    const auto read_third = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *third_cookie));
    EXPECT_EQ(read_third.body(), "alice-admin");

    // Revoking between load and commit fails rotation with HTTP 409 Conflict.
    const auto stale = app.dispatch(ruvia::test_request::post("/mem-session/stale").cookie("mem_sid", *third_cookie).cookie("XSRF-TOKEN", *csrf_token).set_header("X-XSRF-TOKEN", *csrf_token));
    EXPECT_EQ(stale.status(), ruvia::http_status::conflict);
    EXPECT_FALSE(memory_session_test::find_set_cookie_value(stale, "mem_sid").has_value());

    // Recreate and destroy: clear() removes the entry and emits an expired cookie.
    const auto recreated = app.dispatch(ruvia::test_request::post("/mem-session/write").cookie("XSRF-TOKEN", *csrf_token).set_header("X-XSRF-TOKEN", *csrf_token).body("ephemeral", "text/plain"));
    ASSERT_EQ(recreated.status(), ruvia::http_status::ok);
    const auto fourth_cookie = memory_session_test::find_set_cookie_value(recreated, "mem_sid");
    ASSERT_TRUE(fourth_cookie.has_value());

    const auto cleared = app.dispatch(ruvia::test_request::post("/mem-session/clear").cookie("mem_sid", *fourth_cookie).cookie("XSRF-TOKEN", *csrf_token).set_header("X-XSRF-TOKEN", *csrf_token));
    EXPECT_EQ(cleared.status(), ruvia::http_status::ok);
    EXPECT_EQ(cleared.body(), "cleared");
    EXPECT_EQ(store->destroy_count_, std::size_t{1});
    EXPECT_TRUE(store->entries_.empty());
    const auto expired_header = memory_session_test::find_set_cookie_header(cleared, "mem_sid");
    ASSERT_TRUE(expired_header.has_value());
    EXPECT_TRUE(expired_header->starts_with("mem_sid=;"));
    EXPECT_NE(expired_header->find("Expires=Thu, 01 Jan 1970 00:00:00 GMT"), std::string::npos);
    const auto read_fourth = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *fourth_cookie));
    EXPECT_EQ(read_fourth.body(), "empty");
}

TEST(Ruvia, buffered_session_conflict_uses_the_application_error_response) {
    auto store = std::make_shared<memory_session_test::memory_session_store>();
    const auto id = ruvia::session_cookie_policy::generate_id();
    store->entries_.emplace(id, "active");
    ruvia::test_app app;
    app.controllers<memory_session_test::memory_session_controller>();
    app.bind_worker_state(store);
    app.use<ruvia::session_middleware>(store, ruvia::session_config{});
    app.on_error([](ruvia::context& c, ruvia::http_error_view error) -> ruvia::task<ruvia::http_response> {
        // A buffered conflict is a selected error, not a handler exception.
        co_return c.text(c.exception() ? std::string_view("unexpected exception") : error.code(), {.status_ = error.status()});
    });
    const auto response = app.dispatch(ruvia::test_request::post("/mem-session/stale").cookie("sid", id));
    EXPECT_EQ(response.status(), ruvia::http_status::conflict);
    EXPECT_EQ(response.body(), "session_conflict");
    EXPECT_FALSE(response.header("Set-Cookie").has_value());
}

TEST(Ruvia, session_rotation_conflict_replaces_stream_head) {
    asio::io_context io;
    ruvia::test::http_server_fixture server;
    const auto id = ruvia::session_cookie_policy::generate_id();
    const auto wire = ruvia::test::exchange(io, server.endpoint(), "GET /mem-session/stream HTTP/1.1\r\nHost: localhost\r\nCookie: sid=" + id + "\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(wire.starts_with("HTTP/1.1 409 ")) << wire;
    EXPECT_NE(wire.find("session_conflict"), std::string::npos);
    EXPECT_EQ(wire.find("stream opened"), std::string::npos);
    EXPECT_EQ(wire.find("Set-Cookie:"), std::string::npos);
    server.finish();
}

TEST(Ruvia, session_rotation_conflict_prevents_websocket_handshake) {
    asio::io_context io;
    ruvia::test::http_server_fixture server;
    {
        asio::ip::tcp::socket socket(io);
        socket.connect(server.endpoint());
        const auto request = "GET /mem-session/websocket HTTP/1.1\r\nHost: localhost\r\nCookie: sid=" + ruvia::session_cookie_policy::generate_id() +
            "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
        asio::write(socket, asio::buffer(request));
        std::string head;
        asio::read_until(socket, asio::dynamic_buffer(head), "\r\n\r\n");
        EXPECT_TRUE(head.starts_with("HTTP/1.1 409 ")) << head;
        EXPECT_EQ(head.find("Sec-WebSocket-Accept:"), std::string::npos);
        EXPECT_EQ(head.find("Set-Cookie:"), std::string::npos);
    }
    server.finish();
}

TEST(Ruvia, session_raw_payload_can_borrow_a_parsed_entry) {
    const auto store = std::make_shared<memory_session_test::memory_session_store>();
    const auto id = ruvia::session_cookie_policy::generate_id();
    const std::string payload(256, 's');
    store->entries_.emplace(id, "{\"payload\":\"" + payload + "\"}");

    ruvia::test_app app;
    app.controllers<memory_session_test::memory_session_controller>();
    app.use<ruvia::session_middleware>(store, ruvia::session_config{});
    const auto promoted = app.dispatch(ruvia::test_request::post("/mem-session/promote").cookie("sid", id));
    ASSERT_EQ(promoted.status(), ruvia::http_status::ok);
    const auto rotated = memory_session_test::find_set_cookie_value(promoted, "sid");
    ASSERT_TRUE(rotated.has_value());
    const auto fetched = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("sid", *rotated));
    EXPECT_EQ(fetched.body(), payload);
}

TEST(Ruvia, session_edits_keep_unmodified_fields_and_rotate_once_after_clear) {
    const auto store = std::make_shared<memory_session_test::memory_session_store>();
    const auto id = ruvia::session_cookie_policy::generate_id();
    store->entries_.emplace(id, R"({"z":"literal","\u0062":"one\ntwo","a":"old"})");
    auto edit = [&id](ruvia::context& c) -> ruvia::task<void> {
        auto& current = ruvia::session(c);
        EXPECT_EQ(current.get("b"), "one\ntwo");
        current.set("a", current.get("z").value());
        const std::string first(current.payload());
        current.set("c", current.get("b").value());
        EXPECT_TRUE(current.remove("a"));
        EXPECT_EQ(current.get("z"), "literal");
        current.set_raw_payload(current.payload());
        EXPECT_EQ(current.get("c"), "one\ntwo");
        EXPECT_FALSE(current.contains("a"));
        current.set_raw_payload(first);
        EXPECT_EQ(current.get("a"), "literal");
        EXPECT_FALSE(current.contains("c"));
        current.clear();
        EXPECT_TRUE(current.id().empty());
        std::string value = "key and a transferred value longer than inline storage";
        const auto key = std::string_view(value).substr(0, 3);
        current.set(key, std::move(value));
        current.regenerate();
        EXPECT_EQ(current.id(), id);
        c.respond(c.text("edited"));
        co_return;
    };
    const auto response = memory_session_test::with_loaded_session(store, id, edit);
    ASSERT_EQ(response.body(), "edited");
    const auto rotated = memory_session_test::find_set_cookie_value(response, "sid");
    ASSERT_TRUE(rotated);
    EXPECT_FALSE(store->entries_.contains(id));
    EXPECT_EQ(store->rotate_count_, 1U);
    EXPECT_EQ(store->entries_.at(*rotated), R"({"key":"key and a transferred value longer than inline storage"})");
}

TEST(Ruvia, session_writing_the_loaded_value_still_replaces_the_id) {
    const auto store = std::make_shared<memory_session_test::memory_session_store>();
    const auto id = ruvia::session_cookie_policy::generate_id();
    store->entries_.emplace(id, R"({"user":"alice"})");
    auto rewrite = [](ruvia::context& c) -> ruvia::task<void> {
        auto& current = ruvia::session(c);
        current.set("user", current.get("user").value());
        c.respond(c.text("ok"));
        co_return;
    };
    const auto response = memory_session_test::with_loaded_session(store, id, rewrite);
    const auto rotated = memory_session_test::find_set_cookie_value(response, "sid");
    ASSERT_TRUE(rotated);
    EXPECT_FALSE(store->entries_.contains(id));
    EXPECT_EQ(store->entries_.at(*rotated), R"({"user":"alice"})");
}

TEST(Ruvia, session_duplicate_decoded_keys_never_expose_or_commit_a_partial_dictionary) {
    const auto store = std::make_shared<memory_session_test::memory_session_store>();
    const auto id = ruvia::session_cookie_policy::generate_id();
    constexpr std::string_view invalid = R"({"z":"first","a":"other","\u007a":"second"})";
    store->entries_.emplace(id, invalid);
    auto inspect = [](ruvia::context& c) -> ruvia::task<void> {
        auto& current = ruvia::session(c);
        EXPECT_THROW((void)current.get("a"), std::logic_error);
        EXPECT_THROW(current.set("new", "value"), std::logic_error);
        c.respond(c.text(current.payload()));
        co_return;
    };
    const auto response = memory_session_test::with_loaded_session(store, id, inspect);
    EXPECT_EQ(response.body(), invalid);
    EXPECT_FALSE(response.header("Set-Cookie"));
    EXPECT_EQ(store->entries_.at(id), invalid);
}

TEST(Ruvia, session_empty_reports_payload_emptiness_after_entry_access) {
    auto store = std::make_shared<memory_session_test::memory_session_store>();
    const auto empty_map = ruvia::session_cookie_policy::generate_id();
    const auto last_entry = ruvia::session_cookie_policy::generate_id();
    const auto two_entries = ruvia::session_cookie_policy::generate_id();
    store->entries_.emplace(empty_map, "{}");
    store->entries_.emplace(last_entry, R"({"entry":"value"})");
    store->entries_.emplace(two_entries, R"({"entry":"value","keep":"ok"})");
    ruvia::test_app app;
    app.controllers<memory_session_test::memory_session_controller>();
    app.use<ruvia::session_middleware>(store, ruvia::session_config{});

    EXPECT_EQ(app.dispatch(ruvia::test_request::post("/mem-session/remove-entry")).take_body(), "empty");
    EXPECT_EQ(app.dispatch(ruvia::test_request::post("/mem-session/remove-entry").cookie("sid", empty_map)).take_body(), "{}");

    const auto cleared_last = app.dispatch(ruvia::test_request::post("/mem-session/remove-entry").cookie("sid", last_entry));
    EXPECT_EQ(cleared_last.body(), "empty");
    EXPECT_FALSE(store->entries_.contains(last_entry));
    const auto expired = memory_session_test::find_set_cookie_header(cleared_last, "sid");
    ASSERT_TRUE(expired.has_value());
    EXPECT_TRUE(expired->starts_with("sid=;"));

    EXPECT_EQ(app.dispatch(ruvia::test_request::post("/mem-session/remove-entry").cookie("sid", two_entries)).take_body(), R"({"keep":"ok"})");

    // Also verify in-request set() followed by remove() of the sole key resets size() == 0 && empty().
    ruvia::test_app inline_app;
    inline_app.controllers<memory_session_test::memory_session_controller>();
    inline_app.use<ruvia::session_middleware>(store, ruvia::session_config{});
    auto check_inline = [](ruvia::context& c) -> ruvia::task<void> {
        auto& current = ruvia::session(c);
        current.set("only", "one");
        EXPECT_EQ(current.size(), std::size_t{1});
        EXPECT_FALSE(current.empty());
        EXPECT_TRUE(current.remove("only"));
        EXPECT_EQ(current.size(), std::size_t{0});
        EXPECT_TRUE(current.empty());
        EXPECT_TRUE(current.payload().empty());
        c.respond(c.text("ok"));
        co_return;
    };
    inline_app.use<ruvia::test::context_callback<decltype(check_inline)>>(&check_inline);
    const auto inline_resp = inline_app.dispatch(ruvia::test_request::get("/mem-session/read"));
    EXPECT_EQ(inline_resp.status(), ruvia::http_status::ok);
}

TEST(Ruvia, session_config_rejects_short_secret_and_insecure_cookie_attributes_at_startup) {
    auto store = std::make_shared<memory_session_test::memory_session_store>();

    // Non-empty secret must be >= 32 bytes (min_session_secret_bytes).
    for (const std::size_t len : {std::size_t{1}, std::size_t{16}, ruvia::min_session_secret_bytes - 1}) {
        const ruvia::session_config short_secret{.secret_ = std::string(len, 's')};
        EXPECT_THROW((void)ruvia::session_cookie_policy(short_secret), std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_middleware(store, short_secret), std::invalid_argument);
    }
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{.secret_ = ""}));
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{.secret_ = std::string(ruvia::min_session_secret_bytes, 's')}));

    // __Host-, __Secure-, SameSite=None, and Partitioned require secure_ = true at startup.
    for (const std::optional<bool> insecure : {std::optional<bool>{false}, std::optional<bool>{std::nullopt}}) {
        EXPECT_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
                         .cookie_name_ = "__Host-sid",
                         .secure_ = insecure,
                     }),
            std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
                         .cookie_name_ = "__Secure-sid",
                         .secure_ = insecure,
                     }),
            std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
                         .same_site_ = ruvia::cookie_same_site::none,
                         .secure_ = insecure,
                     }),
            std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
                         .secure_ = insecure,
                         .partitioned_ = ruvia::cookie_attribute_policy::emit,
                     }),
            std::invalid_argument);
        EXPECT_THROW((void)ruvia::session_middleware(store, ruvia::session_config{
                                                                .same_site_ = ruvia::cookie_same_site::none,
                                                                .secure_ = insecure,
                                                            }),
            std::invalid_argument);
    }

    // With secure_ = true, all four attributes succeed at startup (and __Host- still enforces Path=/ and no Domain).
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
        .cookie_name_ = "__Host-sid",
        .path_ = "/",
        .secure_ = true,
    }));
    EXPECT_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
                     .cookie_name_ = "__Host-sid",
                     .path_ = "/sub",
                     .secure_ = true,
                 }),
        std::invalid_argument);
    EXPECT_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
                     .cookie_name_ = "__Host-sid",
                     .domain_ = "example.test",
                     .secure_ = true,
                 }),
        std::invalid_argument);
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
        .cookie_name_ = "__Secure-sid",
        .secure_ = true,
    }));
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
        .same_site_ = ruvia::cookie_same_site::none,
        .secure_ = true,
    }));
    EXPECT_NO_THROW((void)ruvia::session_cookie_policy(ruvia::session_config{
        .secure_ = true,
        .partitioned_ = ruvia::cookie_attribute_policy::emit,
    }));
}

TEST(Ruvia, session_middleware_accepts_store_factory_and_rejects_null_store) {
    EXPECT_THROW((void)ruvia::session_middleware(std::shared_ptr<ruvia::session_store>{}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::session_middleware(ruvia::session_store_factory{}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::session_middleware(ruvia::session_store_factory([] {
        return std::shared_ptr<ruvia::session_store>{};
    })),
        std::invalid_argument);

    auto store = std::make_shared<memory_session_test::memory_session_store>();
    std::size_t factory_calls = 0;
    ruvia::test_app app;
    app.controllers<memory_session_test::memory_session_controller>();
    app.use<ruvia::session_middleware>(
        ruvia::session_store_factory([store, &factory_calls]() -> std::shared_ptr<ruvia::session_store> {
        ++factory_calls;
        return store;
    }),
        ruvia::session_config{.cookie_name_ = "factory_sid"});

    const auto written = app.dispatch(ruvia::test_request::post("/mem-session/write").body("from-factory", "text/plain"));
    EXPECT_EQ(written.status(), ruvia::http_status::ok);
    EXPECT_EQ(factory_calls, std::size_t{1});
    const auto sid = memory_session_test::find_set_cookie_value(written, "factory_sid");
    ASSERT_TRUE(sid.has_value());
    const auto read_factory = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("factory_sid", *sid));
    EXPECT_EQ(read_factory.body(), "from-factory");
}
