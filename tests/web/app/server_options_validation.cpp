#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <asio.hpp>
#include <asio/ssl.hpp>
#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/ocsp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/request_stream.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/tls_certificate_store.h"
#include "ruvia/worker_ref.h"

namespace listener_contract {

using namespace ruvia;

template <typename service>
concept redirects = requires(service& value) { value.auto_https_redirect_ = true; };
template <typename service>
concept custom_alpn = requires(service& value) { value.alpn_ = {"echo/1"}; };
template <typename service>
concept http_dispatchable = requires(service& value) {
    { value.dispatch_ } -> std::same_as<http_dispatch&>;
};
template <typename service, typename transport>
concept accepts_transport = requires(service& value, transport option) { value.transport_ = option; };
template <typename service>
concept accepts_tls = requires(service& value, server_tls_config tls) { value.tls_ = std::move(tls); };
template <typename service>
concept allows_proxy_flag = requires(service& value) { value.proxy_protocol_ = true; };

static_assert(std::constructible_from<listener_service, http_service> && std::constructible_from<listener_service, https_service> && std::constructible_from<listener_service, mixed_http_service> && std::constructible_from<listener_service, connection_service>);
static_assert(redirects<mixed_http_service> && !redirects<http_service> && !redirects<https_service> && !redirects<connection_service> && !redirects<connection_tls>);
static_assert(custom_alpn<connection_tls> && !custom_alpn<server_tls_config> && !custom_alpn<connection_service> && !custom_alpn<https_service> && !custom_alpn<http_service>);
static_assert(http_dispatchable<http_service> && http_dispatchable<https_service> && !http_dispatchable<connection_service>);
static_assert(accepts_tls<https_service> && !accepts_tls<http_service> && !accepts_tls<listen_config>);
static_assert(accepts_transport<https_service, proxy_protocol> && !allows_proxy_flag<https_service> && !allows_proxy_flag<mixed_http_service> && !allows_proxy_flag<listen_config>);
#if defined(RUVIA_ENABLE_HTTP3)
static_assert(accepts_transport<https_service, http3_service> && !accepts_transport<http_service, http3_service> && !accepts_transport<connection_service, http3_service> && !accepts_transport<connection_tls, http3_service>);
static_assert(!std::constructible_from<listener_service, http3_service> && !allows_proxy_flag<http3_service> && !accepts_transport<proxy_protocol, http3_service>);
#endif

}  // namespace listener_contract

