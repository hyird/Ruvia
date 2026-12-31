#include <stdexcept>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "ruvia/context.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/routes.h"
#include "ruvia/test_app.h"

namespace route_conflict_tests {

class route_conflict_controller final {
public:
    ruvia::task<ruvia::http_response> first(ruvia::buffered_context&) {
        co_return ruvia::response::text("first");
    }
    ruvia::task<ruvia::http_response> second(ruvia::buffered_context&) {
        co_return ruvia::response::text("second");
    }
};

class route_encoded_duplicate_controller final {
public:
    ruvia::task<ruvia::http_response> first(ruvia::buffered_context&) {
        co_return ruvia::response::text("first");
    }
    ruvia::task<ruvia::http_response> second(ruvia::buffered_context&) {
        co_return ruvia::response::text("second");
    }
};

class route_protocol_controller final {
public:
    ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel&) {
        co_return;
    }
};

class route_dot_segment_controller final {
public:
    ruvia::task<ruvia::http_response> unreachable(ruvia::buffered_context&) {
        co_return ruvia::response::text("unreachable");
    }
};

class route_valid_controller final {
public:
    ruvia::task<ruvia::http_response> valid(ruvia::buffered_context&) {
        co_return ruvia::response::text("valid");
    }
};

template <typename configure_type>
[[nodiscard]] std::string startup_error(configure_type&& configure, std::string_view target) {
    try {
        ruvia::test_app app;
        app.routes(std::forward<configure_type>(configure));
        (void)app.dispatch(ruvia::test_request::get(target));
    } catch (const std::invalid_argument& error) {
        return error.what();
    }
    return {};
}

TEST(Ruvia, route_conflict_and_invalid_controller_registrations_fail_at_startup) {
    const auto conflict = startup_error([](ruvia::routes& r) {
        r.get("/conflict/:id/files", &route_conflict_controller::first);
        r.get("/conflict/:name/files", &route_conflict_controller::second);
    }, "/conflict/1/files");
    EXPECT_NE(conflict.find("GET /conflict/:id/files"), std::string::npos);
    EXPECT_NE(conflict.find("GET /conflict/:name/files"), std::string::npos);

    EXPECT_NE(startup_error([](ruvia::routes& r) {
        r.get("/dup/admin", &route_encoded_duplicate_controller::first);
        r.get("/dup/%61dmin", &route_encoded_duplicate_controller::second);
    }, "/dup/admin")
                  .find("duplicate route registration"),
        std::string::npos);

    EXPECT_NE(startup_error([](ruvia::routes& r) {
        r.connect_protocol("bad protocol", "/foo/:host/:port", &route_protocol_controller::tunnel);
    }, "/foo/example.test/53")
                  .find("CONNECT protocol must be an HTTP token"),
        std::string::npos);

    EXPECT_NE(startup_error([](ruvia::routes& r) {
        r.get("/a/../b", &route_dot_segment_controller::unreachable);
    }, "/b")
                  .find("dot segment"),
        std::string::npos);

    EXPECT_NE(startup_error([](ruvia::routes& r) {
        r.get("/valid", &route_valid_controller::valid);
        r.get("/valid", &route_valid_controller::valid);
    }, "/valid")
                  .find("duplicate route registration"),
        std::string::npos);
}

TEST(Ruvia, route_test_apps_serve_only_their_named_controllers) {
    ruvia::test_app named;
    named.routes([](ruvia::routes& r) {
        r.get("/valid", &route_valid_controller::valid);
    });
    ruvia::test_app unnamed;
    EXPECT_EQ(named.dispatch(ruvia::test_request::get("/valid")).status(), ruvia::http_status::ok);
    EXPECT_EQ(unnamed.dispatch(ruvia::test_request::get("/valid")).status(), ruvia::http_status::not_found);
}

}  // namespace route_conflict_tests
