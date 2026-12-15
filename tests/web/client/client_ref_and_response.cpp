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
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/ssl.h>
#include <tl/expected.hpp>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_client.h"
#include "ruvia/http_header.h"
#include "ruvia/model_json.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_scope.h"
#include "ruvia/websocket.h"
#include "worker_task_fixture.h"

namespace {

template <typename value_type>
[[nodiscard]] value_type unwrap_client(tl::expected<value_type, ruvia::http_client_failure> result) {
    if (!result) {
        const auto& error = result.error();
        throw ruvia::http_client_error(error.code(), error.message(), error.status(), error.connection_info(), error.request_written(), error.redirect_hops());
    }
    return *std::move(result);
}

inline void check_client(tl::expected<void, ruvia::http_client_failure> result) {
    if (!result) {
        const auto& error = result.error();
        throw ruvia::http_client_error(error.code(), error.message(), error.status(), error.connection_info(), error.request_written(), error.redirect_hops());
    }
}

}  // namespace

namespace client_ref_core_tests {

template <typename callback_type>
[[nodiscard]] bool throws_logic_error(callback_type&& callback) {
    try {
        callback();
    } catch (const std::logic_error&) {
        return true;
    }
    return false;
}

// An independent legacy server, with an absolute deadline covering accept,
// TLS and HTTP. It never uses the production TLS policy under test.
class legacy_http_peer final {
public:
    explicit legacy_http_peer(asio::ssl::context& context) :
        acceptor_(io_, {asio::ip::tcp::v4(), 0}),
        socket_(io_),
        deadline_(io_),
        context_(context),
        port_(acceptor_.local_endpoint().port()),
        done_(asio::co_spawn(io_, serve(), asio::use_future)),
        thread_([this] {
            io_.run();
        }) {}

    ~legacy_http_peer() {
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            socket_.close(ignored);
            deadline_.cancel();
        });
        finish();
    }

    void finish() {
        if (done_.valid()) {
            try {
                done_.get();
            } catch (const std::system_error&) {
                // Handshake rejection or connection close is expected in
                // negative cases; assertions below inspect all received data.
            }
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    [[nodiscard]] std::string url() const {
        return "https://127.0.0.1:" + std::to_string(port_);
    }

    std::string request_;
    bool timed_out_{};

private:
    asio::awaitable<void> serve() {
        deadline_.expires_after(std::chrono::seconds(5));
        deadline_.async_wait([this](const std::error_code& error) {
            if (!error) {
                timed_out_ = true;
                std::error_code ignored;
                acceptor_.close(ignored);
                socket_.close(ignored);
            }
        });
        struct cancel_deadline final {
            asio::steady_timer& timer_;
            ~cancel_deadline() {
                timer_.cancel();
            }
        } guard{deadline_};
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        asio::ssl::stream<asio::ip::tcp::socket&> stream(socket_, context_);
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
        std::error_code error;
        co_await asio::async_read_until(stream, asio::dynamic_buffer(request_), "\r\n\r\n", asio::redirect_error(asio::use_awaitable, error));
        if (error) {
            co_return;
        }
        constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 6\r\nConnection: close\r\n\r\nlegacy";
        co_await asio::async_write(stream, asio::buffer(response), asio::use_awaitable);
        co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, error));
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    asio::steady_timer deadline_;
    asio::ssl::context& context_;
    std::uint16_t port_;
    std::future<void> done_;
    std::thread thread_;
};

void exercise_legacy_http_peer(int version, ruvia::http_client_versions protocol) {
    ruvia::test::tls_identity identity("server.example");
    auto* context = identity.context_.native_handle();
    ASSERT_EQ(SSL_CTX_set_min_proto_version(context, version), 1);
    ASSERT_EQ(SSL_CTX_set_max_proto_version(context, version), 1);
    ASSERT_EQ(SSL_CTX_set_cipher_list(context, "ECDHE-RSA-AES128-SHA"), 1);
    // Only the independent fixture allows legacy handshake signatures this
    // way; the real client keeps its own policy.
    SSL_CTX_set_security_level(context, 0);
    legacy_http_peer peer(identity.context_);
    const auto url = peer.url();
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::http_client client(pool.loop(0), {.base_url_ = url, .connect_timeout_ = std::chrono::seconds(2), .request_timeout_ = std::chrono::seconds(2), .versions_ = protocol, .tls_ = {.ca_file_ = identity.ca_file_, .server_name_ = "server.example"}});
    std::optional<std::error_code> failure_code;
    std::exception_ptr unexpected;
    bool exchanged = false;
    const auto run = [&]() -> ruvia::task<void> {
        try {
            auto response = unwrap_client(co_await client.ref().get("/legacy").send());
            EXPECT_TRUE(response.protocol_version() == ruvia::http_protocol_version::http11);
            EXPECT_TRUE(response.status() == ruvia::http_status::ok);
            const auto body = unwrap_client(co_await response.bytes());
            EXPECT_EQ(body.text(), std::string_view("legacy"));
            exchanged = true;
        } catch (const ruvia::http_client_error& error) {
            failure_code = error.code();
        } catch (...) {
            unexpected = std::current_exception();
        }
        co_await client.shutdown();
    };
    pool.start();
    pool.loop(0).submit(run()).take_value().take_value();
    pool.join();
    peer.finish();
    if (unexpected) {
        std::rethrow_exception(unexpected);
    }
    EXPECT_FALSE(peer.timed_out_);
    EXPECT_FALSE(exchanged);
    EXPECT_EQ(failure_code, ruvia::make_error_code(ruvia::http_client_errc::tls_failed));
    EXPECT_TRUE(peer.request_.empty());
}

// RFC 8996 §2-3: a peer offering only TLS 1.0 or 1.1 never receives a request.
TEST(Ruvia, http_client_rejects_tls10_and_tls11_without_request_bytes) {
    for (const int version : {TLS1_VERSION, TLS1_1_VERSION}) {
        for (const auto protocol : {ruvia::http_client_versions{.http2_ = false}, ruvia::http_client_versions{}}) {
            exercise_legacy_http_peer(version, protocol);
        }
    }
}

TEST(Ruvia, http_client_ref_origin_and_expired_send_reject_after_shutdown) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8089"});
        auto origin_ref = client.ref();
        try {
            EXPECT_TRUE(origin_ref.scheme() == ruvia::http_scheme::http);
            EXPECT_EQ(origin_ref.host(), std::string_view("127.0.0.1"));
            EXPECT_EQ(origin_ref.port(), std::uint16_t{8089});
            const auto origin = origin_ref.origin();
            EXPECT_TRUE(origin.scheme() == ruvia::http_scheme::http);
            EXPECT_EQ(origin.host(), std::string_view("127.0.0.1"));
            EXPECT_EQ(origin.port(), std::uint16_t{8089});
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (!failure) {
            try {
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.get("/").send();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.get("/").upload({});
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.connect("127.0.0.1:8089").open();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.connect_udp("/udp").open();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.with_options({});
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.stats();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.next_push();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.next_advertisement();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.host();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.port();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.scheme();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.origin();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.refresh_dns();
                }));
                EXPECT_TRUE(throws_logic_error([&] {
                    (void)origin_ref.resolve_dns();
                }));
            } catch (...) {
                failure = std::current_exception();
            }
        }
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

TEST(Ruvia, http_client_response_and_body_moved_from_throw_logic_error) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::exception_ptr peer_failure;
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await peer.async_accept(asio::use_awaitable);
        std::string request{};
        co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
        constexpr std::string_view response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nX-Test: ok\r\nConnection: close\r\n\r\nhi";
        co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr error) {
        peer_failure = error;
    });

    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        const std::string client_url("http://127.0.0.1:" + std::string(std::to_string(peer.local_endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = client_url, .request_timeout_ = std::chrono::seconds(5)});
        try {
            auto original = unwrap_client(co_await client.ref().get("/moved").send());
            auto active = std::move(original);

            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.body().verify_complete();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.status();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.received_status();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.protocol_version();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.headers();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.trailers();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.header("x-test");
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.trailer("x-test");
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.informational_responses();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.reprioritize({});
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.body().read();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.body().read_text();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)original.bytes();
            }));

            EXPECT_TRUE(active.status() == ruvia::http_status::ok);
            EXPECT_EQ(active.header("x-test"), std::optional<std::string_view>("ok"));
            auto body = unwrap_client(co_await active.bytes());
            EXPECT_EQ(body.text(), std::string_view("hi"));
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        peer.close();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

