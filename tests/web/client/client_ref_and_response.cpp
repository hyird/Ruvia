#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/ssl.h>
#include <tl/expected.hpp>

#include "http_client_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_client.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/model_json.h"
#include "ruvia/operation_options.h"
#include "ruvia/routes.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_capability.h"
#include "worker_task_fixture.h"

namespace client_ref_core_tests {
using namespace ruvia::http_client_test;
using namespace ruvia::http_client_test::http_client_pool_test;
using namespace std::chrono_literals;
using tls_stream = asio::ssl::stream<asio::ip::tcp::socket>;

template <typename value_type>
concept can_take_response_bytes = requires(value_type&& value) { std::forward<value_type>(value).take_bytes(); };
template <typename value_type>
concept can_take_response_text = requires(value_type&& value) { std::forward<value_type>(value).take_text(); };

static_assert(can_take_response_bytes<ruvia::http_client_response_bytes>);
static_assert(!can_take_response_bytes<ruvia::http_client_response_bytes&>);
static_assert(!can_take_response_bytes<const ruvia::http_client_response_bytes&>);
static_assert(!can_take_response_bytes<const ruvia::http_client_response_bytes>);
static_assert(can_take_response_text<ruvia::http_client_response_bytes>);
static_assert(!can_take_response_text<ruvia::http_client_response_bytes&>);
static_assert(!can_take_response_text<const ruvia::http_client_response_bytes&>);
static_assert(!can_take_response_text<const ruvia::http_client_response_bytes>);

static_assert(std::is_copy_constructible_v<ruvia::http_client_failure>);
static_assert(std::is_nothrow_move_constructible_v<ruvia::http_client_failure>);
static_assert(std::is_copy_assignable_v<ruvia::http_client_failure>);
static_assert(std::is_nothrow_move_assignable_v<ruvia::http_client_failure>);

TEST(Ruvia, http_capability_alias_replacement_and_clear_leave_compiled_plans_intact) {
    ruvia::worker_capability_catalog catalog;
    catalog.install(ruvia::use_http_client({.alias_ = "api", .base_url_ = "http://127.0.0.1"}));
    const auto original = catalog.compile();
    catalog.install(ruvia::use_http_client({.alias_ = "api", .base_url_ = "http://127.0.0.2"}));
    EXPECT_THROW(catalog.install([](ruvia::worker_capability_catalog& next) {
        next.install(ruvia::clear_http_clients()).install(ruvia::use_http_client({.alias_ = "", .base_url_ = "http://127.0.0.3"}));
    }),
        std::invalid_argument);
    const auto replacement = catalog.compile();
    catalog.install(ruvia::clear_http_clients());
    const std::array plans{std::pair{original, "127.0.0.1"}, std::pair{replacement, "127.0.0.2"}};
    ruvia::test::run_on_loop([&plans, &catalog](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        for (const auto& [plan, expected] : plans) {
            ruvia::worker_capability_runtime runtime(loop, plan);
            co_await runtime.start();
            try {
                const auto api = ruvia::http(runtime, "api");
                EXPECT_EQ(api.host(), expected);
            } catch (const std::system_error& error) {
                ADD_FAILURE() << error.what();
            }
            co_await runtime.stop();
        }
        ruvia::worker_capability_runtime cleared(loop, catalog.compile());
        co_await cleared.start();
        EXPECT_THROW((void)ruvia::http(cleared, "api"), std::system_error);
        co_await cleared.stop();
    });
}

TEST(Ruvia, http_client_rejects_tls10_and_tls11_without_request_bytes) {
    for (const int version : {TLS1_VERSION, TLS1_1_VERSION}) {
        for (const auto protocol : {ruvia::http_client_versions{.http2_ = false}, ruvia::http_client_versions{}}) {
            ruvia::test::tls_identity identity("server.example");
            auto* ctx = identity.context_.native_handle();
            ASSERT_EQ(SSL_CTX_set_min_proto_version(ctx, version), 1);
            ASSERT_EQ(SSL_CTX_set_max_proto_version(ctx, version), 1);
            ASSERT_EQ(SSL_CTX_set_cipher_list(ctx, "ECDHE-RSA-AES128-SHA"), 1);
            SSL_CTX_set_security_level(ctx, 0);
            std::string received;
            run_scripted(
                [&](scripted_origin& origin) -> asio::awaitable<void> {
                tls_stream stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
                auto watched = origin.watch_scoped(stream.lowest_layer());
                std::error_code ec;
                co_await stream.async_handshake(asio::ssl::stream_base::server, asio::redirect_error(asio::use_awaitable, ec));
                if (ec) {
                    co_return;
                }
                co_await asio::async_read_until(stream, asio::dynamic_buffer(received), "\r\n\r\n", asio::redirect_error(asio::use_awaitable, ec));
            },
                [&](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
                url = origin.url(true);
                cfg.base_url_ = url;
                cfg.connect_timeout_ = 2s;
                cfg.request_timeout_ = 2s;
                cfg.versions_ = protocol;
                cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
                cfg.tls_.options_.server_name_ = "server.example";
            },
                [](ruvia::http_client& client) -> ruvia::task<void> {
                EXPECT_EQ(co_await client_error_code(client.executor().get("/legacy").send()), ruvia::make_error_code(ruvia::http_client_errc::tls_failed));
            });
            EXPECT_TRUE(received.empty());
        }
    }
}

TEST(Ruvia, http_client_ref_builders_moved_response_and_error_contracts) {
    // Default connection limit and inline failure connection_info copy/move ownership.
    EXPECT_EQ(ruvia::http_client_connection_limits{}.max_open_, std::optional<ruvia::positive_size>{256});
    ruvia::http_client_connection_info info{.id_ = 42, .remote_ = ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), 8443), .reused_ = true, .connect_duration_ = 15ms, .tls_duration_ = 25ms};
    const ruvia::http_client_failure original(make_error_code(ruvia::http_client_errc::io_error), "dropped", ruvia::http_status::bad_gateway, &info, true, 2);
    info.id_ = 999;
    info.reused_ = false;
    ASSERT_NE(original.connection_info(), nullptr);
    EXPECT_TRUE(original.connection_info()->id_ == 42U && original.connection_info()->reused_);
    const ruvia::http_client_failure copied(original);
    ASSERT_NE(copied.connection_info(), nullptr);
    EXPECT_TRUE(copied.connection_info() != original.connection_info() && copied.connection_info()->id_ == 42U);
    const ruvia::http_client_failure moved(std::move(copied));
    ASSERT_NE(moved.connection_info(), nullptr);
    EXPECT_EQ(moved.connection_info()->id_, 42U);

    // Moved-from response throws logic_error on all accessors; active response remains valid.
    run_with_head_peer(std::vector<std::string>{"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nX-Test: ok\r\nConnection: close\r\n\r\nhi"}, [](ruvia::http_client& client) -> ruvia::task<void> {
        auto orig = unwrap_client(co_await client.executor().get("/moved").send());
        auto active = std::move(orig);
        EXPECT_THROW((void)orig.body().verify_complete(), std::logic_error);
        EXPECT_THROW((void)orig.status(), std::logic_error);
        EXPECT_THROW((void)orig.received_status(), std::logic_error);
        EXPECT_THROW((void)orig.protocol_version(), std::logic_error);
        EXPECT_THROW((void)orig.headers(), std::logic_error);
        EXPECT_THROW((void)orig.trailers(), std::logic_error);
        EXPECT_THROW((void)orig.header("x-test"), std::logic_error);
        EXPECT_THROW((void)orig.trailer("x-test"), std::logic_error);
        EXPECT_THROW((void)orig.informational_responses(), std::logic_error);
        EXPECT_THROW((void)orig.reprioritize({}), std::logic_error);
        EXPECT_THROW((void)orig.body().read(), std::logic_error);
        EXPECT_THROW((void)orig.body().read_text(), std::logic_error);
        EXPECT_THROW((void)orig.bytes(), std::logic_error);
        EXPECT_TRUE(active.status() == ruvia::http_status::ok && active.header("x-test") == std::optional<std::string_view>("ok") && response_text(unwrap_client(co_await active.bytes())) == "hi");
    });

    // Expired executor, tunnel zero idle timeout, and outlived unconsumed builders.
    ruvia::test::run_on_loop([](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        return [](ruvia::worker_ref loop_ref) -> ruvia::task<void> {
            std::optional<ruvia::http_executor> outlived_ref;
            std::optional<ruvia::http_client_request> req;
            std::optional<ruvia::http_client_tunnel_request> conn;
            std::optional<ruvia::http_client_websocket_request> ws;
            {
                ruvia::http_client client(loop_ref, {.base_url_ = "http://127.0.0.1:8089"});
                auto ref = client.executor();
                outlived_ref.emplace(ref);
                EXPECT_TRUE(ref.scheme() == ruvia::http_scheme::http && ref.host() == "127.0.0.1" && ref.port() == 8089U && ref.origin().port() == 8089U);
                const ruvia::http_client_tunnel_config zero_idle{.idle_timeout_ = 0ms};
                EXPECT_THROW((void)ref.connect("127.0.0.1:8089").open(zero_idle), std::invalid_argument);
                EXPECT_THROW((void)ref.connect_udp("/udp").open(zero_idle), std::invalid_argument);
                EXPECT_THROW((void)ref.get("/chat").set_header("Connection", "Upgrade").set_header("Upgrade", "chat").upgrade(zero_idle), std::invalid_argument);

                const std::string path("/" + std::string(1024, 'p')), val(4096, 'v');
                req.emplace(ref.post(path));
                req->set_header("x-owned", val).query("owned", path).body(std::string(8192, 'b'));
                conn.emplace(ref.connect("a.b.test:443"));
                conn->protocol("owned-protocol").target(path).set_header("x-owned", val);
                ws.emplace(ref.websocket(path));
                ws->set_header("x-owned", val).subprotocol("proto");

                co_await client.shutdown();
                EXPECT_THROW((void)ref.get("/").send(), std::logic_error);
                EXPECT_THROW((void)ref.get("/").upload({}), std::logic_error);
                EXPECT_THROW((void)ref.connect("127.0.0.1:8089").open(), std::logic_error);
                EXPECT_THROW((void)ref.connect_udp("/udp").open(), std::logic_error);
                EXPECT_THROW((void)ref.with_options({}), std::logic_error);
                EXPECT_THROW((void)ref.stats(), std::logic_error);
#ifdef RUVIA_ENABLE_HTTP2
                EXPECT_THROW((void)ref.next_push(), std::logic_error);
#endif
                EXPECT_THROW((void)ref.next_advertisement(), std::logic_error);
                EXPECT_THROW((void)ref.host(), std::logic_error);
                EXPECT_THROW((void)ref.port(), std::logic_error);
                EXPECT_THROW((void)ref.scheme(), std::logic_error);
                EXPECT_THROW((void)ref.origin(), std::logic_error);
                EXPECT_THROW((void)ref.refresh_dns(), std::logic_error);
                EXPECT_THROW((void)ref.resolve_dns(), std::logic_error);
            }
            EXPECT_THROW((void)outlived_ref->refresh_dns(), std::logic_error);
            EXPECT_THROW((void)std::move(*req).send(), std::logic_error);
            EXPECT_THROW((void)std::move(*conn).open(), std::logic_error);
            EXPECT_THROW((void)std::move(*ws).connect(), std::logic_error);
        }(loop);
    });
}

