// Runtime configuration: dotenv, app-wide middleware via application::use, memory
// pool, timeouts, limits, compression and optional TLS. Typed Env::get<T>()
// returns nullopt only when a variable is absent; malformed values fail fast.
// Run ruvia_example_runtime_config and GET http://127.0.0.1:8087/runtime.
// RUVIA_HTTP_PORT/PORT and RUVIA_WORKERS override the listener and worker count.
// RUVIA_GZIP=true enables negotiated gzip/Brotli/zstd; RUVIA_CORS=true enables
// the CORS policy below. A .env file is optional and preserves existing values.
// For HTTPS, set RUVIA_TLS_CERT/KEY and optionally RUVIA_HTTPS_PORT (8443).
// RUVIA_TLS_CLIENT_CA supplies a client CA; RUVIA_REQUIRE_CLIENT_CERT=true
// requires mTLS. SNI uses RUVIA_SNI_HOST/CERT/KEY. RUVIA_AUTO_HTTPS=true redirects
// plain HTTP. Never replace certificate verification with an insecure policy.

#include <chrono>
#include <exception>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"

// Registered app-wide below (application::use): one instance per worker runs before the
// controller and route middlewares of EVERY matched route, in use() order.
// Requests that match no route (404/405) skip it: only a middleware declaring
// `static constexpr bool ruvia_runs_on_unmatched_requests = true;` wraps those.
class global_header_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Runtime-Example", "true");
    }
};

class scoped_header_middleware final {
public:
    explicit scoped_header_middleware(std::string_view value) :
        value_(value) {}

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.edit_response().header("X-Scoped-Example", value_);
    }

private:
    std::string value_;
};

class runtime_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/runtime")
    RUVIA_ROUTES_BEGIN(runtime_controller)
    RUVIA_GET("/", runtime);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> runtime(ruvia::context& c) {
        co_return c.text("runtime configured\n");
    }
};

int main() {
    try {
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env_value(&app.env());
        app.use<global_header_middleware>();
        // Runs on requests whose path is under /runtime; scope membership is
        // compiled into the route plan. Constructor arguments are owned by the
        // registration and materialized separately on each worker.
        app.use_at<scoped_header_middleware>({.prefix_ = "/runtime"}, "configured");

        const auto http_port = env_value.get<std::uint16_t>("RUVIA_HTTP_PORT").value_or(env_value.get<std::uint16_t>("RUVIA_PORT").value_or(8087));
        std::optional<ruvia::compression_config> compression;
        if (env_value.get<bool>("RUVIA_GZIP").value_or(false)) {
            compression.emplace();
        }
        std::optional<ruvia::http_cors_policy_options> cors;
        if (env_value.get<bool>("RUVIA_CORS").value_or(false)) {
            ruvia::http_cors_policy_options policy;
            policy.allow_any_origin_ = true;
            policy.allowed_headers_ = {"content-type", "authorization"};
            policy.max_age_ = std::chrono::seconds(600);
            cors = std::move(policy);
        }
        app.set_workers({
            .worker_count_ = env_value.get<std::uint32_t>("RUVIA_WORKERS").value_or(2),
            .process_signal_handlers_ = ruvia::process_signal_handler_policy::install,
        });
        app.set_server_config({
            .idle_timeout_ = std::chrono::seconds(75),
            .connection_scan_interval_ = std::chrono::seconds(1),
            .request_header_timeout_ = std::chrono::seconds(60),
            .request_body_timeout_ = std::chrono::seconds(60),
            .write_timeout_ = std::chrono::seconds(60),
            .max_connections_per_worker_ = 10000,
            .max_requests_per_connection_ = 1000,
            .max_buffered_body_bytes_ = 16 * 1024 * 1024,
            .max_websocket_message_bytes_ = 16 * 1024 * 1024,
            .compression_ = std::move(compression),
            .cors_ = std::move(cors),
        });

        auto primary = env_value.identity("RUVIA_TLS_CERT", "RUVIA_TLS_KEY");
        auto sni = env_value.identity("RUVIA_SNI_CERT", "RUVIA_SNI_KEY");
        const auto host = env_value.get("RUVIA_SNI_HOST");
        auto client_ca = env_value.path("RUVIA_TLS_CLIENT_CA");
        const bool require_client = env_value.get<bool>("RUVIA_REQUIRE_CLIENT_CERT").value_or(false);
        const bool redirect = env_value.get<bool>("RUVIA_AUTO_HTTPS").value_or(false);
        const auto https_port = env_value.get<std::uint16_t>("RUVIA_HTTPS_PORT");
        const auto password = env_value.get("RUVIA_TLS_PASSWORD");
        if (sni.has_value() != host.has_value()) {
            throw std::invalid_argument("set RUVIA_SNI_HOST, RUVIA_SNI_CERT and RUVIA_SNI_KEY together");
        }
        if (require_client && !client_ca) {
            throw std::invalid_argument("RUVIA_REQUIRE_CLIENT_CERT requires RUVIA_TLS_CLIENT_CA");
        }
        if (!primary && (sni || client_ca || redirect || https_port || password)) {
            throw std::invalid_argument("HTTPS settings require RUVIA_TLS_CERT and RUVIA_TLS_KEY");
        }
        if (primary) {
            if (password) {
                primary->private_key_password_.assign(*password);
            }
            ruvia::tls_fixed_identities identities{.primary_ = std::move(*primary)};
            if (sni) {
                identities.sni_.push_back({
                    .host_ = std::string(*host),
                    .identity_ = std::move(*sni),
                });
            }
            ruvia::listen_config listener_value{
                .address_ = "0.0.0.0",
                .http_ = http_port,
                .https_ = https_port.value_or(8443),
                .tls_ = {.identities_ = std::move(identities)},
                .auto_https_redirect_ = redirect,
            };
            if (client_ca) {
                listener_value.tls_.client_certificates_.ca_file_ = std::move(client_ca);
                listener_value.tls_.client_certificates_.requirement_ = require_client ? ruvia::tls_client_certificate_requirement::required : ruvia::tls_client_certificate_requirement::optional;
            }
            app.append_listener(std::move(listener_value));
        } else {
            app.append_listener({
                .address_ = "0.0.0.0",
                .http_ = http_port,
            });
        }

        app.run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