namespace server_options_callback_tests {

struct reentrant_target final {
    int* destroyed_;
    explicit reentrant_target(int& d) noexcept :
        destroyed_(&d) {}
    reentrant_target(reentrant_target&& o) noexcept :
        destroyed_(std::exchange(o.destroyed_, nullptr)) {
        (void)ruvia::app().worker_refs();
    }
    ~reentrant_target() {
        if (destroyed_) {
            (void)ruvia::app().stats();
            (void)ruvia::app().worker_refs();
            ++*destroyed_;
        }
    }
    void operator()() const {}
    ruvia::task<void> operator()(ruvia::web_worker_context&) const {
        co_return;
    }
    void operator()(const ruvia::access_log_record&) const noexcept {}
    void operator()(const ruvia::connection_failure_record&) const noexcept {}
    ruvia::task<ruvia::http_response> operator()(ruvia::context&, ruvia::http_error_view) const {
        co_return ruvia::response::text("error");
    }
    ruvia::task<ruvia::http_response> operator()(ruvia::context&) const {
        co_return ruvia::response::text("not found");
    }
};

TEST(Ruvia, application_callbacks_and_hooks_retire_outside_lock_own_state_and_reject_nulls) {
    auto& app = ruvia::app();
    int access_destroyed = 0, failure_destroyed = 0, hooks_destroyed = 0;
    const auto make_cbs = [&] {
        return ruvia::http_server_callbacks{.access_ = reentrant_target(access_destroyed), .connection_failure_ = reentrant_target(failure_destroyed)};
    };
    app.set_callbacks(make_cbs()).set_callbacks(make_cbs());
    EXPECT_TRUE(access_destroyed == 1 && failure_destroyed == 1);
    app.set_callbacks({});
    app.add_start_hook(reentrant_target(hooks_destroyed)).add_start_hook(reentrant_target(hooks_destroyed)).clear_start_hooks().add_stop_hook(reentrant_target(hooks_destroyed)).clear_stop_hooks().on_error(ruvia::http_error_handler(reentrant_target(hooks_destroyed))).clear_error_handler().on_not_found(ruvia::http_not_found_handler(reentrant_target(hooks_destroyed))).clear_not_found_handler();
    app.add_background_task(reentrant_target(hooks_destroyed)).clear_background_tasks();
    EXPECT_TRUE(access_destroyed == 2 && failure_destroyed == 2 && hooks_destroyed == 6);

    const auto check_owned = [](auto&& build) {
        std::weak_ptr<int> weak;
        {
            auto sp = std::make_shared<int>(1);
            weak = sp;
            auto cb = build(sp);
            sp.reset();
            EXPECT_FALSE(weak.expired());
        }
        EXPECT_TRUE(weak.expired());
    };
    check_owned([](auto sp) {
        return ruvia::access_log_callback([sp, g = std::make_unique<int>(2)](const ruvia::access_log_record&) noexcept {
            (void)sp;
            (void)g;
        });
    });
    check_owned([](auto sp) {
        return ruvia::connection_failure_callback([sp](const ruvia::connection_failure_record&) noexcept {
            (void)sp;
        });
    });
    check_owned([](auto sp) {
        return ruvia::http_error_handler([sp](ruvia::context&, ruvia::http_error_view) -> ruvia::task<ruvia::http_response> {
            (void)sp;
            co_return ruvia::http_response{};
        });
    });
    check_owned([](auto sp) {
        return ruvia::http_not_found_handler([sp](ruvia::context&) -> ruvia::task<ruvia::http_response> {
            (void)sp;
            co_return ruvia::http_response{};
        });
    });

    void (*null_hook)() = nullptr;
    void (*null_access)(const ruvia::access_log_record&) noexcept = nullptr;
    ruvia::task<ruvia::http_response> (*null_error)(ruvia::context&, ruvia::http_error_view) = nullptr;
    EXPECT_TRUE(!ruvia::app_hook(null_hook) && !ruvia::access_log_callback(std::move(null_access)) && !ruvia::http_error_handler(null_error));

    struct retire_probe final {
        int* d_;
        bool* empty_;
        ruvia::access_log_callback* owner_;
        bool armed_{true};
        retire_probe(int& d, bool& e, ruvia::access_log_callback& o) noexcept :
            d_(&d),
            empty_(&e),
            owner_(&o) {}
        retire_probe(retire_probe&& o) noexcept :
            d_(o.d_),
            empty_(o.empty_),
            owner_(o.owner_),
            armed_(std::exchange(o.armed_, false)) {}
        ~retire_probe() noexcept {
            if (armed_) {
                ++*d_;
                if ((*empty_ = !*owner_)) {
                    *owner_ = nullptr;
                }
            }
        }
    };
    int probe_destroyed = 0;
    bool owner_empty = false;
    ruvia::access_log_callback cb;
    cb = [g = retire_probe(probe_destroyed, owner_empty, cb)](const ruvia::access_log_record&) noexcept {
        (void)g;
    };
    cb = nullptr;
    EXPECT_TRUE(!cb && owner_empty && probe_destroyed == 1);

    app.clear_listeners();
    EXPECT_THROW(app.set_listeners(std::initializer_list<ruvia::listen_config>{}), std::invalid_argument);
    EXPECT_THROW(app.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8080}}, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8080}}}), std::invalid_argument);
    app.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8080}}, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8081}}}).clear_listeners();
    EXPECT_THROW(app.add_start_hook(ruvia::app_hook{}), std::invalid_argument);
    EXPECT_THROW(app.add_stop_hook(ruvia::app_hook{}), std::invalid_argument);
    EXPECT_THROW(app.add_background_task(ruvia::app_background_task{}), std::invalid_argument);
    EXPECT_THROW(app.on_error(ruvia::http_error_handler{nullptr}), std::invalid_argument);
    EXPECT_THROW(app.on_not_found(ruvia::http_not_found_handler{nullptr}), std::invalid_argument);
    app.add_start_hook([] {}).clear_start_hooks().add_stop_hook([] {}).clear_stop_hooks().on_error([](ruvia::context&, ruvia::http_error_view info) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::error(info);
    }).clear_error_handler()
        .on_not_found([](ruvia::context&) -> ruvia::task<ruvia::http_response> {
        co_return ruvia::response::text("missing");
    }).clear_not_found_handler();
}

TEST(Ruvia, listener_and_tls_config_validation_matrix) {
    auto& app = ruvia::app();
    app.clear_listeners();
    const ruvia::tls_server_identity_config primary{.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = "cert.pem", .private_key_file_ = "key.pem"}}}, other{.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = "other.pem", .private_key_file_ = "other.key"}}};
    const auto reject_listen = [&](ruvia::listen_config cfg) {
        EXPECT_THROW(app.append_listener(std::move(cfg)), std::invalid_argument);
    };
    const auto reject_tls = [&](ruvia::server_tls_config tls) {
        reject_listen({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = 8443, .tls_ = std::move(tls)}});
    };

    const std::string bad_addr("127.0.0.1\0bad", 13);
    for (auto cfg : std::initializer_list<ruvia::listen_config>{
             {.address_ = {}, .service_ = ruvia::http_service{.port_ = 8080}},
             {.address_ = "localhost", .service_ = ruvia::http_service{.port_ = 8080}},
             {.address_ = bad_addr, .service_ = ruvia::http_service{.port_ = 8080}},
             {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 0}},
             {.service_ = ruvia::https_service{.port_ = 8443}},
             {.service_ = ruvia::mixed_http_service{.http_port_ = 0, .https_ = {.port_ = 8443, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary}}}}},