TEST(Ruvia, http_client_options_redirect_preserves_server_wide_and_resource_targets) {
    struct hop final {
        std::string_view request_;
        std::string_view url_suffix_;
        std::string_view status_;
        std::string_view location_;
    };
    // @ denotes the absolute origin, // its scheme-relative form.
    constexpr hop chain[]{
        {"OPTIONS /old", "/old", "307", "@#one"},
        {"OPTIONS *", "#one", "308", "#two"},
        {"OPTIONS *", "#two", "307", "?"},
        {"OPTIONS /?", "?#two", "307", ""},
        {"OPTIONS /?", "?#two", "308", "/"},
        {"OPTIONS /", "/#two", "307", "//"},
        {"OPTIONS *", "#two", "303", "@"},
        {"GET /", "/#two", {}, {}},
    };
    run_scripted(
        [&chain](scripted_origin& origin) -> asio::awaitable<void> {
        for (const auto& step : chain) {
            auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(sock.lowest_layer());
            const auto head = co_await read_http_head(sock);
            EXPECT_TRUE(head.starts_with(std::string(step.request_) + " HTTP/1.1\r\n")) << head;
            if (step.status_.empty()) {
                co_await write_bytes(sock, http_ok("landed", true));
                continue;
            }
            std::string location(step.location_);
            if (location.starts_with('@')) {
                location.replace(0, 1, origin.url());
            } else if (location == "//") {
                location = origin.url().substr(5);
            }
            const auto reply = "HTTP/1.1 " + std::string(step.status_) + " \r\nLocation: " + location + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            co_await write_bytes(sock, reply);
        }
    },
        [](ruvia::http_client_config& config) {
        config.versions_ = {.http2_ = false};
    },
        [&chain](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        const auto base = origin.url();
        std::size_t index = 0;
        auto request = client.executor().request("OPTIONS", "/old");
        request.redirects(std::size(chain) - 1).on_redirect([&index, &chain, &base](const ruvia::http_client_redirect_hop& observed) {
            if (index + 1 >= std::size(chain)) {
                ADD_FAILURE() << "unexpected redirect";
                return false;
            }
            const auto& from = chain[index++];
            const auto& to = chain[index];
            EXPECT_EQ(observed.source_target(), from.request_.substr(from.request_.find(' ') + 1));
            EXPECT_EQ(observed.target(), to.request_.substr(to.request_.find(' ') + 1));
            EXPECT_EQ(observed.source_url(), base + std::string(from.url_suffix_));
            EXPECT_EQ(observed.target_url(), base + std::string(to.url_suffix_));
            return true;
        });
        auto response = unwrap_client(co_await std::move(request).send());
        EXPECT_EQ(index, std::size(chain) - 1);
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "landed");
    });
}

TEST(Ruvia, http_client_redirect_preserves_raw_utf8_from_an_upstream_location) {
    static constexpr std::string_view target = "/\xE7\x9B\xAE\xE6\xA0\x87/[v2]?ok=1";
    run_with_head_peer(
        {"HTTP/1.1 302 Found\r\nLocation: " + std::string(target) + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", http_ok("landed", true)},
        [](ruvia::http_client_config& config) {
        config.versions_ = {.http2_ = false};
        config.request_target_policy_ = ruvia::http_request_target_policy::proxy_preserve_utf8;
    },
        [](ruvia::http_client& client, scripted_head_peer& peer) -> ruvia::task<void> {
        auto response = unwrap_client(co_await client.executor().get("/\xE8\xB7\xB3\xE8\xBD\xAC/[0]").redirects(2).send());
        EXPECT_EQ(response.status(), ruvia::http_status::ok);
        EXPECT_EQ(response_text(unwrap_client(co_await response.bytes())), "landed");
        EXPECT_EQ(peer.requests_.size(), 2U);
        if (peer.requests_.size() == 2) {
            EXPECT_TRUE(peer.requests_[1].starts_with("GET " + std::string(target) + " HTTP/1.1\r\n"));
        }
    });
}

TEST(Ruvia, http_client_redirect_url_normalizes_ipv6_without_rewriting_location) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(sock.lowest_layer());
        (void)co_await read_http_head(sock);
        co_await write_bytes(sock, "HTTP/1.1 302 Found\r\nLocation: https://[2001:0DB8:0:0:0:0:0:1]:8443/next?q=1#part\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    },
        [](ruvia::http_client_config& config) {
        config.versions_ = {.http2_ = false};
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        std::string target_url;
        auto request = client.executor().get("/old");
        request.redirects(1).on_redirect([&target_url](const ruvia::http_client_redirect_hop& hop) {
            EXPECT_EQ(hop.location(), "https://[2001:0DB8:0:0:0:0:0:1]:8443/next?q=1#part");
            EXPECT_EQ(hop.target(), "/next?q=1");
            target_url = hop.target_url();
            return false;
        });
        auto response = unwrap_client(co_await std::move(request).send());
        EXPECT_EQ(response.status(), ruvia::http_status::found);
        EXPECT_EQ(target_url, "https://[2001:db8::1]:8443/next?q=1#part");
    });
}

