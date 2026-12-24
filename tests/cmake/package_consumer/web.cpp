#include <cstdio>
#include <string>
#include <utility>

#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"

namespace {

// Notes scenario adapted from v1.3.0's examples/testing.cpp, using only the
// installed ruvia::web target and in-memory dispatch.
RUVIA_MODEL(note_request, RUVIA_OPTIONAL_FIELD(text, ruvia::model_string));

class audit_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        co_await next();
        context.edit_response().header("X-Audited", "yes");
    }
};

class notes_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/notes")
    RUVIA_ROUTES_BEGIN(notes_controller)
    RUVIA_GET("/:id", note);
    RUVIA_POST("/", create, ruvia::json_body<note_request>);
    RUVIA_PUT("/:id", replace_note);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> note(ruvia::buffered_context& context) {
        const auto id = context.request().param("id").value_or("?");
        std::string body = "note ";
        body.append(id);
        body.append(" self=");
        body.append(context.url_for("/notes/:id", {id}));
        co_return context.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> create(ruvia::buffered_context& context, const note_request& request) {
        const auto& text = request.get<"text">();
        co_return context.response_body(text.has_value() ? text->view() : "empty", {.status_ = ruvia::http_status::created});
    }

    // Port of v1.3.0's examples/api_surface.cpp replace_item: the buffered
    // body reader moved from c.request().body_text() to c.read_body_text_view().
    ruvia::task<ruvia::http_response> replace_note(ruvia::buffered_context& context) {
        const auto body = co_await context.read_body_text_view();
        std::string output = "replace id=";
        output.append(context.request().param("id").value_or(""));
        output.append(" text=");
        output.append(body);
        co_return context.text(std::move(output));
    }
};

ruvia::task<ruvia::http_response> notes_missing(ruvia::context& context) {
    co_return context.text("no such note", {.status_ = ruvia::http_status::not_found});
}

ruvia::task<ruvia::http_response> not_found(ruvia::context& context) {
    co_return context.response_body("installed fallback", {.status_ = ruvia::http_status::not_found});
}

}  // namespace

int main() {
    ruvia::test_app app;
    app.on_not_found(&not_found);
    app.controllers<notes_controller>();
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
    return passed ? 0 : 1;
}
