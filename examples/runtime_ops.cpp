// Runtime configuration & operational surface: dotenv, global/scoped middleware,
// compression, CORS, TLS/SNI/mTLS/auto-HTTPS, security headers, rate limits,
// health/readiness probes, trusted proxies, stats, lifecycle hooks, and callbacks.
// Run ruvia_example_runtime_ops on port 8087 (RUVIA_HTTP_PORT/RUVIA_PORT overrides).
// Try: GET /runtime, /admin/health, /admin/ready?db=down (503), /admin/stats, /admin/peer.
// Optional env: RUVIA_WORKERS, RUVIA_GZIP=true, RUVIA_CORS=true, RUVIA_TRUST_LOCAL_PROXY=true,
// RUVIA_TLS_CERT/KEY, RUVIA_TLS_PASSWORD, RUVIA_HTTPS_PORT, RUVIA_AUTO_HTTPS=true,
// RUVIA_SNI_HOST/CERT/KEY, RUVIA_TLS_CLIENT_CA, RUVIA_REQUIRE_CLIENT_CERT=true.

#include <chrono>
#include <cstdio>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "backend_config.h"
#include "ruvia/app.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/middleware.h"
#include "ruvia/routes.h"
#include "ruvia/security_middleware.h"
#include "ruvia/streaming.h"

namespace ruvia::examples::runtime_ops_example {

class global_header_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.response().edit().header("X-Runtime-Example", "true");
    }
};

class scoped_header_middleware final {
public:
    explicit scoped_header_middleware(std::string_view value) :
        value_(value) {}

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        co_await next_value();
        c.response().edit().header("X-Scoped-Example", value_);
    }

private:
    std::string value_;
};

class runtime_ops_controller final {
public:
    ruvia::task<ruvia::http_response> runtime(ruvia::buffered_context&) {
        co_return ruvia::response::text("runtime configured\n");
    }

    ruvia::task<ruvia::http_response> health(ruvia::buffered_context&) {
        co_return ruvia::response::health();
    }

    ruvia::task<ruvia::http_response> ready(ruvia::buffered_context& c) {
        const bool database_ready = c.request().query("db").value_or("up") != "down";
        co_return ruvia::response::readiness({
            .state_ = database_ready ? ruvia::readiness_state::ready : ruvia::readiness_state::unavailable,
            .unavailable_reason_ = "database is not ready",
        });
    }

    ruvia::task<ruvia::http_response> stats(ruvia::buffered_context&) {
        const auto s = ruvia::app().stats();
        co_return ruvia::response::text("connections=" + std::to_string(s.active_connections_) + " refused=" + std::to_string(s.connections_refused_) + " failures=" + std::to_string(s.connection_failures_) + '\n');
    }

    ruvia::task<ruvia::http_response> peer(ruvia::buffered_context& c) {
        const auto conn = c.transport().connection();
        co_return ruvia::response::text(std::string("proxy=") + (conn.via_trusted_proxy() ? "trusted" : "none") + " scheme=" + (conn.scheme() == ruvia::http_scheme::https ? "https" : "http") + " local_tls=" + (conn.tls() ? "yes\n" : "no\n"));
    }

    ruvia::task<void> fail_after_head(ruvia::stream_context& c) {
        auto writer = co_await c.response().stream_text().commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("the response has already started\n");
        throw std::runtime_error("example streaming producer failed");
    }
};

void runtime_ops_routes(ruvia::routes& r) {
    r.get("/runtime", &runtime_ops_controller::runtime);
    auto admin = r.group("/admin", ruvia::security_headers_middleware{});
    admin.get("/health", &runtime_ops_controller::health);
    admin.get("/ready", &runtime_ops_controller::ready, ruvia::rate_limit<10, 1000>{});
    admin.get("/stats", &runtime_ops_controller::stats);
    admin.get("/peer", &runtime_ops_controller::peer);
    admin.get("/fail-after-head", &runtime_ops_controller::fail_after_head);
}