#if defined(RUVIA_ENABLE_HTTP3)
             {.service_ = ruvia::https_service{.port_ = 8443, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary}}, .transport_ = ruvia::http3_service{.port_ = 0}}},
             {.service_ = ruvia::https_service{.port_ = 8443, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary}}, .transport_ = ruvia::http3_service{.port_ = 8443, .alt_svc_max_age_ = std::chrono::seconds{0}}}},
#endif
         }) {
        reject_listen(std::move(cfg));
    }
    EXPECT_THROW(app.set_workers({.process_signal_handlers_ = static_cast<ruvia::process_signal_handler_policy>(0xFF)}), std::invalid_argument);

    const auto store = std::make_shared<ruvia::tls_certificate_store>();
    const auto selector = std::make_shared<const ruvia::tls_certificate_selector>([](const ruvia::tls_certificate_selection&) -> std::optional<ruvia::tls_certificate_selection_result> {
        return std::nullopt;
    });
    for (auto tls : std::initializer_list<ruvia::server_tls_config>{
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = "cert.pem"}}}}},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_pem{.certificate_chain_pem_ = "pem"}}}}},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_pem{.private_key_pem_ = "pem"}}}}},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary}, .client_certificates_ = {.requirement_ = ruvia::tls_client_certificate_requirement::required}},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary}, .client_certificates_ = {.ca_ = ruvia::tls_ca_pem{.pem_ = ""}}},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary}, .minimum_version_ = static_cast<ruvia::tls_version>(0)},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary}, .max_outgoing_records_ = 0},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary}, .max_outgoing_records_ = (std::uint64_t{1} << 23) + 1},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary, .sni_ = {{.host_ = "Example.com", .identity_ = other}, {.host_ = "example.COM", .identity_ = primary}}}},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary, .sni_ = {{.host_ = "*.Example.com", .identity_ = other}, {.host_ = "*.example.COM", .identity_ = other}}}},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary, .local_addresses_ = {{.address_ = "127.0.0.2"}}}},
             {.identities_ = ruvia::tls_fixed_identities{.primary_ = primary, .local_addresses_ = {{.address_ = "127.0.0.2", .identity_ = primary}, {.address_ = "::ffff:127.0.0.2", .identity_ = primary}}}},
             {.identities_ = ruvia::tls_stored_identity{.id_ = 1}}, {.identities_ = ruvia::tls_stored_identity{.store_ = store}},
             {.identities_ = ruvia::tls_selected_identities{.select_ = selector}}, {.identities_ = ruvia::tls_selected_identities{.store_ = store}}
         }) {
        reject_tls(std::move(tls));
    }
    for (const char* host : {"", "example.com:443", "127.0.0.1", "*", "a.*.example.com", "w*.example.com", "*.example.com.", "*.127.0.0.1"}) {
        reject_tls({.identities_ = ruvia::tls_fixed_identities{.primary_ = primary, .sni_ = {{.host_ = host, .identity_ = other}}}});
    }
    for (const char* addr : {"", "localhost", "127.0.0.1:443", "0.0.0.0", "::", "::ffff:0.0.0.0"}) {
        reject_tls({.identities_ = ruvia::tls_fixed_identities{.primary_ = primary, .local_addresses_ = {{.address_ = addr, .identity_ = primary}}}});
    }

    const std::string expected(80, 's');
    std::optional<ruvia::server_tls_config> owned;
    {
        std::string pw(expected);
        owned.emplace(ruvia::server_tls_config{.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = "cert.pem", .private_key_file_ = "key.pem"}, .private_key_password_ = pw}}}});
        pw.assign(pw.size(), 'x');
    }
    EXPECT_EQ(std::get<ruvia::tls_fixed_identities>(owned->identities_).primary_.identity_.private_key_password_, expected);
}

}  // namespace server_options_callback_tests

namespace route_middleware_config_test {

template <int a, int b = 0>
struct typed_header_mw final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        co_await next();
        c.response().edit().header(b == 0 ? (a == 0 ? "X-Plain" : "X-Config") : "X-Config-Pair", b == 0 ? (a == 0 ? "on" : (a == 2 ? "two" : "other")) : (a == 10 && b == 1000 ? "ok" : "bad"));
    }
};

struct response_middleware final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) {
        c.response().set(ruvia::response::text("returned by middleware", {.status_ = ruvia::http_status::accepted}));
        co_return;
    }
};

struct middleware_lifetime_observation final {
    unsigned live_{}, constructed_{}, destroyed_{};
};

