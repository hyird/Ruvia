#include <array>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "route_test_state.h"
#include "ruvia/context.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
#include "ruvia/routes.h"
#include "ruvia/test_app.h"

namespace route_conflict_tests {

class route_conflict_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/conflict/:id/files", &route_conflict_controller::first);
        r.get("/conflict/:name/files", &route_conflict_controller::second);
    }

private:
    ruvia::task<ruvia::http_response> first(ruvia::buffered_context&) {
        co_return ruvia::response::text("first");
    }
    ruvia::task<ruvia::http_response> second(ruvia::buffered_context&) {
        co_return ruvia::response::text("second");
    }
};

class route_encoded_duplicate_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/dup/admin", &route_encoded_duplicate_controller::first);
        r.get("/dup/%61dmin", &route_encoded_duplicate_controller::second);
    }

private:
    ruvia::task<ruvia::http_response> first(ruvia::buffered_context&) {
        co_return ruvia::response::text("first");
    }
    ruvia::task<ruvia::http_response> second(ruvia::buffered_context&) {
        co_return ruvia::response::text("second");
    }
};

class route_protocol_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.connect_protocol("bad protocol", "/foo/:host/:port", &route_protocol_controller::tunnel);
    }

private:
    ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel&) {
        co_return;
    }
};

class route_dot_segment_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/a/../b", &route_dot_segment_controller::unreachable);
    }

private:
    ruvia::task<ruvia::http_response> unreachable(ruvia::buffered_context&) {
        co_return ruvia::response::text("unreachable");
    }
};

class route_valid_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/valid", &route_valid_controller::valid);
    }

private:
    ruvia::task<ruvia::http_response> valid(ruvia::buffered_context&) {
        co_return ruvia::response::text("valid");
    }
};

class duplicate_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/valid", &duplicate_controller::valid);
        r.get("/valid", &duplicate_controller::valid);
    }

private:
    ruvia::task<ruvia::http_response> valid(ruvia::buffered_context&) {
        co_return ruvia::response::text("valid");
    }
};

class report_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.add("REPORT", "/files/%61", &report_controller::valid);
        r.add("REPORT", "/files/a", &report_controller::valid);
    }

private:
    ruvia::task<ruvia::http_response> valid(ruvia::buffered_context&) {
        co_return ruvia::response::text("valid");
    }
};

using authorities = std::pair<const char*, const char*>;

class duplicate_connect_controller final {
public:
    static void routes(ruvia::routes& r) {
        const auto& [left, right] = ruvia::test::registration_state<authorities>::get();
        r.connect(left, &duplicate_connect_controller::tunnel);
        r.connect(right, &duplicate_connect_controller::tunnel);
    }

private:
    ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel&) {
        co_return;
    }
};

class extended_connect_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.connect_protocol("echo", "/t/%61", &extended_connect_controller::tunnel);
        r.connect_protocol("echo", "/t/a", &extended_connect_controller::tunnel);
    }

private:
    ruvia::task<void> tunnel(ruvia::upgraded_context&, ruvia::http_tunnel&) {
        co_return;
    }
};

template <typename controller_type>
[[nodiscard]] std::string startup_error(std::string_view target) {
    try {
        ruvia::test_app app;
        app.controller<controller_type>();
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
    EXPECT_NE(startup_error<duplicate_controller>("/valid").find("duplicate route registration"), std::string::npos);
}

TEST(Ruvia, route_static_conflicts_use_method_protocol_and_canonical_target) {
    EXPECT_NE(startup_error<report_controller>("/files/a").find("duplicate route registration"), std::string::npos);
    for (auto pair : {authorities{"EXAMPLE.test:0443", "example.test:443"}, authorities{"[2001:db8::1]:443", "[2001:db8:0:0:0:0:0:1]:443"}, authorities{"*", "*"}}) {
        const ruvia::test::registration_state scope(pair);
        EXPECT_NE(startup_error<duplicate_connect_controller>("/").find("duplicate CONNECT route registration"), std::string::npos) << pair.first;
    }
    EXPECT_NE(startup_error<extended_connect_controller>("/t/a").find("duplicate CONNECT route registration"), std::string::npos);
}

TEST(Ruvia, route_failed_declarations_and_reentrant_module_dispatch_leave_no_bindings) {
    class reentrant_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/partial", &reentrant_controller::partial);
            auto& app = ruvia::test::registration_state<ruvia::test_app>::get();
            (void)app.dispatch(ruvia::test_request::get("/partial"));
        }

    private:
        ruvia::http_response partial(ruvia::buffered_context&) {
            return ruvia::response::text("unexpected");
        }
    };
    ruvia::test_app app;
    {
        const ruvia::test::registration_state scope(app);
        EXPECT_THROW(app.controller<reentrant_controller>(), std::logic_error);
    }

    class rejected_controller final {
    public:
        static void routes(ruvia::routes& r) {
            using method = ruvia::http_known_method;
            const auto handler = &rejected_controller::handle;
            EXPECT_THROW(r.add("not a token", "/ok", handler), std::invalid_argument);
            EXPECT_THROW(r.add("CONNECT", "/ok", handler), std::invalid_argument);
            EXPECT_THROW(r.on({}, "/ok", handler), std::invalid_argument);
            for (const auto bad : {method::get, method::connect, method::unknown, static_cast<method>(255)}) {
                EXPECT_THROW(r.on({method::get, method::post, bad}, "/ok", handler), std::invalid_argument);
            }
        }

    private:
        struct construction_guard final {
            construction_guard() {
                throw std::runtime_error("rejected route constructed its controller");
            }
        } guard_;
        ruvia::http_response handle(ruvia::buffered_context&) const {
            return ruvia::response::text("unexpected");
        }
    };
    app.controller<rejected_controller>();

    class ok_controller final {
    public:
        static void routes(ruvia::routes& r) {
            auto group = r.group("/");
            EXPECT_THROW((void)group.use(ruvia::body_limit{0}), std::invalid_argument);
            EXPECT_THROW((void)group.use(ruvia::where("id", {})), std::invalid_argument);
            group.post("/ok", &ok_controller::valid);
        }

    private:
        ruvia::http_response valid(ruvia::buffered_context&) {
            return ruvia::response::text("valid");
        }
    };
    app.controller<ok_controller>();
    const auto response = app.dispatch(ruvia::test_request::post("/ok").body("accepted"));
    EXPECT_EQ(response.body(), "valid");
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/partial")).status(), ruvia::http_status::not_found);
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/ok")).status(), ruvia::http_status::method_not_allowed);
}