// RFC 9110 §§10.2.2, 15.4: automatic following is optional. The client
// leaves non-followed responses readable and resolves absolute Locations
// independently of the path and query of the original request.
TEST(Ruvia, http_client_redirect_policy_retains_responses_and_resolves_empty_absolute_paths) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());
    constexpr std::string_view source_target = "/start?old=1";
    constexpr std::string_view cached_target = "/cached";
    constexpr std::string_view cached_etag = "\"cached-v1\"";
    struct redirect_case final {
        std::uint16_t status_;
        std::optional<std::string_view> location_suffix_;
        std::string_view response_body_;
        std::string_view next_target_;
    };
    // RFC 9110 §15.4.1 permits following a 300's preferred choice; Ruvia
    // leaves that choice to the caller. With a usable Location, it follows 308.
    constexpr redirect_case cases[]{
        {300, "/preferred", "text/plain /preferred\ntext/html /alternate\n", {}},
        {308, std::nullopt, "The resource has moved to /preferred.", {}},
        {308, "", "", "/"},
        {308, "?", "", "/?"},
    };
    const auto exchange = [&](std::string_view target, std::string_view response, std::optional<std::string_view> expected_etag = std::nullopt) -> asio::awaitable<void> {
        auto socket = co_await peer.async_accept(asio::use_awaitable);
        std::string request;
        co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
        std::string_view fields = request;
        const auto request_line_end = fields.find("\r\n");
        EXPECT_EQ(fields.substr(0, request_line_end), "GET " + std::string(target) + " HTTP/1.1");
        fields.remove_prefix(request_line_end + 2);
        std::optional<std::string_view> validator;
        while (!fields.starts_with("\r\n")) {
            const auto line_end = fields.find("\r\n");
            const auto field = fields.substr(0, line_end);
            const auto colon = field.find(':');
            if (ruvia::http_ascii_equals_ignore_case(field.substr(0, colon), "if-none-match")) {
                validator = ruvia::http_trim_ows(field.substr(colon + 1));
            }
            fields.remove_prefix(line_end + 2);
        }
        EXPECT_EQ(validator, expected_etag);
        co_await asio::async_write(socket, asio::buffer(response), asio::use_awaitable);
    };
    const auto serve = [&]() -> asio::awaitable<void> {
        for (const auto& test : cases) {
            std::string response = "HTTP/1.1 " + std::to_string(test.status_) + " \r\n";
            if (test.location_suffix_) {
                response.append("Location: ").append(base_url).append(*test.location_suffix_).append("\r\n");
            }
            response.append("Content-Length: ").append(std::to_string(test.response_body_.size())).append("\r\nConnection: close\r\n\r\n").append(test.response_body_);
            co_await exchange(source_target, response);
            if (!test.next_target_.empty()) {
                co_await exchange(test.next_target_, "HTTP/1.1 200 OK\r\nContent-Length: 6\r\nConnection: close\r\n\r\nlanded");
            }
        }
        co_await exchange(cached_target, "HTTP/1.1 200 OK\r\nETag: \"cached-v1\"\r\nCache-Control: no-cache\r\nContent-Length: 6\r\nConnection: close\r\n\r\ncached");
        co_await exchange(cached_target, "HTTP/1.1 304 Not Modified\r\nETag: \"cached-v1\"\r\nCache-Control: no-cache\r\nLocation: /preferred\r\nConnection: close\r\n\r\n", cached_etag);
    };
    std::exception_ptr peer_failure;
    asio::co_spawn(io, serve(), [&](std::exception_ptr error) {
        peer_failure = error;
    });
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = base_url, .request_timeout_ = std::chrono::seconds(2), .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            for (const auto& test : cases) {
                SCOPED_TRACE(test.status_);
                SCOPED_TRACE(test.next_target_);
                auto response = unwrap_client(co_await client.ref().get(source_target).send());
                const auto body = unwrap_client(co_await response.bytes());
                if (test.next_target_.empty()) {
                    EXPECT_EQ(response.received_status().value(), test.status_);
                    const auto location = test.location_suffix_ ? std::optional(base_url + std::string(*test.location_suffix_)) : std::nullopt;
                    EXPECT_EQ(response.header("location"), location);
                    EXPECT_EQ(body.text(), test.response_body_);
                } else {
                    EXPECT_TRUE(response.status() == ruvia::http_status::ok);
                    EXPECT_EQ(body.text(), "landed");
                }
            }
            auto initial = unwrap_client(co_await client.ref().get(cached_target).send());
            const auto cached_body = unwrap_client(co_await initial.bytes());
            EXPECT_EQ(initial.status(), ruvia::http_status::ok);
            EXPECT_EQ(cached_body.text(), "cached");
            EXPECT_EQ(initial.header("etag"), cached_etag);

            // RFC 9110 §15.4.5: a conditional 304 directs reuse of the stored
            // representation; Location does not turn it into a redirect.
            auto revalidated = unwrap_client(co_await client.ref().get(cached_target).set_header("If-None-Match", initial.header("etag").value()).on_redirect([](const ruvia::http_client_redirect_hop&) {
                ADD_FAILURE() << "304 Location was offered as a redirect";
                return false;
            }).send());
            EXPECT_EQ(revalidated.status(), ruvia::http_status::not_modified);
            EXPECT_EQ(revalidated.header("etag"), cached_etag);
            EXPECT_EQ(revalidated.header("location"), "/preferred");
            const auto validation_body = unwrap_client(co_await revalidated.bytes());
            EXPECT_TRUE(validation_body.text().empty());
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        peer.close();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}

}  // namespace client_ref_core_tests

RUVIA_MODEL(fluent_client_body_rule, RUVIA_REQUIRED_FIELD(body, ruvia::string, RUVIA_MIN_BYTES(5, "body too short")));
RUVIA_MODEL(fluent_client_missing_field, RUVIA_REQUIRED_FIELD(missing_field, ruvia::string));

RUVIA_MODEL(fluent_client_observation, RUVIA_REQUIRED_FIELD(method, ruvia::string), RUVIA_REQUIRED_FIELD(body, ruvia::string), RUVIA_REQUIRED_FIELD(query, ruvia::string), RUVIA_REQUIRED_FIELD(single_header, ruvia::string), RUVIA_REQUIRED_FIELD(span_header, ruvia::string), RUVIA_REQUIRED_FIELD(authorization, ruvia::string), RUVIA_REQUIRED_FIELD(proxy_authorization, ruvia::string), RUVIA_REQUIRED_FIELD(cookie, ruvia::string), RUVIA_REQUIRED_FIELD(content_type, ruvia::string), RUVIA_REQUIRED_FIELD(authority, ruvia::string));

namespace fluent_client_tests {

std::atomic<std::size_t> host_cancel_waiters{};
std::atomic<std::size_t> host_cancelled_requests{};
std::atomic<std::size_t> committed_pipe_rejections{};

constexpr char gzip_payload[] = "\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x4b\x49\x4d\xce\x4f\x49\x4d\x51\x28\x4a\x2d\x28\x4a\x2d\x4e\xcd\x2b\x49\x2c\xc9\xcc\xcf\x03\x00\xde\xa6\x1e\x06\x16\x00\x00\x00";
constexpr std::string_view encoded_representation(gzip_payload, sizeof(gzip_payload) - 1);
constexpr std::string_view encoded_digest = "sha-256=:vrPTezhk1SNaYbv/eicOBAg1JASM7q2s0DjKtLdm2NQ=:";
constexpr std::string_view encoded_legacy_digest = "SHA-256=vrPTezhk1SNaYbv/eicOBAg1JASM7q2s0DjKtLdm2NQ=";
constexpr std::string_view encoded_md5 = "HhL8I7WaIvCzFkAtiU6fQQ==";
constexpr std::string_view empty_digest = "sha-256=:47DEQpj8HBSa+/TImW+5JCeuQeRkm5NMpJWZG3hSuFU=:";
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

class fluent_routes final {
public:
    RUVIA_ROUTES_BEGIN(fluent_routes)
    RUVIA_GET("/fluent/inspect", inspect);
    RUVIA_POST("/fluent/inspect", inspect);
    RUVIA_PUT("/fluent/inspect", inspect);
    RUVIA_PATCH("/fluent/inspect", inspect);
    RUVIA_DELETE("/fluent/inspect", inspect);
    RUVIA_HEAD("/fluent/inspect", inspect);
    RUVIA_OPTIONS("/fluent/inspect", inspect);
    RUVIA_GET("/fluent/redirect", redirect);
    RUVIA_POST("/fluent/redirect", redirect);
    RUVIA_PUT("/fluent/redirect", redirect);
    RUVIA_HEAD("/fluent/redirect", redirect);
    RUVIA_GET("/fluent/redirect-fragment", redirect_fragment);
    RUVIA_GET("/fluent/registered", registered_redirect);
    RUVIA_GET("/fluent/stream-source", stream_source);
    RUVIA_GET("/fluent/framed-source", framed_source);
    RUVIA_HEAD("/fluent/framed-source", framed_source);
    RUVIA_GET("/fluent/pipe-fixed", pipe_fixed);
    RUVIA_HEAD("/fluent/pipe-fixed", pipe_fixed);
    RUVIA_GET("/fluent/host-cancel", host_cancel);
    RUVIA_GET("/fluent/hold", hold);
    RUVIA_GET("/fluent/pipe", pipe);
    RUVIA_GET("/fluent/pipe-bounded", pipe_bounded);
    RUVIA_GET_WS("/fluent/websocket", websocket_echo, (ruvia::websocket_route_config{.subprotocols_ = {"echo.v1"}, .require_subprotocol_ = true, .deflate_ = {.enabled_ = true}}));
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> inspect(ruvia::context& c) {
        const auto body = co_await c.read_body_bytes();
        fluent_client_observation observed;
        observed.set<"method">(c.request().method()).set<"body">(std::string_view(reinterpret_cast<const char*>(body.data()), body.size())).set<"query">(c.request().query("escaped name").value_or("")).set<"single_header">(c.request().header("x-owned").value_or("")).set<"span_header">(c.request().header("x-span").value_or("")).set<"authorization">(c.request().header("authorization").value_or("")).set<"proxy_authorization">(c.request().header("proxy-authorization").value_or("")).set<"cookie">(c.request().header("cookie").value_or("")).set<"content_type">(c.request().header("content-type").value_or("")).set<"authority">(c.request().authority().empty() ? c.request().header("host").value_or("") : c.request().authority());
        const auto cookie = c.request().query("set-cookie");
        const std::array headers{ruvia::http_header_view{"x-observed-method", c.request().method()}, ruvia::http_header_view{"x-observed-user-agent", c.request().header("user-agent").value_or("")}, ruvia::http_header_view{"x-observed-last-modified", c.request().header("last-modified").value_or("")}, ruvia::http_header_view{"set-cookie", cookie.value_or("")}};
        co_return c.json(observed, {.headers_ = std::span(headers).first(cookie ? 4 : 3)});
    }

    ruvia::task<ruvia::http_response> redirect(ruvia::context& c) {
        (void)co_await c.read_body_bytes();
        const std::array headers{ruvia::http_header_view{"location", c.request().query("location").value_or("/fluent/inspect")}};
        co_return c.text("redirect", {.status_ = ruvia::http_status_code(c.request().query<std::uint16_t>("status").value().value_or(302)), .headers_ = headers});
    }

    ruvia::task<ruvia::http_response> redirect_fragment(ruvia::context& c) {
        constexpr std::string_view locations[]{"redirect-fragment?hop=1#section", "?hop=2", "?hop=3#", "?hop=4", "../fluent/inspect?escaped%20name=landed#last"};
        const auto hop = c.request().query<std::size_t>("hop").value().value_or(0);
        if (hop >= std::size(locations)) {
            co_return c.text("unknown hop", {.status_ = ruvia::http_status::not_found});
        }
        const std::array headers{ruvia::http_header_view{"location", locations[hop]}};
        co_return c.text("redirect", {.status_ = ruvia::http_status::found, .headers_ = headers});
    }

    ruvia::task<ruvia::http_response> hold(ruvia::context& c) {
        ++host_cancel_waiters;
        (void)co_await ruvia::sleep_for(c.worker(), std::chrono::seconds(5), c.stop_token());
        co_return c.text("released");
    }

    // Streaming dispatch observes downstream disconnects while the upstream waits.
    ruvia::task<void> host_cancel(ruvia::context& c) {
        ruvia::stop_source independent;
        try {
            auto response = unwrap_client(co_await c.http_client("source").with_options({.timeout_ = std::chrono::milliseconds(500), .stop_token_ = independent.token()}).get("/fluent/hold").send());
            (void)unwrap_client(co_await response.bytes());
        } catch (const ruvia::http_client_error& error) {
            if (error.code() == std::make_error_code(std::errc::operation_canceled) && !independent.stop_requested()) {
                ++host_cancelled_requests;
            }
        }
        if (c.stop_token().stop_requested()) {
            co_return;
        }
        auto& output = c.stream_text();
        if (co_await output.commit() == ruvia::stream_commit_result::body) {
            co_await output.write("finished");
            co_await output.finish();
        }
    }