ruvia::listen_config build_listener(const example::environment& env, std::uint16_t http_port) {
    auto primary = env.identity("RUVIA_TLS_CERT", "RUVIA_TLS_KEY");
    auto sni = env.identity("RUVIA_SNI_CERT", "RUVIA_SNI_KEY");
    const auto host = env.get("RUVIA_SNI_HOST");
    auto client_ca = env.path("RUVIA_TLS_CLIENT_CA");
    const bool require_client = env.get<bool>("RUVIA_REQUIRE_CLIENT_CERT").value_or(false);
    const bool redirect = env.get<bool>("RUVIA_AUTO_HTTPS").value_or(false);
    const auto https_port = env.get<std::uint16_t>("RUVIA_HTTPS_PORT");
    const auto password = env.get("RUVIA_TLS_PASSWORD");
    if (sni.has_value() != host.has_value()) {
        throw std::invalid_argument("set RUVIA_SNI_HOST, RUVIA_SNI_CERT and RUVIA_SNI_KEY together");
    }
    if (require_client && !client_ca) {
        throw std::invalid_argument("RUVIA_REQUIRE_CLIENT_CERT requires RUVIA_TLS_CLIENT_CA");
    }
    if (!primary && (sni || client_ca || redirect || https_port || password)) {
        throw std::invalid_argument("HTTPS settings require RUVIA_TLS_CERT and RUVIA_TLS_KEY");
    }
    if (!primary) {
        return {.address_ = "0.0.0.0", .service_ = ruvia::http_service{.port_ = http_port}};
    }
    if (password) {
        primary->private_key_password_.assign(*password);
    }
    ruvia::tls_fixed_identities identities{.primary_ = {.identity_ = std::move(*primary)}};
    if (sni) {
        identities.sni_.push_back({.host_ = std::string(*host), .identity_ = {.identity_ = std::move(*sni)}});
    }
    ruvia::https_service https{
        .port_ = https_port.value_or(8443),
        .tls_ = {.identities_ = std::move(identities), .client_certificates_ = {.ca_ = client_ca ? std::optional<ruvia::tls_trust_source>(ruvia::tls_ca_file{.path_ = std::move(*client_ca)}) : std::nullopt, .requirement_ = require_client ? ruvia::tls_client_certificate_requirement::required : ruvia::tls_client_certificate_requirement::optional}},
    };
    return {.service_ = ruvia::mixed_http_service{.http_port_ = http_port, .https_ = std::move(https), .auto_https_redirect_ = redirect}};
}

}  // namespace ruvia::examples::runtime_ops_example

int main() {
    using namespace ruvia::examples::runtime_ops_example;
    try {
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());
        app.use<global_header_middleware>();
        app.use_at<scoped_header_middleware>({.prefix_ = "/runtime"}, "configured");

        const auto http_port = env.get<std::uint16_t>("RUVIA_HTTP_PORT").value_or(env.get<std::uint16_t>("RUVIA_PORT").value_or(8087));
        std::optional<ruvia::compression_config> compression;
        if (env.get<bool>("RUVIA_GZIP").value_or(false)) {
            compression.emplace();
        }
        std::optional<ruvia::http_cors_policy_options> cors;
        if (env.get<bool>("RUVIA_CORS").value_or(false)) {
            ruvia::http_cors_policy_options policy;
            policy.allow_any_origin_ = true;
            policy.allowed_headers_ = {"content-type", "authorization"};
            policy.max_age_ = std::chrono::seconds(600);
            cors = std::move(policy);
        }
        if (env.get<bool>("RUVIA_TRUST_LOCAL_PROXY").value_or(false)) {
            app.set_trusted_proxies({.cidrs_ = {"127.0.0.1", "::1"}, .trust_x_forwarded_proto_ = true});
        }
        app.routes(runtime_ops_routes)
            .set_workers({.worker_count_ = env.get<std::uint32_t>("RUVIA_WORKERS").value_or(2), .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .set_server_config({.handler_timeout_ = std::chrono::seconds(30), .max_connections_per_worker_ = 10000, .max_requests_per_connection_ = 1000, .max_buffered_body_bytes_ = 16 * 1024 * 1024, .compression_ = std::move(compression), .cors_ = std::move(cors)})
            .set_rate_limit({.rule_ = {.max_requests_ = 100, .window_ = std::chrono::seconds(1)}})
            .append_listener(build_listener(env, http_port))
            .add_start_hook([] {
            std::puts("workers ready");
        })
            .add_stop_hook([] {
            std::puts("admission closed");
        })
            .set_callbacks({
                .access_ = [](const ruvia::access_log_record& r) noexcept {
            std::printf("%.*s %.*s in %llu us\n", static_cast<int>(r.method().size()), r.method().data(), static_cast<int>(r.path().size()), r.path().data(), static_cast<unsigned long long>(r.duration_micros()));
        },
                .connection_failure_ = [](const ruvia::connection_failure_record& r) noexcept {
            try {
                std::fprintf(stderr, "connection failed: %s\n", ruvia::exception_text(r.exception()).c_str());
            } catch (...) {
                std::fputs("connection failed\n", stderr);
            }
        },
            })
            .run();
    } catch (...) {
        std::fprintf(stderr, "%s\n", ruvia::exception_text(std::current_exception()).c_str());
        return 1;
    }
}