TEST(Ruvia, route_group_rejects_foreign_member_and_rolls_back_whole_controller) {
    class mixed_controller;
    class foreign_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/own", &foreign_controller::answer);
        }

    private:
        friend class mixed_controller;
        ruvia::http_response answer(ruvia::buffered_context&) {
            return ruvia::response::text("foreign");
        }
    };
    class mixed_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/partial", &mixed_controller::partial);
            auto group = r.group("/group");
            group.get("/foreign", &foreign_controller::answer);
        }

    private:
        ruvia::http_response partial(ruvia::buffered_context&) {
            return ruvia::response::text("partial");
        }
    };
    ruvia::test_app app;
    app.controller<foreign_controller>();
    EXPECT_THROW(app.controller<mixed_controller>(), std::invalid_argument);
    const auto own = app.dispatch(ruvia::test_request::get("/own"));
    EXPECT_EQ(own.body(), "foreign");
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/partial")).status(), ruvia::http_status::not_found);
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/group/foreign")).status(), ruvia::http_status::not_found);
}

TEST(Ruvia, route_method_batch_snapshots_borrowed_inputs_and_isolates_per_method_middleware) {
    using method = ruvia::http_known_method;
    struct visit_header final {
        std::array<method, 2> methods_{method::get, method::post};
        std::array<char, sizeof("/items")> path_ = std::to_array("/items");
        bool visited_{};

        visit_header() = default;
        visit_header(const visit_header&) = default;
        visit_header(visit_header&& source) noexcept {
            source.methods_.front() = method::delete_;
            source.path_[1] = 'x';
        }
        ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
            c.response().overrides().header("X-Visit", std::exchange(visited_, true) ? "again" : "first");
            co_await next();
        }
    };

    ruvia::test_app app;
    class api_controller final {
    public:
        static void routes(ruvia::routes& r) {
            auto group = r.group("/api");
            visit_header header;
            group.on(header.methods_, header.path_.data(), &api_controller::count, std::move(header));
        }

    private:
        int visits_{};
        ruvia::http_response count(ruvia::buffered_context&) {
            return ruvia::response::text(std::to_string(++visits_));
        }
    };
    app.controller<api_controller>();
    const auto first = app.dispatch(ruvia::test_request::get("/api/items"));
    const auto other = app.dispatch(ruvia::test_request::post("/api/items"));
    const auto again = app.dispatch(ruvia::test_request::get("/api/items"));
    EXPECT_EQ(first.body(), "1");
    EXPECT_EQ(first.header("X-Visit"), "first");
    EXPECT_EQ(other.body(), "2");
    EXPECT_EQ(other.header("X-Visit"), "first");
    EXPECT_EQ(again.body(), "3");
    EXPECT_EQ(again.header("X-Visit"), "again");
    EXPECT_EQ(app.dispatch(ruvia::test_request::delete_("/api/items")).status(), ruvia::http_status::method_not_allowed);
}

TEST(Ruvia, route_test_apps_serve_only_their_named_controllers) {
    ruvia::test_app named;
    named.controller<route_valid_controller>();
    ruvia::test_app unnamed;
    EXPECT_EQ(named.dispatch(ruvia::test_request::get("/valid")).status(), ruvia::http_status::ok);
    EXPECT_EQ(unnamed.dispatch(ruvia::test_request::get("/valid")).status(), ruvia::http_status::not_found);
}

}  // namespace route_conflict_tests