struct lifetime_middleware final {
    std::shared_ptr<middleware_lifetime_observation> obs_;
    lifetime_middleware(std::shared_ptr<middleware_lifetime_observation> obs, bool fail) :
        obs_(std::move(obs)) {
        if (fail) {
            throw std::runtime_error("middleware construction failed");
        }
        ++obs_->live_;
        ++obs_->constructed_;
    }
    ~lifetime_middleware() {
        --obs_->live_;
        ++obs_->destroyed_;
    }
    ruvia::task<void> invoke(ruvia::context&, ruvia::next& next) {
        co_await next();
    }
};

class configured_by_type_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto g = r.group("/route-config");
        g.get("/one", &configured_by_type_controller::one, typed_header_mw<2>{});
        g.get("/two", &configured_by_type_controller::one, typed_header_mw<10, 1000>{});
        g.get("/limited", &configured_by_type_controller::one, ruvia::rate_limit({.max_requests_ = 10, .window_ = std::chrono::minutes(1)}));
        g.post("/small", &configured_by_type_controller::echo_body, ruvia::body_limit{16});
        g.post("/small-decoded", &configured_by_type_controller::echo_body, ruvia::body_limit{64});
        g.post("/default", &configured_by_type_controller::echo_body);
        g.get("/answered", &configured_by_type_controller::one, response_middleware{});
        g.post("/mixed", &configured_by_type_controller::mixed, typed_header_mw<2>{}, typed_header_mw<0>{}, ruvia::body_limit{32}, ruvia::rate_limit(ruvia::rate_limit_rule::per_second(10)));
    }

private:
    ruvia::task<ruvia::http_response> one(ruvia::buffered_context&) {
        co_return ruvia::response::text("one");
    }
    ruvia::task<ruvia::http_response> mixed(ruvia::buffered_context&) {
        co_return ruvia::response::text("mixed");
    }
    ruvia::task<ruvia::http_response> echo_body(ruvia::buffered_context& c) {
        co_return ruvia::response::body(co_await c.body().read_text());
    }
};

class stacked_rate_limit_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto g = r.group("/stacked-limit", ruvia::rate_limit({.max_requests_ = 4, .window_ = std::chrono::minutes(1)}));
        g.get("/same", &stacked_rate_limit_controller::limited, ruvia::rate_limit({.max_requests_ = 4, .window_ = std::chrono::minutes(1)}));
        g.get("/looser", &stacked_rate_limit_controller::limited, ruvia::rate_limit({.max_requests_ = 6, .window_ = std::chrono::minutes(1)}));
        g.get("/fast", &stacked_rate_limit_controller::limited, ruvia::rate_limit({.max_requests_ = 1, .window_ = std::chrono::seconds(2)}));
        g.get("/slow", &stacked_rate_limit_controller::limited, ruvia::rate_limit({.max_requests_ = 2, .window_ = std::chrono::seconds(5)}));
    }

private:
    ruvia::task<ruvia::http_response> limited(ruvia::buffered_context&) {
        co_return ruvia::response::text("limited");
    }
};

template <typename mw>
concept can_host_use = requires(ruvia::test_app& app) { app.use<mw>(); };
template <typename mw>
concept can_host_use_at = requires(ruvia::test_app& app) { app.use_at<mw>({.prefix_ = "/route-config"}); };

TEST(Ruvia, route_middleware_type_config_body_limits_and_short_circuit_response) {
    static_assert(!ruvia::middleware<ruvia::body_limit> && ruvia::route_policy<ruvia::body_limit>);
    static_assert(!can_host_use<ruvia::body_limit> && !can_host_use_at<ruvia::body_limit>);
    ruvia::test_app app;
    app.controller<configured_by_type_controller>();

    const auto one = app.dispatch(ruvia::test_request::get("/route-config/one")), two = app.dispatch(ruvia::test_request::get("/route-config/two")), mixed = app.dispatch(ruvia::test_request::post("/route-config/mixed").body("x")), answered = app.dispatch(ruvia::test_request::get("/route-config/answered"));
    EXPECT_TRUE(one.header("X-Config") == "two" && two.header("X-Config-Pair") == "ok" && mixed.status() == ruvia::http_status::ok && mixed.body() == "mixed" && mixed.header("X-Plain") == "on" && mixed.header("X-Config") == "two" && answered.status() == ruvia::http_status::accepted && answered.body() == "returned by middleware");

    const auto small_ok = app.dispatch(ruvia::test_request::post("/route-config/small").body("0123456789")), default_ok = app.dispatch(ruvia::test_request::post("/route-config/default").body(std::string(64, 'x')));
    const std::string plain(4096, 'x');
    const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, plain, {.max_encoded_bytes_ = 64});
    ASSERT_TRUE(encoded.has_value());
    const auto decoded_ok = app.dispatch(ruvia::test_request::post("/route-config/default").set_header("Content-Encoding", "gzip").body(*encoded));
    EXPECT_TRUE(small_ok.body() == "0123456789" && app.dispatch(ruvia::test_request::post("/route-config/small").body(std::string(64, 'x'))).status() == ruvia::http_status::content_too_large && default_ok.body().size() == 64U && app.dispatch(ruvia::test_request::post("/route-config/small-decoded").set_header("Content-Encoding", "gzip").body(*encoded)).status() == ruvia::http_status::content_too_large && decoded_ok.body() == plain);
}

