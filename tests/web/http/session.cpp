#include "ruvia/session.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
#include "ruvia/security_middleware.h"
#include "ruvia/test_app.h"

namespace {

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

}  // namespace

TEST(Ruvia, csrf_rejects_repeated_token_cookie_or_header) {
    const std::string token(48, 'a');
    const auto run = [](const ruvia::test_request& request) {
        ruvia::csrf_middleware csrf;
        ruvia::test_app app;
        app.use<forward_csrf>(&csrf);
        app.use<csrf_accepted>();
        return app.dispatch(request).status();
    };

    auto single = ruvia::test_request::post("/");
    single.cookie("XSRF-TOKEN", token).header("X-XSRF-TOKEN", token);
    EXPECT_EQ(run(single), ruvia::http_status::ok);

    // Both occurrences match the header, so only the repetition can reject.
    auto repeated_cookie = ruvia::test_request::post("/");
    repeated_cookie.cookie("XSRF-TOKEN", token).cookie("XSRF-TOKEN", token).header("X-XSRF-TOKEN", token);
    EXPECT_EQ(run(repeated_cookie), ruvia::http_status::forbidden);

    auto split_cookie = ruvia::test_request::post("/");
    split_cookie.header("Cookie", "XSRF-TOKEN=" + std::string(48, 'b')).cookie("XSRF-TOKEN", token).header("X-XSRF-TOKEN", token);
    EXPECT_EQ(run(split_cookie), ruvia::http_status::forbidden);

    auto repeated_header = ruvia::test_request::post("/");
    repeated_header.cookie("XSRF-TOKEN", token).header("X-XSRF-TOKEN", token).header("X-XSRF-TOKEN", token);
    EXPECT_EQ(run(repeated_header), ruvia::http_status::forbidden);
}

namespace {

template <typename session_type>
concept session_allows_rvalue_payload = requires(session_type s) { std::move(s).payload(); };

template <typename session_type>
concept session_allows_lvalue_set_owned = requires(session_type& s, std::string payload) { s.set(std::move(payload)); };

}  // namespace

TEST(Ruvia, session_set_rvalue_string_and_rvalue_payload_borrow_guards) {
    static_assert(!session_allows_rvalue_payload<ruvia::session>);
    static_assert(session_allows_lvalue_set_owned<ruvia::session>);
}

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

class memory_session_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/mem-session")
    RUVIA_ROUTES_BEGIN(memory_session_controller)
    RUVIA_GET("/read", read);
    RUVIA_POST("/write", write);
    RUVIA_POST("/rotate", rotate);
    RUVIA_POST("/stale", stale);
    RUVIA_POST("/clear", clear);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> read(ruvia::context& c) {
        const auto current = c.session();
        co_return c.text(current.empty() ? "empty" : current.payload());
    }

    ruvia::task<ruvia::http_response> write(ruvia::context& c) {
        const auto body = co_await c.request().body_text();
        c.session().set(body);
        co_return c.text("written");
    }

    ruvia::task<ruvia::http_response> rotate(ruvia::context& c) {
        c.session().regenerate();
        co_return c.text("rotated");
    }

    ruvia::task<ruvia::http_response> stale(ruvia::context& c) {
        auto& store = c.worker_state<std::shared_ptr<memory_session_store>>();
        store->entries_.clear();
        c.session().regenerate();
        co_return c.text("stale");
    }

    ruvia::task<ruvia::http_response> clear(ruvia::context& c) {
        c.session().clear();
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
    const auto created = app.dispatch(ruvia::test_request::post("/mem-session/write").cookie("XSRF-TOKEN", *csrf_token).header("X-XSRF-TOKEN", *csrf_token).body("alice", "text/plain"));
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
    const auto updated = app.dispatch(ruvia::test_request::post("/mem-session/write").cookie("mem_sid", *first_cookie).cookie("XSRF-TOKEN", *csrf_token).header("X-XSRF-TOKEN", *csrf_token).body("alice-admin", "text/plain"));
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
    const auto rotated = app.dispatch(ruvia::test_request::post("/mem-session/rotate").cookie("mem_sid", *second_cookie).cookie("XSRF-TOKEN", *csrf_token).header("X-XSRF-TOKEN", *csrf_token));
    EXPECT_EQ(rotated.status(), ruvia::http_status::ok);
    const auto third_cookie = memory_session_test::find_set_cookie_value(rotated, "mem_sid");
    ASSERT_TRUE(third_cookie.has_value());
    EXPECT_NE(*third_cookie, *second_cookie);
    EXPECT_EQ(store->rotate_count_, std::size_t{2});
    const auto read_third = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("mem_sid", *third_cookie));
    EXPECT_EQ(read_third.body(), "alice-admin");

    // Revoking between load and commit fails rotation with HTTP 409 Conflict.
    const auto stale = app.dispatch(ruvia::test_request::post("/mem-session/stale").cookie("mem_sid", *third_cookie).cookie("XSRF-TOKEN", *csrf_token).header("X-XSRF-TOKEN", *csrf_token));
    EXPECT_EQ(stale.status(), ruvia::http_status::conflict);
    EXPECT_FALSE(memory_session_test::find_set_cookie_value(stale, "mem_sid").has_value());

    // Recreate and destroy: clear() removes the entry and emits an expired cookie.
    const auto recreated = app.dispatch(ruvia::test_request::post("/mem-session/write").cookie("XSRF-TOKEN", *csrf_token).header("X-XSRF-TOKEN", *csrf_token).body("ephemeral", "text/plain"));
    ASSERT_EQ(recreated.status(), ruvia::http_status::ok);
    const auto fourth_cookie = memory_session_test::find_set_cookie_value(recreated, "mem_sid");
    ASSERT_TRUE(fourth_cookie.has_value());

    const auto cleared = app.dispatch(ruvia::test_request::post("/mem-session/clear").cookie("mem_sid", *fourth_cookie).cookie("XSRF-TOKEN", *csrf_token).header("X-XSRF-TOKEN", *csrf_token));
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

TEST(Ruvia, session_middleware_cookie_rejection_leaves_store_unchanged) {
    auto store = std::make_shared<memory_session_test::memory_session_store>();
    const auto old_id = ruvia::session_cookie_policy::generate_id();
    store->entries_.emplace(old_id, "existing");

    ruvia::test_app app;
    app.controllers<memory_session_test::memory_session_controller>();
    // Secure is selected from the transport; the test app dispatches over plain HTTP.
    app.use<ruvia::session_middleware>(store, ruvia::session_config{.same_site_ = ruvia::cookie_same_site::none});

    const auto created = app.dispatch(ruvia::test_request::post("/mem-session/write").body("new"));
    EXPECT_EQ(created.status(), ruvia::http_status::internal_server_error);
    EXPECT_FALSE(memory_session_test::find_set_cookie_value(created, "sid").has_value());
    EXPECT_EQ(store->entries_.size(), std::size_t{1});

    const auto rotated = app.dispatch(ruvia::test_request::post("/mem-session/rotate").cookie("sid", old_id));
    EXPECT_EQ(rotated.status(), ruvia::http_status::internal_server_error);
    EXPECT_FALSE(memory_session_test::find_set_cookie_value(rotated, "sid").has_value());
    EXPECT_EQ(store->entries_.size(), std::size_t{1});

    const auto read = app.dispatch(ruvia::test_request::get("/mem-session/read").cookie("sid", old_id));
    EXPECT_EQ(read.status(), ruvia::http_status::ok);
    EXPECT_EQ(read.body(), "existing");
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
