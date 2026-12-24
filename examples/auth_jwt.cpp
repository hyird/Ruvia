// JWT auth: signing, verification, bearer-token middleware and protected
// routes.
// Run ruvia_example_auth_jwt on port 8085. POST /auth/token to issue a demo
// token; send it as Authorization: Bearer <token> to GET /auth/me.
// The demo issuer signs any ?sub= it is given without authenticating anyone;
// replace it with real authentication.

#include <array>
#include <chrono>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "credentials.h"
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/jwt.h"
#include "ruvia/middleware.h"

namespace {

inline constexpr std::array<ruvia::jwt_claim_view, 1> default_claims{{
    {.name_ = "scope", .value_ = "example"},
}};

ruvia::jwt_sign_options sign_options() {
    ruvia::jwt_sign_options options;
    options.key_ = ruvia::jwt_signing_key::hs256(example::signing_key());
    options.issuer_ = "ruvia-example";
    options.audience_ = "ruvia-api";
    options.expires_in_ = std::chrono::minutes(30);
    options.claims_ = default_claims;
    return options;
}

ruvia::jwt_verify_options verify_options(std::string_view token) {
    ruvia::jwt_verify_options options;
    options.token_ = token;
    options.key_ = ruvia::jwt_verifier::hs256(example::signing_key());
    options.issuer_ = "ruvia-example";
    options.audience_ = "ruvia-api";
    options.leeway_ = std::chrono::seconds(30);
    return options;
}

}  // namespace

// What an authenticated caller is, for the routes behind this middleware.
struct authenticated_user final {
    std::string_view subject_;
};

class jwt_auth_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        const auto authorization = c.request().unique_header("Authorization");
        const auto token = authorization.status_ == ruvia::unique_lookup_status::found ? ruvia::extract_bearer_token(authorization.value_) : std::nullopt;
        if (!token) {
            // RFC 9110 15.5.2: a 401 names the scheme that would succeed.
            c.response_overrides().header("WWW-Authenticate", "Bearer");
            c.respond(c.error_response({.status_ = ruvia::http_status::unauthorized, .code_ = "missing_token", .message_ = "missing bearer token"}));
            co_return;
        }

        // A rejected token is a routine value, not an exception, so a downstream
        // handler's exception still reaches on_error unchanged.
        auto verified = ruvia::verify_jwt(verify_options(*token));
        if (!verified.has_value()) {
            // RFC 6750 3.1: a presented but unusable token is invalid_token.
            c.response_overrides().header("WWW-Authenticate", R"(Bearer error="invalid_token")");
            c.respond(c.error_response({.status_ = ruvia::http_status::unauthorized, .code_ = "invalid_token", .message_ = "invalid bearer token"}));
            co_return;
        }

        // The payload and the value built from it stay owned by this coroutine
        // frame, which outlives the next() below -- that is what makes binding
        // by address safe and allocation-free.
        const auto payload = std::move(*verified);
        const authenticated_user user_value{.subject_ = payload.subject()};
        const auto binding = c.state().bind(user_value);
        co_await next_value();
    }
};

class auth_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/auth")

    RUVIA_ROUTES_BEGIN(auth_controller)
    RUVIA_POST("/token", token);
    RUVIA_GET("/me", me, jwt_auth_middleware);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> token(ruvia::buffered_context& c) {
        auto options = sign_options();
        options.subject_ = c.request().query("sub").value_or("example-user");
        auto jwt = ruvia::sign_jwt(options);
        if (!jwt.has_value()) {
            co_return c.error_response({.status_ = ruvia::http_status::internal_server_error, .code_ = "token_issue_failed", .message_ = "could not issue bearer token"});
        }
        co_return c.text(std::move(*jwt));
    }

    // The middleware published the verified identity as request state; the
    // handler reads it back by type, with no out-of-band channel.
    ruvia::task<ruvia::http_response> me(ruvia::buffered_context& c) {
        const auto& user_value = c.state().get<authenticated_user>();
        std::string reply;
        reply.append("authenticated as ");
        reply.append(user_value.subject_);
        reply.push_back('\n');
        co_return c.text(std::move(reply));
    }
};

int main() {
    try {
        (void)example::signing_key();
        ruvia::app().append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8085}}).set_workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install}).run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