    ruvia::task<ruvia::http_response> registered_redirect(ruvia::context& c) {
        const auto& targets = *c.worker_state<std::shared_ptr<redirect_destinations>>();
        const auto mode = c.request().query("mode").value_or("cross");
        const auto& target = mode == "unregistered" ? targets.unregistered_ : targets.destination_;
        auto origin = c.http_client(mode == "downgrade" ? "secure" : "source");
        auto response = unwrap_client(co_await origin.post("/fluent/redirect").query("location", std::string(target) + "/fluent/inspect").query("status", c.request().query("status").value_or("302")).set_header("authorization", "Bearer source-secret").set_header("proxy-authorization", "Basic proxy-secret").set_header("cookie", "explicit=source-secret").set_header("content-type", "text/plain").body("source-body").send());
        const auto status = response.status();
        auto body = unwrap_client(co_await response.bytes());
        co_return c.body(body.bytes(), {.status_ = status});
    }

    ruvia::task<void> stream_source(ruvia::context& c) {
        const auto mode = c.request().query("mode");
        if (mode == "decoded-trailer" || mode == "raw-trailer") {
            const std::array headers{ruvia::http_header_view{"Content-Encoding", "gzip"}, ruvia::http_header_view{"Trailer", "Content-Digest, ETag, Repr-Digest, X-Finished"}};
            auto& output = c.stream({.headers_ = headers});
            if (co_await output.commit() == ruvia::stream_commit_result::body) {
                co_await output.write(encoded_representation);
                const std::array trailers{ruvia::http_header_view{"Content-Digest", encoded_digest}, ruvia::http_header_view{"ETag", "\"gzip-v1\""}, ruvia::http_header_view{"Repr-Digest", encoded_digest}, ruvia::http_header_view{"X-Finished", "yes"}};
                co_await output.finish(trailers);
            }
            co_return;
        }
        const std::array headers{ruvia::http_header_view{"x-stream-source", "retained"}, ruvia::http_header_view{"Content-Type", "application/octet-stream"}, ruvia::http_header_view{"Date", "Thu, 01 Jan 1970 00:00:00 GMT"}, ruvia::http_header_view{"Link", "</first>; rel=preload"}, ruvia::http_header_view{"Link", "</second>; rel=preload"}, ruvia::http_header_view{"Trailer", "Content-Digest, ETag, Repr-Digest, X-Finished"}};
        auto& output = c.stream({.status_ = ruvia::http_status::created, .headers_ = headers});
        if (co_await output.commit() == ruvia::stream_commit_result::body) {
            co_await output.write("first");
            co_await output.write("second");
            const std::array trailers{ruvia::http_header_view{"Content-Digest", streamed_body_digest}, ruvia::http_header_view{"ETag", "\"stream-v1\""}, ruvia::http_header_view{"Repr-Digest", streamed_body_digest}, ruvia::http_header_view{"X-Finished", "yes"}};
            co_await output.finish(trailers);
        }
    }

    ruvia::task<ruvia::http_response> framed_source(ruvia::context& c) {
        const auto mode = c.request().query("mode").value_or("");
        if (mode == "decoded" || mode == "raw") {
            ruvia::http_response response;
            response.header("content-encoding", "gzip");
            response.header("etag", "\"gzip-v1\"");
            response.header("Content-Digest", encoded_digest);
            response.header("Repr-Digest", encoded_digest);
            response.header("Digest", encoded_legacy_digest);
            response.header("Content-MD5", encoded_md5);
            response.body(encoded_representation);
            co_return response;
        }
        auto response = c.text(std::string(65553, 'x'));
        response.header("etag", "\"identity-v1\"");
        if (mode.empty() || mode == "partial" || mode == "all" || mode == "head") {
            response.header("Content-Digest", c.request().known_method() == ruvia::http_known_method::head ? empty_digest : fixed_body_digest);
            response.header("Repr-Digest", fixed_body_digest);
        }
        if (c.request().header("Range") == requested_range) {
            response.status(ruvia::http_status::partial_content);
            response.header("Content-Range", response_range);
        } else if (mode == "204") {
            response.status(ruvia::http_status::no_content);
        } else if (mode == "205") {
            response.status(ruvia::http_status::reset_content);
        } else if (mode == "304") {
            response.status(ruvia::http_status::not_modified);
            response.header("content-length", "65553");
        }
        co_return response;
    }

    ruvia::task<void> pipe_fixed(ruvia::context& c) {
        const auto mode = c.request().query("mode").value_or("");
        auto origin = c.http_client("source");
        const auto target = (mode == "decoded-trailer" || mode == "raw-trailer" || mode == "all-trailers") ? "/fluent/stream-source" : "/fluent/framed-source";
        auto request = mode == "head" ? origin.head(target) : origin.get(target);
        const bool range = mode.starts_with("range");
        if (range) {
            request.set_header("Range", requested_range);
        }
        if (mode == "raw" || mode == "raw-trailer") {
            request.configure({.decode_content_ = false});
        }
        request.query("mode", mode);
        auto response = unwrap_client(co_await std::move(request).send());
        // Framing must use progress at cold-task start, not construction time.
        auto forwarding = response.pipe_to(c);
        if (mode == "committed") {
            const std::array empty{ruvia::http_header_view{"content-length", "0"}};
            auto& output = c.stream({.headers_ = empty});
            if (co_await output.commit() == ruvia::stream_commit_result::body) {
                co_await output.finish();
            }
            try {
                check_client(co_await std::move(forwarding));
            } catch (const std::logic_error&) {
                ++committed_pipe_rejections;
            }
            co_return;
        }
        std::size_t consumed = 0;
        if (mode == "partial" || mode == "range-partial") {
            const auto first = unwrap_client(co_await response.body().read_text());
            consumed += first ? first->size() : 0;
            const auto second = unwrap_client(co_await response.body().read());
            consumed += second ? second->size() : 0;
        } else if (mode == "all" || mode == "all-trailers" || mode == "range-all") {
            const auto body = unwrap_client(co_await response.bytes());
            consumed = body.size();
        }
        const auto consumed_text = std::to_string(consumed);
        if (range) {
            bool rejected = false;
            try {
                check_client(co_await std::move(forwarding));
            } catch (const std::logic_error&) {
                rejected = true;
            }
            if (rejected) {
                const std::array headers{ruvia::http_header_view{"x-consumed", consumed_text}};
                auto& output = c.stream_text({.status_ = ruvia::http_status::conflict, .headers_ = headers});
                if (co_await output.commit() != ruvia::stream_commit_result::body) {
                    co_return;
                }
                co_await output.write("range already read");
                co_await output.finish();
            }
            co_return;
        }
        // A stale destination length must not frame the upstream body.
        const std::array fields{ruvia::http_header_view{"x-consumed", consumed_text}, ruvia::http_header_view{"content-length", "999999"}};
        (void)c.stream({.headers_ = fields});
        check_client(co_await std::move(forwarding));
    }

    ruvia::task<void> pipe(ruvia::context& c) {
        auto response = unwrap_client(co_await c.http_client("source").get("/fluent/stream-source").send());
        auto forwarding = response.pipe_to(c);
        // Replacing one group must not collapse an interleaved local group.
        const std::array fields{
            ruvia::http_header_view{"link", "</stale>"},
            ruvia::http_header_view{"X-Local", "preserved"},
            ruvia::http_header_view{"LINK", "</also-stale>"},
            ruvia::http_header_view{"X-LOCAL", "second"},
            ruvia::http_header_view{"Content-Type", "text/plain"},
        };
        (void)c.stream({.headers_ = fields});
        auto moved = std::move(response);
        check_client(co_await std::move(forwarding));
        if (!unwrap_client(moved.body().verify_complete())) {
            throw std::runtime_error("response pipe did not consume the moved source");
        }
    }

    // An already-stopped token forwards nothing, so the bounded forward that
    // follows still commits the whole response.
    ruvia::task<void> pipe_bounded(ruvia::context& c) {
        auto response = unwrap_client(co_await c.http_client("source").get("/fluent/stream-source").send());
        ruvia::stop_source stop;
        stop.request_stop();
        bool cancelled = false;
        try {
            check_client(co_await response.pipe_to(c, {.stop_token_ = stop.token()}));
        } catch (const ruvia::http_client_error& error) {
            cancelled = error.code() == std::make_error_code(std::errc::operation_canceled);
        }
        if (!cancelled || unwrap_client(response.body().verify_complete())) {
            throw std::runtime_error("stopped response pipe did not fail before forwarding");
        }
        bool rejected = false;
        try {
            (void)response.pipe_to(c, {.timeout_ = std::chrono::milliseconds(0)});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        if (!rejected) {
            throw std::runtime_error("response pipe accepted a non-positive timeout");
        }
        check_client(co_await response.pipe_to(c, {.timeout_ = std::chrono::seconds(5)}));
    }

    ruvia::task<void> websocket_echo(ruvia::upgraded_context& c, ruvia::websocket& ws) {
        if (c.request().header("x-owned") != "pooled") {
            throw std::runtime_error("WebSocket builder did not retain its fields");
        }
        if (c.request().query("oversize")) {
            const std::string payload(64, 'm');
            co_await ws.text(payload);
        }
        while (auto message = co_await ws.read()) {
            co_await ws.send(std::move(*message));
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
        targets_->source_ = "http://127.0.0.1:" + std::string(std::to_string(source_port_.endpoint().port()));
        targets_->destination_ = "http://127.0.0.1:" + std::string(std::to_string(destination_port_.endpoint().port()));
        targets_->secure_ = "https://localhost:" + std::string(std::to_string(secure_port_.endpoint().port()));
        targets_->unregistered_ = "http://127.0.0.1:" + std::string(std::to_string(unknown_port_.endpoint().port()));
        const auto& key = identity_.private_key_file();
        const std::array listeners{ruvia::listen_config{.address_ = "127.0.0.1", .http_ = source_port_.endpoint().port(), .https_ = secure_port_.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity_.ca_file_, .private_key_file_ = key}}}}, ruvia::listen_config{.address_ = "127.0.0.1", .http_ = destination_port_.endpoint().port()}};
        auto& app = ruvia::app();
        app.workers({.worker_count_ = 1}).set_listeners(std::span<const ruvia::listen_config>(listeners)).http_client({.alias_ = "source", .base_url_ = targets_->source_, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}, .cookies_ = {{"configured", "source-secret"}}}).http_client({.alias_ = "destination", .base_url_ = targets_->destination_, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}}).http_client({.alias_ = "secure", .base_url_ = targets_->secure_, .request_timeout_ = std::chrono::seconds(3), .versions_ = ruvia::http_client_versions{.http2_ = false}, .tls_ = {.ca_file_ = identity_.ca_file_, .server_name_ = "localhost"}});
        app.use_worker_state<std::shared_ptr<redirect_destinations>>([targets = targets_] {
            return targets;
        });
        app.on_start([this] {
            ready_.set_value();
        });
        auto ready = ready_.get_future();
        run_.emplace(app);
        ruvia::test::wait_until([&] {
            if (const auto failure = run_->failure()) {
                std::rethrow_exception(failure);
            }
            return ready.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        }, std::chrono::seconds(10));
        ready.get();
    }

    ~server() = default;

    const redirect_destinations& targets() const noexcept {
        return *targets_;
    }

    ruvia::http_client_config secure_config() const {
        return {.alias_ = "secure", .base_url_ = targets_->secure_, .versions_ = ruvia::http_client_versions{.http2_ = false}, .tls_ = {.ca_file_ = identity_.ca_file_, .server_name_ = "localhost"}};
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

ruvia::task<void> verify_redirect_observer(const ruvia::http_client_ref& origin, const std::string& base_url) {
    struct observed_uri final {
        std::string_view target_;
        std::string_view fragment_;
    };
    constexpr observed_uri uris[]{
        {"/fluent/redirect-fragment?hop=0", ""},
        {"/fluent/redirect-fragment?hop=1", "#section"},
        {"/fluent/redirect-fragment?hop=2", "#section"},
        {"/fluent/redirect-fragment?hop=3", "#"},
        {"/fluent/redirect-fragment?hop=4", "#"},
        {"/fluent/inspect?escaped%20name=landed", "#last"},
    };
    std::size_t hops = 0;
    auto request = origin.get(uris[0].target_);
    request.on_redirect([&](const ruvia::http_client_redirect_hop& hop) {
        const auto from = hops++;
        const auto to = from + 1;
        EXPECT_LT(to, std::size(uris));
        if (to >= std::size(uris)) {
            return false;
        }
        SCOPED_TRACE(from);
        EXPECT_FALSE(hop.cross_origin());
        EXPECT_EQ(hop.source_target(), uris[from].target_);
        EXPECT_EQ(hop.target(), uris[to].target_);
        EXPECT_EQ(hop.source_url(), base_url + std::string(uris[from].target_) + std::string(uris[from].fragment_));
        EXPECT_EQ(hop.target_url(), base_url + std::string(uris[to].target_) + std::string(uris[to].fragment_));
        return true;
    });
    auto response = unwrap_client(co_await std::move(request).send());
    EXPECT_EQ(hops, std::size(uris) - 1);
    EXPECT_TRUE(response.ok());
    const auto report = unwrap_client(co_await response.json<fluent_client_observation>());
    EXPECT_EQ(report.value().get<"query">().view(), "landed");
}

// The process-wide application keeps its registrations after shutdown. Run
// these scenarios against the fluent test's one configured, live host.
void verify_standalone_origins(server& server);
void verify_request_host_cancellation(server& server);

}  // namespace fluent_client_tests

