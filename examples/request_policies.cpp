// Request policies and local dispatch; no external services are required.
// Build: cmake --build build --config Release --target ruvia_example_request_policies -j$(nproc)
// Run the executable, then try:
//   curl -i -d hello http://127.0.0.1:8097/policies/small
//   curl -i -H "X-Demo-Name: reader" http://127.0.0.1:8097/policies/dispatch
// Expected: an echo and "reader (subrequest)" respectively.
// GET /policies/csrf issues XSRF-TOKEN. For POST, send that cookie AND copy its
// value into X-XSRF-TOKEN; a missing or mismatched value is rejected with 403.

#include <array>
#include <exception>
#include <iostream>
#include <string>
#include <utility>

#include "ruvia/app.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
#include "ruvia/security_middleware.h"
namespace ruvia::examples::request_policies_example {

struct request_label final {
    std::string_view name_;
};

class label_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        // The binding borrows this local value until next() finishes. Neither
        // the label nor its request-backed string_view may escape the request.
        const request_label label{c.request().header("X-Demo-Name").value_or("guest")};
        auto binding = c.state().bind(label);
        co_await next_value();
    }
};

class policy_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/policies", label_middleware)
    RUVIA_ROUTES_BEGIN(policy_controller)
    RUVIA_POST("/small", small, ruvia::body_limit<16>);
    RUVIA_GET("/label", label);
    RUVIA_GET("/dispatch", dispatch);
    RUVIA_GET("/csrf", csrf, ruvia::csrf_middleware);
    RUVIA_POST("/csrf", csrf, ruvia::csrf_middleware);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> small(ruvia::context& c) {
        // body_limit is checked before buffering. More than 16 bytes produces
        // 413; a route may tighten, but cannot enlarge, the server-wide limit.
        const auto body = co_await c.read_body_text_view();
        co_return c.text(body);
    }

    ruvia::task<ruvia::http_response> label(ruvia::context& c) {
        const auto& value = c.state().get<request_label>();
        std::string text(value.name_);
        text.append(c.is_subrequest() ? " (subrequest)\n" : " (network request)\n");
        co_return c.text(std::move(text));
    }

    ruvia::task<ruvia::http_response> dispatch(ruvia::context& c) {
        // Re-enter the production router on this worker. Child requests have
        // fresh state, so credentials and other headers must be passed explicitly.
        // Only buffered requests/responses are supported; streams, files, SSE,
        // and upgrades belong on their own network routes. Nesting is bounded.
        const std::array<ruvia::http_header_view, 1> headers{{
            {"X-Demo-Name", c.state().get<request_label>().name_},
        }};
        auto response = co_await c.dispatch({
            .method_ = "GET",
            .target_ = "/policies/label",
            .headers_ = headers,
        });
        co_return c.text(std::move(response).take_body(), {.status_ = response.status()});
    }

    ruvia::task<ruvia::http_response> csrf(ruvia::context& c) {
        co_return c.text("CSRF check passed\n");
    }
};

}  // namespace ruvia::examples::request_policies_example

int main() {
    try {
        ruvia::app().set_workers({.process_signal_handlers_ = ruvia::process_signal_handler_policy::install}).set_server_config({.max_buffered_body_bytes_ = 1024}).append_listener({.address_ = "127.0.0.1", .http_ = 8097}).run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