TEST(Ruvia, route_rate_limits_error_handler_stacking_and_middleware_lifetime) {
    using namespace std::chrono_literals;
    {
        ruvia::test_app app;
        app.controller<configured_by_type_controller>();
        int calls = 0;
        app.on_error([&calls](ruvia::context&, ruvia::http_error_view err) -> ruvia::task<ruvia::http_response> {
            ++calls;
            auto r = ruvia::response::text(err.code(), {.status_ = err.status()});
            r.header("Cache-Control", "public, max-age=60");
            co_return r;
        });
        for (int i = 0; i < 10; ++i) {
            (void)app.dispatch(ruvia::test_request::get("/route-config/limited"));
        }
        const auto rej = app.dispatch(ruvia::test_request::get("/route-config/limited"));
        EXPECT_TRUE(calls == 1 && rej.status() == ruvia::http_status::too_many_requests && rej.body() == "too_many_requests" && rej.header("Retry-After").has_value() && rej.header("Cache-Control") == "no-store" && rej.header("X-RateLimit-Limit") == "10");
    }
    {
        ruvia::test_app app;
        app.controller<stacked_rate_limit_controller>();
        for (const auto target : {"/stacked-limit/same", "/stacked-limit/looser"}) {
            for (int i = 0; i < 4; ++i) {
                EXPECT_EQ(app.dispatch(ruvia::test_request::get(target)).status(), ruvia::http_status::ok);
            }
            const auto rej = app.dispatch(ruvia::test_request::get(target));
            EXPECT_TRUE(rej.status() == ruvia::http_status::too_many_requests && rej.header("X-RateLimit-Limit") == "4");
        }
    }
    {
        const std::chrono::steady_clock::time_point t0{1h};
        ruvia::test_app app;
        app.controller<stacked_rate_limit_controller>();
        const auto go = [&](std::string_view p, std::chrono::milliseconds dt) {
            return app.dispatch(ruvia::test_request::get(p).arrival(t0 + dt));
        };
        EXPECT_EQ(go("/stacked-limit/fast", 0s).status(), ruvia::http_status::ok);
        const auto fast_rej = go("/stacked-limit/fast", 1s);
        EXPECT_TRUE(fast_rej.status() == ruvia::http_status::too_many_requests && fast_rej.header("Retry-After") == "2" && go("/stacked-limit/slow", 2s).status() == ruvia::http_status::ok && go("/stacked-limit/fast", 3s).status() == ruvia::http_status::ok && go("/stacked-limit/slow", 4s).status() == ruvia::http_status::ok);
        const auto slow_rej = go("/stacked-limit/slow", 6500ms);
        EXPECT_TRUE(slow_rej.status() == ruvia::http_status::too_many_requests && slow_rej.header("Retry-After") == "1" && go("/stacked-limit/slow", 7500ms).status() == ruvia::http_status::ok);
    }

    const auto obs = std::make_shared<middleware_lifetime_observation>();
    {
        ruvia::test_app app;
        app.controller<configured_by_type_controller>().use<lifetime_middleware>(obs, false).use<lifetime_middleware>(obs, true);
        EXPECT_THROW((void)app.dispatch(ruvia::test_request::get("/route-config/one")), std::runtime_error);
        EXPECT_TRUE(obs->constructed_ == 1U && obs->destroyed_ == 1U && obs->live_ == 0U);
    }
    {
        ruvia::test_app app;
        app.controller<configured_by_type_controller>().use<lifetime_middleware>(obs, false).use_at<lifetime_middleware>({.prefix_ = "/route-config"}, obs, false);
        EXPECT_TRUE(obs.use_count() == 3L && app.dispatch(ruvia::test_request::get("/route-config/one")).status() == ruvia::http_status::ok && obs->live_ == 2U);
        const auto running_count = obs.use_count();
        EXPECT_THROW(app.use<lifetime_middleware>(obs, false), std::logic_error);
        EXPECT_EQ(obs.use_count(), running_count);
    }
    EXPECT_TRUE(obs->live_ == 0U && obs.use_count() == 1L);
}

}  // namespace route_middleware_config_test

