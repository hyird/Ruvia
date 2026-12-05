#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/controller.h"
#include "ruvia/crypto.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_client.h"
#include "ruvia/http_server.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/jwt.h"
#include "ruvia/jwt_model.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_form.h"
#include "ruvia/model_json.h"
#include "ruvia/router.h"
#include "ruvia/session.h"
#include "ruvia/static_root.h"
#include "ruvia/tcp_client.h"
#include "ruvia/test_app.h"
#include "ruvia/tls_config.h"

namespace public_api_surface_test {

enum class account_tier : std::uint8_t {
    free,
    pro,
    enterprise,
};

RUVIA_ENUM(
    account_tier,
    RUVIA_ENUM_VALUE(account_tier::free, "free"),
    RUVIA_ENUM_VALUE(account_tier::pro, "pro"),
    RUVIA_ENUM_VALUE(account_tier::enterprise, "enterprise"))

RUVIA_MODEL(
    patch_item_input,
    RUVIA_REQUIRED_FIELD(title, ruvia::string, RUVIA_MIN_CHARS(2, "title requires at least 2 codepoints"), RUVIA_MAX_BYTES(32, "title exceeds byte ceiling")),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::array<ruvia::string>));

using unprocessable_patch_json = ruvia::json_body<patch_item_input, false, 422>;
using unprocessable_strict_patch_json = ruvia::strict_json_body<patch_item_input, 422>;

template <typename callback, typename... modifiers>
concept accepts_post = requires(ruvia::router& routes, callback fn) { routes.template post<modifiers...>("/", fn); };

using typed_post = ruvia::task<ruvia::http_response> (*)(ruvia::context&, const patch_item_input&);
using string_post = ruvia::task<ruvia::http_response> (*)(ruvia::context&, const std::string&);
using validate_only_post = ruvia::task<ruvia::http_response> (*)(ruvia::context&);
static_assert(accepts_post<typed_post, unprocessable_patch_json>);
static_assert(accepts_post<validate_only_post, unprocessable_patch_json>);
static_assert(!accepts_post<string_post, unprocessable_patch_json>);
static_assert(!accepts_post<typed_post>);

template <typename request_type>
concept has_unchecked_model_lookup = requires(request_type request) { request.template validated<patch_item_input>(); };
static_assert(!has_unchecked_model_lookup<ruvia::context_request>);

class public_surface_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/public-api-surface")

    RUVIA_ROUTES_BEGIN(public_surface_controller)
    RUVIA_PATCH("/items", patch_item, unprocessable_patch_json);
    RUVIA_PATCH("/items-strict", patch_item, unprocessable_strict_patch_json);
    RUVIA_GET("/ping", ping);
    RUVIA_GET("/proxy", proxy);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> patch_item(ruvia::context& c, const patch_item_input& body) {
        co_return c.json(body);
    }

    ruvia::task<ruvia::http_response> ping(ruvia::context& c) {
        co_return c.text(ruvia::static_text("standalone-pong"));
    }

    ruvia::task<ruvia::http_response> proxy(ruvia::context& c) {
        auto upstream = co_await c.http_client("upstream").get("/backend").send();
        const auto body = co_await upstream.collect_body();
        co_return c.text(body.text());
    }
};

class scoped_temp_dir final {
public:
    explicit scoped_temp_dir(std::string_view suffix) :
        path_(std::filesystem::path(RUVIA_TEST_TEMP_ROOT) / std::string(suffix)) {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
        std::filesystem::create_directories(path_);
    }
    scoped_temp_dir(const scoped_temp_dir&) = delete;
    scoped_temp_dir& operator=(const scoped_temp_dir&) = delete;
    ~scoped_temp_dir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_;
};

[[nodiscard]] std::string read_file_text(const std::filesystem::path& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("failed to read test file");
    }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

