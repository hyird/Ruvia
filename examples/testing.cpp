// In-memory application testing: test_app/test_request/dispatch_response drive the
// production dispatch pipeline over the routes registered on it -- routing, params, model bodies, middleware,
// fallbacks, url_for and worker state -- without opening a socket. This is the
// pattern an application's own test suite uses; the example doubles as a
// runnable check and exits non-zero on any mismatch.
// Run ruvia_example_testing with no arguments or external services.
// Assertions below check functional responses; test_app owns startup/teardown.

#include <cstdio>
#include <string>
#include <string_view>

#include "ruvia/app.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/routes.h"
#include "ruvia/test_app.h"

RUVIA_MODEL(note_request, RUVIA_OPTIONAL_FIELD(text, std::string));

namespace ruvia::examples::testing_example {

struct note_counter final {
    int stored_{0};
};

class audit_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.response().edit().header("X-Audited", "yes");
    }
};

class notes_controller final {
public:
    ruvia::task<ruvia::http_response> note(ruvia::buffered_context& c) {
        // url_for builds links from registered patterns; the pattern is the
        // route's identity.
        std::string body;
        body.append("note ");
        body.append(c.request().param("id").value_or("?"));
        body.append(" self=");
        body.append(c.url_for("/notes/:id", {c.request().param("id").value_or("0")}));
        co_return ruvia::response::text(std::move(body));
    }

    ruvia::task<ruvia::http_response> create(ruvia::buffered_context& c, const note_request& note) {
        ++c.worker_state<note_counter>().stored_;
        const auto* text = note.try_get<"text">();
        co_return ruvia::response::body(text ? std::string_view(*text) : "empty", {.status_ = ruvia::http_status::created});
    }

    ruvia::task<ruvia::http_response> stats(ruvia::buffered_context& c) {
        std::string body;
        body.append("stored=");
        body.append(std::to_string(c.worker_state<note_counter>().stored_));
        co_return ruvia::response::text(std::move(body));
    }
};

void notes_routes(ruvia::routes& r) {
    auto notes = r.group("/notes");
    notes.get("/:id", &notes_controller::note);
    notes.post("/", &notes_controller::create, ruvia::json_body<note_request>{});
    notes.get("/", &notes_controller::stats);
}

ruvia::task<ruvia::http_response> notes_missing(ruvia::context&) {
    co_return ruvia::response::text("no such note", {.status_ = ruvia::http_status::not_found});
}

int failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        ++failures;
        std::fprintf(stderr, "FAILED: %s\n", what);
    }
}

}  // namespace ruvia::examples::testing_example

int main() {
    using namespace ruvia::examples::testing_example;
    ruvia::test_app app;
    app.routes(notes_routes);
    app.use<audit_middleware>().on_not_found_at({.prefix_ = "/notes", .handler_ = &notes_missing});
    app.use_worker_state<note_counter>();

    // Routing, params and url_for.
    const auto note = app.dispatch(ruvia::test_request::get("/notes/7"));
    expect(note.status() == ruvia::http_status::ok, "GET /notes/7 is 200");
    expect(note.body() == "note 7 self=/notes/7", "url_for builds the note link");
    expect(note.header("X-Audited").value_or("") == "yes", "global middleware stamped the response");

    // Model bodies keep their production status split: 415 for the wrong
    // media type, 400 for a malformed body of the right type.
    const auto created = app.dispatch(ruvia::test_request::post("/notes").json(R"({"text":"remember"})"));
    expect(created.status() == ruvia::http_status::created, "valid JSON is 201");
    expect(created.body() == "remember", "created body echoes the model field");
    const auto wrong_type = app.dispatch(ruvia::test_request::post("/notes").headers({{"Content-Type", "text/plain"}}).body("text"));
    expect(wrong_type.status() == ruvia::http_status::unsupported_media_type, "wrong media type is 415");

    // Worker state persisted across the requests above.
    const auto stats = app.dispatch(ruvia::test_request::get("/notes"));
    expect(stats.body() == "stored=1", "worker state persisted");

    // The prefix-scoped not_found handled the miss under /notes.
    const auto missing = app.dispatch(ruvia::test_request::get("/notes/9/edit"));
    expect(missing.status() == ruvia::http_status::not_found, "miss is 404");
    expect(missing.body() == "no such note", "prefix not_found rendered the miss");

    if (failures == 0) {
        std::puts("testing facade example: all checks passed");
    }
    return failures == 0 ? 0 : 1;
}