TEST(Ruvia, http_client_redirect_policy_retains_responses_and_resolves_empty_absolute_paths) {
    constexpr std::string_view source_target = "/start?old=1";
    constexpr std::string_view cached_target = "/cached";
    constexpr std::string_view cached_etag = "\"cached-v1\"";
    struct redirect_case final {
        std::uint16_t status_;
        std::optional<std::string_view> location_suffix_;
        std::string_view response_body_;
        std::string_view next_target_;
    };
    constexpr redirect_case cases[]{
        {300, "/preferred", "choices", {}},
        {308, std::nullopt, "moved", {}},
        {308, "", "", "/"},
        {308, "?", "", "/?"},
    };
    std::string base_url;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        base_url = origin.url();
        const auto exchange = [&](std::string_view target, std::string_view reply, std::optional<std::string_view> expect_etag = std::nullopt) -> asio::awaitable<void> {
            auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(sock.lowest_layer());
            const auto head = co_await read_http_head(sock);
            EXPECT_TRUE(head.starts_with("GET " + std::string(target) + " HTTP/1.1\r\n"));
            if (expect_etag) {
                EXPECT_NE(head.find("If-None-Match: " + std::string(*expect_etag) + "\r\n"), std::string::npos);
            }
            co_await write_bytes(sock, reply);
        };
        for (const auto& tc : cases) {
            std::string reply = "HTTP/1.1 " + std::to_string(tc.status_) + " \r\n";
            if (tc.location_suffix_) {
                reply += "Location: " + base_url + std::string(*tc.location_suffix_) + "\r\n";
            }
            reply += "Content-Length: " + std::to_string(tc.response_body_.size()) + "\r\nConnection: close\r\n\r\n" + std::string(tc.response_body_);
            co_await exchange(source_target, reply);
            if (!tc.next_target_.empty()) {
                co_await exchange(tc.next_target_, http_ok("landed", true));
            }
        }
        co_await exchange(cached_target, "HTTP/1.1 200 OK\r\nETag: \"cached-v1\"\r\nCache-Control: no-cache\r\nContent-Length: 6\r\nConnection: close\r\n\r\ncached");
        co_await exchange(cached_target, "HTTP/1.1 304 Not Modified\r\nETag: \"cached-v1\"\r\nCache-Control: no-cache\r\nLocation: /preferred\r\nConnection: close\r\n\r\n", cached_etag);
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_ = {.http2_ = false};
    },
        [&](ruvia::http_client& client) -> ruvia::task<void> {
        for (const auto& tc : cases) {
            auto resp = unwrap_client(co_await client.executor().get(source_target).send());
            const auto body = unwrap_client(co_await resp.bytes());
            if (tc.next_target_.empty()) {
                EXPECT_EQ(resp.received_status().value(), tc.status_);
                EXPECT_EQ(resp.header("location"), tc.location_suffix_ ? std::optional(base_url + std::string(*tc.location_suffix_)) : std::nullopt);
                EXPECT_EQ(body.text(), tc.response_body_);
            } else {
                EXPECT_EQ(resp.status(), ruvia::http_status::ok);
                EXPECT_EQ(body.text(), "landed");
            }
        }
        auto initial = unwrap_client(co_await client.executor().get(cached_target).send());
        EXPECT_EQ(response_text(unwrap_client(co_await initial.bytes())), "cached");
        auto revalidated = unwrap_client(co_await client.executor().get(cached_target).set_header("If-None-Match", initial.header("etag").value()).on_redirect([](const ruvia::http_client_redirect_hop&) {
            ADD_FAILURE() << "304 Location was offered as a redirect";
            return false;
        }).send());
        EXPECT_EQ(revalidated.status(), ruvia::http_status::not_modified);
        EXPECT_EQ(revalidated.header("location"), "/preferred");
        EXPECT_TRUE(unwrap_client(co_await revalidated.bytes()).empty());
    });
}

}  // namespace client_ref_core_tests

RUVIA_MODEL(fluent_client_body_rule, ruvia::validated, RUVIA_REQUIRED_FIELD(body, std::string));
void validate(const fluent_client_body_rule& m, ruvia::validator& v) {
    v.field<"body">(m).min_bytes(5, "body too short");
}
RUVIA_MODEL(fluent_client_missing_field, RUVIA_REQUIRED_FIELD(missing_field, std::string));
RUVIA_MODEL(fluent_client_observation, RUVIA_REQUIRED_FIELD(method, std::string), RUVIA_REQUIRED_FIELD(body, std::string), RUVIA_REQUIRED_FIELD(query, std::string), RUVIA_REQUIRED_FIELD(single_header, std::string), RUVIA_REQUIRED_FIELD(span_header, std::string), RUVIA_REQUIRED_FIELD(authorization, std::string), RUVIA_REQUIRED_FIELD(proxy_authorization, std::string), RUVIA_REQUIRED_FIELD(cookie, std::string), RUVIA_REQUIRED_FIELD(content_type, std::string), RUVIA_REQUIRED_FIELD(authority, std::string));

namespace fluent_client_tests {
using namespace ruvia::http_client_test;
using namespace std::chrono_literals;

std::atomic<std::size_t> host_cancel_waiters{};
std::atomic<std::size_t> host_cancelled_requests{};
std::atomic<std::size_t> committed_pipe_rejections{};

constexpr char gzip_payload[] = "\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x4b\x49\x4d\xce\x4f\x49\x4d\x51\x28\x4a\x2d\x28\x4a\x2d\x4e\xcd\x2b\x49\x2c\xc9\xcc\xcf\x03\x00\xde\xa6\x1e\x06\x16\x00\x00\x00";
constexpr std::string_view encoded_representation(gzip_payload, sizeof(gzip_payload) - 1);
constexpr std::string_view encoded_digest = "sha-256=:vrPTezhk1SNaYbv/eicOBAg1JASM7q2s0DjKtLdm2NQ=:";
constexpr std::string_view encoded_legacy_digest = "SHA-256=vrPTezhk1SNaYbv/eicOBAg1JASM7q2s0DjKtLdm2NQ=";
constexpr std::string_view encoded_md5 = "HhL8I7WaIvCzFkAtiU6fQQ==";
constexpr std::string_view fixed_body_digest = "sha-256=:VPiUCoFfCUKgvDF/OlQ/2xYeKSju0kRhCCAu+E5gGwg=:";
constexpr std::string_view streamed_body_digest = "sha-256=:2oP2PhpHMANxLBj1r8WnkEQiGUPRCDx8WnrHI22F6NI=:";
constexpr std::string_view requested_range = "bytes=10-65562";
constexpr std::string_view response_range = "bytes 10-65562/100000";

struct redirect_destinations final {
    std::string source_{};
    std::string destination_{};
    std::string secure_{};
    std::string unregistered_{};
};

class fluent_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/fluent/inspect", &fluent_controller::inspect);
        r.post("/fluent/inspect", &fluent_controller::inspect);
        r.put("/fluent/inspect", &fluent_controller::inspect);
        r.patch("/fluent/inspect", &fluent_controller::inspect);
        r.delete_("/fluent/inspect", &fluent_controller::inspect);
        r.head("/fluent/inspect", &fluent_controller::inspect);
        r.options("/fluent/inspect", &fluent_controller::inspect);
        r.get("/fluent/redirect", &fluent_controller::redirect);
        r.post("/fluent/redirect", &fluent_controller::redirect);
        r.put("/fluent/redirect", &fluent_controller::redirect);
        r.head("/fluent/redirect", &fluent_controller::redirect);
        r.get("/fluent/redirect-fragment", &fluent_controller::redirect_fragment);
        r.get("/fluent/registered", &fluent_controller::registered_redirect);
        r.get("/fluent/stream-source", &fluent_controller::stream_source);
        r.get("/fluent/framed-source", &fluent_controller::framed_source);
        r.head("/fluent/framed-source", &fluent_controller::framed_source);
        r.get("/fluent/pipe-fixed", &fluent_controller::pipe_fixed);
        r.get("/fluent/host-cancel", &fluent_controller::host_cancel);
        r.get("/fluent/hold", &fluent_controller::hold);
        r.get("/fluent/pipe", &fluent_controller::pipe);
        r.get("/fluent/pipe-bounded", &fluent_controller::pipe_bounded);
        r.websocket("/fluent/websocket", &fluent_controller::websocket_echo, ruvia::websocket_route_config{.subprotocols_ = {"echo.v1"}, .require_subprotocol_ = true, .deflate_ = {.enabled_ = true}});
    }