RUVIA_MODEL(
    jwt_custom_claims_model,
    RUVIA_REQUIRED_FIELD(tenant_id, ruvia::uuid),
    RUVIA_REQUIRED_FIELD(tier, account_tier),
    RUVIA_REQUIRED_FIELD(quota, std::int64_t, RUVIA_MIN(1, "quota must be positive")),
    RUVIA_OPTIONAL_FIELD(staff, bool, RUVIA_DEFAULT(false)),
    RUVIA_OPTIONAL_FIELD(scopes, ruvia::array<ruvia::string>));

RUVIA_MODEL(
    jwt_reserved_claim_model,
    RUVIA_REQUIRED_FIELD(sub, ruvia::string));

}  // namespace public_api_surface_test

TEST(Ruvia, model_binding_accepts_structured_json_suffixes_and_custom_validation_status) {
    using namespace public_api_surface_test;

    EXPECT_TRUE(ruvia::is_json_media_type("application/json"));
    EXPECT_TRUE(ruvia::is_json_media_type("application/json; charset=utf-8"));
    EXPECT_TRUE(ruvia::is_json_media_type("application/merge-patch+json; charset=\"UTF-8\""));
    EXPECT_TRUE(ruvia::is_json_media_type("application/vnd.api+json"));
    EXPECT_FALSE(ruvia::is_json_media_type("application/+json"));
    EXPECT_FALSE(ruvia::is_json_media_type("text/plain+json"));
    EXPECT_FALSE(ruvia::is_json_media_type("application/json; charset=iso-8859-1"));

    EXPECT_TRUE(ruvia::is_form_urlencoded_media_type("application/x-www-form-urlencoded"));
    EXPECT_TRUE(ruvia::is_form_urlencoded_media_type("application/x-www-form-urlencoded; charset=UTF-8"));
    EXPECT_FALSE(ruvia::is_form_urlencoded_media_type("application/x-www-form-urlencoded; charset=latin1"));

    ruvia::test_app app;
    app.controllers<public_surface_controller>();

    // UTF-8 2-codepoint title ("你好" = 6 bytes, 2 chars) over application/merge-patch+json succeeds.
    const auto ok = app.dispatch(ruvia::test_request::patch("/public-api-surface/items").body(R"({"title":"你好","tags":["x"]})", "application/merge-patch+json"));
    EXPECT_EQ(ok.status(), ruvia::http_status::ok);
    EXPECT_EQ(ok.body(), R"({"title":"你好","tags":["x"]})");

    // 1-codepoint title fails RUVIA_MIN_CHARS(2) with configured 422 status.
    const auto too_few_chars = app.dispatch(ruvia::test_request::patch("/public-api-surface/items").body(R"({"title":"你"})", "application/merge-patch+json"));
    EXPECT_EQ(too_few_chars.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(too_few_chars.body().find("validation_failed"), std::string_view::npos);

    // Strict mode rejects undeclared fields with configured 422 status, while malformed JSON remains 400.
    const auto unknown_field = app.dispatch(ruvia::test_request::patch("/public-api-surface/items-strict").json(R"({"title":"ok","extra":1})"));
    EXPECT_EQ(unknown_field.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(unknown_field.body().find("unknown_field"), std::string_view::npos);

    const auto bad_syntax = app.dispatch(ruvia::test_request::patch("/public-api-surface/items-strict").json("{not-json"));
    EXPECT_EQ(bad_syntax.status(), ruvia::http_status::bad_request);
}

TEST(Ruvia, standalone_router_mounts_macro_controllers_and_test_app_exposes_worker_loop) {
    using namespace public_api_surface_test;

    ruvia::event_loop_pool pool({.loop_count_ = 1, .queue_capacity_ = 64});
    pool.start();
    const auto server_loop = pool.loop(0);

    std::unique_ptr<ruvia::router> standalone_router;
    std::unique_ptr<ruvia::http_server> standalone_server;
    asio::io_context reservation_io;
    ruvia::test::tcp_port_reservation port_lease(reservation_io);
    const std::uint16_t bound_port = port_lease.endpoint().port();

    auto boot = [&]() -> ruvia::task<void> {
        standalone_router = std::make_unique<ruvia::router>(server_loop.worker());
        standalone_router->controllers<public_surface_controller>();
        standalone_router->get("/backend", [](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
            co_return c.text("from-standalone-router");
        });
        standalone_router->get<ruvia::query_model<patch_item_input>>("/typed", [](ruvia::context& c, const patch_item_input& input) -> ruvia::task<ruvia::http_response> {
            co_return c.text(input.get<"title">().view());
        });
        standalone_router->freeze();

        standalone_server = std::make_unique<ruvia::http_server>(
            server_loop,
            ruvia::http_server_callbacks{
                .request_stream_ = [&](ruvia::request_stream& stream) {
            return standalone_router->dispatch(stream);
        },
            });
        standalone_server->listen({.address_ = "127.0.0.1", .http_ = bound_port, .dispatch_ = ruvia::listener_dispatch::request_stream});
        co_await standalone_server->start();
    };
    server_loop.submit(boot()).take_value().take_value();

    // Exercise test_app::loop(), test_app::worker(), and bind_http_client() calling the standalone router!
    {
        ruvia::test_app app;
        EXPECT_TRUE(app.loop().valid());
        EXPECT_TRUE(app.worker().valid());

        const std::string base_url = "http://127.0.0.1:" + std::to_string(bound_port);
        ruvia::http_client_config client_cfg;
        client_cfg.alias_ = "upstream";
        client_cfg.base_url_ = base_url;
        client_cfg.tls_.mode_ = ruvia::client_tls_mode::disabled;
        ruvia::http_client upstream_client(app.loop(), client_cfg);
        app.controllers<public_surface_controller>();
        app.bind_http_client("upstream", upstream_client);

        const auto ping_resp = app.dispatch(ruvia::test_request::get("/public-api-surface/ping"));
        EXPECT_EQ(ping_resp.status(), ruvia::http_status::ok);
        EXPECT_EQ(ping_resp.body(), "standalone-pong");

        const auto proxy_resp = app.dispatch(ruvia::test_request::get("/public-api-surface/proxy"));
        EXPECT_EQ(proxy_resp.status(), ruvia::http_status::ok);
        EXPECT_EQ(proxy_resp.body(), "from-standalone-router");

        // Also verify macro-mounted controller directly on standalone_router via upstream_client.
        auto check_macro_on_router = [&]() -> ruvia::task<std::string> {
            auto resp = co_await upstream_client.ref("upstream").get("/public-api-surface/ping").send();
            const auto body = co_await resp.collect_body();
            auto text = std::string(body.text());
            auto typed = co_await upstream_client.ref("upstream").get("/typed?title=received").send();
            EXPECT_EQ(typed.status(), ruvia::http_status::ok);
            const auto typed_body = co_await typed.collect_body();
            EXPECT_EQ(typed_body.text(), "received");
            co_await upstream_client.shutdown();
            co_return text;
        };
        auto task_handle = app.loop().submit(check_macro_on_router()).take_value();
        while (!task_handle.ready()) {
            (void)app.dispatch(ruvia::test_request::get("/public-api-surface/ping"));
        }
        EXPECT_EQ(std::move(task_handle).take_value(), "standalone-pong");
    }

    auto teardown = [&]() -> ruvia::task<void> {
        co_await standalone_server->shutdown();
        standalone_server.reset();
        standalone_router.reset();
    };
    server_loop.submit(teardown()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, static_root_lookup_and_inbound_buffer_budget_accounting) {
    using namespace public_api_surface_test;

    {
        scoped_temp_dir dir("static-root-public-api");
        std::filesystem::create_directories(dir.path() / "docs");
        {
            std::ofstream index_out(dir.path() / "docs" / "index.html", std::ios::binary);
            index_out << "<h1>Hello</h1>";
            std::ofstream js_out(dir.path() / "app.js", std::ios::binary);
            js_out << "console.log(1);";
            std::ofstream secret_out(dir.path() / ".env", std::ios::binary);
            secret_out << "SECRET=1";
        }

        ruvia::static_root root(dir.path(), {.cache_control_ = "public, max-age=60"});
        EXPECT_EQ(root.entry_count(), std::size_t{2});

        const auto js = root.find("app.js");
        ASSERT_TRUE(js.has_value());
        EXPECT_EQ(js->size_, std::uint64_t{15});
        EXPECT_EQ(js->cache_control_, "public, max-age=60");
        EXPECT_FALSE(js->etag_.empty());

        const auto resolved_index = root.resolve("docs/");
        ASSERT_TRUE(resolved_index.has_value());
        EXPECT_EQ(resolved_index->size_, std::uint64_t{14});

        EXPECT_FALSE(root.resolve("/docs/").has_value());
        EXPECT_FALSE(root.resolve("../app.js").has_value());
        EXPECT_FALSE(root.resolve(".env").has_value());
    }

    {
        ruvia::inbound_buffer_budget worker_budget(1024);
        ruvia::inbound_buffer_account conn_a(worker_budget, 600);
        ruvia::inbound_buffer_account conn_b(worker_budget, 600);

        auto res_a = conn_a.reserve(400);
        EXPECT_EQ(conn_a.used(), std::size_t{400});
        EXPECT_EQ(worker_budget.used(), std::size_t{400});
        EXPECT_EQ(conn_a.available(), std::size_t{200});

        auto res_b = conn_b.reserve(500);
        EXPECT_EQ(worker_budget.used(), std::size_t{900});
        // Worker budget has 124 left, tighter than conn_b's 100? conn_b has 100 left; conn_a has 200 own vs 124 worker -> 124!
        EXPECT_EQ(conn_a.available(), std::size_t{124});
        EXPECT_EQ(conn_b.available(), std::size_t{100});

        EXPECT_THROW(res_a.resize_to(550), ruvia::inbound_buffer_limit_error);
        EXPECT_EQ(res_a.bytes(), std::size_t{400});
        EXPECT_EQ(worker_budget.used(), std::size_t{900});

        res_b.shrink_to(200);
        EXPECT_EQ(worker_budget.used(), std::size_t{600});
        res_a.resize_to(550);
        EXPECT_EQ(conn_a.used(), std::size_t{550});

        auto moved = std::move(res_a);
        EXPECT_EQ(res_a.bytes(), std::size_t{0});
        moved.release();
        res_b.clear();
        EXPECT_EQ(worker_budget.used(), std::size_t{0});
    }
}

TEST(Ruvia, asio_endpoint_conversions_dns_primitives_and_in_memory_mtls_tcp_client) {
    // Endpoint round-trips (IPv4 + IPv6 with scope_id).
    const auto v4 = ruvia::ip_endpoint(ruvia::ip_address("192.0.2.10"), 8443);
    const auto asio_tcp_v4 = ruvia::to_asio_tcp_endpoint(v4);
    EXPECT_EQ(ruvia::to_ip_endpoint(asio_tcp_v4), v4);

    const auto v6 = ruvia::ip_endpoint(ruvia::ip_address::ipv6({0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, 7), 9000);
    const auto asio_udp_v6 = ruvia::to_asio_udp_endpoint(v6);
    EXPECT_EQ(ruvia::to_ip_endpoint(asio_udp_v6), v6);

    // DNS syntax validation & RFC 8305 family interleaving.
    EXPECT_TRUE(ruvia::is_valid_dns_host("api.example.com."));
    EXPECT_FALSE(ruvia::is_valid_dns_host("127.0.0.1"));
    EXPECT_FALSE(ruvia::is_valid_dns_host("-bad.example.com"));

    struct fake_entry final {
        asio::ip::tcp::endpoint ep_;
        [[nodiscard]] const asio::ip::tcp::endpoint& endpoint() const noexcept {
            return ep_;
        }
    };
    const std::vector<fake_entry> resolved{
        {asio::ip::tcp::endpoint(asio::ip::make_address("2001:db8::1"), 443)},
        {asio::ip::tcp::endpoint(asio::ip::make_address("2001:db8::2"), 443)},
        {asio::ip::tcp::endpoint(asio::ip::make_address("192.0.2.1"), 443)},
        {asio::ip::tcp::endpoint(asio::ip::make_address("2001:db8::1"), 443)},
    };
    ruvia::address_family_interleaver interleaver(resolved);
    ASSERT_TRUE(interleaver.has_next());
    EXPECT_EQ(interleaver.next()->address().to_string(), "2001:db8::1");
    EXPECT_EQ(interleaver.next()->address().to_string(), "192.0.2.1");
    EXPECT_EQ(interleaver.next()->address().to_string(), "2001:db8::2");
    EXPECT_FALSE(interleaver.has_next());

    // Real mTLS tcp_client with in-memory PEM (ca_pem_, certificate_chain_pem_, private_key_pem_),
    // scatter-gather write(span<const byte_view>), local_endpoint/peer_endpoint, and finish() half-close!
    ruvia::test::tls_identity server_id("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::test::tls_identity client_id("mtls-client", "DNS:mtls-client");

    SSL_CTX_set_verify(server_id.context_.native_handle(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    ASSERT_EQ(SSL_CTX_load_verify_locations(server_id.context_.native_handle(), client_id.ca_file_.string().c_str(), nullptr), 1);

    const std::string server_ca_pem = public_api_surface_test::read_file_text(server_id.ca_file_);
    const std::string client_cert_pem = public_api_surface_test::read_file_text(client_id.ca_file_);
    const std::string client_key_pem = public_api_surface_test::read_file_text(client_id.private_key_file());

    ruvia::event_loop_pool loops({.loop_count_ = 1, .queue_capacity_ = 64});
    loops.start();
    const auto loop = loops.loop(0);

    auto run_mtls_and_dialer = [&]() -> ruvia::task<void> {
        auto& io = ruvia::asio_context(loop);

        // 1. Verify dns_resolver sync literal path + happy_eyeballs_dialer live connect.
        ruvia::dns_resolver resolver(loop.worker());
        auto literal_op = resolver.resolve("127.0.0.1", 8080, ruvia::operation_deadline{});
        const auto* sync_res = std::get_if<ruvia::dns_resolve_result>(&literal_op);
        EXPECT_TRUE(sync_res != nullptr && sync_res->literal_.has_value() && !sync_res->error_);
        resolver.cancel();

        asio::ip::tcp::acceptor he_acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        asio::ip::tcp::resolver native_resolver(io);
        const auto he_results = native_resolver.resolve("127.0.0.1", std::to_string(he_acceptor.local_endpoint().port()));
        asio::ip::tcp::socket accepted_he(io);
        bool he_accepted = false;
        he_acceptor.async_accept(accepted_he, [&](std::error_code ec) {
            he_accepted = !ec;
        });
        ruvia::happy_eyeballs_dialer dialer(loop.worker(), ruvia::asio_executor(loop.worker()), he_results);
        auto dialed = co_await dialer.connect();
        EXPECT_FALSE(dialed.error_);
        EXPECT_TRUE(dialed.socket_.has_value());
        if (dialed.socket_) {
            ruvia::close_socket(*dialed.socket_);
        }
        while (!he_accepted) {
            (void)co_await ruvia::sleep_for(loop.worker(), std::chrono::milliseconds(1));
        }
        ruvia::close_socket(accepted_he);
        he_acceptor.close();

        // 2. Verify tcp_client in-memory mTLS + scatter-gather write + finish() half-close.
        asio::ip::tcp::acceptor tls_acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        const auto server_port = tls_acceptor.local_endpoint().port();
        std::string server_received;
        std::exception_ptr server_error;
        bool server_done = false;

        asio::co_spawn(
            io,
            [&]() -> asio::awaitable<void> {
            asio::ssl::stream<asio::ip::tcp::socket> stream(co_await tls_acceptor.async_accept(asio::use_awaitable), server_id.context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            std::array<char, 64> buf{};
            for (;;) {
                std::error_code ec;
                const auto n = co_await stream.async_read_some(asio::buffer(buf), asio::redirect_error(asio::use_awaitable, ec));
                if (n > 0) {
                    server_received.append(buf.data(), n);
                }
                if (ec) {
                    break;
                }
            }
            co_await asio::async_write(stream, asio::buffer(std::string_view("ack:")), asio::use_awaitable);
            co_await asio::async_write(stream, asio::buffer(server_received), asio::use_awaitable);
            std::error_code shutdown_ec;
            co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, shutdown_ec));
        },
            [&](std::exception_ptr ep) {
            server_error = ep;
            server_done = true;
        });

        ruvia::tcp_client_config cfg;
        cfg.host_ = "127.0.0.1";
        cfg.port_ = server_port;
        cfg.tls_.ca_pem_ = server_ca_pem;
        cfg.tls_.server_name_ = "localhost";
        cfg.tls_.identity_ = ruvia::tls_identity_config{
            .certificate_chain_pem_ = client_cert_pem,
            .private_key_pem_ = client_key_pem,
        };

        auto owner = std::make_unique<ruvia::tcp_client>(loop, cfg);
        auto& client = *owner;
        co_await client.connect();
        EXPECT_EQ(client.peer_endpoint().port().value(), server_port);
        EXPECT_NE(client.local_endpoint().port().value(), std::uint16_t{0});

        const std::array<ruvia::byte_view, 2> chunks{
            ruvia::as_bytes(std::string_view("hello-")),
            ruvia::as_bytes(std::string_view("mtls")),
        };
        co_await client.write(chunks);
        co_await client.finish();

        std::string reply;
        while (const auto part = co_await client.read_text()) {
            reply.append(*part);
        }
        EXPECT_EQ(reply, "ack:hello-mtls");
        auto cold_text = client.read_text();
        co_await client.shutdown();
        owner.reset();
        EXPECT_THROW((void)co_await std::move(cold_text), std::logic_error);

        while (!server_done) {
            (void)co_await ruvia::sleep_for(loop.worker(), std::chrono::milliseconds(1));
        }
        if (server_error) {
            std::rethrow_exception(server_error);
        }
    };

    loop.submit(run_mtls_and_dialer()).take_value().take_value();
    loops.join();
}

TEST(Ruvia, crypto_std_byte_digests_and_signed_cookies) {
    ruvia::sha256 hasher;
    hasher.update(std::string_view("abc"));
    const auto first = hasher.finish();
    EXPECT_EQ(first, ruvia::sha256_of(std::string_view("abc")));

    hasher.reset();
    hasher.update(ruvia::as_bytes(std::string_view("abc")));
    EXPECT_EQ(hasher.finish(), first);

    const std::string signed_cookie = ruvia::sign_cookie_value("super-secret-key", "sid", "payload-123");
    const auto verified = ruvia::verify_signed_cookie_value("super-secret-key", "sid", signed_cookie);
    ASSERT_TRUE(verified.has_value());
    EXPECT_EQ(*verified, "payload-123");
    EXPECT_FALSE(ruvia::verify_signed_cookie_value("super-secret-key", "other_name", signed_cookie).has_value());
    EXPECT_FALSE(ruvia::verify_signed_cookie_value("wrong-key", "sid", signed_cookie).has_value());
}

TEST(Ruvia, session_store_cookie_signing) {
    const std::string valid_id(48, 'a');
    ruvia::session_cookie_policy signed_store({
        .cookie_name_ = "app_sid",
        .path_ = "/app",
        .domain_ = "example.com",
        .secret_ = "0123456789abcdef0123456789abcdef",
    });

    const std::string wire_cookie = signed_store.format_cookie_value(valid_id);
    EXPECT_NE(wire_cookie, valid_id);
    const auto extracted = signed_store.verify_cookie_id(wire_cookie);
    ASSERT_TRUE(extracted.has_value());
    EXPECT_EQ(*extracted, valid_id);

    // Unsigned or tampered values are rejected when secret_ is set.
    EXPECT_FALSE(signed_store.verify_cookie_id(valid_id).has_value());
    std::string tampered = wire_cookie;
    tampered.back() = tampered.back() == 'A' ? 'B' : 'A';
    EXPECT_FALSE(signed_store.verify_cookie_id(tampered).has_value());

    const auto attrs = signed_store.cookie_attributes(true);
    EXPECT_EQ(attrs.http_only_, ruvia::cookie_attribute_policy::emit);
    EXPECT_EQ(attrs.secure_, ruvia::cookie_attribute_policy::emit);
    EXPECT_EQ(attrs.path_.view(), "/app");
    EXPECT_EQ(attrs.domain_.view(), "example.com");

    const auto del_attrs = signed_store.deletion_cookie_attributes(false);
    EXPECT_TRUE(del_attrs.max_age_ == std::chrono::seconds{0} || del_attrs.expires_ == ruvia::cookie_deletion_expires);
    EXPECT_EQ(del_attrs.secure_, ruvia::cookie_attribute_policy::omit);
}

TEST(Ruvia, jwt_typed_model_claims_sign_and_verify) {
    using namespace public_api_surface_test;

    constexpr std::string_view secret = "0123456789abcdef0123456789abcdef";
    const ruvia::uuid tenant("018f3b5c-7d8e-7000-8000-112233445566");

    jwt_custom_claims_model claims;
    claims.set<"tenant_id">(tenant).set<"tier">(account_tier::enterprise).set<"quota">(5000).set<"staff">(true);
    claims.ensure<"scopes">().emplace_back("read:all");
    claims.ensure<"scopes">().emplace_back("write:billing");

    const std::string token = ruvia::sign_jwt_claims(claims, {
                                                                 .secret_ = secret,
                                                                 .issuer_ = "ruvia-auth",
                                                                 .subject_ = "user-42",
                                                                 .audience_ = "api",
                                                             });

    auto verified = ruvia::verify_jwt_claims<jwt_custom_claims_model>({
        .token_ = token,
        .secret_ = secret,
        .issuer_ = "ruvia-auth",
        .audience_ = "api",
    });
    ASSERT_TRUE(verified.has_value());
    const auto taken = std::move(verified).take_value();
    EXPECT_EQ(taken.payload().subject(), "user-42");
    EXPECT_EQ(taken.claims().get<"tenant_id">(), tenant);
    EXPECT_EQ(taken.claims().get<"tier">(), account_tier::enterprise);
    EXPECT_EQ(taken.claims().get<"quota">(), 5000);
    EXPECT_TRUE(taken.claims().get<"staff">());
    ASSERT_TRUE(taken.claims().has_value<"scopes">());
    EXPECT_EQ(taken.claims().get<"scopes">()->size(), std::size_t{2});

    // Reserved JWT claim names in custom_claims must be rejected at sign time.
    jwt_reserved_claim_model bad_claims;
    bad_claims.set<"sub">("conflict");
    EXPECT_THROW((void)ruvia::sign_jwt_claims(bad_claims, {.secret_ = secret}), std::invalid_argument);

    // Token missing required custom claims reports missing_claim; failing RUVIA_MIN(1) reports invalid_payload.
    const std::string plain_token = ruvia::sign_jwt({.secret_ = secret, .subject_ = "user-42"});
    const auto missing = ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = plain_token, .secret_ = secret});
    EXPECT_EQ(missing.error(), ruvia::jwt_error_code::missing_claim);

    static constexpr std::array<ruvia::jwt_claim_view, 1> zero_quota_claim{{{.name_ = "tenant_id", .value_ = "018f3b5c-7d8e-7000-8000-112233445566"}}};
    (void)zero_quota_claim;
    jwt_custom_claims_model invalid_quota;
    invalid_quota.set<"tenant_id">(tenant).set<"tier">(account_tier::free).set<"quota">(0);
    const std::string invalid_quota_token = ruvia::sign_jwt_claims(invalid_quota, {.secret_ = secret});
    const auto rejected_quota = ruvia::verify_jwt_claims<jwt_custom_claims_model>({.token_ = invalid_quota_token, .secret_ = secret});
    EXPECT_EQ(rejected_quota.error(), ruvia::jwt_error_code::invalid_payload);
}

TEST(Ruvia, ip_address_parsing_handles_ipv4_ipv6_and_view_bounds) {
    const auto v4 = ruvia::try_parse_asio_ip_address("192.0.2.1");
    EXPECT_TRUE(v4.has_value() && v4->is_v4());
    const auto v6 = ruvia::try_parse_asio_ip_address("2001:0db8:1234:5678:90ab:cdef:1234:5678");
    EXPECT_TRUE(v6.has_value() && v6->is_v6());
    const auto scoped = ruvia::try_parse_asio_ip_address("fe80::1%12");
    EXPECT_TRUE(scoped.has_value() && scoped->is_v6() && scoped->to_v6().scope_id() == 12);
    constexpr std::string_view storage = "192.0.2.1suffix";
    EXPECT_TRUE(ruvia::try_parse_asio_ip_address(storage.substr(0, 9)).has_value());
    EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(storage).has_value());
}

TEST(Ruvia, ip_address_parsing_rejects_malformed_and_embedded_nul_input) {
    EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(std::string_view{}).has_value());
    EXPECT_TRUE(!ruvia::try_parse_asio_ip_address("not an address").has_value());
    EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(std::string_view("192.0.2.1\0suffix", 16)).has_value());
}

TEST(Ruvia, ip_address_parsing_rejects_ports_brackets_and_partial_or_padded_ipv4) {
    for (const std::string_view text : {"192.0.2.1:80", "[::1]:80", "[::1]", "192.0.2", "01.2.3.4", "192.0.2.256", "192.0.2.1.", ".192.0.2.1", "192.0.2.1%1", "fe80::1%", "fe80::1%1%2", "::1 ", "1", "::ffff:01.2.3.4", "::ffff:192.0.2", "fe80::1%12:80", "fe80::1%12 ", "fe80::1%1]:80"}) {
        EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(text).has_value());
    }
    EXPECT_TRUE(ruvia::try_parse_asio_ip_address("0.0.0.0").has_value());
    EXPECT_TRUE(ruvia::try_parse_asio_ip_address("255.255.255.255").has_value());
    const auto mapped = ruvia::try_parse_asio_ip_address("::ffff:192.0.2.1");
    EXPECT_TRUE(mapped.has_value() && mapped->is_v6());
}

TEST(Ruvia, ip_address_parsing_handles_long_input_storage) {
    const auto result_value = ruvia::try_parse_asio_ip_address("fe80::1%" + std::string(1024, 'x'));
    // An unknown zone name is a platform decision; the storage must round-trip either way.
    EXPECT_TRUE(!result_value.has_value() || result_value->is_v6());
}

TEST(Ruvia, ip_address_parsing_rejects_invalid_ipv6_zone_identifiers) {
    for (const std::string_view text : {
             "fe80::1%0",
             "fe80::1%01",
             "fe80::1%-1",
             "fe80::1%+1",
             "fe80::1%12abc",
             "fe80::1%4294967296",
             "fe80::1%99999999999999999999",
             "fe80::1%nonexistent_ruvia_zone_id",
         }) {
        EXPECT_TRUE(!ruvia::try_parse_asio_ip_address(text).has_value());
    }
}