namespace {

using namespace std::chrono_literals;
using tls_stream = asio::ssl::stream<asio::ip::tcp::socket>;
template <typename T, auto Fn>
using o_ptr = std::unique_ptr<T, decltype(Fn)>;

struct ocsp_runtime final {
    ruvia::blocking_pool pool_{{.thread_count_ = 1, .queue_capacity_ = 64}};
    asio::io_context io1_, io2_;
    ruvia::worker_attachment a1_{ruvia::worker_attachment(io1_, {.blocking_pool_ = &pool_})}, a2_{ruvia::worker_attachment(io2_, {.blocking_pool_ = &pool_})};
    std::array<ruvia::worker_ref, 2> loops_{a1_.worker(), a2_.worker()};
    std::jthread t1_{[this] {
        a1_.run();
    }},
        t2_{[this] {
        a2_.run();
    }};
    ~ocsp_runtime() {
        a1_.request_stop();
        a2_.request_stop();
    }
};

struct issued_identity final {
    ruvia::test::scoped_temp_directory dir_{"ruvia-ocsp-tls"};
    X509* issuer_cert_;
    EVP_PKEY* issuer_key_;
    o_ptr<X509, X509_free> cert_{nullptr, X509_free};
    std::filesystem::path cert_file_{dir_.path() / "cert.pem"}, key_file_{dir_.path() / "key.pem"};

    issued_identity(ruvia::test::tls_identity& issuer, const char* cn, long serial) :
        issuer_cert_(SSL_CTX_get0_certificate(issuer.context_.native_handle())),
        issuer_key_(SSL_CTX_get0_privatekey(issuer.context_.native_handle())) {
        std::filesystem::permissions(dir_.path(), std::filesystem::perms::owner_all);
        o_ptr<EVP_PKEY, EVP_PKEY_free> key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), EVP_PKEY_free);
        cert_.reset(X509_new_ex(nullptr, nullptr));
        const o_ptr<X509_NAME, X509_NAME_free> sub(X509_NAME_new(), X509_NAME_free);
        if (!key || !cert_ || !sub || X509_set_version(cert_.get(), 2) != 1 || ASN1_INTEGER_set(X509_get_serialNumber(cert_.get()), serial) != 1 || !X509_gmtime_adj(X509_getm_notBefore(cert_.get()), -60) || !X509_gmtime_adj(X509_getm_notAfter(cert_.get()), 86400) || X509_set_pubkey(cert_.get(), key.get()) != 1 || X509_NAME_add_entry_by_txt(sub.get(), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn), -1, -1, 0) != 1 || X509_set_subject_name(cert_.get(), sub.get()) != 1 || X509_set_issuer_name(cert_.get(), X509_get_subject_name(issuer_cert_)) != 1 || ruvia::test::sign_tls_certificate(cert_.get(), issuer_key_) <= 0) {
            throw std::runtime_error("cannot generate OCSP leaf identity");
        }
        const o_ptr<BIO, BIO_free> co(BIO_new_file(cert_file_.string().c_str(), "w"), BIO_free), ko(BIO_new_file(key_file_.string().c_str(), "w"), BIO_free);
        if (!co || PEM_write_bio_X509(co.get(), cert_.get()) != 1 || !ko || ruvia::test::write_tls_private_key(ko.get(), key.get()) != 1) {
            throw std::runtime_error("cannot write OCSP leaf identity");
        }
    }
};

std::vector<std::byte> sign_ocsp(const issued_identity& id, unsigned char nonce) {
    const o_ptr<OCSP_CERTID, OCSP_CERTID_free> cid(OCSP_cert_to_id(EVP_sha256(), id.cert_.get(), id.issuer_cert_), OCSP_CERTID_free);
    const o_ptr<OCSP_BASICRESP, OCSP_BASICRESP_free> basic(OCSP_BASICRESP_new(), OCSP_BASICRESP_free);
    const o_ptr<ASN1_TIME, ASN1_TIME_free> cur(X509_gmtime_adj(nullptr, -60), ASN1_TIME_free), next(X509_gmtime_adj(nullptr, 3600), ASN1_TIME_free);
    if (!cid || !basic || !cur || !next || !OCSP_basic_add1_status(basic.get(), cid.get(), V_OCSP_CERTSTATUS_GOOD, 0, nullptr, cur.get(), next.get()) || OCSP_basic_add1_nonce(basic.get(), &nonce, 1) != 1 || OCSP_basic_sign(basic.get(), id.issuer_cert_, id.issuer_key_, EVP_sha256(), nullptr, 0) != 1) {
        throw std::runtime_error("cannot sign OCSP response");
    }
    const o_ptr<OCSP_RESPONSE, OCSP_RESPONSE_free> enc(OCSP_response_create(OCSP_RESPONSE_STATUS_SUCCESSFUL, basic.get()), OCSP_RESPONSE_free);
    const int n = enc ? i2d_OCSP_RESPONSE(enc.get(), nullptr) : -1;
    std::vector<std::byte> out(static_cast<std::size_t>(n));
    auto* p = reinterpret_cast<unsigned char*>(out.data());
    if (n <= 0 || i2d_OCSP_RESPONSE(enc.get(), &p) != n) {
        throw std::runtime_error("cannot encode OCSP response");
    }
    return out;
}

void run_client_io(asio::ip::tcp::socket& sock, auto&& init) {
    auto& io = static_cast<asio::io_context&>(sock.get_executor().context());
    bool done = false;
    asio::error_code ec;
    init([&](const asio::error_code& r) {
        ec = r;
        done = true;
    });
    io.restart();
    io.run_for(3s);
    if (!done) {
        asio::error_code ig;
        sock.close(ig);
        io.restart();
        io.run();
        ec = asio::error::timed_out;
    }
    if (ec) {
        throw std::system_error(ec, "OCSP client I/O");
    }
}

