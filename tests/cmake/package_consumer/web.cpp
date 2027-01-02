#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>

#include "ruvia/context.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/routes.h"
#ifdef RUVIA_ENABLE_DATABASE
#include "ruvia/db_client.h"
#include "ruvia/db_config.h"
#endif
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_client.h"
#include "ruvia/redis_config.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_pipeline.h"
#endif
#include "ruvia/task.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"

namespace {

// Notes scenario exercising the installed ruvia::web target and in-memory dispatch.
RUVIA_MODEL(note_request, RUVIA_OPTIONAL_FIELD(text, std::string));

class audit_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        co_await next();
        context.response().edit().header("X-Audited", "yes");
    }
};

class notes_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto notes = r.group("/notes");
        notes.get("/:id", &notes_controller::note);
        notes.post("/", &notes_controller::create);
        notes.put("/:id", &notes_controller::replace_note);
    }

private:
    ruvia::task<ruvia::http_response> note(ruvia::buffered_context& context) {
        const auto id = context.request().param("id").value_or("?");
        std::string body = "note ";
        body.append(id);
        body.append(" self=");
        body.append(context.url_for("/notes/:id", {id}));
        co_return ruvia::response::text(std::move(body));
    }

    ruvia::task<ruvia::http_response> create(ruvia::buffered_context&, const note_request& request) {
        const auto* text = request.try_get<"text">();
        co_return ruvia::response::body(text ? std::string_view(*text) : "empty", {.status_ = ruvia::http_status::created});
    }

    ruvia::task<ruvia::http_response> replace_note(ruvia::buffered_context& context) {
        const auto body = co_await context.body().read_text();
        std::string output = "replace id=";
        output.append(context.request().param("id").value_or(""));
        output.append(" text=");
        output.append(body);
        co_return ruvia::response::text(std::move(output));
    }
};

ruvia::task<ruvia::http_response> notes_missing(ruvia::context&) {
    co_return ruvia::response::text("no such note", {.status_ = ruvia::http_status::not_found});
}

ruvia::task<ruvia::http_response> not_found(ruvia::context&) {
    co_return ruvia::response::body("installed fallback", {.status_ = ruvia::http_status::not_found});
}

}  // namespace

int main() {
    ruvia::test_app app;
    app.on_not_found(&not_found);
    app.controller<notes_controller>();
    app.use<audit_middleware>().on_not_found_at({.prefix_ = "/notes", .handler_ = &notes_missing});

    bool passed = true;
    const auto expect = [&passed](bool condition, const char* description) {
        if (!condition) {
            std::fprintf(stderr, "FAILED: %s\n", description);
            passed = false;
        }
    };

    const auto note = app.dispatch(ruvia::test_request::get("/notes/7"));
    expect(note.status() == ruvia::http_status::ok && note.body() == "note 7 self=/notes/7", "route and reverse link");
    expect(note.header("X-Audited").value_or("") == "yes", "middleware runs after the route");

    const auto created = app.dispatch(ruvia::test_request::post("/notes").json(R"({"text":"remember"})"));
    expect(created.status() == ruvia::http_status::created && created.body() == "remember", "JSON binds the note model");
    const auto wrong_type = app.dispatch(ruvia::test_request::post("/notes").body("text", "text/plain"));
    expect(wrong_type.status() == ruvia::http_status::unsupported_media_type, "model rejects the wrong media type");
    const auto invalid = app.dispatch(ruvia::test_request::post("/notes").json("{"));
    expect(invalid.status() == ruvia::http_status::bad_request, "model rejects malformed JSON");

    const auto replaced = app.dispatch(ruvia::test_request::put("/notes/7").body("revised note", "text/plain"));
    expect(replaced.status() == ruvia::http_status::ok && replaced.body() == "replace id=7 text=revised note",
        "migrated body reader returns the PUT payload");

    const auto missing_note = app.dispatch(ruvia::test_request::get("/notes/9/edit"));
    expect(missing_note.status() == ruvia::http_status::not_found && missing_note.body() == "no such note", "scoped not-found callback");
    const auto missing = app.dispatch(ruvia::test_request::get("/missing"));
    expect(missing.status() == ruvia::http_status::not_found && missing.body() == "installed fallback", "global not-found callback");

#if defined(RUVIA_ENABLE_DATABASE) || defined(RUVIA_ENABLE_REDIS)
    {
        auto check_backends = [](ruvia::worker_ref loop) -> ruvia::task<bool> {
            auto rejects_disconnected = [&]<typename client_type, typename config_type>(config_type config) -> ruvia::task<bool> {
                client_type client(loop, config);
                bool rejected = false;
                try {
                    (void)client.executor();
                } catch (const std::logic_error&) {
                    rejected = true;
                }
                co_await client.shutdown();
                co_return rejected;
            };
#ifdef RUVIA_ENABLE_MARIADB
            if (!(co_await rejects_disconnected.template operator()<ruvia::db_client>(ruvia::db_config{.driver_ = ruvia::db_driver::mariadb}))) {
                co_return false;
            }
#endif
#ifdef RUVIA_ENABLE_POSTGRESQL
            if (!(co_await rejects_disconnected.template operator()<ruvia::db_client>(ruvia::db_config{.driver_ = ruvia::db_driver::postgresql}))) {
                co_return false;
            }
#endif
#ifdef RUVIA_ENABLE_REDIS
            if (!(co_await rejects_disconnected.template operator()<ruvia::redis_client>(ruvia::redis_config{.pool_size_per_worker_ = 1}))) {
                co_return false;
            }
#endif
            co_return true;
        };
        ruvia::worker_pool pool({.worker_count_ = 1, .blocking_pool_ = nullptr});
        pool.start();
        const auto loop = pool.worker(0);
        auto root = loop.submit(check_backends(loop)).take_value();
        root.wait();
        expect(std::move(root).take_value(), "installed web data features reject disconnected executors");
        pool.join();
    }
#endif
    return passed ? 0 : 1;
}