private:
    ruvia::task<ruvia::http_response> inspect(ruvia::buffered_context& c) {
        const auto body = co_await c.body().read_bytes();
        fluent_client_observation obs;
        obs.set<"method">(c.request().method()).set<"body">(std::string_view(reinterpret_cast<const char*>(body.data()), body.size())).set<"query">(c.request().query("escaped name").value_or("")).set<"single_header">(c.request().header("x-owned").value_or("")).set<"span_header">(c.request().header("x-span").value_or("")).set<"authorization">(c.request().header("authorization").value_or("")).set<"proxy_authorization">(c.request().header("proxy-authorization").value_or("")).set<"cookie">(c.request().header("cookie").value_or("")).set<"content_type">(c.request().header("content-type").value_or("")).set<"authority">(c.request().authority().empty() ? c.request().header("host").value_or("") : c.request().authority());
        const auto cookie = c.request().query("set-cookie");
        const std::array headers{ruvia::http_header_view{"x-observed-method", c.request().method()}, ruvia::http_header_view{"x-observed-user-agent", c.request().header("user-agent").value_or("")}, ruvia::http_header_view{"x-observed-last-modified", c.request().header("last-modified").value_or("")}, ruvia::http_header_view{"x-observed-referer", c.request().header("referer").value_or("absent")}, ruvia::http_header_view{"set-cookie", cookie.value_or("")}};
        co_return ruvia::response::json(obs, {.headers_ = std::span(headers).first(headers.size() - (cookie ? 0U : 1U))});
    }

    ruvia::task<ruvia::http_response> redirect(ruvia::buffered_context& c) {
        (void)co_await c.body().read_bytes();
        const std::array headers{ruvia::http_header_view{"location", c.request().query("location").value_or("/fluent/inspect")}};
        co_return ruvia::response::text("redirect", {.status_ = ruvia::http_status_code(c.request().query<std::uint16_t>("status").value().value_or(302)), .headers_ = headers});
    }

    ruvia::task<ruvia::http_response> redirect_fragment(ruvia::buffered_context& c) {
        constexpr std::string_view locations[]{"redirect-fragment?hop=1#section", "?hop=2", "?hop=3#", "?hop=4", "../fluent/inspect?escaped%20name=landed#last"};
        const auto hop = c.request().query<std::size_t>("hop").value().value_or(0);
        if (hop >= std::size(locations)) {
            co_return ruvia::response::text("unknown hop", {.status_ = ruvia::http_status::not_found});
        }
        const std::array headers{ruvia::http_header_view{"location", locations[hop]}};
        co_return ruvia::response::text("redirect", {.status_ = ruvia::http_status::found, .headers_ = headers});
    }

    ruvia::task<ruvia::http_response> hold(ruvia::buffered_context& c) {
        ++host_cancel_waiters;
        (void)co_await ruvia::sleep_for(c.worker(), 5s, c.stop_token());
        co_return ruvia::response::text("released");
    }

    ruvia::task<void> host_cancel(ruvia::stream_context& c) {
        ruvia::stop_source independent;
        if (const auto code = co_await client_error_code(ruvia::http(c, "source").with_options({.timeout_ = 500ms, .stop_token_ = independent.token()}).get("/fluent/hold").send());
            code == std::make_error_code(std::errc::operation_canceled) && !independent.stop_requested()) {
            ++host_cancelled_requests;
        }
        if (!c.stop_token().stop_requested()) {
            if (auto output = co_await c.response().stream_text().commit()) {
                co_await output->write("finished");
                co_await std::move(*output).finish();
            }
        }
    }

    ruvia::task<ruvia::http_response> registered_redirect(ruvia::buffered_context& c) {
        const auto& targets = *c.worker_state<std::shared_ptr<redirect_destinations>>();
        const auto mode = c.request().query("mode").value_or("cross");
        const auto& target = mode == "unregistered" ? targets.unregistered_ : targets.destination_;
        auto origin = ruvia::http(c, mode == "downgrade" ? "secure" : "source");
        auto resp = unwrap_client(co_await origin.post("/fluent/redirect").query("location", target + "/fluent/inspect").query("status", c.request().query("status").value_or("302")).set_header("authorization", "Bearer source-secret").set_header("proxy-authorization", "Basic proxy-secret").set_header("cookie", "explicit=source-secret").set_header("content-type", "text/plain").body("source-body").send());
        const auto status = resp.status();
        auto body = unwrap_client(co_await resp.bytes());
        co_return ruvia::response::body(body.bytes(), {.status_ = status});
    }

    ruvia::task<void> stream_source(ruvia::stream_context& c) {
        if (c.request().query("mode") == "decoded-trailer") {
            const std::array headers{ruvia::http_header_view{"Content-Encoding", "gzip"}, ruvia::http_header_view{"Trailer", "Content-Digest, ETag, Repr-Digest, X-Finished"}};
            if (auto out = co_await c.response().stream({.headers_ = headers}).commit()) {
                co_await out->write(encoded_representation);
                const std::array trailers{ruvia::http_header_view{"Content-Digest", encoded_digest}, ruvia::http_header_view{"ETag", "\"gzip-v1\""}, ruvia::http_header_view{"Repr-Digest", encoded_digest}, ruvia::http_header_view{"X-Finished", "yes"}};
                co_await std::move(*out).finish(trailers);
            }
            co_return;
        }
        const std::array headers{ruvia::http_header_view{"x-stream-source", "retained"}, ruvia::http_header_view{"Content-Type", "application/octet-stream"}, ruvia::http_header_view{"Date", "Thu, 01 Jan 1970 00:00:00 GMT"}, ruvia::http_header_view{"Link", "</first>; rel=preload"}, ruvia::http_header_view{"Link", "</second>; rel=preload"}, ruvia::http_header_view{"Trailer", "Content-Digest, ETag, Repr-Digest, X-Finished"}};
        if (auto out = co_await c.response().stream({.status_ = ruvia::http_status::created, .headers_ = headers}).commit()) {
            co_await out->write("first");
            co_await out->write("second");
            const std::array trailers{ruvia::http_header_view{"Content-Digest", streamed_body_digest}, ruvia::http_header_view{"ETag", "\"stream-v1\""}, ruvia::http_header_view{"Repr-Digest", streamed_body_digest}, ruvia::http_header_view{"X-Finished", "yes"}};
            co_await std::move(*out).finish(trailers);
        }
    }

    ruvia::task<ruvia::http_response> framed_source(ruvia::buffered_context& c) {
        const auto mode = c.request().query("mode").value_or("");
        if (mode == "decoded" || mode.starts_with("raw")) {
            ruvia::http_response resp;
            resp.header("content-encoding", "gzip");
            resp.header("etag", "\"gzip-v1\"");
            resp.header("Content-Digest", encoded_digest);
            resp.header("Repr-Digest", encoded_digest);
            resp.header("Digest", encoded_legacy_digest);
            resp.header("Content-MD5", encoded_md5);
            resp.body(encoded_representation);
            co_return resp;
        }
        auto resp = ruvia::response::text(std::string(65553, 'x'));
        resp.header("etag", "\"identity-v1\"");
        if (mode.starts_with("no-transform")) {
            resp.header("Cache-Control", "public, No-Transform");
        }
        resp.header("Content-Digest", fixed_body_digest);
        resp.header("Repr-Digest", fixed_body_digest);
        if (c.request().header("Range") == requested_range) {
            resp.status(ruvia::http_status::partial_content);
            resp.header("Content-Range", response_range);
        }
        co_return resp;
    }

    ruvia::task<void> pipe_fixed(ruvia::stream_context& c) {
        const auto mode = c.request().query("mode").value_or("");
        const auto origin = ruvia::http(c, "source");
        auto req = mode == "raw-head" ? origin.head("/fluent/framed-source") : origin.get(mode == "decoded-trailer" ? "/fluent/stream-source" : "/fluent/framed-source");
        const bool range = mode.starts_with("range");
        if (range) {
            req.set_header("Range", requested_range);
        }
        if (mode.starts_with("raw")) {
            req.configure({.decode_content_ = false});
        }
        req.query("mode", mode);
        auto resp = unwrap_client(co_await std::move(req).send());
        auto forwarding = resp.pipe_to(c);
        if (mode == "committed") {
            const std::array empty{ruvia::http_header_view{"content-length", "0"}};
            co_await c.response().stream({.headers_ = empty}).finish();
            if (co_await throws_on_await<std::logic_error>(std::move(forwarding))) {
                ++committed_pipe_rejections;
            }
            co_return;
        }
        std::size_t consumed = 0;
        if (mode == "partial" || mode == "range-partial" || mode == "raw-partial" || mode.starts_with("no-transform")) {
            const auto first = unwrap_client(co_await resp.body().read_text());
            consumed += first ? first->size() : 0;
            const auto second = unwrap_client(co_await resp.body().read());
            consumed += second ? second->size() : 0;
        }
        const auto consumed_text = std::to_string(consumed);
        if (mode == "no-transform-taken") {
            (void)std::move(resp).take_headers();
        }
        if (mode == "range-partial" || mode == "raw-partial" || mode == "raw-head" || mode.starts_with("no-transform")) {
            if (co_await throws_on_await<std::logic_error>(std::move(forwarding))) {
                const std::array headers{ruvia::http_header_view{"x-consumed", consumed_text}};
                if (auto out = co_await c.response().stream_text({.status_ = ruvia::http_status::conflict, .headers_ = headers}).commit()) {
                    co_await out->write(range ? "range already read" : "transformation forbidden");
                    co_await std::move(*out).finish();
                }
            }
            co_return;
        }
        const std::array fields{ruvia::http_header_view{"x-consumed", consumed_text}, ruvia::http_header_view{"content-length", "999999"}};
        (void)c.response().stream({.headers_ = fields});
        check_client(co_await std::move(forwarding));
    }

    ruvia::task<void> pipe(ruvia::stream_context& c) {
        auto resp = unwrap_client(co_await ruvia::http(c, "source").get("/fluent/stream-source").send());
        auto forwarding = resp.pipe_to(c);
        const std::array fields{ruvia::http_header_view{"link", "</stale>; rel=prev"}, ruvia::http_header_view{"X-Local", "preserved"}, ruvia::http_header_view{"LINK", "</also-stale>; rel=next"}, ruvia::http_header_view{"X-LOCAL", "second"}, ruvia::http_header_view{"Content-Type", "text/plain"}};
        (void)c.response().stream({.headers_ = fields});
        auto moved = std::move(resp);
        check_client(co_await std::move(forwarding));
        if (!unwrap_client(moved.body().verify_complete())) {
            throw std::runtime_error("response pipe did not consume moved source");
        }
    }

    ruvia::task<void> pipe_bounded(ruvia::stream_context& c) {
        auto resp = unwrap_client(co_await ruvia::http(c, "source").get("/fluent/stream-source").send());
        ruvia::stop_source stop;
        stop.request_stop();
        if (co_await client_error_code(resp.pipe_to(c, {.stop_token_ = stop.token()})) != std::make_error_code(std::errc::operation_canceled) || unwrap_client(resp.body().verify_complete())) {
            throw std::runtime_error("stopped response pipe did not fail before forwarding");
        }
        EXPECT_THROW((void)resp.pipe_to(c, {.timeout_ = 0ms}), std::invalid_argument);
        check_client(co_await resp.pipe_to(c, {.timeout_ = 5s}));
    }

    ruvia::task<void> websocket_echo(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        if (c.request().header("x-owned") != "pooled") {
            throw std::runtime_error("WebSocket builder did not retain its fields");
        }
        while (auto msg = unwrap_client(co_await ws.read())) {
            check_client(co_await ws.send_borrowed(std::move(*msg)));
        }
    }
};