TEST(Ruvia, http_client_moved_upload_response_retains_buffered_body_and_trailers) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    asio::ip::tcp::socket socket(io);
    const auto url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());
    std::exception_ptr peer_failure;
    const auto serve = [&]() -> asio::awaitable<void> {
        co_await peer.async_accept(socket, asio::use_awaitable);
        std::string request;
        const auto head_size = co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
        request.erase(0, head_size);
        co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n0\r\n\r\n", asio::use_awaitable);

        // Supported content coding makes this response wholly buffered before
        // the handoff returns, regardless of how TCP delivers these bytes.
        constexpr auto encoded = fluent_client_tests::encoded_representation;
        static_assert(encoded.size() == 0x2a);
        constexpr std::string_view head = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Encoding: gzip\r\nTrailer: X-Receipt\r\nX-Job: completed\r\n\r\n2a\r\n";
        constexpr std::string_view end = "\r\n0\r\nX-Receipt: verified\r\n\r\n";
        const std::array buffers{asio::buffer(head), asio::buffer(encoded), asio::buffer(end)};
        co_await asio::async_write(socket, buffers, asio::use_awaitable);
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr error) {
        peer_failure = error;
    });

    const auto run = [&]() -> ruvia::task<void> {
        std::optional<ruvia::http_client_response> retained;
        std::optional<ruvia::task<tl::expected<ruvia::http_client_response_bytes, ruvia::http_client_failure>>> collect;
        std::exception_ptr failure;
        {
            ruvia::http_client client(attachment.loop(), {.base_url_ = url, .request_timeout_ = std::chrono::seconds(2), .versions_ = {.http2_ = false}});
            try {
                const auto origin = client.ref();
                const auto shared = origin;
                auto exchange = unwrap_client(co_await shared.post("/upload").upload({}));
                check_client(co_await exchange.body().write("data"));
                check_client(co_await exchange.body().finish());
                auto response = unwrap_client(co_await exchange.response());
                EXPECT_EQ(response.trailer("x-receipt"), "verified");
                collect.emplace(response.bytes());
                retained.emplace(std::move(response));
            } catch (...) {
                failure = std::current_exception();
            }
            co_await client.shutdown();
        }
        peer.close();
        socket.close();
        if (failure) {
            std::rethrow_exception(failure);
        }

        EXPECT_EQ(retained->status(), ruvia::http_status::ok);
        EXPECT_EQ(retained->header("x-job"), "completed");
        EXPECT_FALSE(unwrap_client(retained->body().verify_complete()));
        const auto body = unwrap_client(co_await std::move(*collect));
        EXPECT_EQ(body.text(), "decoded representation");
        EXPECT_TRUE(unwrap_client(retained->body().verify_complete()));
        EXPECT_EQ(retained->trailer("X-Receipt"), "verified");
        const auto trailers = std::move(*retained).take_trailers();
        EXPECT_TRUE(retained->trailers().empty());
        retained.reset();
        EXPECT_EQ(ruvia::find_first_http_header(trailers, "x-receipt"), "verified");
    };
    ruvia::test::run_worker_tasks(attachment, run());
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}

