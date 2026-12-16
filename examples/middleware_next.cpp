// Middleware continuation, response decoration, and early responses.
// Run ruvia_example_middleware_next on port 8089.
// curl -i http://127.0.0.1:8089/middleware-next
// /middleware-next/protected requires X-Demo-Key matching RUVIA_DEMO_KEY.

#include <array>
#include <exception>
#include <iostream>

#include "credentials.h"
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
class decorate_response final {
public:
    ruvia::task<void> invoke(ruvia::context& context_value, ruvia::next& next_value) {
        // response_overrides() fields cross response replacement and replace same-name handler fields.
        context_value.response_overrides().header("X-Before", "set");
        // next() is a single-shot continuation. Await it exactly once; do not
        // store it, detach it, or attempt to restart the downstream handler.
        co_await next_value();
        context_value.edit_response().header("X-After", "set");
    }
};

class require_demo_key final {
public:
    ruvia::task<void> invoke(ruvia::context& context_value, ruvia::next& next_value) {
        if (!token_.matches(context_value.request().unique_header("X-Demo-Key"))) {
            // An early response skips this branch. Outer middleware still
            // resumes after its own awaited next(). A 401 must carry a
            // challenge (RFC 9110 15.5.2); this demo's credential is the
            // X-Demo-Key header, so it names its own scheme rather than
            // Bearer, which would tell clients to send Authorization.
            const std::array headers{ruvia::http_header_view{"WWW-Authenticate", R"(DemoKey realm="middleware-next")"}};
            context_value.respond(context_value.text("demo key required\n", {.status_ = ruvia::http_status::unauthorized, .headers_ = headers}));
            co_return;
        }
        co_await next_value();
    }

private:
    example::header_token token_{"RUVIA_DEMO_KEY"};
};

class middleware_next_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/middleware-next", decorate_response)

    RUVIA_ROUTES_BEGIN(middleware_next_controller)
    RUVIA_GET("/", ok);
    RUVIA_GET("/protected", ok, require_demo_key);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> ok(ruvia::context& context) {
        co_return context.text("ok\n");
    }
};

int main() {
    try {
        ruvia::app().append_listener({.address_ = "127.0.0.1", .http_ = 8089}).set_workers({.worker_count_ = 1, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install}).run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