class server final {
public:
    server() :
        source_port_(io_),
        destination_port_(io_),
        secure_port_(io_),
        unknown_port_(io_),
        identity_("localhost"),
        targets_(std::make_shared<redirect_destinations>()) {
        targets_->source_ = make_url(source_port_.endpoint().port());
        targets_->destination_ = make_url(destination_port_.endpoint().port());
        targets_->secure_ = make_url(secure_port_.endpoint().port(), true, "localhost");
        targets_->unregistered_ = make_url(unknown_port_.endpoint().port());
        const std::array listeners{
            ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = source_port_.endpoint().port(), .https_ = {.port_ = secure_port_.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity_.ca_file_, .private_key_file_ = identity_.private_key_file()}}}}}}}},
            ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = destination_port_.endpoint().port()}},
        };
        auto& app = ruvia::app();
        app.clear_routes()
            .controller<fluent_controller>()
            .set_workers({.worker_count_ = 1})
            .set_listeners(std::span<const ruvia::listen_config>(listeners))
            .install(ruvia::use_http_client({.alias_ = "source", .base_url_ = targets_->source_, .request_timeout_ = 3s, .versions_ = {.http2_ = false}, .cookies_ = {{"configured", "source-secret"}}}))
            .install(ruvia::use_http_client({.alias_ = "destination", .base_url_ = targets_->destination_, .request_timeout_ = 3s, .versions_ = {.http2_ = false}}))
            .install(ruvia::use_http_client({.alias_ = "secure", .base_url_ = targets_->secure_, .request_timeout_ = 3s, .versions_ = {.http2_ = false}, .tls_ = {.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = identity_.ca_file_}, .server_name_ = "localhost"}}}));
        app.use_worker_state<std::shared_ptr<redirect_destinations>>([targets = targets_] {
            return targets;
        });
        app.add_start_hook([this] {
            ready_.set_value();
        });
        auto ready = ready_.get_future();
        run_.emplace(app);
        ruvia::test::wait_until([&] {
            if (const auto fail = run_->failure()) {
                std::rethrow_exception(fail);
            }
            return ready.wait_for(0s) == std::future_status::ready;
        }, 10s);
        ready.get();
    }

    const redirect_destinations& targets() const noexcept {
        return *targets_;
    }
    ruvia::http_client_config secure_config() const {
        return {.alias_ = "secure", .base_url_ = targets_->secure_, .versions_ = {.http2_ = false}, .tls_ = {.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = identity_.ca_file_}, .server_name_ = "localhost"}}};
    }
    void finish() {
        ruvia::app().request_stop();
        run_->join();
    }

private:
    asio::io_context io_;
    ruvia::test::tcp_port_reservation source_port_;
    ruvia::test::tcp_port_reservation destination_port_;
    ruvia::test::tcp_port_reservation secure_port_;
    ruvia::test::tcp_port_reservation unknown_port_;
    ruvia::test::tls_identity identity_;
    std::shared_ptr<redirect_destinations> targets_;
    std::promise<void> ready_;
    std::optional<ruvia::test::app_run> run_;
};

ruvia::task<void> verify_redirect_observer(const ruvia::http_executor& origin, const std::string& base_url) {
    struct hop_t final {
        std::string_view target_;
        std::string_view fragment_;
    };
    constexpr hop_t uris[]{
        {"/fluent/redirect-fragment?hop=0", ""},
        {"/fluent/redirect-fragment?hop=1", "#section"},
        {"/fluent/redirect-fragment?hop=2", "#section"},
        {"/fluent/redirect-fragment?hop=3", "#"},
        {"/fluent/redirect-fragment?hop=4", "#"},
        {"/fluent/inspect?escaped%20name=landed", "#last"},
    };
    std::size_t hops = 0;
    auto req = origin.get(uris[0].target_);
    req.on_redirect([&](const ruvia::http_client_redirect_hop& hop) {
        const auto from = hops++;
        const auto to = from + 1;
        if (to >= std::size(uris)) {
            ADD_FAILURE();
            return false;
        }
        EXPECT_FALSE(hop.cross_origin());
        EXPECT_EQ(hop.source_url(), base_url + std::string(uris[from].target_) + std::string(uris[from].fragment_));
        EXPECT_EQ(hop.target_url(), base_url + std::string(uris[to].target_) + std::string(uris[to].fragment_));
        return true;
    });
    auto resp = unwrap_client(co_await std::move(req).send());
    EXPECT_EQ(hops, std::size(uris) - 1);
    const auto report = unwrap_client(co_await resp.json<fluent_client_observation>());
    EXPECT_EQ(report.value().get<"query">(), "landed");
}