TEST(Ruvia, http_client_fluent_ownership_json_and_registered_redirects) {
    fluent_client_tests::server server;
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::exception_ptr failure;
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = server.targets().source_, .request_timeout_ = std::chrono::seconds(5), .versions_ = ruvia::http_client_versions{.http2_ = false}});
        try {
            const auto origin = client.ref();
            auto cold = [&] {
                std::string path("/fluent/inspect");
                std::string name("x-owned");
                std::string value("owned-value");
                std::string query_name("escaped name");
                std::string query_value("a &b=+/%?#\xc3\xa9");
                std::string span_value("span-value");
                std::string payload("owned-payload");
                const std::array fields{ruvia::http_header_view{"x-span", span_value}};
                auto request = origin.post(path);
                request.set_header(name, value).append_headers(fields).query(query_name, query_value).body(std::as_bytes(std::span(payload)));
                path.assign("/changed");
                name.assign("x-changed");
                value.assign("changed");
                query_name.assign("changed");
                query_value.assign("changed");
                span_value.assign("changed");
                payload.assign("changed");
                return std::move(request).send();
            }();
            auto response = unwrap_client(co_await std::move(cold));
            EXPECT_TRUE(response.ok());
            auto observed = unwrap_client(co_await response.json<fluent_client_observation>());
            EXPECT_EQ(observed.value().get<"method">().view(), "POST");
            EXPECT_EQ(observed.value().get<"body">().view(), "owned-payload");
            EXPECT_EQ(observed.value().get<"query">().view(), "a &b=+/%?#\xc3\xa9");
            EXPECT_EQ(observed.value().get<"single_header">().view(), "owned-value");
            EXPECT_EQ(observed.value().get<"span_header">().view(), "span-value");
            EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());
            EXPECT_TRUE(!unwrap_client(co_await response.body().read()));
            const auto replay = co_await response.json<fluent_client_observation>();
            EXPECT_FALSE(replay.has_value());
            EXPECT_EQ(replay.error().code(), ruvia::make_error_code(ruvia::http_client_errc::invalid_json));

            auto temporary = origin.post(std::string("/fluent/inspect")).body(std::string("temporary-body")).send();
            auto temporary_response = unwrap_client(co_await std::move(temporary));
            auto temporary_observed = unwrap_client(co_await temporary_response.json<fluent_client_observation>());
            EXPECT_EQ(temporary_observed.value().get<"body">().view(), "temporary-body");
            {
                auto invalid_rules = unwrap_client(co_await origin.post("/fluent/inspect").body("x").send());
                const auto rejected = co_await invalid_rules.json<fluent_client_body_rule>();
                EXPECT_FALSE(rejected.has_value());
                EXPECT_TRUE(unwrap_client(invalid_rules.body().verify_complete()));
                EXPECT_EQ(rejected.error().code(), ruvia::make_error_code(ruvia::http_client_errc::invalid_json));
                EXPECT_EQ(rejected.error().issues().size(), std::size_t{1});
                if (rejected.error().issues().size() == 1) {
                    EXPECT_EQ(rejected.error().issues()[0].field(), "body");
                    EXPECT_EQ(rejected.error().issues()[0].code(), "too_small");
                    EXPECT_EQ(rejected.error().issues()[0].message(), "body too short");
                }
                auto missing_field = unwrap_client(co_await origin.get("/fluent/inspect").send());
                const auto missing = co_await missing_field.json<fluent_client_missing_field>();
                EXPECT_FALSE(missing.has_value());
                EXPECT_EQ(missing.error().code(), ruvia::make_error_code(ruvia::http_client_errc::invalid_json));
                EXPECT_EQ(missing.error().issues().size(), std::size_t{1});
                if (missing.error().issues().size() == 1) {
                    EXPECT_EQ(missing.error().issues()[0].field(), "missing_field");
                    EXPECT_EQ(missing.error().issues()[0].code(), "required");
                }
            }
            {
                auto piped = unwrap_client(co_await origin.get("/fluent/pipe").send());
                EXPECT_TRUE(piped.status() == ruvia::http_status::created);
                EXPECT_TRUE(piped.header("x-stream-source") == "retained");
                EXPECT_EQ(piped.header("x-local"), "preserved");
                EXPECT_TRUE(piped.header("content-type") == "application/octet-stream");
                EXPECT_TRUE(piped.header("date") == "Thu, 01 Jan 1970 00:00:00 GMT");
                std::vector<std::string_view> forwarded_lines;
                for (const auto& field : piped.headers()) {
                    if (ruvia::http_ascii_equals_ignore_case(field.name(), "link") || ruvia::http_ascii_equals_ignore_case(field.name(), "x-local")) {
                        forwarded_lines.push_back(field.value());
                    }
                }
                EXPECT_EQ(forwarded_lines, (std::vector<std::string_view>{"</first>; rel=preload", "preserved", "second", "</second>; rel=preload"}));
                const auto contents = unwrap_client(co_await piped.bytes());
                EXPECT_EQ(contents.text(), "firstsecond");
                EXPECT_TRUE(piped.trailer("x-finished") == "yes");
                EXPECT_EQ(piped.trailer("Content-Digest"), fluent_client_tests::streamed_body_digest);
                EXPECT_EQ(piped.trailer("Repr-Digest"), fluent_client_tests::streamed_body_digest);
                EXPECT_EQ(piped.trailer("ETag"), "\"stream-v1\"");
                auto bounded = unwrap_client(co_await origin.get("/fluent/pipe-bounded").send());
                EXPECT_TRUE(bounded.status() == ruvia::http_status::created);
                EXPECT_TRUE(bounded.header("x-stream-source") == "retained");
                const auto bounded_contents = unwrap_client(co_await bounded.bytes());
                EXPECT_EQ(bounded_contents.text(), "firstsecond");
                EXPECT_TRUE(bounded.trailer("x-finished") == "yes");
            }
            for (const auto mode : {"", "partial", "all", "head", "decoded", "204", "205", "304"}) {
                auto piped = unwrap_client(co_await origin.get("/fluent/pipe-fixed").query("mode", mode).send());
                const auto consumed = std::stoull(std::string(piped.header("x-consumed").value_or("0")));
                const bool suppressed = mode == std::string_view("204") || mode == std::string_view("205") || mode == std::string_view("304");
                if (mode == std::string_view("decoded")) {
                    EXPECT_FALSE(piped.header("content-encoding"));
                    EXPECT_FALSE(piped.header("content-length"));
                    EXPECT_EQ(piped.header("etag"), "W/\"gzip-v1\"");
                    for (const auto field : {"Content-Digest", "Repr-Digest", "Digest", "Content-MD5"}) {
                        EXPECT_FALSE(piped.header(field)) << field;
                    }
                    const auto body = unwrap_client(co_await piped.bytes());
                    EXPECT_EQ(body.text(), "decoded representation");
                } else if (suppressed) {
                    const auto expected = mode == std::string_view("204") ? std::optional<std::string_view>{} : std::optional<std::string_view>{mode == std::string_view("205") ? "0" : "65553"};
                    EXPECT_EQ(piped.header("content-length"), expected);
                    EXPECT_TRUE(unwrap_client(co_await piped.bytes()).empty());
                } else {
                    const auto expected = mode == std::string_view("head") ? 0 : 65553 - consumed;
                    EXPECT_EQ(piped.content_length(), expected);
                    EXPECT_EQ(piped.framing(), ruvia::http_client_response_framing::fixed_length);
                    if (mode == std::string_view("")) {
                        EXPECT_EQ(piped.header("etag"), "\"identity-v1\"");
                        EXPECT_EQ(piped.header("Content-Digest"), fluent_client_tests::fixed_body_digest);
                        EXPECT_EQ(piped.header("Repr-Digest"), fluent_client_tests::fixed_body_digest);
                    } else {
                        EXPECT_FALSE(piped.header("ETag")) << mode;
                        EXPECT_FALSE(piped.header("Repr-Digest")) << mode;
                        if (mode == std::string_view("head")) {
                            EXPECT_EQ(piped.header("Content-Digest"), fluent_client_tests::empty_digest);
                        } else {
                            EXPECT_FALSE(piped.header("Content-Digest")) << mode;
                        }
                    }
                    EXPECT_FALSE(piped.header("transfer-encoding"));
                    const auto body = unwrap_client(co_await piped.bytes());
                    EXPECT_EQ(body.text(), std::string(expected, 'x'));
                    if (mode == std::string_view("partial")) {
                        EXPECT_GT(consumed, 0U);
                        EXPECT_LT(consumed, 65553U);
                    }
                }
            }
            {
                auto piped = unwrap_client(co_await origin.get("/fluent/pipe-fixed").query("mode", "decoded-trailer").send());
                EXPECT_FALSE(piped.header("content-encoding"));
                EXPECT_FALSE(piped.header("etag"));
                EXPECT_EQ(piped.header("Trailer"), "ETag, X-Finished");
                const auto body = unwrap_client(co_await piped.bytes());
                EXPECT_EQ(body.text(), "decoded representation");
                EXPECT_EQ(piped.trailer("etag"), "W/\"gzip-v1\"");
                EXPECT_FALSE(piped.trailer("Content-Digest"));
                EXPECT_FALSE(piped.trailer("Repr-Digest"));
                EXPECT_EQ(piped.trailer("X-Finished"), "yes");
            }
            {
                auto piped = unwrap_client(co_await origin.get("/fluent/pipe-fixed").configure({.decode_content_ = false}).query("mode", "raw").send());
                EXPECT_EQ(piped.header("content-encoding"), "gzip");
                EXPECT_EQ(piped.header("etag"), "\"gzip-v1\"");
                EXPECT_EQ(piped.header("Content-Digest"), fluent_client_tests::encoded_digest);
                EXPECT_EQ(piped.header("Repr-Digest"), fluent_client_tests::encoded_digest);
                EXPECT_EQ(piped.header("Digest"), fluent_client_tests::encoded_legacy_digest);
                EXPECT_EQ(piped.header("Content-MD5"), fluent_client_tests::encoded_md5);
                const auto body = unwrap_client(co_await piped.bytes());
                EXPECT_EQ(body.text(), fluent_client_tests::encoded_representation);
            }
            {
                auto piped = unwrap_client(co_await origin.get("/fluent/pipe-fixed").configure({.decode_content_ = false}).query("mode", "raw-trailer").send());
                EXPECT_EQ(piped.header("Trailer"), "Content-Digest, ETag, Repr-Digest, X-Finished");
                const auto body = unwrap_client(co_await piped.bytes());
                EXPECT_EQ(body.text(), fluent_client_tests::encoded_representation);
                EXPECT_EQ(piped.trailer("Content-Digest"), fluent_client_tests::encoded_digest);
                EXPECT_EQ(piped.trailer("Repr-Digest"), fluent_client_tests::encoded_digest);
            }
            {
                auto piped = unwrap_client(co_await origin.get("/fluent/pipe-fixed").query("mode", "all-trailers").send());
                EXPECT_EQ(piped.header("Trailer"), "X-Finished");
                EXPECT_EQ(piped.header("x-consumed"), "11");
                EXPECT_TRUE(unwrap_client(co_await piped.bytes()).empty());
                EXPECT_FALSE(piped.trailer("Content-Digest"));
                EXPECT_FALSE(piped.trailer("Repr-Digest"));
                EXPECT_FALSE(piped.trailer("ETag"));
                EXPECT_EQ(piped.trailer("X-Finished"), "yes");
            }
            {
                auto head = unwrap_client(co_await origin.head("/fluent/pipe-fixed").send());
                EXPECT_EQ(head.content_length(), 65553U);
                EXPECT_FALSE(head.header("Content-Digest"));
                EXPECT_EQ(head.header("Repr-Digest"), fluent_client_tests::fixed_body_digest);
                EXPECT_EQ(head.header("ETag"), "\"identity-v1\"");
                EXPECT_TRUE(unwrap_client(co_await head.bytes()).empty());
                auto head_to_head = unwrap_client(co_await origin.head("/fluent/pipe-fixed").query("mode", "head").send());
                EXPECT_EQ(head_to_head.header("Content-Digest"), fluent_client_tests::empty_digest);
                EXPECT_EQ(head_to_head.header("Repr-Digest"), fluent_client_tests::fixed_body_digest);
                EXPECT_EQ(head_to_head.header("ETag"), "\"identity-v1\"");
            }
            {
                auto piped = unwrap_client(co_await origin.get("/fluent/pipe-fixed").set_header("Range", fluent_client_tests::requested_range).query("mode", "range").send());
                EXPECT_EQ(piped.status(), ruvia::http_status::partial_content);
                EXPECT_EQ(piped.header("Content-Range"), fluent_client_tests::response_range);
                const auto body = unwrap_client(co_await piped.bytes());
                EXPECT_EQ(body.text(), std::string(65553, 'x'));
            }
            for (const auto mode : {std::string_view("range-partial"), std::string_view("range-all")}) {
                SCOPED_TRACE(mode);
                auto piped = unwrap_client(co_await origin.get("/fluent/pipe-fixed").set_header("Range", fluent_client_tests::requested_range).query("mode", mode).send());
                EXPECT_EQ(piped.status(), ruvia::http_status::conflict);
                EXPECT_FALSE(piped.header("Content-Range"));
                const auto consumed = std::stoull(std::string(piped.header("x-consumed").value_or("0")));
                if (mode == "range-all") {
                    EXPECT_EQ(consumed, 65553U);
                } else {
                    EXPECT_GT(consumed, 0U);
                    EXPECT_LT(consumed, 65553U);
                }
                const auto body = unwrap_client(co_await piped.bytes());
                EXPECT_EQ(body.text(), "range already read");
            }

            {
                fluent_client_tests::committed_pipe_rejections.store(0);
                auto committed = unwrap_client(co_await origin.get("/fluent/pipe-fixed").query("mode", "committed").send());
                EXPECT_EQ(committed.content_length(), 0U);
                EXPECT_TRUE(unwrap_client(co_await committed.bytes()).empty());
                ruvia::test::wait_until([] {
                    return fluent_client_tests::committed_pipe_rejections.load() == 1;
                }, std::chrono::seconds(5));
            }

            auto json_request = [&] {
                const auto encoded = ruvia::to_json(observed.value());
                auto model = std::move(ruvia::parse_json<fluent_client_observation>(encoded)).value();
                return origin.post("/fluent/inspect").json(model).send();
            }();
            auto json_response = unwrap_client(co_await std::move(json_request));
            auto json_observed = unwrap_client(co_await json_response.json<fluent_client_observation>());
            EXPECT_EQ(json_observed.value().get<"content_type">().view(), "application/json");
            auto echoed_model = std::move(ruvia::parse_json<fluent_client_observation>(json_observed.value().get<"body">().view())).value();
            EXPECT_EQ(echoed_model.get<"body">().view(), "owned-payload");

            using method_factory = ruvia::http_client_request (ruvia::http_client_ref::*)(std::string_view) const;
            const std::array<std::pair<std::string_view, method_factory>, 7> methods{{
                {"GET", &ruvia::http_client_ref::get},
                {"POST", &ruvia::http_client_ref::post},
                {"PUT", &ruvia::http_client_ref::put},
                {"PATCH", &ruvia::http_client_ref::patch},
                {"DELETE", &ruvia::http_client_ref::delete_},
                {"HEAD", &ruvia::http_client_ref::head},
                {"OPTIONS", &ruvia::http_client_ref::options},
            }};
            for (const auto& [method, make] : methods) {
                auto result = unwrap_client(co_await (origin.*make)("/fluent/inspect").send());
                EXPECT_TRUE(result.ok());
                EXPECT_TRUE(result.header("x-observed-method") == method);
                auto body = unwrap_client(co_await result.bytes());
                if (method == "HEAD") {
                    EXPECT_TRUE(body.empty());
                } else {
                    auto report = std::move(ruvia::parse_json<fluent_client_observation>(body.text())).value();
                    EXPECT_EQ(report.get<"method">().view(), method);
                }
            }

            struct redirect_case final {
                std::string_view status_;
                std::string_view method_;
                std::string_view expected_method_;
                bool keep_body_;
            };
            constexpr std::string_view last_modified = "Mon, 01 Jan 2024 00:00:00 GMT";
            for (const auto test : std::array{redirect_case{"301", "POST", "GET", false}, redirect_case{"301", "PUT", "PUT", true}, redirect_case{"302", "POST", "GET", false}, redirect_case{"302", "PUT", "PUT", true}, redirect_case{"303", "PUT", "GET", false}, redirect_case{"307", "POST", "POST", true}, redirect_case{"308", "PUT", "PUT", true}}) {
                SCOPED_TRACE(test.status_);
                SCOPED_TRACE(test.method_);
                const std::string payload = std::string(64 * 1024, 'r') + std::string("\0bytes", 6);
                auto result = unwrap_client(co_await origin.request(test.method_, "/fluent/redirect").query("status", test.status_).redirects(test.status_ == "308" ? 1 : 5).set_header("authorization", "Bearer same-origin").set_header("content-type", "text/plain").set_header("Last-Modified", last_modified).body(payload).send());
                EXPECT_TRUE(result.ok());
                EXPECT_EQ(result.header("x-observed-last-modified"), test.keep_body_ ? last_modified : std::string_view{});
                auto report = unwrap_client(co_await result.json<fluent_client_observation>());
                EXPECT_EQ(report.value().get<"method">().view(), test.expected_method_);
                EXPECT_TRUE(report.value().get<"body">().view() == (test.keep_body_ ? std::string_view(payload) : std::string_view{}));
                EXPECT_EQ(report.value().get<"content_type">().view(), test.keep_body_ ? "text/plain" : "");
                EXPECT_EQ(report.value().get<"authorization">().view(), "Bearer same-origin");
            }
            co_await fluent_client_tests::verify_redirect_observer(origin, server.targets().source_);
            {
                auto result = unwrap_client(co_await origin.head("/fluent/redirect").query("status", "303").send());
                EXPECT_TRUE(result.ok());
                EXPECT_TRUE(result.header("x-observed-method") == "HEAD");
                EXPECT_TRUE(unwrap_client(co_await result.bytes()).empty());
            }
            {
                auto result = unwrap_client(co_await origin.get("/fluent/redirect").redirects(0).send());
                EXPECT_TRUE(!result.ok());
                EXPECT_TRUE(result.status() == ruvia::http_status::found);
                auto text = unwrap_client(co_await result.bytes());
                EXPECT_EQ(text.text(), "redirect");
            }
            for (const std::string_view status : {"302", "307"}) {
                SCOPED_TRACE(status);
                const bool keep_body = status == "307";
                auto result = unwrap_client(co_await origin.get("/fluent/registered").query("status", status).send());
                EXPECT_TRUE(result.ok());
                auto report = unwrap_client(co_await result.json<fluent_client_observation>());
                EXPECT_EQ(report.value().get<"method">().view(), keep_body ? "POST" : "GET");
                EXPECT_EQ(report.value().get<"body">().view(), keep_body ? "source-body" : "");
                EXPECT_TRUE(report.value().get<"authorization">().view().empty());
                EXPECT_TRUE(report.value().get<"proxy_authorization">().view().empty());
                EXPECT_TRUE(report.value().get<"cookie">().view().empty());
                EXPECT_EQ(report.value().get<"content_type">().view(), keep_body ? "text/plain" : "");
                EXPECT_EQ(report.value().get<"authority">().view(), std::string_view(server.targets().destination_).substr(std::string_view("http://").size()));
            }
            for (const auto mode : {"unregistered", "downgrade"}) {
                auto result = unwrap_client(co_await origin.get("/fluent/registered").query("mode", mode).redirects(0).send());
                EXPECT_TRUE(!result.ok());
                EXPECT_TRUE(result.status() == ruvia::http_status::found);
                auto text = unwrap_client(co_await result.bytes());
                EXPECT_EQ(text.text(), "redirect");
            }
            for (const auto protocol : {
                     ruvia::http_client_versions{.http2_ = false},
#if defined(RUVIA_ENABLE_HTTP2)
                     ruvia::http_client_versions{.http1_ = false},
#endif
                 }) {
                ruvia::http_client websocket_client(attachment.loop(), {.base_url_ = server.targets().source_, .request_timeout_ = std::chrono::seconds(1), .versions_ = protocol});
                std::exception_ptr websocket_failure;
                try {
                    auto connecting = [&] {
                        const std::string path("/fluent/websocket");
                        const std::string value("pooled");
                        const std::string subprotocol("echo.v1");
                        const std::array fields{ruvia::http_header_view{"x-owned", value}};
                        return websocket_client.ref().websocket(path).append_headers(fields).subprotocol(subprotocol).deflate({.compression_ = {.enabled_ = true}}).connect();
                    }();
                    auto connected = unwrap_client(co_await std::move(connecting));
                    auto session = std::move(connected);
                    EXPECT_EQ(session.subprotocol(), "echo.v1");
                    // Accepted WebSockets are not ordinary finite HTTP responses.
                    // The HTTP exchange deadline must not become their lifetime.
                    EXPECT_TRUE(co_await ruvia::sleep_for(session.worker(), std::chrono::milliseconds(1250)) == ruvia::sleep_status::elapsed);
                    EXPECT_TRUE(session.connected());
                    const std::string payload(32768, 'w');
                    for (const bool compress : {false, true}) {
                        auto writing = [&] {
                            const std::string owned(payload);
                            return compress ? session.binary(std::as_bytes(std::span(owned)), {.compress_ = true}) : session.text(owned, {.compress_ = false});
                        }();
                        co_await std::move(writing);
                        const auto message = co_await session.read();
                        EXPECT_TRUE(message.has_value());
                        if (message) {
                            EXPECT_EQ(message->text(), payload);
                            EXPECT_TRUE(message->is_binary() == compress);
                            EXPECT_TRUE(message->is_text() != compress);
                        }
                    }
                    co_await session.close({.code_ = ruvia::websocket_close_status::normal_closure, .reason_ = "pooled"});
                    EXPECT_TRUE(!(co_await session.read()));
                    {
                        auto timed = unwrap_client(co_await websocket_client.ref().websocket("/fluent/websocket").set_header("x-owned", "pooled").subprotocol("echo.v1").connect());
                        bool timed_out = false;
                        try {
                            (void)co_await timed.read({.timeout_ = std::chrono::milliseconds(20)});
                        } catch (const std::system_error& error) {
                            timed_out = error.code() == std::errc::timed_out;
                        }
                        EXPECT_TRUE(timed_out);
                        // A read deadline ends only that read: the session keeps
                        // its buffered input and serves the next read.
                        EXPECT_TRUE(timed.connected());
                        co_await timed.text("after-timeout");
                        const auto echoed = co_await timed.read({.timeout_ = std::chrono::seconds(5)});
                        EXPECT_TRUE(echoed.has_value() && echoed->text() == "after-timeout");
                        EXPECT_TRUE(timed.termination() == ruvia::websocket_termination::none);
                        co_await timed.close();
                        EXPECT_TRUE(timed.termination() == ruvia::websocket_termination::local_close);
                    }
                    {
                        auto limited = unwrap_client(co_await websocket_client.ref().websocket("/fluent/websocket").set_header("x-owned", "pooled").subprotocol("echo.v1").max_message_bytes(32).connect());
                        bool rejected = false;
                        try {
                            co_await limited.text(std::string(33, 'm'));
                        } catch (const std::invalid_argument&) {
                            rejected = true;
                        }
                        EXPECT_TRUE(rejected);
                        EXPECT_TRUE(limited.connected());
                        limited.abort();
                    }
                    {
                        auto limited = unwrap_client(co_await websocket_client.ref().websocket("/fluent/websocket?oversize=1").set_header("x-owned", "pooled").subprotocol("echo.v1").max_message_bytes(32).connect());
                        EXPECT_FALSE((co_await limited.read()).has_value());
                        EXPECT_TRUE(limited.termination() == ruvia::websocket_termination::message_too_large);
                        limited.abort();
                    }
                    auto active = unwrap_client(co_await websocket_client.ref().websocket("/fluent/websocket").set_header("x-owned", "pooled").subprotocol("echo.v1").connect());
                    const auto loop_for_worker = attachment.loop();
                    const auto worker = loop_for_worker.worker();
                    ruvia::task_scope readers(worker);
                    bool cancelled = false;
                    const auto receive = [&]() -> ruvia::task<void> {
                        try {
                            cancelled = !(co_await active.read()).has_value();
                        } catch (const std::system_error&) {
                            cancelled = true;
                        }
                    };
                    readers.spawn(receive());
                    co_await websocket_client.shutdown();
                    co_await readers.join();
                    EXPECT_TRUE(cancelled);
                    EXPECT_TRUE(!active.connected());
                    EXPECT_TRUE(!session.connected());
                    EXPECT_EQ(session.peer_close_code(), std::optional<ruvia::websocket_close_code>(ruvia::websocket_close_status::normal_closure));
                    EXPECT_EQ(session.peer_close_reason(), "pooled");
                } catch (...) {
                    websocket_failure = std::current_exception();
                }
                co_await websocket_client.shutdown();
                if (websocket_failure) {
                    std::rethrow_exception(websocket_failure);
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (!failure) {
        fluent_client_tests::verify_standalone_origins(server);
        fluent_client_tests::verify_request_host_cancellation(server);
    }
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

void fluent_client_tests::verify_standalone_origins(server& server) {
    SCOPED_TRACE("standalone origins, isolated policies and shared budget");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::exception_ptr failure;
    const auto run = [&]() -> ruvia::task<void> {
        auto secure = server.secure_config();
        auto untrusted = secure;
        untrusted.alias_ = "untrusted";
        untrusted.tls_ = {};
        const std::array configs{ruvia::http_client_config{.base_url_ = server.targets().source_, .versions_ = ruvia::http_client_versions{.http2_ = false}, .received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send, .user_agent_ = "source-agent", .cookies_ = {{"configured", "source"}}}, ruvia::http_client_config{.alias_ = "destination", .base_url_ = server.targets().destination_, .versions_ = ruvia::http_client_versions{.http2_ = false}, .user_agent_ = "destination-agent", .cookies_ = {{"configured", "destination"}}}, secure, untrusted};
        ruvia::http_client client(attachment.loop(), std::span<const ruvia::http_client_config>(configs));
        try {
            const auto source = client.ref();
            const auto destination = client.ref("destination");
            for (const auto status : {"302", "307"}) {
                auto result = unwrap_client(co_await source.post("/fluent/redirect").query("status", status).query("location", std::string(server.targets().destination_) + "/fluent/inspect").set_header("authorization", "Bearer source-secret").set_header("proxy-authorization", "Basic proxy-secret").set_header("cookie", "explicit=source-secret").set_header("content-type", "text/plain").body("source-body").send());
                EXPECT_TRUE(result.ok());
                EXPECT_TRUE(result.header("x-observed-user-agent") == "destination-agent");
                const auto report = unwrap_client(co_await result.json<fluent_client_observation>());
                EXPECT_EQ(report.value().get<"method">().view(), std::string_view(status) == "302" ? "GET" : "POST");
                EXPECT_EQ(report.value().get<"body">().view(), std::string_view(status) == "302" ? "" : "source-body");
                EXPECT_EQ(report.value().get<"content_type">().view(), std::string_view(status) == "302" ? "" : "text/plain");
                EXPECT_EQ(report.value().get<"authorization">().view(), "");
                EXPECT_EQ(report.value().get<"proxy_authorization">().view(), "");
                EXPECT_EQ(report.value().get<"cookie">().view(), "configured=destination");
                EXPECT_EQ(report.value().get<"authority">().view(), std::string_view(server.targets().destination_).substr(7));
            }
            for (const auto& origin : {source, destination}) {
                auto set = unwrap_client(co_await origin.get("/fluent/inspect").query("set-cookie", "received=retained; Path=/").send());
                (void)unwrap_client(co_await set.bytes());
            }
            {
                auto result = unwrap_client(co_await source.get("/fluent/inspect").send());
                EXPECT_TRUE(result.header("x-observed-user-agent") == "source-agent");
                const auto report = unwrap_client(co_await result.json<fluent_client_observation>());
                EXPECT_EQ(report.value().get<"cookie">().view(), "configured=source; received=retained");
            }
            {
                auto result = unwrap_client(co_await destination.get("/fluent/inspect").send());
                const auto report = unwrap_client(co_await result.json<fluent_client_observation>());
                EXPECT_EQ(report.value().get<"cookie">().view(), "configured=destination");
            }
            {
                auto result = unwrap_client(co_await source.get("/fluent/redirect").query("location", std::string(server.targets().unregistered_) + "/fluent/inspect").send());
                EXPECT_TRUE(result.status() == ruvia::http_status::found);
                const auto text = unwrap_client(co_await result.bytes());
                EXPECT_EQ(text.text(), "redirect");
            }
            {
                auto result = unwrap_client(co_await client.ref("secure").get("/fluent/redirect").query("location", std::string(server.targets().destination_) + "/fluent/inspect").send());
                EXPECT_TRUE(result.status() == ruvia::http_status::found);
                const auto text = unwrap_client(co_await result.bytes());
                EXPECT_EQ(text.text(), "redirect");
            }
            bool tls_rejected = false;
            try {
                (void)unwrap_client(co_await client.ref("untrusted").get("/fluent/inspect").send());
            } catch (const ruvia::http_client_error& error) {
                tls_rejected = error.code() == ruvia::make_error_code(ruvia::http_client_errc::tls_failed);
            }
            EXPECT_TRUE(tls_rejected);
            bool unknown_rejected = false;
            try {
                (void)client.ref("unknown");
            } catch (const ruvia::http_client_error& error) {
                unknown_rejected = error.code() == ruvia::make_error_code(ruvia::http_client_errc::not_configured);
            }
            EXPECT_TRUE(unknown_rejected);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (!failure) {
            const std::span<const ruvia::http_client_config> origins(configs.data(), 2);
            ruvia::http_client bounded(attachment.loop(), origins, {.result_budget_ = {.max_retained_bytes_ = 16}});
            try {
                auto first = unwrap_client(co_await bounded.ref().get("/fluent/stream-source").send());
                const auto retained = unwrap_client(co_await first.bytes(11));
                EXPECT_EQ(retained.text(), "firstsecond");
                auto second = unwrap_client(co_await bounded.ref("destination").get("/fluent/stream-source").send());
                bool exhausted = false;
                try {
                    (void)unwrap_client(co_await second.bytes(11));
                } catch (const ruvia::http_client_error& error) {
                    exhausted = error.code() == ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded);
                }
                EXPECT_TRUE(exhausted);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await bounded.shutdown();
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    if (failure) {
        std::rethrow_exception(failure);
    }
}

void fluent_client_tests::verify_request_host_cancellation(server& server) {
    SCOPED_TRACE("user options preserve request-host cancellation");
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::exception_ptr failure;
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_client owner(attachment.loop(), {.base_url_ = server.targets().source_, .request_timeout_ = std::chrono::seconds(2), .versions_ = ruvia::http_client_versions{.http2_ = false}});
        try {
            const auto before_waiters = fluent_client_tests::host_cancel_waiters.load();
            const auto before_cancelled = fluent_client_tests::host_cancelled_requests.load();
            ruvia::stop_source stop;
            bool cancelled = false;
            const auto request = [&]() -> ruvia::task<void> {
                try {
                    (void)unwrap_client(co_await owner.ref().with_options({.stop_token_ = stop.token()}).get("/fluent/host-cancel").send());
                } catch (const ruvia::http_client_error& error) {
                    cancelled = error.code() == std::make_error_code(std::errc::operation_canceled);
                }
            };
            ruvia::task_scope tasks(owner.worker());
            tasks.spawn(request());
            const auto started = std::chrono::steady_clock::now();
            while (fluent_client_tests::host_cancel_waiters.load() == before_waiters && std::chrono::steady_clock::now() - started < std::chrono::seconds(1)) {
                (void)co_await ruvia::sleep_for(owner.worker(), std::chrono::milliseconds(1));
            }
            EXPECT_GT(fluent_client_tests::host_cancel_waiters.load(), before_waiters);
            stop.request_stop();
            co_await tasks.join();
            EXPECT_TRUE(cancelled);
            const auto stopped = std::chrono::steady_clock::now();
            while (fluent_client_tests::host_cancelled_requests.load() == before_cancelled && std::chrono::steady_clock::now() - stopped < std::chrono::seconds(1)) {
                (void)co_await ruvia::sleep_for(owner.worker(), std::chrono::milliseconds(1));
            }
            EXPECT_GT(fluent_client_tests::host_cancelled_requests.load(), before_cancelled);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await owner.shutdown();
    };
    ruvia::test::run_worker_tasks(attachment, run());
    if (failure) {
        std::rethrow_exception(failure);
    }
}

TEST(Ruvia, http_client_unconsumed_builders_outlive_shutdown_and_client_storage) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::exception_ptr failure;
    const auto run = [&]() -> ruvia::task<void> {
        std::optional<ruvia::http_client_request> request;
        std::optional<ruvia::http_client_tunnel_request> connect;
        std::optional<ruvia::http_client_websocket_request> websocket;
        {
            ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:1"});
            {
                const std::string path("/" + std::string(2048, 'p'));
                const std::string value(16384, 'v');
                const std::string body(32768, 'b');
                const std::string authority(std::string(63, 'a') + "." + std::string(63, 'b') + ".test:443");
                const auto origin = client.ref();
                request.emplace(origin.post(path));
                request->set_header("x-owned", value).query("owned", path).body(body);
                connect.emplace(origin.connect(authority));
                connect->protocol("owned-protocol").target(path).set_header("x-owned", value);
                websocket.emplace(origin.websocket(path));
                websocket->set_header("x-owned", value).subprotocol(std::string(256, 's'));
            }
            co_await client.shutdown();
        }
        try {
            using client_ref_core_tests::throws_logic_error;
            EXPECT_TRUE(throws_logic_error([&] {
                (void)std::move(*request).send();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)std::move(*connect).open();
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)std::move(*websocket).connect();
            }));
            request.reset();
            connect.reset();
            websocket.reset();
        } catch (...) {
            failure = std::current_exception();
        }
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

namespace client_phase3_contract_tests {

template <typename value_type>
concept can_take_response_bytes = requires(value_type&& value) {
    std::forward<value_type>(value).take_bytes();
};

template <typename value_type>
concept can_take_response_text = requires(value_type&& value) {
    std::forward<value_type>(value).take_text();
};

static_assert(can_take_response_bytes<ruvia::http_client_response_bytes>);
static_assert(!can_take_response_bytes<ruvia::http_client_response_bytes&>);
static_assert(!can_take_response_bytes<const ruvia::http_client_response_bytes&>);
static_assert(!can_take_response_bytes<const ruvia::http_client_response_bytes>);

static_assert(can_take_response_text<ruvia::http_client_response_bytes>);
static_assert(!can_take_response_text<ruvia::http_client_response_bytes&>);
static_assert(!can_take_response_text<const ruvia::http_client_response_bytes&>);
static_assert(!can_take_response_text<const ruvia::http_client_response_bytes>);

void verify_deduplicated_wire_head(std::string_view wire_head) {
    const auto request_line_end = wire_head.find("\r\n");
    ASSERT_NE(request_line_end, std::string_view::npos);
    std::string_view fields = wire_head.substr(request_line_end + 2);
    std::vector<std::pair<std::string_view, std::string_view>> parsed_fields;
    while (!fields.starts_with("\r\n")) {
        const auto line_end = fields.find("\r\n");
        ASSERT_NE(line_end, std::string_view::npos);
        const auto line = fields.substr(0, line_end);
        const auto colon = line.find(':');
        ASSERT_NE(colon, std::string_view::npos);
        parsed_fields.emplace_back(line.substr(0, colon), ruvia::http_trim_ows(line.substr(colon + 1)));
        fields.remove_prefix(line_end + 2);
    }

    std::size_t dup_count = 0;
    std::optional<std::size_t> before_index;
    std::optional<std::size_t> dup_index;
    std::optional<std::size_t> middle_index;
    std::optional<std::size_t> after_index;
    for (std::size_t index = 0; index < parsed_fields.size(); ++index) {
        const auto [name, value] = parsed_fields[index];
        if (ruvia::http_ascii_equals_ignore_case(name, "x-dup")) {
            ++dup_count;
            dup_index = index;
            EXPECT_EQ(name, "X-Dup");
            EXPECT_EQ(value, "final");
        } else if (ruvia::http_ascii_equals_ignore_case(name, "x-before")) {
            before_index = index;
            EXPECT_EQ(value, "keep-before");
        } else if (ruvia::http_ascii_equals_ignore_case(name, "x-middle")) {
            middle_index = index;
            EXPECT_EQ(value, "keep-middle");
        } else if (ruvia::http_ascii_equals_ignore_case(name, "x-after")) {
            after_index = index;
            EXPECT_EQ(value, "keep-after");
        }
    }
    EXPECT_EQ(dup_count, std::size_t{1});
    ASSERT_TRUE(before_index.has_value());
    ASSERT_TRUE(dup_index.has_value());
    ASSERT_TRUE(middle_index.has_value());
    ASSERT_TRUE(after_index.has_value());
    EXPECT_LT(*before_index, *dup_index);
    EXPECT_LT(*dup_index, *middle_index);
    EXPECT_LT(*middle_index, *after_index);
}

}  // namespace client_phase3_contract_tests

TEST(Ruvia, http_client_connection_limits_default_max_open_and_tunnel_zero_idle_timeout_rejection) {
    using namespace std::chrono_literals;
    const ruvia::http_client_connection_limits default_limits{};
    EXPECT_EQ(default_limits.max_open_, std::optional<std::size_t>{256});
    const ruvia::http_client_config default_config{.base_url_ = "http://127.0.0.1:8089"};
    EXPECT_EQ(default_config.connection_limits_.max_open_, std::optional<std::size_t>{256});

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto run = [&attachment]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8089"});
        std::exception_ptr failure;
        try {
            const ruvia::http_client_tunnel_config zero_idle{.idle_timeout_ = 0ms};
            EXPECT_THROW((void)client.ref().connect("127.0.0.1:8089").open(zero_idle), std::invalid_argument);
            EXPECT_THROW((void)client.ref().connect_udp("/udp").open(zero_idle), std::invalid_argument);
            EXPECT_THROW((void)client.ref().get("/chat").set_header("Connection", "Upgrade").set_header("Upgrade", "chat").upgrade(zero_idle), std::invalid_argument);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_builders_set_header_replaces_first_and_clears_case_insensitive_duplicates) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::array<std::string, 3> wire_heads{};
    std::exception_ptr peer_failure;
    const auto serve = [&peer, &wire_heads]() -> asio::awaitable<void> {
        constexpr std::array<std::string_view, 3> replies{
            "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
            "HTTP/1.1 200 Connection Established\r\n\r\n",
            "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        };
        for (std::size_t index = 0; index < replies.size(); ++index) {
            auto socket = co_await peer.async_accept(asio::use_awaitable);
            const auto head_size = co_await asio::async_read_until(socket, asio::dynamic_buffer(wire_heads[index]), "\r\n\r\n", asio::use_awaitable);
            wire_heads[index].resize(head_size);
            co_await asio::async_write(socket, asio::buffer(replies[index]), asio::use_awaitable);
            std::error_code ignored;
            socket.shutdown(asio::ip::tcp::socket::shutdown_send, ignored);
        }
    };
    asio::co_spawn(io, serve(), [&peer_failure](std::exception_ptr error) {
        peer_failure = error;
    });

    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());
    const auto run = [&attachment, &base_url, &peer]() -> ruvia::task<void> {
        ruvia::http_client client(attachment.loop(), {.base_url_ = base_url, .request_timeout_ = std::chrono::seconds(3), .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            const auto origin = client.ref();
            const std::array batch{
                ruvia::http_header_view{"X-Middle", "keep-middle"},
                ruvia::http_header_view{"X-DUP", "second"},
            };
            auto request = origin.get("/req");
            request.append_header("X-Before", "keep-before")
                .append_header("x-dup", "first")
                .append_headers(batch)
                .append_header("x-DuP", "third")
                .set_header("X-Dup", "final")
                .append_header("X-After", "keep-after");
            auto response = unwrap_client(co_await std::move(request).send());
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_TRUE(unwrap_client(co_await response.bytes()).empty());

            auto tunnel_request = origin.connect("target.test:443");
            tunnel_request.append_header("X-Before", "keep-before")
                .append_header("x-dup", "first")
                .append_headers(batch)
                .append_header("x-DuP", "third")
                .set_header("X-Dup", "final")
                .append_header("X-After", "keep-after");
            auto tunnel_result = unwrap_client(co_await std::move(tunnel_request).open());
            EXPECT_NE(tunnel_result.tunnel(), nullptr);
            if (auto* tunnel = tunnel_result.tunnel()) {
                tunnel->stream().abort();
            }

            auto ws_request = origin.websocket("/ws");
            ws_request.append_header("X-Before", "keep-before")
                .append_header("x-dup", "first")
                .append_headers(batch)
                .append_header("x-DuP", "third")
                .set_header("X-Dup", "final")
                .append_header("X-After", "keep-after");
            const auto ws_result = co_await std::move(ws_request).connect();
            EXPECT_FALSE(ws_result.has_value());
            if (!ws_result) {
                EXPECT_EQ(ws_result.error().code(), ruvia::make_error_code(ruvia::http_client_errc::handshake_rejected));
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        std::error_code ignored;
        peer.close(ignored);
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }

    for (std::size_t index = 0; index < wire_heads.size(); ++index) {
        SCOPED_TRACE(index);
        client_phase3_contract_tests::verify_deduplicated_wire_head(wire_heads[index]);
    }
}

TEST(Ruvia, http_client_response_bytes_take_transfers_data_and_immediately_releases_result_budget) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    const std::string payload("budget\0payload", 14);
    std::exception_ptr peer_failure;
    const auto serve = [&peer, &payload]() -> asio::awaitable<void> {
        const std::string reply = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload;
        for (int index = 0; index < 3; ++index) {
            auto socket = co_await peer.async_accept(asio::use_awaitable);
            std::string request;
            co_await asio::async_read_until(socket, asio::dynamic_buffer(request), "\r\n\r\n", asio::use_awaitable);
            co_await asio::async_write(socket, asio::buffer(reply), asio::use_awaitable);
        }
    };
    asio::co_spawn(io, serve(), [&peer_failure](std::exception_ptr error) {
        peer_failure = error;
    });

    const std::string base_url = "http://127.0.0.1:" + std::to_string(peer.local_endpoint().port());
    const auto run = [&attachment, &base_url, &payload, &peer]() -> ruvia::task<void> {
        ruvia::http_client client(
            attachment.loop(),
            {.base_url_ = base_url, .request_timeout_ = std::chrono::seconds(3), .versions_ = {.http2_ = false}},
            {.result_budget_ = {.max_retained_bytes_ = payload.size()}});
        std::exception_ptr failure;
        try {
            auto first_response = unwrap_client(co_await client.ref().get("/first").send());
            auto first_bytes = unwrap_client(co_await first_response.bytes());
            EXPECT_EQ(first_bytes.size(), payload.size());

            auto second_response = unwrap_client(co_await client.ref().get("/second").send());
            const auto blocked_by_first = co_await second_response.bytes();
            EXPECT_FALSE(blocked_by_first.has_value());
            if (!blocked_by_first) {
                EXPECT_EQ(blocked_by_first.error().code(), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
            }

            const std::vector<std::byte> taken_bytes = std::move(first_bytes).take_bytes();
            EXPECT_TRUE(first_bytes.empty());
            EXPECT_EQ(first_bytes.size(), std::size_t{0});
            const auto expected_span = std::as_bytes(std::span(payload));
            EXPECT_TRUE(std::ranges::equal(taken_bytes, expected_span));

            // first_bytes and taken_bytes are still live in scope; budget must already be free.
            auto second_bytes = unwrap_client(co_await second_response.bytes());
            EXPECT_EQ(second_bytes.size(), payload.size());

            auto third_response = unwrap_client(co_await client.ref().get("/third").send());
            const auto blocked_by_second = co_await third_response.bytes();
            EXPECT_FALSE(blocked_by_second.has_value());
            if (!blocked_by_second) {
                EXPECT_EQ(blocked_by_second.error().code(), ruvia::make_error_code(ruvia::http_client_errc::result_budget_exceeded));
            }

            const std::string taken_text = std::move(second_bytes).take_text();
            EXPECT_TRUE(second_bytes.empty());
            EXPECT_EQ(second_bytes.size(), std::size_t{0});
            EXPECT_EQ(taken_text, payload);

            // second_bytes and taken_text are still live in scope; budget must already be free.
            const auto third_bytes = unwrap_client(co_await third_response.bytes());
            EXPECT_EQ(third_bytes.text(), payload);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        std::error_code ignored;
        peer.close(ignored);
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}

TEST(Ruvia, http_client_expired_ref_refresh_dns_throws_logic_error) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const auto run = [&attachment]() -> ruvia::task<void> {
        std::optional<ruvia::http_client_ref> outlived;
        {
            ruvia::http_client client(attachment.loop(), {.base_url_ = "http://127.0.0.1:8089"});
            auto active_ref = client.ref();
            outlived.emplace(active_ref);
            co_await client.shutdown();
            EXPECT_THROW((void)active_ref.refresh_dns(), std::logic_error);
        }
        EXPECT_THROW((void)outlived->refresh_dns(), std::logic_error);
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, http_client_error_captures_and_preserves_inline_connection_info) {
    static_assert(std::is_nothrow_copy_constructible_v<ruvia::http_client_error>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::http_client_error>);
    static_assert(std::is_nothrow_copy_assignable_v<ruvia::http_client_error>);
    static_assert(std::is_nothrow_move_assignable_v<ruvia::http_client_error>);

    ruvia::http_client_connection_info info{
        .id_ = 42,
        .remote_ = ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), 8443),
        .reused_ = true,
        .connect_duration_ = std::chrono::milliseconds(15),
        .tls_duration_ = std::chrono::milliseconds(25),
    };
    const ruvia::http_client_error original(
        make_error_code(ruvia::http_client_errc::io_error),
        "connection dropped",
        ruvia::http_status::bad_gateway,
        &info,
        true,
        2);
    info.id_ = 999;
    info.reused_ = false;

    ASSERT_NE(original.connection_info(), nullptr);
    EXPECT_EQ(original.connection_info()->id_, std::uint64_t{42});
    EXPECT_TRUE(original.connection_info()->reused_);
    EXPECT_EQ(original.connection_info()->remote_.port(), std::uint16_t{8443});
    EXPECT_EQ(original.connection_info()->connect_duration_, std::chrono::milliseconds(15));
    EXPECT_EQ(original.connection_info()->tls_duration_, std::chrono::milliseconds(25));

    const ruvia::http_client_error copied(original);
    ASSERT_NE(copied.connection_info(), nullptr);
    EXPECT_NE(copied.connection_info(), original.connection_info());
    EXPECT_EQ(copied.connection_info()->id_, std::uint64_t{42});
    EXPECT_EQ(copied.connection_info()->remote_.port(), std::uint16_t{8443});

    const ruvia::http_client_error moved(std::move(copied));
    ASSERT_NE(moved.connection_info(), nullptr);
    EXPECT_EQ(moved.connection_info()->id_, std::uint64_t{42});
    EXPECT_TRUE(moved.connection_info()->reused_);
}
