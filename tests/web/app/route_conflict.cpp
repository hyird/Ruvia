#include <stdexcept>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/test_app.h"

namespace route_conflict_tests {

class route_conflict_controller final {
public:
    RUVIA_ROUTES_BEGIN(route_conflict_controller)
    RUVIA_GET("/conflict/:id/files", first);
    RUVIA_GET("/conflict/:name/files", second);
    RUVIA_ROUTES_END
    ruvia::task<ruvia::http_response> first(ruvia::buffered_context& c) {
        co_return c.text("first");
    }
    ruvia::task<ruvia::http_response> second(ruvia::buffered_context& c) {
        co_return c.text("second");
    }
};

class route_encoded_duplicate_controller final {
public:
    RUVIA_ROUTES_BEGIN(route_encoded_duplicate_controller)
    RUVIA_GET("/dup/admin", first);
    RUVIA_GET("/dup/%61dmin", second);
    RUVIA_ROUTES_END
    ruvia::task<ruvia::http_response> first(ruvia::buffered_context& c) {
        co_return c.text("first");
    }
    ruvia::task<ruvia::http_response> second(ruvia::buffered_context& c) {
        co_return c.text("second");
    }
};

class route_protocol_controller final {
public:
    RUVIA_ROUTES_BEGIN(route_protocol_controller)
    RUVIA_CONNECT_PROTOCOL("bad protocol", "/foo/:host/:port", tunnel, {});
    RUVIA_ROUTES_END
    ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel&) {
        co_return;
    }
};

class route_dot_segment_controller final {
public:
    RUVIA_ROUTES_BEGIN(route_dot_segment_controller)
    RUVIA_GET("/a/../b", unreachable);
    RUVIA_ROUTES_END
    ruvia::task<ruvia::http_response> unreachable(ruvia::buffered_context& c) {
        co_return c.text("unreachable");
    }
};

class route_valid_controller final {
public:
    RUVIA_ROUTES_BEGIN(route_valid_controller)
    RUVIA_GET("/valid", valid);
    RUVIA_ROUTES_END
    ruvia::task<ruvia::http_response> valid(ruvia::buffered_context& c) {
        co_return c.text("valid");
    }
};

template <typename... controllers>
[[nodiscard]] std::string startup_error(std::string_view target) {
    ruvia::test_app app;
    app.controllers<controllers...>();
    try {
        (void)app.dispatch(ruvia::test_request::get(target));
    } catch (const std::invalid_argument& error) {
        return error.what();
    }
    return {};
}

TEST(Ruvia, route_conflict_and_invalid_controller_registrations_fail_at_startup) {
    const auto conflict = startup_error<route_conflict_controller>("/conflict/1/files");
    EXPECT_NE(conflict.find("GET /conflict/:id/files"), std::string::npos);
    EXPECT_NE(conflict.find("GET /conflict/:name/files"), std::string::npos);
    EXPECT_NE(startup_error<route_encoded_duplicate_controller>("/dup/admin").find("duplicate route registration"), std::string::npos);
    EXPECT_NE(startup_error<route_protocol_controller>("/foo/example.test/53").find("CONNECT protocol must be an HTTP token"), std::string::npos);
    EXPECT_NE(startup_error<route_dot_segment_controller>("/b").find("dot segment"), std::string::npos);
    EXPECT_NE((startup_error<route_valid_controller, route_valid_controller>("/valid")).find("duplicate route registration"), std::string::npos);
}

TEST(Ruvia, route_test_apps_serve_only_their_named_controllers) {
    ruvia::test_app named;
    named.controllers<route_valid_controller>();
    ruvia::test_app unnamed;
    EXPECT_EQ(named.dispatch(ruvia::test_request::get("/valid")).status(), ruvia::http_status::ok);
    EXPECT_EQ(unnamed.dispatch(ruvia::test_request::get("/valid")).status(), ruvia::http_status::not_found);
}

}  // namespace route_conflict_tests