void verify_standalone_origins_and_host_cancel(server& srv) {
    ruvia::test::run_on_loop([&srv](const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](ruvia::worker_ref loop_ref, ruvia::worker_ref worker_val, server& s) -> ruvia::task<void> {
            auto secure = s.secure_config();
            auto untrusted = secure;
            untrusted.alias_ = "untrusted";
            untrusted.tls_ = {};
            const std::array configs{
                ruvia::http_client_config{.base_url_ = s.targets().source_, .versions_ = {.http2_ = false}, .received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send, .user_agent_ = "source-agent", .cookies_ = {{"configured", "source"}}},
                ruvia::http_client_config{.alias_ = "destination", .base_url_ = s.targets().destination_, .versions_ = {.http2_ = false}, .user_agent_ = "destination-agent", .cookies_ = {{"configured", "destination"}}},
                secure,
                untrusted,
            };
            co_await with_http_client(loop_ref, std::span<const ruvia::http_client_config>(configs), [&](ruvia::http_client& client) -> ruvia::task<void> {
                const auto src = client.executor();
                const auto dst = client.executor("destination");
                for (const auto referer : {"HtTpS://example.test/private", "WSS://example.test/chat"}) {
                    const auto rejected = co_await src.get("/fluent/inspect").set_header("rEfErEr", referer).send();
                    EXPECT_TRUE(!rejected && rejected.error().code() == ruvia::http_client_errc::invalid_request && !rejected.error().request_written());
                }
                const std::array tagged{ruvia::http_header_view::forward("Referer", "https://example.test/private")};
                const auto blocked = co_await src.get("/fluent/inspect").headers(tagged).send();
                EXPECT_TRUE(!blocked && blocked.error().code() == ruvia::http_client_errc::invalid_request && !blocked.error().request_written());
                const auto referrer = s.targets().secure_ + "/private";
                const auto tls = client.executor("secure");
                auto secure_request = unwrap_client(co_await tls.head("/fluent/inspect").set_header("Referer", referrer).send());
                EXPECT_EQ(secure_request.header("x-observed-referer"), referrer);
                auto forwarded = unwrap_client(co_await src.head("/fluent/inspect").configure({.field_source_ = ruvia::http_request_field_source::forwarded}).set_header("Referer", referrer).send());
                EXPECT_EQ(forwarded.header("x-observed-referer"), referrer);
                for (const auto source : {"/source", "https+custom://example.test/public"}) {
                    auto same = unwrap_client(co_await src.head("/fluent/redirect").set_header("Referer", source).send());
                    EXPECT_EQ(same.header("x-observed-referer"), source);
                }
                auto downgrade = tls.head("/fluent/redirect");
                downgrade.query("location", s.targets().destination_ + "/fluent/inspect").set_header("Referer", referrer).on_redirect([](const ruvia::http_client_redirect_hop&) {
                    return true;
                });
                auto redirected = unwrap_client(co_await std::move(downgrade).send());
                EXPECT_EQ(redirected.header("x-observed-referer"), "absent");
                for (const std::string_view status : {"302", "307"}) {
                    auto res = unwrap_client(co_await src.post("/fluent/redirect").query("status", status).query("location", s.targets().destination_ + "/fluent/inspect").set_header("authorization", "Bearer s").set_header("proxy-authorization", "Basic p").set_header("cookie", "explicit=s").set_header("content-type", "text/plain").body("source-body").send());
                    EXPECT_EQ(res.header("x-observed-user-agent"), "destination-agent");
                    const auto rpt = unwrap_client(co_await res.json<fluent_client_observation>());
                    EXPECT_TRUE(rpt.value().get<"method">() == (status == "302" ? "GET" : "POST") && rpt.value().get<"body">() == (status == "302" ? "" : "source-body") && rpt.value().get<"authorization">().empty() && rpt.value().get<"proxy_authorization">().empty() && rpt.value().get<"cookie">() == "configured=destination");
                }
                for (const auto& origin : {src, dst}) {
                    auto set = unwrap_client(co_await origin.get("/fluent/inspect").query("set-cookie", "received=retained; Path=/").send());
                    (void)unwrap_client(co_await set.bytes());
                }
                {
                    auto r1 = unwrap_client(co_await src.get("/fluent/inspect").send());
                    EXPECT_EQ(r1.header("x-observed-user-agent"), "source-agent");
                    const auto obs1 = unwrap_client(co_await r1.json<fluent_client_observation>());
                    EXPECT_EQ(obs1.value().get<"cookie">(), "configured=source; received=retained");
                    auto r2 = unwrap_client(co_await dst.get("/fluent/inspect").send());
                    const auto obs2 = unwrap_client(co_await r2.json<fluent_client_observation>());
                    EXPECT_EQ(obs2.value().get<"cookie">(), "configured=destination");
                }
                EXPECT_EQ(unwrap_client(co_await src.get("/fluent/redirect").query("location", s.targets().unregistered_ + "/fluent/inspect").send()).status(), ruvia::http_status::found);
                EXPECT_EQ(unwrap_client(co_await client.executor("secure").get("/fluent/redirect").query("location", s.targets().destination_ + "/fluent/inspect").send()).status(), ruvia::http_status::found);
                EXPECT_EQ(co_await client_error_code(client.executor("untrusted").get("/fluent/inspect").send()), ruvia::make_error_code(ruvia::http_client_errc::tls_failed));
                EXPECT_THROW((void)client.executor("unknown"), std::system_error);
            });

            // Shared result budget across origins.
            co_await with_http_client(loop_ref, std::span<const ruvia::http_client_config>(configs.data(), 2), [&](ruvia::http_client& bounded) -> ruvia::task<void> {
                auto first = unwrap_client(co_await bounded.executor().get("/fluent/stream-source").send());
                const auto retained = unwrap_client(co_await first.bytes(11));
                EXPECT_EQ(retained.text(), "firstsecond");
                auto second = unwrap_client(co_await bounded.executor("destination").get("/fluent/stream-source").send());
                EXPECT_EQ(co_await client_error_code(second.bytes(11)), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
            }, {.result_budget_ = {.max_retained_bytes_ = 16}});

            // Downstream cancellation cancels upstream c.http_client() even with independent stop_token.
            co_await with_http_client(loop_ref, {.base_url_ = s.targets().source_, .request_timeout_ = 2s, .versions_ = {.http2_ = false}}, [&](ruvia::http_client& owner) -> ruvia::task<void> {
                const auto before_w = host_cancel_waiters.load();
                const auto before_c = host_cancelled_requests.load();
                ruvia::stop_source stop;
                std::optional<std::error_code> code;
                ruvia::task_group tasks(worker_val);
                tasks.spawn([](ruvia::http_client& c, ruvia::stop_token tok, std::optional<std::error_code>& out) -> ruvia::task<void> {
                    out = co_await client_error_code(c.executor().with_options({.stop_token_ = std::move(tok)}).get("/fluent/host-cancel").send());
                }(owner, stop.token(), code));
                for (int i = 0; i != 1000 && host_cancel_waiters.load() == before_w; ++i) {
                    (void)co_await ruvia::sleep_for(worker_val, 1ms);
                }
                EXPECT_GT(host_cancel_waiters.load(), before_w);
                stop.request_stop();
                co_await tasks.join();
                EXPECT_EQ(code, std::make_error_code(std::errc::operation_canceled));
                for (int i = 0; i != 1000 && host_cancelled_requests.load() == before_c; ++i) {
                    (void)co_await ruvia::sleep_for(worker_val, 1ms);
                }
                EXPECT_GT(host_cancelled_requests.load(), before_c);
            });
        }(loop, worker, srv);
    });
}

}  // namespace fluent_client_tests

TEST(Ruvia, http_client_moved_upload_response_retains_buffered_body_and_trailers) {
    using namespace ruvia::http_client_test;
    using namespace ruvia::http_client_test::http_client_pool_test;
    using namespace std::chrono_literals;
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        return [](asio::io_context& io_ref, ruvia::worker_ref loop_ref, ruvia::worker_ref worker_val) -> ruvia::task<void> {
            scripted_origin origin(io_ref, worker_val);
            origin.start([](scripted_origin& o) -> asio::awaitable<void> {
                auto sock = co_await o.acceptor().async_accept(asio::use_awaitable);
                auto watched = o.watch_scoped(sock.lowest_layer());
                std::string buf;
                (void)co_await read_http_head(sock, buf);
                co_await asio::async_read_until(sock, asio::dynamic_buffer(buf), "\r\n0\r\n\r\n", asio::use_awaitable);
                const std::string reply = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Encoding: gzip\r\nTrailer: X-Receipt\r\nX-Job: completed\r\n\r\n2a\r\n" + std::string(fluent_client_tests::encoded_representation) + "\r\n0\r\nX-Receipt: verified\r\n\r\n";
                co_await write_bytes(sock, reply);
            }(origin));
            std::optional<ruvia::http_client_response> retained;
            std::optional<ruvia::task<tl::expected<ruvia::http_client_response_bytes, ruvia::http_client_failure>>> collect;
            const auto url = origin.url();
            co_await with_http_client(loop_ref, {.base_url_ = url, .request_timeout_ = 2s, .versions_ = {.http2_ = false}}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                auto ex = unwrap_client(co_await client.executor().post("/upload").upload({}));
                check_client(co_await ex.body().write("data"));
                check_client(co_await ex.body().finish());
                auto resp = unwrap_client(co_await ex.response());
                EXPECT_EQ(resp.trailer("x-receipt"), "verified");
                collect.emplace(resp.bytes());
                retained.emplace(std::move(resp));
            });
            origin.stop_accepting();
            co_await origin.join();
            EXPECT_EQ(retained->header("x-job"), "completed");
            EXPECT_FALSE(unwrap_client(retained->body().verify_complete()));
            EXPECT_EQ(response_text(unwrap_client(co_await std::move(*collect))), "decoded representation");
            EXPECT_TRUE(unwrap_client(retained->body().verify_complete()));
            const auto trailers = std::move(*retained).take_trailers();
            EXPECT_TRUE(retained->trailers().empty());
            retained.reset();
            EXPECT_EQ(ruvia::find_first_http_header(trailers, "x-receipt"), "verified");
        }(io, loop, worker);
    });
}