std::unique_ptr<tls_stream> ocsp_connect(asio::io_context& io, int ver, const asio::ip::tcp::endpoint& ep, const char* name, bool req_status = true) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.set_verify_mode(asio::ssl::verify_none);
    if (SSL_CTX_set_min_proto_version(client.native_handle(), ver) != 1 || SSL_CTX_set_max_proto_version(client.native_handle(), ver) != 1) {
        throw std::runtime_error("cannot configure TLS version");
    }
    auto s = std::make_unique<tls_stream>(io, client);
    if ((name && SSL_set_tlsext_host_name(s->native_handle(), name) != 1) || (req_status && SSL_set_tlsext_status_type(s->native_handle(), TLSEXT_STATUSTYPE_ocsp) != 1)) {
        throw std::runtime_error("cannot request OCSP status");
    }
    run_client_io(s->next_layer(), [&](auto h) {
        s->next_layer().async_connect(ep, std::move(h));
    });
    run_client_io(s->next_layer(), [&](auto h) {
        s->async_handshake(asio::ssl::stream_base::client, std::move(h));
    });
    return s;
}

std::vector<std::byte> received_ocsp(SSL* ssl) {
    const unsigned char* bytes = nullptr;
    const auto n = SSL_get_tlsext_status_ocsp_resp(ssl, &bytes);
    return n <= 0 ? std::vector<std::byte>{} : std::vector<std::byte>{reinterpret_cast<const std::byte*>(bytes), reinterpret_cast<const std::byte*>(bytes) + n};
}

void expect_ocsp_status(SSL* ssl, const issued_identity& id, const std::vector<std::byte>& expected) {
    const auto bytes = received_ocsp(ssl);
    const o_ptr<X509, X509_free> peer(SSL_get1_peer_certificate(ssl), X509_free);
    ASSERT_TRUE(bytes == expected && peer && X509_cmp(peer.get(), id.cert_.get()) == 0);
    if (bytes.empty()) {
        return;
    }
    const auto* cur = reinterpret_cast<const unsigned char*>(bytes.data());
    const o_ptr<OCSP_RESPONSE, OCSP_RESPONSE_free> parsed(d2i_OCSP_RESPONSE(nullptr, &cur, static_cast<long>(bytes.size())), OCSP_RESPONSE_free);
    const o_ptr<OCSP_BASICRESP, OCSP_BASICRESP_free> basic(parsed && OCSP_response_status(parsed.get()) == OCSP_RESPONSE_STATUS_SUCCESSFUL ? OCSP_response_get1_basic(parsed.get()) : nullptr, OCSP_BASICRESP_free);
    const o_ptr<X509_STORE, X509_STORE_free> trust(X509_STORE_new(), X509_STORE_free);
    const o_ptr<OCSP_CERTID, OCSP_CERTID_free> cid(OCSP_cert_to_id(EVP_sha256(), peer.get(), id.issuer_cert_), OCSP_CERTID_free);
    int st = -1, reason = -1;
    ASN1_GENERALIZEDTIME *rev = nullptr, *c = nullptr, *n = nullptr;
    ASSERT_TRUE(basic && trust && cid && X509_STORE_add_cert(trust.get(), id.issuer_cert_) == 1 && OCSP_basic_verify(basic.get(), nullptr, trust.get(), 0) == 1 && OCSP_resp_find_status(basic.get(), cid.get(), &st, &reason, &rev, &c, &n) == 1 && st == V_OCSP_CERTSTATUS_GOOD);
}

}  // namespace

