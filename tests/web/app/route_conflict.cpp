#include <array>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "controller_fixture.h"
#include "ruvia/context.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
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
        const ruvia::test::controller_fixture fixture(std::forward<configure_type>(configure));
        app.controller<typename decltype(fixture)::controller>();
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

TEST(Ruvia, route_static_conflicts_use_method_protocol_and_canonical_target) {
    EXPECT_NE(startup_error([](ruvia::routes& r) {
        r.add("REPORT", "/files/%61", &route_valid_controller::valid);
        r.add("REPORT", "/files/a", &route_valid_controller::valid);
    }, "/files/a")
                  .find("duplicate route registration"),
        std::string::npos);

    for (const auto& [left, right] : {std::pair{"EXAMPLE.test:0443", "example.test:443"}, std::pair{"[2001:db8::1]:443", "[2001:db8:0:0:0:0:0:1]:443"}, std::pair{"*", "*"}}) {
        EXPECT_NE(startup_error([&](ruvia::routes& r) {
            r.connect(left, &route_protocol_controller::tunnel);
            r.connect(right, &route_protocol_controller::tunnel);
        }, "/")
                      .find("duplicate CONNECT route registration"),
            std::string::npos)
            << left;
    }

    EXPECT_NE(startup_error([](ruvia::routes& r) {
        r.connect_protocol("echo", "/t/%61", &route_protocol_controller::tunnel);
        r.connect_protocol("echo", "/t/a", &route_protocol_controller::tunnel);
    }, "/t/a")
                  .find("duplicate CONNECT route registration"),
        std::string::npos);
}

TEST(Ruvia, route_failed_declarations_and_reentrant_module_dispatch_leave_no_bindings) {
    struct rejected_controller final {
        rejected_controller() {
            throw std::runtime_error("rejected route constructed its controller");
        }
        ruvia::http_response handle(ruvia::buffered_context&) const {
            return ruvia::response::text("unexpected");
        }
    };

    ruvia::test_app app;
    {
        const ruvia::test::controller_fixture fixture([&app](ruvia::routes& r) {
            r.get("/partial", &route_valid_controller::valid);
            (void)app.dispatch(ruvia::test_request::get("/partial"));
        });
        EXPECT_THROW(app.controller<decltype(fixture)::controller>(),
            std::logic_error);
    }

    struct ok_controller final {
        static void routes(ruvia::routes& r) {
            using method = ruvia::http_known_method;
            const auto handler = &rejected_controller::handle;
            EXPECT_THROW(r.add("not a token", "/ok", handler), std::invalid_argument);
            EXPECT_THROW(r.add("CONNECT", "/ok", handler), std::invalid_argument);
            EXPECT_THROW(r.on({}, "/ok", handler), std::invalid_argument);
            for (const auto bad : {method::get, method::connect, method::unknown, static_cast<method>(255)}) {
                EXPECT_THROW(r.on({method::get, method::post, bad}, "/ok", handler), std::invalid_argument);
            }
            auto group = r.group("/");
            EXPECT_THROW((void)group.use(ruvia::body_limit{0}), std::invalid_argument);
            EXPECT_THROW((void)group.use(ruvia::where("id", {})), std::invalid_argument);
            group.post("/ok", &route_valid_controller::valid);
        }
    };
    app.controller<ok_controller>();
    const auto response = app.dispatch(ruvia::test_request::post("/ok").body("accepted"));
    EXPECT_EQ(response.body(), "valid");
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/partial")).status(), ruvia::http_status::not_found);
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/ok")).status(), ruvia::http_status::method_not_allowed);
}

TEST(Ruvia, route_method_batch_snapshots_borrowed_inputs_and_isolates_per_method_state) {
    using method = ruvia::http_known_method;
    struct counted_route final {
        std::array<method, 2> methods_{method::get, method::post};
        std::array<char, sizeof("/items")> path_ = std::to_array("/items");
        int visits_{};

        counted_route() = default;
        counted_route(const counted_route&) = default;
        counted_route(counted_route&& source) noexcept {
            source.methods_.front() = method::delete_;
            source.path_[1] = 'x';
        }
        ruvia::http_response operator()(ruvia::buffered_context&) {
            return ruvia::response::text(std::to_string(++visits_));
        }
    };
    struct visit_header final {
        bool visited_{};
        ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
            c.response().overrides().header("X-Visit", std::exchange(visited_, true) ? "again" : "first");
            co_await next();
        }
    };

    ruvia::test_app app;
    struct api_controller final {
        static void routes(ruvia::routes& r) {
            auto group = r.group("/api");
            counted_route route;
            group.on(route.methods_, route.path_.data(), std::move(route), visit_header{});
        }
    };
    app.controller<api_controller>();
    const auto first = app.dispatch(ruvia::test_request::get("/api/items"));
    const auto other = app.dispatch(ruvia::test_request::post("/api/items"));
    const auto again = app.dispatch(ruvia::test_request::get("/api/items"));
    EXPECT_EQ(first.body(), "1");
    EXPECT_EQ(first.header("X-Visit"), "first");
    EXPECT_EQ(other.body(), "1");
    EXPECT_EQ(other.header("X-Visit"), "first");
    EXPECT_EQ(again.body(), "2");
    EXPECT_EQ(again.header("X-Visit"), "again");
    EXPECT_EQ(app.dispatch(ruvia::test_request::delete_("/api/items")).status(), ruvia::http_status::method_not_allowed);
}

TEST(Ruvia, route_test_apps_serve_only_their_named_controllers) {
    ruvia::test_app named;
    struct valid_controller final {
        static void routes(ruvia::routes& r) {
            r.get("/valid", &route_valid_controller::valid);
        }
    };
    named.controller<valid_controller>();
    ruvia::test_app unnamed;
    EXPECT_EQ(named.dispatch(ruvia::test_request::get("/valid")).status(), ruvia::http_status::ok);
    EXPECT_EQ(unnamed.dispatch(ruvia::test_request::get("/valid")).status(), ruvia::http_status::not_found);
}

}  // namespace route_conflict_tests