TEST(Ruvia, http_client_fluent_ownership_json_pipe_redirects_and_websocket) {
    using namespace fluent_client_tests;
    server srv;
    std::exception_ptr failure;
    try {
        ruvia::test::run_on_loop([&srv](const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            return [](ruvia::worker_ref loop_ref, ruvia::worker_ref worker_val, server& s) -> ruvia::task<void> {
                co_await with_http_client(loop_ref, {.base_url_ = s.targets().source_, .request_timeout_ = 5s, .versions_ = {.http2_ = false}}, [&](ruvia::http_client& client) -> ruvia::task<void> {
                    const auto origin = client.executor();
                    // 1. Owned request inputs, query escaping, JSON decode/validation & replay.
                    auto cold = [&] {
                        std::string path("/fluent/inspect"), name("x-owned"), value("owned-value"), qn("escaped name"), qv("a &b=+/%?#\xc3\xa9"), sv("span-value"), body("owned-payload");
                        const std::array fields{ruvia::http_header_view{"x-span", sv}};
                        auto req = origin.post(path);
                        req.headers(fields).set_header(name, value).query(qn, qv).body(std::as_bytes(std::span(body)));
                        path = "/changed";
                        name = "x-changed";
                        value = "changed";
                        qn = "changed";
                        qv = "changed";
                        sv = "changed";
                        body = "changed";
                        return std::move(req).send();
                    }();
                    auto resp = unwrap_client(co_await std::move(cold));
                    auto obs = unwrap_client(co_await resp.json<fluent_client_observation>());
                    EXPECT_EQ(obs.value().get<"body">(), "owned-payload");
                    EXPECT_EQ(obs.value().get<"query">(), "a &b=+/%?#\xc3\xa9");
                    EXPECT_EQ(obs.value().get<"single_header">(), "owned-value");
                    EXPECT_EQ(obs.value().get<"span_header">(), "span-value");
                    EXPECT_EQ(co_await client_error_code(resp.json<fluent_client_observation>()), ruvia::make_error_code(ruvia::http_client_errc::invalid_json));

                    {
                        auto short_r = unwrap_client(co_await origin.post("/fluent/inspect").body("x").send());
                        const auto rej = co_await short_r.json<fluent_client_body_rule>();
                        EXPECT_FALSE(rej.has_value());
                        if (!rej && rej.error().issues().size() == 1) {
                            EXPECT_EQ(rej.error().issues()[0].code(), "too_small");
                        }
                        auto miss_r = unwrap_client(co_await origin.get("/fluent/inspect").send());
                        const auto miss = co_await miss_r.json<fluent_client_missing_field>();
                        EXPECT_FALSE(miss.has_value());
                        if (!miss && miss.error().issues().size() == 1) {
                            EXPECT_EQ(miss.error().issues()[0].code(), "required");
                        }
                    }
                    {
                        const auto encoded = ruvia::to_json(obs.value());
                        auto model = std::move(ruvia::parse_json<fluent_client_observation>(encoded)).value();
                        auto jr = unwrap_client(co_await origin.post("/fluent/inspect").json(model).send());
                        auto jo = unwrap_client(co_await jr.json<fluent_client_observation>());
                        EXPECT_EQ(jo.value().get<"content_type">(), "application/json");
                    }

                    // 2. response.pipe_to(c): streamed + bounded + fixed/partial/decoded/raw/range/committed.
                    {
                        auto piped = unwrap_client(co_await origin.get("/fluent/pipe").send());
                        EXPECT_EQ(piped.status(), ruvia::http_status::created);
                        EXPECT_EQ(piped.header("x-stream-source"), "retained");
                        EXPECT_EQ(piped.header("content-type"), "application/octet-stream");
                        std::vector<std::string_view> lines;
                        for (const auto& f : piped.headers()) {
                            if (ruvia::http_ascii_equals_ignore_case(f.name(), "link") || ruvia::http_ascii_equals_ignore_case(f.name(), "x-local")) {
                                lines.push_back(f.value());
                            }
                        }
                        EXPECT_EQ(lines, (std::vector<std::string_view>{"</first>; rel=preload", "preserved", "second", "</second>; rel=preload"}));
                        EXPECT_EQ(response_text(unwrap_client(co_await piped.bytes())), "firstsecond");
                        EXPECT_EQ(piped.trailer("x-finished"), "yes");
                        EXPECT_EQ(piped.trailer("Content-Digest"), streamed_body_digest);
                        EXPECT_EQ(piped.trailer("ETag"), "\"stream-v1\"");

                        auto bounded = unwrap_client(co_await origin.get("/fluent/pipe-bounded").send());
                        EXPECT_EQ(response_text(unwrap_client(co_await bounded.bytes())), "firstsecond");
                        EXPECT_EQ(bounded.trailer("x-finished"), "yes");
                    }
                    for (const std::string_view mode : {"", "partial", "decoded"}) {
                        auto piped = unwrap_client(co_await origin.get("/fluent/pipe-fixed").query("mode", mode).send());
                        const auto consumed = std::stoull(std::string(piped.header("x-consumed").value_or("0")));
                        if (mode == "decoded") {
                            EXPECT_FALSE(piped.header("content-encoding"));
                            EXPECT_EQ(piped.header("etag"), "W/\"gzip-v1\"");
                            for (const auto f : {"Content-Digest", "Repr-Digest", "Digest", "Content-MD5"}) {
                                EXPECT_FALSE(piped.header(f)) << f;
                            }
                            EXPECT_EQ(response_text(unwrap_client(co_await piped.bytes())), "decoded representation");
                        } else {
                            EXPECT_EQ(piped.content_length(), 65553U - consumed);
                            EXPECT_EQ(piped.header("etag").has_value(), mode.empty());
                            EXPECT_EQ(response_text(unwrap_client(co_await piped.bytes())), std::string(65553U - consumed, 'x'));
                        }
                    }
                    {
                        auto dt = unwrap_client(co_await origin.get("/fluent/pipe-fixed").query("mode", "decoded-trailer").send());
                        EXPECT_EQ(dt.header("Trailer"), "ETag, X-Finished");
                        EXPECT_EQ(response_text(unwrap_client(co_await dt.bytes())), "decoded representation");
                        EXPECT_EQ(dt.trailer("etag"), "W/\"gzip-v1\"");
                        EXPECT_FALSE(dt.trailer("Content-Digest"));
                        EXPECT_EQ(dt.trailer("X-Finished"), "yes");

                        auto raw = unwrap_client(co_await origin.get("/fluent/pipe-fixed").configure({.decode_content_ = false}).query("mode", "raw").send());
                        EXPECT_EQ(raw.header("content-encoding"), "gzip");
                        EXPECT_EQ(raw.header("Content-Digest"), encoded_digest);
                        EXPECT_EQ(response_text(unwrap_client(co_await raw.bytes())), encoded_representation);

                        auto rng = unwrap_client(co_await origin.get("/fluent/pipe-fixed").set_header("Range", requested_range).query("mode", "range").send());
                        EXPECT_EQ(rng.status(), ruvia::http_status::partial_content);
                        EXPECT_EQ(rng.header("Content-Range"), response_range);
                        EXPECT_EQ(response_text(unwrap_client(co_await rng.bytes())), std::string(65553, 'x'));

                        auto rng_p = unwrap_client(co_await origin.get("/fluent/pipe-fixed").set_header("Range", requested_range).query("mode", "range-partial").send());
                        EXPECT_EQ(rng_p.status(), ruvia::http_status::conflict);
                        EXPECT_EQ(response_text(unwrap_client(co_await rng_p.bytes())), "range already read");

                        for (const std::string_view mode : {"no-transform", "no-transform-taken", "raw-partial", "raw-head"}) {
                            auto rejected = unwrap_client(co_await origin.get("/fluent/pipe-fixed").query("mode", mode).send());
                            EXPECT_EQ(rejected.status(), ruvia::http_status::conflict);
                            EXPECT_EQ(std::stoull(std::string(rejected.header("x-consumed").value_or("0"))) > 0, mode != "raw-head");
                            EXPECT_EQ(response_text(unwrap_client(co_await rejected.bytes())), "transformation forbidden");
                        }

                        committed_pipe_rejections.store(0);
                        auto committed = unwrap_client(co_await origin.get("/fluent/pipe-fixed").query("mode", "committed").send());
                        EXPECT_TRUE(unwrap_client(co_await committed.bytes()).empty());
                        ruvia::test::wait_until([] {
                            return committed_pipe_rejections.load() == 1;
                        }, 5s);
                    }

                    // 3. All 7 fluent HTTP method builders.
                    using method_fn = ruvia::http_client_request (ruvia::http_executor::*)(std::string_view) const;
                    for (const auto& [m, fn] : std::array<std::pair<std::string_view, method_fn>, 7>{{{"GET", &ruvia::http_executor::get}, {"POST", &ruvia::http_executor::post}, {"PUT", &ruvia::http_executor::put}, {"PATCH", &ruvia::http_executor::patch}, {"DELETE", &ruvia::http_executor::delete_}, {"HEAD", &ruvia::http_executor::head}, {"OPTIONS", &ruvia::http_executor::options}}}) {
                        auto r = unwrap_client(co_await (origin.*fn)("/fluent/inspect").send());
                        EXPECT_EQ(r.header("x-observed-method"), m);
                        auto b = unwrap_client(co_await r.bytes());
                        EXPECT_EQ(b.empty(), m == "HEAD");
                    }

                    // 4. Redirect matrix, fragment observer, and app().register_http_client cross-origin rules.
                    struct rc final {
                        std::string_view status_;
                        std::string_view method_;
                        std::string_view expected_;
                        bool keep_;
                    };
                    for (const auto tc : std::array{rc{"301", "POST", "GET", false}, rc{"302", "POST", "GET", false}, rc{"303", "PUT", "GET", false}, rc{"307", "POST", "POST", true}, rc{"308", "PUT", "PUT", true}}) {
                        const std::string payload = std::string(1024, 'r') + std::string("\0b", 2);
                        auto r = unwrap_client(co_await origin.request(tc.method_, "/fluent/redirect").query("status", tc.status_).redirects(tc.status_ == "308" ? 1 : 5).set_header("authorization", "Bearer same").set_header("content-type", "text/plain").set_header("Last-Modified", "Mon, 01 Jan 2024 00:00:00 GMT").body(payload).send());
                        EXPECT_EQ(r.header("x-observed-last-modified"), tc.keep_ ? std::string_view("Mon, 01 Jan 2024 00:00:00 GMT") : std::string_view{});
                        auto rpt = unwrap_client(co_await r.json<fluent_client_observation>());
                        EXPECT_EQ(rpt.value().get<"method">(), tc.expected_);
                        EXPECT_EQ(rpt.value().get<"body">(), tc.keep_ ? std::string_view(payload) : std::string_view{});
                        EXPECT_EQ(rpt.value().get<"authorization">(), "Bearer same");
                    }
                    co_await verify_redirect_observer(origin, s.targets().source_);
                    auto head_redir = unwrap_client(co_await origin.head("/fluent/redirect").query("status", "303").send());
                    EXPECT_EQ(head_redir.header("x-observed-method"), "HEAD");
                    EXPECT_EQ(unwrap_client(co_await origin.get("/fluent/redirect").redirects(0).send()).status(), ruvia::http_status::found);
                    for (const std::string_view status : {"302", "307"}) {
                        auto r = unwrap_client(co_await origin.get("/fluent/registered").query("status", status).send());
                        auto rpt = unwrap_client(co_await r.json<fluent_client_observation>());
                        EXPECT_EQ(rpt.value().get<"method">(), status == "307" ? "POST" : "GET");
                        EXPECT_TRUE(rpt.value().get<"authorization">().empty());
                        EXPECT_TRUE(rpt.value().get<"proxy_authorization">().empty());
                        EXPECT_TRUE(rpt.value().get<"cookie">().empty());
                    }
                    for (const auto mode : {"unregistered", "downgrade"}) {
                        EXPECT_EQ(unwrap_client(co_await origin.get("/fluent/registered").query("mode", mode).redirects(0).send()).status(), ruvia::http_status::found);
                    }

                    // 5. Fluent WebSocket builder over H1 (and H2 when enabled).
                    for (const auto protocol : {
                             ruvia::http_client_versions{.http2_ = false},
#if defined(RUVIA_ENABLE_HTTP2)
                             ruvia::http_client_versions{.http1_ = false},
#endif
                         }) {
                        co_await with_http_client(loop_ref, {.base_url_ = s.targets().source_, .request_timeout_ = 60ms, .versions_ = protocol}, [&](ruvia::http_client& ws_client) -> ruvia::task<void> {
                            ruvia::stop_source opening;
                            const auto executor = ws_client.executor().with_options({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() + 100ms), .stop_token_ = opening.token()});
                            auto session = unwrap_client(co_await executor.websocket("/fluent/websocket").set_header("x-owned", "pooled").subprotocol("echo.v1").deflate({.compression_ = {.enabled_ = true}}).connect());
                            EXPECT_EQ(session.subprotocol(), "echo.v1");
                            opening.request_stop();
                            EXPECT_EQ(co_await ruvia::sleep_for(worker_val, 120ms), ruvia::sleep_status::elapsed);
                            EXPECT_TRUE(session.connected());
                            check_client(co_await session.text("fluent-ws", {.compress_ = true}));
                            const auto msg = unwrap_client(co_await session.read());
                            EXPECT_TRUE(msg && msg->text() == "fluent-ws");
                            EXPECT_EQ(co_await system_error_code(session.read({.timeout_ = 20ms})), std::make_error_code(std::errc::timed_out));
                            EXPECT_TRUE(session.connected());
                            check_client(co_await session.close({.code_ = ruvia::websocket_close_status::normal_closure, .reason_ = "pooled"}));
                            EXPECT_FALSE(unwrap_client(co_await session.read()).has_value());
                            EXPECT_EQ(session.peer_close_reason(), "pooled");
                        });
                    }
                });
            }(loop, worker, srv);
        });
        verify_standalone_origins_and_host_cancel(srv);
    } catch (...) {
        failure = std::current_exception();
    }
    srv.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