TEST(Ruvia, ocsp_stapling_selects_identity_and_replaces_certificate_status_pairs) {
    ruvia::test::tls_identity issuer("ocsp-issuer-ca");
    issued_identity primary(issuer, "primary", 1), exact(issuer, "exact", 2), wildcard(issuer, "wildcard", 3), local(issuer, "local", 4), ren_primary(issuer, "renewed-primary", 5), ren_exact(issuer, "renewed-exact", 6);
    ocsp_runtime rt;
    const auto caller = rt.loops_[0];
    asio::io_context io;
    ruvia::test::tcp_port_reservation resv(io);
    const auto port = resv.endpoint().port();
    const asio::ip::tcp::endpoint ep1(asio::ip::make_address("127.0.0.1"), port), ep2(asio::ip::make_address("::1"), port);
    const ruvia::listener_endpoint listener{.address_ = "::", .port_ = port};
    const auto id_cfg = [](const issued_identity& id, std::vector<std::byte> ocsp = {}) {
        return ruvia::tls_server_identity_config{.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.cert_file_, .private_key_file_ = id.key_file_}}, .ocsp_response_ = std::move(ocsp)};
    };
    const auto make_cfg = [&](bool ren) {
        return ruvia::server_tls_config{.identities_ = ruvia::tls_fixed_identities{.primary_ = id_cfg(ren ? ren_primary : primary, sign_ocsp(ren ? ren_primary : primary, ren ? 11 : 1)), .sni_ = {{.host_ = "api.example.test", .identity_ = id_cfg(ren ? ren_exact : exact, sign_ocsp(ren ? ren_exact : exact, ren ? 12 : 2))}, {.host_ = "*.example.test", .identity_ = id_cfg(wildcard, sign_ocsp(wildcard, ren ? 13 : 3))}, {.host_ = "empty.example.test", .identity_ = id_cfg(exact)}}, .local_addresses_ = {{.address_ = "::1", .identity_ = id_cfg(local, sign_ocsp(local, ren ? 14 : 4))}}}};
    };
    ruvia::http_server_group srv(rt.loops_, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = [](ruvia::request_stream& s) -> ruvia::task<void> {
            if (auto writer = co_await s.response().stream().commit()) {
                co_await writer->write("ocsp");
                co_await std::move(*writer).finish();
            }
        }};
    });
    const auto original = make_cfg(false);
    srv.append_listener({.address_ = "::", .ipv6_only_ = false, .service_ = ruvia::https_service{.port_ = port, .tls_ = original, .dispatch_ = ruvia::http_dispatch::request_stream}});
    caller.submit(srv.start(caller)).take_value().take_value();
    auto retained = ocsp_connect(io, TLS1_3_VERSION, ep1, nullptr);
    const auto& orig_ids = std::get<ruvia::tls_fixed_identities>(original.identities_);
    expect_ocsp_status(retained->native_handle(), primary, orig_ids.primary_.ocsp_response_);

    const auto check = [&](const ruvia::server_tls_config& cfg, bool ren) {
        const auto& ids = std::get<ruvia::tls_fixed_identities>(cfg.identities_);
        for (const int ver : {TLS1_2_VERSION, TLS1_3_VERSION}) {
            expect_ocsp_status(ocsp_connect(io, ver, ep1, nullptr)->native_handle(), ren ? ren_primary : primary, ids.primary_.ocsp_response_);
            expect_ocsp_status(ocsp_connect(io, ver, ep1, "unknown.test")->native_handle(), ren ? ren_primary : primary, ids.primary_.ocsp_response_);
            expect_ocsp_status(ocsp_connect(io, ver, ep2, "API.example.TEST")->native_handle(), ren ? ren_exact : exact, ids.sni_[0].identity_.ocsp_response_);
            expect_ocsp_status(ocsp_connect(io, ver, ep1, "www.example.test")->native_handle(), wildcard, ids.sni_[1].identity_.ocsp_response_);
            expect_ocsp_status(ocsp_connect(io, ver, ep2, nullptr)->native_handle(), local, ids.local_addresses_[0].identity_.ocsp_response_);
            expect_ocsp_status(ocsp_connect(io, ver, ep2, "empty.example.test")->native_handle(), exact, ids.sni_[2].identity_.ocsp_response_);
            EXPECT_TRUE(received_ocsp(ocsp_connect(io, ver, ep1, nullptr, false)->native_handle()).empty());
        }
    };
    check(original, false);
    auto repl = make_cfg(true);
    caller.submit(srv.replace_tls_identities(caller, listener, repl)).take_value().take_value();
    check(repl, true);
    expect_ocsp_status(retained->native_handle(), primary, orig_ids.primary_.ocsp_response_);

    for (const auto& bytes : std::array<std::vector<std::byte>, 3>{std::vector<std::byte>{std::byte{0}}, {std::byte{0x30}, std::byte{3}, std::byte{0x0a}, std::byte{1}, std::byte{3}, std::byte{0}}, {std::byte{0x30}, std::byte{0x81}, std::byte{3}, std::byte{0x0a}, std::byte{1}, std::byte{3}}}) {
        for (int entry = 0; entry != 3; ++entry) {
            auto rej = repl;
            auto& ids = std::get<ruvia::tls_fixed_identities>(rej.identities_);
            (entry == 0 ? ids.primary_.ocsp_response_ : (entry == 1 ? ids.sni_[0].identity_.ocsp_response_ : ids.local_addresses_[0].identity_.ocsp_response_)) = bytes;
            EXPECT_THROW(caller.submit(srv.replace_tls_identities(caller, listener, std::move(rej))).take_value().take_value(), std::invalid_argument);
        }
    }
    auto& repl_ids = std::get<ruvia::tls_fixed_identities>(repl.identities_);
    repl_ids.primary_.ocsp_response_.clear();
    repl_ids.sni_[0].identity_.ocsp_response_.clear();
    caller.submit(srv.replace_tls_identities(caller, listener, repl)).take_value().take_value();
    check(repl, true);
    retained.reset();
    caller.submit(srv.shutdown(caller)).take_value().take_value();
}