TEST(Ruvia, http_client_builders_set_header_replaces_first_and_clears_case_insensitive_duplicates) {
    using namespace ruvia::http_client_test;
    using namespace ruvia::http_client_test::http_client_pool_test;
    std::array<std::string, 3> wire_heads{};
    run_scripted(
        [&wire_heads](scripted_origin& origin) -> asio::awaitable<void> {
        constexpr std::array<std::string_view, 3> replies{
            "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
            "HTTP/1.1 200 Connection Established\r\n\r\n",
            "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        };
        for (std::size_t i = 0; i < replies.size(); ++i) {
            auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(sock.lowest_layer());
            wire_heads[i] = co_await read_http_head(sock);
            co_await write_bytes(sock, replies[i]);
            std::error_code ignored;
            sock.shutdown(asio::ip::tcp::socket::shutdown_send, ignored);
        }
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_ = {.http2_ = false};
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        const auto origin = client.executor();
        const std::array batch{ruvia::http_header_view{"X-Middle", "keep-middle"}, ruvia::http_header_view{"X-DUP", "second"}};
        const auto apply = [&](auto& builder) {
            ruvia::request_headers fields;
            fields.append("X-Before", "keep-before");
            fields.append("x-dup", "first");
            fields.append(batch);
            builder.set_header("X-Discard", "obsolete").headers(std::move(fields)).append_header("x-DuP", "third").set_header("X-Dup", "final").append_header("X-After", "keep-after");
        };
        auto req = origin.get("/req");
        apply(req);
        auto resp = unwrap_client(co_await std::move(req).send());
        EXPECT_TRUE(unwrap_client(co_await resp.bytes()).empty());

        auto tun = origin.connect("target.test:443");
        apply(tun);
        auto tun_res = unwrap_client(co_await std::move(tun).open());
        if (auto* t = tun_res.tunnel()) {
            t->stream().abort();
        } else {
            ADD_FAILURE();
        }

        auto ws = origin.websocket("/ws");
        apply(ws);
        EXPECT_EQ(co_await client_error_code(std::move(ws).connect()), ruvia::make_error_code(ruvia::http_client_errc::handshake_rejected));
    });
    for (const auto& wire : wire_heads) {
        const auto pos_before = wire.find("X-Before: keep-before\r\n");
        const auto pos_dup = wire.find("X-Dup: final\r\n");
        const auto pos_middle = wire.find("X-Middle: keep-middle\r\n");
        const auto pos_after = wire.find("X-After: keep-after\r\n");
        EXPECT_TRUE(pos_before != std::string::npos && pos_before < pos_dup && pos_dup < pos_middle && pos_middle < pos_after && pos_after != std::string::npos);
        EXPECT_TRUE(wire.find("first") == std::string::npos && wire.find("second") == std::string::npos && wire.find("third") == std::string::npos);
        EXPECT_EQ(wire.find("obsolete"), std::string::npos);
    }
}

TEST(Ruvia, http_client_response_bytes_take_transfers_data_and_immediately_releases_result_budget) {
    using namespace ruvia::http_client_test;
    using namespace ruvia::http_client_test::http_client_pool_test;
    const std::string payload("budget\0payload", 14);
    run_scripted(
        [&payload](scripted_origin& origin) -> asio::awaitable<void> {
        const auto reply = http_ok(payload, true);
        for (int i = 0; i < 3; ++i) {
            auto sock = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(sock.lowest_layer());
            (void)co_await read_http_head(sock);
            co_await write_bytes(sock, reply);
        }
    },
        [](ruvia::http_client_config& cfg) {
        cfg.versions_ = {.http2_ = false};
    },
        [&payload](ruvia::http_client& client) -> ruvia::task<void> {
        auto r1 = unwrap_client(co_await client.executor().get("/first").send());
        auto b1 = unwrap_client(co_await r1.bytes());
        auto r2 = unwrap_client(co_await client.executor().get("/second").send());
        EXPECT_EQ(co_await client_error_code(r2.bytes()), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
        const auto taken_bytes = std::move(b1).take_bytes();
        EXPECT_TRUE(b1.empty() && std::ranges::equal(taken_bytes, std::as_bytes(std::span(payload))));
        auto b2 = unwrap_client(co_await r2.bytes());
        auto r3 = unwrap_client(co_await client.executor().get("/third").send());
        EXPECT_EQ(co_await client_error_code(r3.bytes()), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
        const auto taken_text = std::move(b2).take_text();
        EXPECT_TRUE(b2.empty() && taken_text == payload && response_text(unwrap_client(co_await r3.bytes())) == payload);
    },
        {.result_budget_ = {.max_retained_bytes_ = payload.size()}});
}
