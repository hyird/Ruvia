#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <new>
#include <optional>
#include <semaphore>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>
#if !defined(_WIN32)
#include <sys/socket.h>
#endif

#include <asio/co_spawn.hpp>
#include <asio/connect.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <ngtcp2/ngtcp2.h>
#include <openssl/ssl.h>

#include "http3_test_client.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_client.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_signal.h"
#include "web/client/client_operations_fixture.h"
// End to end over loopback UDP: a real application with an HTTPS listener and
// an HTTP/3 service on the same port number, four workers, and an ngtcp2 +
// nghttp3 client (http3_test_client.h).

namespace http3_serving_test {
using namespace std::chrono_literals;

using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

constexpr auto client_timeout = 5s;
constexpr std::size_t echo_bytes = 1536 * 1024;
constexpr std::size_t file_bytes = 300 * 1024;
constexpr int stream_chunks = 8;

std::atomic<std::uint16_t> tcp_echo_port{};
std::atomic<std::uint16_t> udp_echo_port{};

std::span<const std::byte> byte_view(std::string_view value) {
    return std::as_bytes(std::span(value.data(), value.size()));
}

std::string udp_capsule(std::string_view payload) {
    std::array<std::byte, 16> prefix{};
    const auto encoded = ruvia::encode_http_capsule_header(prefix, ruvia::http_datagram_capsule_type, payload.size() + 1);
    std::string result(reinterpret_cast<const char*>(prefix.data()), encoded.value());
    result.push_back('\0');
    result.append(payload);
    return result;
}

std::string masked_frame(unsigned char opcode, std::string_view payload) {
    if (payload.size() > 125) {
        throw std::length_error("test frame exceeds short payload");
    }
    std::string frame{};
    frame.push_back(static_cast<char>(0x80U | opcode));
    frame.push_back(static_cast<char>(0x80U | payload.size()));
    constexpr std::array<char, 4> mask{1, 2, 3, 4};
    frame.append(mask.data(), mask.size());
    for (std::size_t index = 0; index < payload.size(); ++index) {
        frame.push_back(static_cast<char>(payload[index] ^ mask[index % mask.size()]));
    }
    return frame;
}

std::string read_tunnel_bytes(ruvia::test::http3_test_client& client, ruvia::http_stream_id stream, std::size_t size) {
    std::string bytes{};
    while (bytes.size() < size) {
        auto chunk = client.read_body_chunk(stream, client_timeout);
        if (!chunk) {
            throw std::runtime_error("tunnel ended before echo");
        }
        bytes.append(*chunk);
    }
    return bytes;
}

ruvia::task<void> await_backend(const ruvia::upgraded_context& context, std::chrono::steady_clock::time_point deadline) {
    if (std::chrono::steady_clock::now() >= deadline || co_await ruvia::sleep_for(context.worker(), 1ms, context.stop_token()) != ruvia::sleep_status::elapsed) {
        throw std::runtime_error("echo backend deadline");
    }
}

// Real loopback TCP and UDP peers, independent of the application's workers.
class echo_backends final {
public:
    echo_backends() :
        tcp_(io_, {asio::ip::address_v4::loopback(), 0}),
        udp_(io_, {asio::ip::address_v4::loopback(), 0}) {
        tcp_echo_port = tcp_.local_endpoint().port();
        udp_echo_port = udp_.local_endpoint().port();
        asio::co_spawn(io_, serve_tcp(), [this](std::exception_ptr failure) {
            tcp_failure_ = failure;
        });
        asio::co_spawn(io_, serve_udp(), [this](std::exception_ptr failure) {
            udp_failure_ = failure;
        });
        thread_ = std::thread([this] {
            io_.run();
        });
    }
    ~echo_backends() {
        io_.stop();
        if (thread_.joinable()) {
            thread_.join();
        }
    }
    void finish() {
        io_.stop();
        thread_.join();
        if (tcp_failure_) {
            std::rethrow_exception(tcp_failure_);
        }
        if (udp_failure_) {
            std::rethrow_exception(udp_failure_);
        }
    }

private:
    static asio::awaitable<void> echo_tcp_client(asio::ip::tcp::socket socket) {
        std::array<char, 16384> buffer{};
        std::error_code error;
        for (;;) {
            const auto count = co_await socket.async_read_some(asio::buffer(buffer), asio::redirect_error(asio::use_awaitable, error));
            if (error == asio::error::eof || error == asio::error::connection_reset) {
                break;
            }
            if (error) {
                throw std::system_error(error);
            }
            co_await asio::async_write(socket, asio::buffer(buffer.data(), count), asio::redirect_error(asio::use_awaitable, error));
            if (error) {
                break;
            }
        }
        socket.shutdown(asio::ip::tcp::socket::shutdown_send, error);
    }
    asio::awaitable<void> serve_tcp() {
        for (;;) {
            auto socket = co_await tcp_.async_accept(asio::use_awaitable);
            asio::co_spawn(io_, echo_tcp_client(std::move(socket)), [this](std::exception_ptr failure) {
                if (failure && !tcp_failure_) {
                    tcp_failure_ = failure;
                }
            });
        }
    }
    asio::awaitable<void> serve_udp() {
        std::array<char, 65536> buffer{};
        asio::ip::udp::endpoint sender;
        for (;;) {
            const auto count = co_await udp_.async_receive_from(asio::buffer(buffer), sender, asio::use_awaitable);
            co_await udp_.async_send_to(asio::buffer(buffer.data(), count), sender, asio::use_awaitable);
        }
    }
    asio::io_context io_;
    asio::ip::tcp::acceptor tcp_;
    asio::ip::udp::socket udp_;
    std::exception_ptr tcp_failure_;
    std::exception_ptr udp_failure_;
    std::thread thread_;
};

std::atomic<bool>& slow_entered() {
    static std::atomic<bool> value{false};
    return value;
}

std::filesystem::path& file_path() {
    static std::filesystem::path value;
    return value;
}

std::string file_content() {
    std::string content(file_bytes, '\0');
    for (std::size_t index = 0; index < content.size(); ++index) {
        content[index] = static_cast<char>('a' + index % 26);
    }
    return content;
}

class http3_routes final {
public:
    RUVIA_ROUTES_BEGIN(http3_routes)
    RUVIA_GET("/hello", hello);
    RUVIA_GET("/dial-authority", dial_authority);
    RUVIA_GET("/connection-hints", connection_hints);
    RUVIA_GET("/connection-silent", connection_silent);
    RUVIA_POST("/echo", echo);
    RUVIA_GET("/stream", stream);
    RUVIA_POST("/upload-trailer", upload_trailer);
    RUVIA_GET("/events", events);
    RUVIA_GET("/push-and-origin", push_and_origin);
    RUVIA_GET("/file", file);
    RUVIA_GET("/worker", worker);
    RUVIA_GET("/slow", slow);
    RUVIA_CONNECT("echo.test:443", tcp_tunnel);
    RUVIA_CONNECT_PROTOCOL("connect-udp", "/.well-known/masque/udp/echo.test/53/", udp_tunnel);
    RUVIA_GET_WS("/websocket", websocket, (ruvia::websocket_route_config{.deflate_ = {.enabled_ = true}}));
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> hello(ruvia::context& context) {
        co_return context.text("hello over http/3");
    }
    ruvia::task<ruvia::http_response> dial_authority(ruvia::context& context) {
        const auto authority = context.request().authority();
        std::string text(authority.empty() ? context.request().header("host").value_or("") : authority);
        text.push_back('|');
        text.append(context.request().header("cookie").value_or(""));
        const std::array cookie{ruvia::http_header_view{"set-cookie", "logical=1; Domain=localhost; Path=/; Secure"}};
        co_return context.text(text, {.headers_ = cookie});
    }
    ruvia::task<ruvia::http_response> connection_hints(ruvia::context& context) {
        const std::array fields{ruvia::http_header_view("x-hint", "connection-controls")};
        co_await context.inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields));
        co_return context.text("hints complete");
    }
    ruvia::task<ruvia::http_response> connection_silent(ruvia::context& context) {
        (void)co_await ruvia::sleep_for(context.worker(), 1s, context.stop_token());
        co_return context.text("delayed");
    }
    ruvia::task<ruvia::http_response> echo(ruvia::context& context) {
        const auto body = co_await context.read_body_text_view();
        co_return context.text(std::string(body.data(), body.size()));
    }
    ruvia::task<void> stream(ruvia::context& context) {
        auto& writer = context.stream_text();
        if (co_await writer.commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        for (int chunk = 0; chunk < stream_chunks; ++chunk) {
            co_await writer.write("chunk-" + std::string(std::to_string(chunk)) + ";");
            (void)co_await writer.sleep(2ms);
        }
        co_await writer.finish();
    }
    ruvia::task<void> upload_trailer(ruvia::context& context) {
        const std::array<ruvia::http_header_view, 1> hint_fields{{{"link", "</app.css>; rel=preload"}}};
        co_await context.inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints, hint_fields));
        std::size_t bytes = 0;
        auto& reader = context.body_stream();
        while (auto chunk = co_await reader.read()) {
            bytes += chunk->size();
        }
        const auto checksum = context.trailer("x-upload-checksum").value_or("missing");
        const std::array trailer_header{ruvia::http_header_view{"Trailer", "x-response-trailer"}};
        auto& out = context.stream_text({.headers_ = trailer_header});
        if (co_await out.commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        co_await out.write("uploaded:" + std::string(std::to_string(bytes)) + ":" + std::string(checksum));
        const ruvia::http_header_view trailers[] = {{"x-response-trailer", "verified"}};
        co_await out.finish(trailers);
    }
    ruvia::task<void> events(ruvia::context& context) {
        auto writer = context.stream_sse();
        if (co_await writer.commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        for (int idx = 0; idx < 3; ++idx) {
            const std::string id = std::string(std::to_string(idx));
            const std::string data(std::string("item-") + id);
            co_await writer.write({.data_ = data, .event_ = "tick", .id_ = id});
        }
        co_await writer.finish();
    }
    ruvia::task<ruvia::http_response> push_and_origin(ruvia::context& context) {
        const std::string origin("https://" + std::string(context.request().authority()));
        const std::array<std::string_view, 1> origins{origin};
        (void)context.advertise_origins(origins);
        if (context.request().protocol_version() == ruvia::http_protocol_version::http2) {
            const std::array<ruvia::http_header_view, 1> push_headers{{{"x-pushed", "1"}}};
            (void)context.push({.scheme_ = "https", .authority_ = context.request().authority(), .target_ = "/hello", .headers_ = push_headers});
        }
        co_return context.text("origin-and-push");
    }
    ruvia::task<ruvia::http_response> file(ruvia::context& context) {
        co_return co_await context.file({.path_ = file_path()});
    }
    // Names the worker that serves the connection.
    ruvia::task<ruvia::http_response> worker(ruvia::context& context) {
        const auto id = std::string(std::to_string(context.worker().id()));
        co_return context.text(std::string(id.data(), id.size()));
    }
    // Ends only on its stop token.
    ruvia::task<ruvia::http_response> slow(ruvia::context& context) {
        slow_entered() = true;
        (void)co_await ruvia::sleep_for(context.worker(), 1h, context.stop_token());
        co_return context.text("slow-done");
    }
    ruvia::task<void> tcp_tunnel(ruvia::upgraded_context& context, ruvia::http_tunnel& tunnel) {
        asio::io_context io;
        asio::ip::tcp::socket socket(io);
        socket.connect({asio::ip::address_v4::loopback(), tcp_echo_port.load()});
        socket.non_blocking(true);
        std::array<char, 16384> buffer{};
        while (auto chunk = co_await tunnel.read()) {
            const auto deadline = std::chrono::steady_clock::now() + client_timeout;
            std::size_t sent = 0;
            while (sent < chunk->size()) {
                std::error_code error;
                sent += socket.write_some(asio::buffer(chunk->data() + sent, chunk->size() - sent), error);
                if (error == asio::error::would_block || error == asio::error::try_again) {
                    co_await await_backend(context, deadline);
                } else if (error) {
                    throw std::system_error(error);
                }
            }
            std::size_t received = 0;
            while (received < chunk->size()) {
                std::error_code error;
                const auto count = socket.read_some(asio::buffer(buffer.data(), (std::min)(buffer.size(), chunk->size() - received)), error);
                if (error == asio::error::would_block || error == asio::error::try_again) {
                    co_await await_backend(context, deadline);
                    continue;
                }
                if (error) {
                    throw std::system_error(error);
                }
                received += count;
                co_await tunnel.write(std::string_view(buffer.data(), count));
            }
        }
        socket.shutdown(asio::ip::tcp::socket::shutdown_send);
        co_await tunnel.finish();
    }
    ruvia::task<void> websocket(ruvia::upgraded_context&, ruvia::websocket& socket) {
        while (auto message = co_await socket.read()) {
            co_await socket.send_borrowed(std::move(*message));
        }
    }
    ruvia::task<void> udp_tunnel(ruvia::upgraded_context& context, ruvia::http_tunnel& raw_tunnel) {
        asio::io_context io;
        asio::ip::udp::socket socket(io, asio::ip::udp::v4());
        socket.connect({asio::ip::address_v4::loopback(), udp_echo_port.load()});
        socket.non_blocking(true);
        auto tunnel = raw_tunnel.udp();
        std::array<char, 65536> buffer{};
        while (auto packet = co_await tunnel.read()) {
            const auto deadline = std::chrono::steady_clock::now() + client_timeout;
            for (;;) {
                std::error_code error;
                socket.send(asio::buffer(packet->text().data(), packet->text().size()), 0, error);
                if (!error) {
                    break;
                }
                if (error != asio::error::would_block && error != asio::error::try_again) {
                    throw std::system_error(error);
                }
                co_await await_backend(context, deadline);
            }
            for (;;) {
                std::error_code error;
                const auto count = socket.receive(asio::buffer(buffer), 0, error);
                if (!error) {
                    co_await tunnel.write(std::string_view(buffer.data(), count));
                    break;
                }
                if (error != asio::error::would_block && error != asio::error::try_again) {
                    throw std::system_error(error);
                }
                co_await await_backend(context, deadline);
            }
        }
        co_await tunnel.finish();
    }
};

// One loopback port number free for both TCP (HTTPS) and UDP (HTTP/3).
class shared_port_reservation final {
public:
    explicit shared_port_reservation(asio::io_context& io) :
        tcp_(io) {
        for (int attempt = 0; attempt < 64; ++attempt) {
            udp_.emplace(io);
            const auto port = udp_->endpoint().port();
            std::error_code error;
            tcp_.open(asio::ip::tcp::v4(), error);
            if (!error) {
                // Bound exclusively first, so no other socket holds the port;
                // then shared with the server's reuseport listeners.
                tcp_.bind({asio::ip::address_v4::loopback(), port}, error);
            }
            if (!error) {
                tcp_.set_option(asio::socket_base::reuse_address(true));
#if !defined(_WIN32)
                const int enabled = 1;
                if (::setsockopt(tcp_.native_handle(), SOL_SOCKET, SO_REUSEPORT, &enabled, sizeof(enabled)) != 0) {
                    throw std::system_error(errno, asio::system_category(), "cannot share the reserved TCP port");
                }
#else
                // Windows fixes sharing at bind time: the named UDP lease
                // keeps other fixtures off the number instead.
                tcp_.close();
#endif
                port_ = port;
                return;
            }
            tcp_.close(error);
        }
        throw std::runtime_error("no loopback port is free for both TCP and UDP");
    }

    [[nodiscard]] std::uint16_t port() const noexcept {
        return port_;
    }

private:
    std::optional<ruvia::test::udp_port_reservation> udp_;
    asio::ip::tcp::socket tcp_;
    std::uint16_t port_{0};
};

// One HTTP/1.1 request over TLS on TCP; returns the response head.
std::string https_head(asio::io_context& io, std::uint16_t port, const std::filesystem::path& ca_file, std::string_view path = "/hello") {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.load_verify_file(ca_file.string());
    client.set_verify_mode(asio::ssl::verify_peer);
    static constexpr unsigned char alpn[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    if (SSL_CTX_set_alpn_protos(client.native_handle(), alpn, sizeof(alpn)) != 0) {
        throw std::runtime_error("cannot offer http/1.1");
    }
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
    if (SSL_set_tlsext_host_name(stream.native_handle(), "localhost") != 1) {
        throw std::runtime_error("cannot offer SNI");
    }
    stream.next_layer().connect({asio::ip::address_v4::loopback(), port});
    stream.handshake(asio::ssl::stream_base::client);
    const std::string request("GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    asio::write(stream, asio::buffer(request));
    std::string response{};
    std::error_code error;
    std::array<char, 4096> buffer{};
    for (;;) {
        const auto count = stream.read_some(asio::buffer(buffer), error);
        response.append(buffer.data(), count);
        if (error || response.find("\r\n\r\n") != std::string::npos) {
            break;
        }
    }
    return std::string(std::string_view(response).substr(0, response.find("\r\n\r\n")));
}

ruvia::task<void> run_protocol_lane(ruvia::http_executor client, ruvia::http_protocol_version expected_version, std::size_t loop_idx, int lane, const std::string& expected_stream, const std::string& expected_file, std::atomic<std::size_t>& completed_ops) {
    for (int round = 0; round < 3; ++round) {
        {
            auto resp = unwrap_client(co_await client.get("/hello").send());
            EXPECT_TRUE(resp.ok());
            EXPECT_TRUE(resp.protocol_version() == expected_version);
            auto body = unwrap_client(co_await resp.bytes());
            EXPECT_EQ(body.text(), "hello over http/3");
        }
        {
            const std::string payload(4096 + static_cast<std::size_t>(lane * 256 + round * 17), static_cast<char>('A' + (lane + round) % 26));
            auto resp = unwrap_client(co_await client.post("/echo").body(payload).send());
            EXPECT_TRUE(resp.ok());
            auto echoed = unwrap_client(co_await resp.bytes());
            EXPECT_EQ(echoed.text(), payload);
        }
        {
            auto resp = unwrap_client(co_await client.get("/stream").set_header("priority", "u=5").send());
            EXPECT_TRUE(resp.ok());
            if (expected_version != ruvia::http_protocol_version::http11) {
                check_client(resp.reprioritize({.urgency_ = ruvia::http_priority_urgency(2), .incremental_ = true}));
            }
            std::string collected{};
            while (auto chunk = unwrap_client(co_await resp.body().read_text())) {
                collected.append(*chunk);
            }
            EXPECT_EQ(collected, expected_stream);
        }
        if (round == 0) {
            auto resp = unwrap_client(co_await client.get("/file").send());
            EXPECT_TRUE(resp.ok());
            auto body = unwrap_client(co_await resp.bytes());
            EXPECT_EQ(body.size(), expected_file.size());
            EXPECT_TRUE(body.text() == expected_file);

            // Mid-stream response abandonment: read one chunk and drop the response.
            {
                auto partial = unwrap_client(co_await client.get("/stream").send());
                EXPECT_TRUE(partial.ok());
                auto first_chunk = unwrap_client(co_await partial.body().read_text());
                EXPECT_TRUE(first_chunk.has_value());
            }

            auto sse_resp = unwrap_client(co_await client.get("/events").send());
            EXPECT_TRUE(sse_resp.ok());
            std::string sse_collected{};
            while (auto chunk = unwrap_client(co_await sse_resp.body().read_text())) {
                sse_collected.append(*chunk);
            }
            EXPECT_TRUE(sse_collected.find("event: tick\nid: 0\ndata: item-0\n\n") != std::string::npos);
            EXPECT_TRUE(sse_collected.find("event: tick\nid: 2\ndata: item-2\n\n") != std::string::npos);

            if (expected_version != ruvia::http_protocol_version::http11) {
                auto po_resp = unwrap_client(co_await client.get("/push-and-origin").send());
                EXPECT_TRUE(po_resp.ok());
                auto po_body = unwrap_client(co_await po_resp.bytes());
                EXPECT_EQ(po_body.text(), "origin-and-push");
                while (auto pushed = client.next_push()) {
                    auto p_resp = unwrap_client(co_await pushed->response());
                    EXPECT_TRUE(p_resp.ok());
                    auto p_text = unwrap_client(co_await p_resp.bytes());
                    EXPECT_EQ(p_text.text(), "hello over http/3");
                }
            }
        }
        if (round == 1) {
            // Mid-upload abandonment: write one chunk and drop the exchange.
            {
                auto abandoned = unwrap_client(co_await client.post("/upload-trailer").upload({}));
                check_client(co_await abandoned.body().write("abandoned-chunk"));
            }
            {
                auto exchange = unwrap_client(co_await client.post("/upload-trailer").set_header("trailer", "x-upload-checksum").upload({.expectation_ = ruvia::http_client_request_expectation::continue_}));
                check_client(co_await exchange.body().write("part-1:"));
                check_client(co_await exchange.body().write("part-2"));
                const std::array<ruvia::http_header_view, 1> req_trailers{{{"x-upload-checksum", "crc-ok"}}};
                check_client(co_await exchange.body().finish(req_trailers));
                auto resp = unwrap_client(co_await exchange.response());
                EXPECT_TRUE(resp.ok());
                EXPECT_TRUE(resp.informational_responses().size() >= std::size_t{1});
                std::string uploaded_text{};
                while (auto chunk = unwrap_client(co_await resp.body().read_text())) {
                    uploaded_text.append(*chunk);
                }
                EXPECT_EQ(uploaded_text, "uploaded:13:crc-ok");
                EXPECT_EQ(resp.trailer("x-upload-checksum").has_value(), false);
                EXPECT_EQ(resp.trailer("x-response-trailer"), std::optional<std::string_view>{"verified"});
            }
            auto ws = unwrap_client(co_await client.websocket("/websocket").deflate({.compression_ = {.enabled_ = true}}).connect());
            EXPECT_TRUE(ws.connected());
            for (int msg_idx = 0; msg_idx < 3; ++msg_idx) {
                const std::string msg(std::string(512, static_cast<char>('a' + msg_idx)) + "-ws-" + std::string(std::to_string(loop_idx)) + "-" + std::string(std::to_string(lane)) + "-" + std::string(std::to_string(msg_idx)));
                co_await ws.text(msg, {.compress_ = (msg_idx % 2 == 0)});
                auto reply = co_await ws.read();
                EXPECT_TRUE(reply.has_value());
                if (reply) {
                    EXPECT_EQ(reply->text(), msg);
                }
            }
            co_await ws.close();
        }
        if (round == 2) {
            auto tunnel_res = unwrap_client(co_await client.connect("echo.test:443").open());
            auto* tunnel = tunnel_res.tunnel();
            EXPECT_TRUE(tunnel != nullptr);
            if (tunnel != nullptr) {
                const std::string msg(8192, static_cast<char>('0' + lane % 10));
                co_await tunnel->stream().write(msg);
                co_await tunnel->stream().finish();
                std::string echoed{};
                while (auto chunk = co_await tunnel->stream().read_text()) {
                    echoed.append(*chunk);
                }
                EXPECT_EQ(echoed, msg);
            }
            if (expected_version != ruvia::http_protocol_version::http11) {
                auto udp_res = unwrap_client(co_await client.connect_udp("/.well-known/masque/udp/echo.test/53/").open());
                auto* raw_tunnel = udp_res.tunnel();
                EXPECT_TRUE(raw_tunnel != nullptr);
                if (raw_tunnel != nullptr) {
                    auto udp = raw_tunnel->stream().udp();
                    const std::string dgram("udp-" + std::string(std::to_string(loop_idx)) + "-" + std::string(std::to_string(lane)));
                    co_await udp.write(dgram);
                    auto echoed_dgram = co_await udp.read();
                    EXPECT_TRUE(echoed_dgram.has_value());
                    if (echoed_dgram) {
                        EXPECT_EQ(echoed_dgram->text(), dgram);
                    }
                    co_await udp.finish();
                    EXPECT_TRUE(!(co_await udp.read()).has_value());
                }
            }
        }
        ++completed_ops;
    }
}

ruvia::task<void> run_cancelled_slow_request(ruvia::http_executor client, ruvia::stop_token token) {
    const auto response = co_await client.with_options({.stop_token_ = std::move(token)}).get("/slow").send();
    const bool cancelled = !response && response.error().code() == std::make_error_code(std::errc::operation_canceled);
    EXPECT_TRUE(cancelled);
}

ruvia::task<void> run_cancellation_and_migration_lane(ruvia::worker_ref worker, std::optional<ruvia::http_executor> h2_client, ruvia::http_executor h3_client) {
    for (int i = 0; i < 3; ++i) {
        ruvia::stop_source cancel_h2;
        ruvia::stop_source cancel_h3;
        ruvia::task_group cancel_scope(worker);
        if (h2_client) {
            cancel_scope.spawn(run_cancelled_slow_request(*h2_client, cancel_h2.token()));
        }
        cancel_scope.spawn(run_cancelled_slow_request(h3_client, cancel_h3.token()));
        (void)co_await ruvia::sleep_for(worker, 5ms);
        cancel_h2.request_stop();
        cancel_h3.request_stop();
        co_await cancel_scope.join();
        check_client(co_await h3_client.migrate(ruvia::ip_address("127.0.0.1"), 0));
    }
}

ruvia::task<void> run_negotiate_upgrade_lane(ruvia::http_executor client) {
    auto first = unwrap_client(co_await client.get("/hello").send());
    EXPECT_TRUE(first.ok());
    (void)unwrap_client(co_await first.bytes());
    auto second = unwrap_client(co_await client.get("/hello").send());
    EXPECT_TRUE(second.ok());
    EXPECT_TRUE(second.protocol_version() == ruvia::http_protocol_version::http3);
    auto text = unwrap_client(co_await second.bytes());
    EXPECT_EQ(text.text(), "hello over http/3");
}

// negotiate learns nothing from Alt-Svc: every request stays on TCP ALPN.
ruvia::task<void> run_negotiate_tcp_lane(ruvia::http_executor client) {
    for (int request = 0; request != 3; ++request) {
        auto response = unwrap_client(co_await client.get("/hello").send());
        EXPECT_TRUE(response.ok());
        EXPECT_TRUE(response.protocol_version() != ruvia::http_protocol_version::http3);
        (void)unwrap_client(co_await response.bytes());
    }
}

struct informational_callback_error final : std::runtime_error {
    using std::runtime_error::runtime_error;
};

enum class informational_callback_outcome { success,
    failure };

ruvia::task<void> exercise_independent_informational(ruvia::event_loop_ref loop, ruvia::http_executor client, informational_callback_outcome outcome) {
    bool entered = false;
    bool released = false;
    bool delivered = false;
    bool callback_failed = false;
    auto request = client.get("/connection-hints");
    request.configure({.informational_ = [loop, &entered, &released, outcome](ruvia::http_status_code status, const ruvia::http_header_block& fields, ruvia::stop_token stop) -> ruvia::task<void> {
        EXPECT_EQ(status.value(), 103);
        entered = true;
        while (!released && !stop.stop_requested()) {
            (void)co_await ruvia::sleep_for(loop.worker(), 1ms, stop);
        }
        EXPECT_TRUE(std::ranges::any_of(fields, [](ruvia::http_header_view field) {
            return field.name() == "x-hint" && field.value() == "connection-controls";
        }));
        if (outcome == informational_callback_outcome::failure) {
            throw informational_callback_error("informational callback failed");
        }
    }});
    auto first = [&request, &delivered, &callback_failed]() -> ruvia::task<void> {
        try {
            auto response = unwrap_client(co_await std::move(request).send());
            delivered = true;
            const auto text = unwrap_client(co_await response.bytes());
            EXPECT_EQ(text.text(), "hints complete");
        } catch (const informational_callback_error&) {
            callback_failed = true;
        }
    };
    ruvia::task_group tasks(loop.worker());
    tasks.spawn(first());
    std::exception_ptr failure;
    try {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!entered) {
            if (std::chrono::steady_clock::now() >= deadline) {
                throw std::runtime_error("informational callback did not start");
            }
            (void)co_await ruvia::sleep_for(loop.worker(), 1ms);
        }
        auto independent = unwrap_client(co_await client.get("/hello").send());
        (void)unwrap_client(co_await independent.bytes());
        EXPECT_FALSE(delivered);
    } catch (...) {
        failure = std::current_exception();
    }
    released = true;
    co_await tasks.join();
    EXPECT_EQ(delivered, outcome == informational_callback_outcome::success);
    EXPECT_EQ(callback_failed, outcome == informational_callback_outcome::failure);
    if (failure) {
        std::rethrow_exception(failure);
    }
}

ruvia::task<void> exercise_connection_controls(ruvia::event_loop_ref loop, std::uint16_t port, const std::filesystem::path& ca_file, ruvia::http_client_versions protocol) {
    bool allowed = true;
    std::size_t validations = 0;
    ruvia::http_client_config config{.base_url_ = "https://localhost", .dial_host_ = "127.0.0.1", .dial_port_ = port};
    config.versions_ = protocol;
    // Unbounded open connections: fresh connections then never evict the
    // pooled one this test expects to reuse.
    config.request_timeout_ = 5s;
    config.tls_.ca_file_ = ca_file;
    config.received_cookies_ = ruvia::http_client_received_cookie_policy::retain_and_send;
    config.address_validator_ = std::make_shared<const ruvia::http_client_address_validator>([&](const ruvia::ip_address& ip, ruvia::port_number dial_port) {
        ++validations;
        EXPECT_EQ(dial_port, port);
        const auto text = ip.to_string();
        return allowed && (text == "127.0.0.1" || text == "127.0.0.2");
    });
    ruvia::http_client owner(loop, config);
    auto client = owner.executor();
    std::exception_ptr failure;
    std::string_view stage = "first-head";
    int finish_attempt = -1;
    try {
        EXPECT_EQ(client.host(), "localhost");
        EXPECT_EQ(client.port(), 443);
        auto first = unwrap_client(co_await client.get("/dial-authority").send());
        const auto first_info = first.connection_info();
        EXPECT_NE(first_info.id_, 0U);
        EXPECT_EQ(first_info.remote_.address().to_string(), "127.0.0.1");
        EXPECT_EQ(first_info.remote_.port(), port);
        EXPECT_FALSE(first_info.reused_);
        EXPECT_GT(first_info.tls_duration_, std::chrono::steady_clock::duration::zero());
        stage = "first-body";
        const auto first_text = unwrap_client(co_await first.bytes());
        EXPECT_EQ(first_text.text(), "localhost|");
        stage = "second-head";
        auto second = unwrap_client(co_await client.get("/dial-authority").send());
        EXPECT_EQ(second.connection_info().id_, first_info.id_);
        EXPECT_TRUE(second.connection_info().reused_);
        stage = "second-body";
        const auto second_text = unwrap_client(co_await second.bytes());
        EXPECT_EQ(second_text.text(), "localhost|logical=1");
        std::uint64_t last_fresh = 0;
        for (int attempt = 0; attempt != 2; ++attempt) {
            stage = "fresh-head";
            auto fresh = unwrap_client(co_await client.get("/hello").configure({.fresh_connection_ = true}).send());
            EXPECT_FALSE(fresh.connection_info().reused_);
            EXPECT_NE(fresh.connection_info().id_, first_info.id_);
            EXPECT_NE(fresh.connection_info().id_, last_fresh);
            last_fresh = fresh.connection_info().id_;
            stage = "fresh-body";
            (void)unwrap_client(co_await fresh.bytes());
        }
        stage = "pooled-reuse";
        auto reused = unwrap_client(co_await client.get("/hello").send());
        EXPECT_EQ(reused.connection_info().id_, first_info.id_);
        (void)unwrap_client(co_await reused.bytes());
        EXPECT_TRUE(client.close_connection(first_info.id_));
        EXPECT_FALSE(client.close_connection(first_info.id_));
        stage = "replace-closed-connection";
        auto replaced = unwrap_client(co_await client.get("/hello").send());
        const auto replacement_id = replaced.connection_info().id_;
        EXPECT_NE(replacement_id, first_info.id_);
        (void)unwrap_client(co_await replaced.bytes());
        // CONNECT names a tunnel: the ordinary request entry refuses it on
        // every HTTP version before a connection is used, so the pooled
        // connection serves the next request untouched.
        stage = "connect-method-rejection";
        std::optional<std::error_code> connect_rejection;
        try {
            (void)unwrap_client(co_await client.request("CONNECT", "/hello").send());
        } catch (const ruvia::http_client_error& error) {
            connect_rejection = error.code();
        }
        EXPECT_TRUE(connect_rejection == ruvia::make_error_code(ruvia::http_client_errc::invalid_request));
        stage = "after-connect-method-rejection";
        auto after_rejection = unwrap_client(co_await client.get("/hello").send());
        EXPECT_EQ(after_rejection.connection_info().id_, replacement_id);
        EXPECT_TRUE(after_rejection.connection_info().reused_);
        (void)unwrap_client(co_await after_rejection.bytes());
        if (protocol != ruvia::http_client_versions{.http2_ = false}) {
            stage = "independent-informational";
            co_await exercise_independent_informational(loop, client, informational_callback_outcome::success);
        }
        if (protocol == ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}) {
            stage = "informational-callback-failure";
            co_await exercise_independent_informational(loop, client, informational_callback_outcome::failure);
            {
                stage = "buffered-upload-continue";
                auto upload = unwrap_client(co_await client.post("/echo").upload({.content_length_ = ruvia::http_content_length(4), .expectation_ = ruvia::http_client_request_expectation::continue_}));
                check_client(co_await upload.body().write("echo"));
                check_client(co_await upload.body().finish());
                auto response = unwrap_client(co_await upload.response());
                EXPECT_TRUE(response.ok());
                const auto interim = response.informational_responses();
                EXPECT_EQ(interim.size(), 1U);
                if (!interim.empty()) {
                    EXPECT_EQ(interim.front().status(), ruvia::http_status::continue_);
                }
                const auto text = unwrap_client(co_await response.bytes());
                EXPECT_EQ(text.text(), "echo");
            }
            // The peer can finish both halves before the UDP send completion
            // resumes the producer that is awaiting its submitted trailers/FIN.
            for (int attempt = 0; attempt != 4; ++attempt) {
                finish_attempt = attempt;
                stage = "upload-open";
                auto upload = unwrap_client(co_await client.post("/upload-trailer").set_header("trailer", "x-upload-checksum").configure({.fresh_connection_ = attempt % 2 == 0}).upload({.expectation_ = ruvia::http_client_request_expectation::continue_}));
                stage = "upload-write";
                check_client(co_await upload.body().write("last"));
                const std::array fields{ruvia::http_header_view("x-upload-checksum", "finish-race")};
                stage = "upload-end";
                check_client(co_await upload.body().finish(fields));
                stage = "upload-response";
                auto response = unwrap_client(co_await upload.response());
                stage = "upload-response-body";
                const auto text = unwrap_client(co_await response.bytes());
                EXPECT_EQ(text.text(), "uploaded:4:finish-race");
                EXPECT_EQ(response.trailer("x-response-trailer"), std::optional<std::string_view>{"verified"});
                stage = "tunnel-open";
                auto connected = unwrap_client(co_await client.connect("echo.test:443").open());
                auto* tunnel = connected.tunnel();
                EXPECT_NE(tunnel, nullptr);
                if (!tunnel) {
                    throw std::runtime_error("HTTP/3 finish race requires an accepted tunnel");
                }
                stage = "tunnel-write";
                co_await tunnel->stream().write("half-close");
                stage = "tunnel-finish";
                co_await tunnel->stream().finish();
                stage = "tunnel-read-eof";
                std::string echoed;
                while (const auto chunk = co_await tunnel->stream().read_text()) {
                    echoed.append(*chunk);
                }
                EXPECT_EQ(echoed, "half-close");
            }
        }
        bool timed_out = false;
        try {
            auto request = client.get("/connection-silent");
            request.configure({.timeouts_ = {.read_ = 10ms}});
            (void)unwrap_client(co_await std::move(request).send());
        } catch (const ruvia::http_client_error& error) {
            timed_out = error.code() == std::make_error_code(std::errc::timed_out);
            const auto* information = error.connection_info();
            EXPECT_NE(information, nullptr);
            if (information) {
                EXPECT_NE(information->id_, 0U);
                EXPECT_EQ(information->remote_.address().to_string(), "127.0.0.1");
                EXPECT_EQ(information->remote_.port(), port);
            }
        }
        EXPECT_TRUE(timed_out);
        stage = "dns-stream-head";
        auto streaming = unwrap_client(co_await client.get("/stream").send());
        const auto draining_id = streaming.connection_info().id_;
        const std::array candidates{ruvia::http_client_endpoint_address{"127.0.0.2", port}, ruvia::http_client_endpoint_address{"127.0.0.1", port}};
        client.update_dns(candidates);
        EXPECT_EQ(client.dns_snapshot().size(), 2U);
        std::exception_ptr replacement_failure;
        auto replace = [&]() -> ruvia::task<void> {
            try {
                auto updated = unwrap_client(co_await client.get("/hello").send());
                EXPECT_NE(updated.connection_info().id_, draining_id);
                EXPECT_EQ(updated.connection_info().remote_.address().to_string(), "127.0.0.1");
                EXPECT_EQ(updated.connection_info().remote_.port(), port);
                (void)unwrap_client(co_await updated.bytes());
            } catch (...) {
                replacement_failure = std::current_exception();
            }
        };
        ruvia::task_group replacement_tasks(loop.worker());
        replacement_tasks.spawn(replace());
        // 旧响应仍占唯一连接容量；新准入与旧正文消费并行，而非相互等待。
        stage = "dns-draining-body";
        std::exception_ptr drain_failure;
        try {
            const auto streamed_text = unwrap_client(co_await streaming.bytes());
            std::string expected;
            for (int chunk = 0; chunk < stream_chunks; ++chunk) {
                expected.append("chunk-");
                expected.append(std::to_string(chunk));
                expected.push_back(';');
            }
            EXPECT_EQ(streamed_text.text(), expected);
            EXPECT_EQ(streaming.connection_info().id_, draining_id);
        } catch (...) {
            drain_failure = std::current_exception();
        }
        co_await replacement_tasks.join();
        if (drain_failure) {
            std::rethrow_exception(drain_failure);
        }
        if (replacement_failure) {
            stage = "dns-replacement";
            std::rethrow_exception(replacement_failure);
        }
        stage = "dns-explicit-refresh";
        check_client(co_await client.refresh_dns());
        const auto snapshot = client.dns_snapshot();
        EXPECT_EQ(snapshot.size(), 1U);
        if (!snapshot.empty()) {
            EXPECT_EQ(snapshot.front().ip_.to_string(), "127.0.0.1");
            EXPECT_EQ(snapshot.front().port_.value(), port);
        }
        stage = "dns-policy-rejection";
        allowed = false;
        bool rejected = false;
        try {
            (void)unwrap_client(co_await client.get("/hello").configure({.fresh_connection_ = true}).send());
        } catch (const ruvia::http_client_error& error) {
            rejected = error.code() == ruvia::make_error_code(ruvia::http_client_errc::resolve_failed);
        }
        EXPECT_TRUE(rejected);
        EXPECT_GT(validations, 0U);
    } catch (const std::exception& error) {
        failure = std::make_exception_ptr(std::runtime_error("connection controls versions=" + std::string(protocol.http1_ ? "1" : "") + (protocol.http2_ ? "2" : "") + (protocol.http3_ ? "3" : "") + " stage=" + std::string(stage) + " attempt=" + std::to_string(finish_attempt) + ": " + error.what()));
    } catch (...) {
        failure = std::current_exception();
    }
    co_await owner.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
    allowed = true;
    config.dns_refresh_interval_ = 10ms;
    ruvia::http_client refreshing(loop, config);
    failure = nullptr;
    try {
        const std::array initial{ruvia::http_client_endpoint_address{"127.0.0.2", port}};
        auto refreshed = refreshing.executor();
        refreshed.update_dns(initial);
        // Background refresh only looks up DNS dial names that still have a
        // live connection: this literal dial host is never queried, so the
        // published snapshot stays.
        (void)co_await ruvia::sleep_for(loop.worker(), 100ms);
        const auto snapshot = refreshed.dns_snapshot();
        EXPECT_TRUE(snapshot.size() == 1 && snapshot.front().ip_.to_string() == "127.0.0.2");
        EXPECT_EQ(refreshed.stats().dns_refreshes_, 0U);
    } catch (...) {
        failure = std::current_exception();
    }
    co_await refreshing.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

ruvia::task<void> exercise_mixed_protocol_worker(ruvia::event_loop_ref loop, std::size_t loop_idx, std::uint16_t port, const std::filesystem::path& ca_file, const std::string& expected_stream, const std::string& expected_file, std::atomic<std::size_t>& completed_ops) {
    const std::string base_url("https://localhost:" + std::string(std::to_string(port)));
    const auto make_client_config = [&](ruvia::http_client_versions protocol) {
        ruvia::http_client_config cfg{.base_url_ = base_url};
        cfg.versions_ = protocol;
        cfg.connection_limits_.max_open_ = protocol == ruvia::http_client_versions{.http2_ = false} ? 4 : 1;
        cfg.connect_timeout_ = 5s;
        cfg.acquire_timeout_ = 5s;
        cfg.read_timeout_ = 5s;
        cfg.write_timeout_ = 5s;
        cfg.request_timeout_ = 10s;
        cfg.tls_.ca_file_ = ca_file;
        cfg.push_.enabled_ = protocol == ruvia::http_client_versions{.http1_ = false};
        cfg.advertisements_.receive_origins_ = protocol != ruvia::http_client_versions{.http2_ = false};
        return cfg;
    };

    ruvia::http_client h1_owner(loop, make_client_config(ruvia::http_client_versions{.http2_ = false}));
    std::optional<ruvia::http_client> h2_owner;
#ifdef RUVIA_ENABLE_HTTP2
    h2_owner.emplace(loop, make_client_config(ruvia::http_client_versions{.http1_ = false}));
#endif
    ruvia::http_client h3_owner(loop, make_client_config(ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}));
    ruvia::http_client neg_owner(loop, make_client_config(ruvia::http_client_versions{.http3_ = true}));
    ruvia::http_client tcp_owner(loop, make_client_config(ruvia::http_client_versions{}));
    std::exception_ptr worker_failure;
    try {
        if (loop_idx == 0) {
            co_await exercise_connection_controls(loop, port, ca_file, ruvia::http_client_versions{.http2_ = false});
#ifdef RUVIA_ENABLE_HTTP2
            co_await exercise_connection_controls(loop, port, ca_file, ruvia::http_client_versions{.http1_ = false});
#endif
            co_await exercise_connection_controls(loop, port, ca_file, ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true});
            co_await ruvia::test::client_operations::exercise(h3_owner.executor(), loop.worker());
        }
        {
            if (h2_owner) {
                auto warm_h2 = unwrap_client(co_await h2_owner->executor().get("/hello").send());
                EXPECT_TRUE(warm_h2.ok());
                (void)unwrap_client(co_await warm_h2.bytes());
            }
            auto warm_h3 = unwrap_client(co_await h3_owner.executor().get("/hello").send());
            EXPECT_TRUE(warm_h3.ok());
            (void)unwrap_client(co_await warm_h3.bytes());
        }
        ruvia::task_group tasks(loop.worker());
        for (int lane = 0; lane < 2; ++lane) {
            tasks.spawn(run_protocol_lane(h1_owner.executor(), ruvia::http_protocol_version::http11, loop_idx, lane, expected_stream, expected_file, completed_ops));
        }
        for (int lane = 0; lane < 4; ++lane) {
            if (h2_owner) {
                tasks.spawn(run_protocol_lane(h2_owner->executor(), ruvia::http_protocol_version::http2, loop_idx, lane, expected_stream, expected_file, completed_ops));
            }
            tasks.spawn(run_protocol_lane(h3_owner.executor(), ruvia::http_protocol_version::http3, loop_idx, lane, expected_stream, expected_file, completed_ops));
        }
        tasks.spawn(run_cancellation_and_migration_lane(loop.worker(), h2_owner ? std::optional(h2_owner->executor()) : std::nullopt, h3_owner.executor()));
        tasks.spawn(run_negotiate_upgrade_lane(neg_owner.executor()));
        tasks.spawn(run_negotiate_tcp_lane(tcp_owner.executor()));
        co_await tasks.join();
    } catch (...) {
        worker_failure = std::current_exception();
    }
    co_await neg_owner.shutdown();
    co_await tcp_owner.shutdown();
    co_await h3_owner.shutdown();
    if (h2_owner) {
        co_await h2_owner->shutdown();
    }
    co_await h1_owner.shutdown();
    if (worker_failure) {
        std::rethrow_exception(worker_failure);
    }
}

ruvia::task<void> run_goaway_reconnect_request(ruvia::http_executor client, ruvia::http_protocol_version expected_version) {
    auto resp = unwrap_client(co_await client.get("/hello").send());
    EXPECT_TRUE(resp.ok());
    EXPECT_TRUE(resp.protocol_version() == expected_version);
    auto text = unwrap_client(co_await resp.bytes());
    EXPECT_EQ(text.text(), "hello over http/3");
}

ruvia::task<void> exercise_capped_goaway_worker(ruvia::event_loop_ref loop, std::uint16_t port, const std::filesystem::path& ca_file) {
    const std::string base_url("https://localhost:" + std::string(std::to_string(port)));
    const auto make_cfg = [&](ruvia::http_client_versions protocol) {
        ruvia::http_client_config cfg{.base_url_ = base_url};
        cfg.versions_ = protocol;
        cfg.connection_limits_.max_open_ = 1;
        cfg.connect_timeout_ = 5s;
        cfg.acquire_timeout_ = 5s;
        cfg.request_timeout_ = 10s;
        cfg.tls_.ca_file_ = ca_file;
        return cfg;
    };
    std::optional<ruvia::http_client> h2_owner;
#ifdef RUVIA_ENABLE_HTTP2
    h2_owner.emplace(loop, make_cfg(ruvia::http_client_versions{.http1_ = false}));
#endif
    ruvia::http_client h3_owner(loop, make_cfg(ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}));
    std::exception_ptr err;
    try {
        {
            if (h2_owner) {
                auto w2 = unwrap_client(co_await h2_owner->executor().get("/hello").send());
                EXPECT_TRUE(w2.ok());
                (void)unwrap_client(co_await w2.bytes());
            }
            auto w3 = unwrap_client(co_await h3_owner.executor().get("/hello").send());
            EXPECT_TRUE(w3.ok());
            (void)unwrap_client(co_await w3.bytes());
        }
        for (int round = 0; round < 4; ++round) {
            ruvia::task_group tasks(loop.worker());
            for (int lane = 0; lane < 2; ++lane) {
                if (h2_owner) {
                    tasks.spawn(run_goaway_reconnect_request(h2_owner->executor(), ruvia::http_protocol_version::http2));
                }
                tasks.spawn(run_goaway_reconnect_request(h3_owner.executor(), ruvia::http_protocol_version::http3));
            }
            co_await tasks.join();
        }
    } catch (...) {
        err = std::current_exception();
    }
    co_await h3_owner.shutdown();
    if (h2_owner) {
        co_await h2_owner->shutdown();
    }
    if (err) {
        std::rethrow_exception(err);
    }
}

ruvia::test::http3_test_client connect(std::uint16_t port, const ruvia::test::tls_identity& identity) {
    return ruvia::test::http3_test_client({asio::ip::address_v4::loopback(), port}, identity.ca_file_, "localhost", client_timeout);
}

ruvia::test::http3_raw_request_client connect_raw(std::uint16_t port, const ruvia::test::tls_identity& identity) {
    return ruvia::test::http3_raw_request_client({asio::ip::address_v4::loopback(), port}, identity.ca_file_, "localhost", client_timeout);
}

namespace retained_tunnel_budget {
constexpr std::size_t payload_bytes = 6 * 1024;
constexpr std::size_t inbound_limit = 32 * 1024;
constexpr std::size_t stream_count = 8;

struct observation final {
    explicit observation(const ruvia::worker_ref& worker) :
        read_(worker),
        release_(worker) {}

    ruvia::worker_signal read_;
    ruvia::worker_signal release_;
    std::array<std::optional<std::string_view>, stream_count> held_{};
    std::size_t entered_{};
    std::size_t exited_{};
    bool stopping_{};
};

ruvia::task<void> serve(ruvia::request_stream& request, observation& observed) {
    if (!request.tunnel_requested()) {
        if (request.request().path() == "/read") {
            observed.read_.notify();
            request.respond(request.text("ready"));
        } else {
            std::size_t held = 0;
            for (std::size_t index = 0; index < observed.held_.size(); ++index) {
                if (const auto view = observed.held_[index]) {
                    EXPECT_EQ(view->size(), payload_bytes);
                    EXPECT_TRUE(std::ranges::all_of(*view, [index](char byte) {
                        return byte == static_cast<char>('a' + index);
                    }));
                    ++held;
                }
            }
            observed.stopping_ = true;
            observed.read_.notify();
            observed.release_.notify();
            request.respond(request.text(std::to_string(held)));
        }
        co_return;
    }

    const auto index = observed.entered_++;
    struct retirement final {
        observation& observed_;
        std::size_t index_;
        ~retirement() {
            if (index_ < observed_.held_.size()) {
                observed_.held_[index_].reset();
            }
            ++observed_.exited_;
        }
    } retired{observed, index};
    auto* tunnel = co_await request.accept_tunnel();
    if (tunnel == nullptr) {
        throw std::runtime_error("HTTP/3 tunnel was not accepted");
    }
    if (observed.stopping_) {
        if (const auto bytes = co_await tunnel->read_text()) {
            co_await tunnel->write(*bytes);
        }
        co_await tunnel->finish();
        co_return;
    }

    // The client first waits for QUIC acknowledgements of the complete
    // payload, then opens this gate with a separate request. Thus the first
    // read takes one queued chunk larger than the small-buffer retention
    // threshold, independent of UDP packet boundaries or scheduling.
    co_await observed.read_.wait();
    if (observed.stopping_) {
        tunnel->abort();
        co_return;
    }
    try {
        const auto bytes = co_await tunnel->read_text();
        if (!bytes || index >= observed.held_.size()) {
            throw std::runtime_error("missing retained HTTP/3 tunnel payload");
        }
        observed.held_[index] = *bytes;
        EXPECT_EQ(bytes->size(), payload_bytes);
        co_await tunnel->write("held");
        // No second read: the acknowledged view must stay valid and charged
        // while later CONNECT streams consume this connection's budget.
        co_await observed.release_.wait();
        EXPECT_EQ(bytes->size(), payload_bytes);
        EXPECT_TRUE(std::ranges::all_of(*bytes, [index](char byte) {
            return byte == static_cast<char>('a' + index);
        }));
        co_await tunnel->finish();
    } catch (const std::bad_alloc&) {
        request.reset_stream();
    }
}

void exercise(std::uint16_t port, const ruvia::test::tls_identity& identity) {
    auto client = connect(port, identity);
    std::vector<ruvia::http_stream_id> held;
    bool limited = false;
    std::size_t delivered = 0;
    for (std::size_t index = 0; index < stream_count; ++index) {
        const auto stream = client.start_tunnel({.method_ = "CONNECT", .authority_ = "budget.test:443"});
        EXPECT_EQ(client.wait_for_response_head(stream).status_, 200);
        const std::string payload(payload_bytes, static_cast<char>('a' + index));
        client.send_stream_data(stream, byte_view(payload), true);
        if (!client.wait_until([&] {
            return client.request_closed(stream) || client.unacknowledged_data_bytes(stream) == 0;
        }, client_timeout)) {
            throw std::runtime_error("retained HTTP/3 payload was not acknowledged");
        }
        EXPECT_EQ(client.request("GET", "/read").body_, "ready");
        const auto acknowledgement = client.read_body_chunk(stream, client_timeout);
        if (!acknowledgement) {
            const auto failed = client.finish_response(stream);
            EXPECT_TRUE(failed.reset_error_.has_value());
            limited = true;
            break;
        }
        EXPECT_EQ(*acknowledgement, "held");
        held.push_back(stream);
        delivered += payload.size();
    }
    EXPECT_GE(held.size(), 2U);
    EXPECT_TRUE(limited) << "all " << delivered << " bytes remained readable with a " << inbound_limit << "-byte inbound budget";
    EXPECT_LE(delivered, inbound_limit);

    // This control response verifies every already-delivered view before
    // explicitly releasing the handlers, even when the budget assertion fails.
    EXPECT_EQ(client.request("GET", "/release").body_, std::to_string(held.size()));
    for (const auto stream : held) {
        EXPECT_FALSE(client.finish_response(stream).reset_error_.has_value());
    }
    const auto recovery = client.start_tunnel({.method_ = "CONNECT", .authority_ = "recover.test:443"});
    EXPECT_EQ(client.wait_for_response_head(recovery).status_, 200);
    const std::string small(128, 'r');
    client.send_stream_data(recovery, byte_view(small), true);
    const auto recovered = client.finish_response(recovery);
    EXPECT_EQ(recovered.body_, small);
    EXPECT_FALSE(recovered.reset_error_.has_value());
    client.close();
}

void run() {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    auto loop = attachment.loop();
    shared_port_reservation reservation(io);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    observation observed(loop.worker());
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(loop,
            {.request_stream_ = [&](ruvia::request_stream& request) {
            return serve(request, observed);
        }},
            {.max_inbound_buffer_bytes_per_worker_ = inbound_limit, .max_inbound_buffer_bytes_per_connection_ = inbound_limit});
        server.append_listener({.address_ = "127.0.0.1", .https_ = reservation.port(), .http3_ = reservation.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto result = co_await ruvia::run_blocking(loop.worker(), [&] {
                exercise(reservation.port(), identity);
            });
            result.value();
        } catch (...) {
            failure = std::current_exception();
        }
        // Also wake gated/holding handlers on client exceptions, before
        // joining the server and finally stopping its worker.
        observed.stopping_ = true;
        observed.read_.notify();
        observed.release_.notify();
        co_await server.shutdown();
        EXPECT_EQ(observed.entered_, observed.exited_);
        EXPECT_EQ(server.stats().active_connections_, 0U);
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    preparation.join();
    std::move(root).take_value();
}
}  // namespace retained_tunnel_budget

TEST(Ruvia, independent_http3_connect_retained_read_views_obey_inbound_budget) {
    retained_tunnel_budget::run();
}

TEST(Ruvia, a_multi_worker_app_serves_http3_and_closes_it_on_stop) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto& private_key = identity.private_key_file();
    file_path() = identity.ca_file_.parent_path() / "body.txt";
    {
        std::ofstream output(file_path(), std::ios::binary);
        const auto content = file_content();
        output.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!output) {
            throw std::runtime_error("cannot write the HTTP/3 test file");
        }
    }

    asio::io_context io;
    shared_port_reservation reservation(io);
    const auto port = reservation.port();
    echo_backends backends;

    auto& app = ruvia::app();
    std::binary_semaphore started{0};
    app.set_workers({.worker_count_ = 4}).set_server_config({.max_buffered_body_bytes_ = 4 * 1024 * 1024}).set_listeners({{
                                                                                                                             .address_ = "127.0.0.1",
                                                                                                                             .https_ = port,
                                                                                                                             .http3_ = port,
                                                                                                                             .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = private_key}}},
                                                                                                                         }})
        .add_start_hook([&started] {
        started.release();
    });
    ruvia::test::app_run run(app);
    EXPECT_TRUE(started.try_acquire_for(10s));

    {
        auto client = connect(port, identity);

        // A buffered body.
        const auto hello = client.request("GET", "/hello");
        EXPECT_EQ(hello.status_, 200);
        EXPECT_EQ(hello.body_, "hello over http/3");
        EXPECT_TRUE(!hello.header("alt-svc").has_value());

        // Request content larger than every flow-control window, echoed back.
        std::string upload(echo_bytes, '\0');
        for (std::size_t index = 0; index < upload.size(); ++index) {
            upload[index] = static_cast<char>('0' + index % 10);
        }
        const auto echoed = client.request("POST", "/echo", {{"content-type", "application/octet-stream"}}, upload);
        EXPECT_EQ(echoed.status_, 200);
        EXPECT_EQ(echoed.body_.size(), upload.size());
        EXPECT_TRUE(echoed.body_ == upload);

        // A response stream, read chunk by chunk.
        const auto stream_id = client.start_request("GET", "/stream");
        const auto& head = client.wait_for_response_head(stream_id);
        EXPECT_EQ(head.status_, 200);
        std::string streamed{};
        while (auto chunk = client.read_body_chunk(stream_id, client_timeout)) {
            streamed += *chunk;
        }
        const auto stream_end = client.finish_response(stream_id);
        streamed += stream_end.body_;
        std::string expected_stream{};
        for (int chunk = 0; chunk < stream_chunks; ++chunk) {
            expected_stream += "chunk-" + std::string(std::to_string(chunk)) + ";";
        }
        EXPECT_EQ(streamed, expected_stream);
        EXPECT_TRUE(!stream_end.reset_error_.has_value());

        // A file body larger than the stream's output budget.
        const auto file = client.request("GET", "/file");
        EXPECT_EQ(file.status_, 200);
        EXPECT_EQ(file.header("content-length").value_or(std::string{}), std::string(std::to_string(file_bytes)));
        EXPECT_TRUE(file.body_ == file_content());

        const auto missing = client.request("GET", "/missing");
        EXPECT_EQ(missing.status_, 404);

        // RFC 9114 §4.3.1: :authority and Host must agree. The malformed
        // request is a stream error of type H3_MESSAGE_ERROR (§4.1.2); the
        // connection keeps serving.
        {
            auto raw = connect_raw(port, identity);
            const auto authority = "localhost:" + std::string(std::to_string(port));
            const auto malformed = raw.request({{":method", "GET"}, {":scheme", "https"}, {":authority", authority}, {":path", "/hello"}, {"host", "attacker.example"}});
            EXPECT_EQ(malformed.reset_error_, std::optional(ruvia::http3_error_code::message_error));
            EXPECT_EQ(malformed.status_, 0);
            const auto served = raw.request({{":method", "GET"}, {":scheme", "https"}, {":authority", authority}, {":path", "/hello"}});
            EXPECT_EQ(served.status_, 200);
        }
    }

    {
        auto client = connect(port, identity);
        EXPECT_TRUE(client.peer_settings().enable_connect_protocol_);
        EXPECT_TRUE(client.peer_settings().h3_datagram_);
        const auto tunnel = client.start_tunnel(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "echo.test:443"});
        EXPECT_EQ(client.wait_for_response_head(tunnel).status_, 200);
        const std::string payload(128 * 1024, 't');
        client.send_stream_data(tunnel, byte_view(payload), true);
        const auto echo = client.finish_response(tunnel);
        EXPECT_EQ(echo.body_, payload);
        EXPECT_TRUE(!echo.reset_error_);
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);
        const auto cancelled = client.start_tunnel(ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "echo.test:443"});
        EXPECT_EQ(client.wait_for_response_head(cancelled).status_, 200);
        client.reset_request(cancelled, ruvia::http3_error_code::request_cancelled);
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);

        constexpr std::array websocket_fields{ruvia::http_header_view{"sec-websocket-version", "13"}};
        const auto websocket = client.start_tunnel(ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "websocket", .authority_ = "localhost", .target_ = "/websocket", .headers_ = websocket_fields});
        const auto& head = client.wait_for_response_head(websocket);
        EXPECT_EQ(head.status_, 200);
        EXPECT_TRUE(!head.header("sec-websocket-accept"));
        EXPECT_TRUE(!head.header("upgrade"));
        const auto frame = masked_frame(1, "websocket-echo");
        client.send_stream_data(websocket, byte_view(frame));
        const auto echoed = read_tunnel_bytes(client, websocket, 16);
        EXPECT_EQ(echoed,
            std::string("\x81\x0e"
                        "websocket-echo",
                16));
        const auto close = masked_frame(8, std::string("\x03\xe8", 2));
        client.send_stream_data(websocket, byte_view(close), true);
        const auto closed = client.finish_response(websocket);
        EXPECT_EQ(closed.body_, std::string("\x88\x02\x03\xe8", 4));
        EXPECT_TRUE(!closed.reset_error_);
    }

    constexpr std::array udp_fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
    const ruvia::http_request_head_view udp_head{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "localhost", .target_ = "/.well-known/masque/udp/echo.test/53/", .headers_ = udp_fields};
    {
        auto client = connect(port, identity);
        const auto tunnel = client.start_tunnel(udp_head);
        const auto& head = client.wait_for_response_head(tunnel);
        EXPECT_EQ(head.status_, 200);
        EXPECT_EQ(head.header("capsule-protocol").value_or(std::string{}), "?1");
        const std::string unknown("\x01ignored", 8);
        client.send_datagram(tunnel, byte_view(unknown));

        // A native packet may interrupt an incomplete reliable capsule.
        const auto capsule = udp_capsule("capsule");
        client.send_stream_data(tunnel, byte_view(std::string_view(capsule).substr(0, 1)));
        const std::string native("\0native", 7);
        client.send_datagram(tunnel, byte_view(native));
        EXPECT_EQ(client.receive_datagram(tunnel), native);
        client.send_stream_data(tunnel, byte_view(std::string_view(capsule).substr(1)));
        EXPECT_EQ(client.receive_datagram(tunnel), std::string("\0capsule", 8));
        const std::string empty(1, '\0');
        client.send_datagram(tunnel, byte_view(empty));
        EXPECT_EQ(client.receive_datagram(tunnel), empty);

        // Oversize UDP packets use reliable capsules, never truncated QUIC DATAGRAMs.
        const std::string large(4096, 'u');
        const auto large_capsule = udp_capsule(large);
        client.send_stream_data(tunnel, byte_view(large_capsule));
        EXPECT_EQ(read_tunnel_bytes(client, tunnel, large_capsule.size()), large_capsule);
        client.send_stream_data(tunnel, {}, true);
        EXPECT_TRUE(!client.finish_response(tunnel).reset_error_);
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);
        const auto malformed = client.start_tunnel(udp_head);
        EXPECT_EQ(client.wait_for_response_head(malformed).status_, 200);
        const std::string truncated_context(1, static_cast<char>(0xff));
        client.send_datagram(malformed, byte_view(truncated_context));
        EXPECT_TRUE(client.finish_response(malformed).reset_error_.has_value());
        const auto cancelled = client.start_tunnel(udp_head);
        EXPECT_EQ(client.wait_for_response_head(cancelled).status_, 200);
        client.reset_request(cancelled, ruvia::http3_error_code::request_cancelled);
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);
    }
    {
        ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), port}, identity.ca_file_, "localhost", client_timeout, nullptr, false, false);
        const auto tunnel = client.start_tunnel(udp_head);
        EXPECT_EQ(client.wait_for_response_head(tunnel).status_, 200);
        const auto capsule = udp_capsule("capsule-only");
        client.send_stream_data(tunnel, byte_view(capsule), true);
        const auto echo = client.finish_response(tunnel);
        EXPECT_EQ(echo.body_, capsule);
        EXPECT_TRUE(!echo.reset_error_);
    }

    {
        // Keep one connection through consecutive active migrations, then NAT
        // rebindings. ngtcp2 1.25.0 could retire the fallback CID when the next
        // migration began after new-path validation but before old-path probing
        // ended. Do not wait for those probes to expire between path changes.
        auto client = connect(port, identity);
        const auto* connection = client.native();
        auto previous_stream = client.start_request("GET", "/worker");
        const auto initial = client.finish_response(previous_stream);
        EXPECT_EQ(initial.status_, 200);
        EXPECT_TRUE(!initial.reset_error_);
        EXPECT_TRUE(!initial.body_.empty());
        std::set<std::uint16_t> dcid_prefixes{};
        const auto record_dcid_prefix = [&] {
            const auto* dcid = ngtcp2_conn_get_dcid2(connection);
            ASSERT_NE(dcid, nullptr);
            ASSERT_GE(dcid->datalen, std::size_t{2});
            dcid_prefixes.insert(static_cast<std::uint16_t>((static_cast<std::uint16_t>(dcid->data[0]) << 8) | static_cast<std::uint16_t>(dcid->data[1])));
        };
        record_dcid_prefix();
        for (const bool active_migration : {true, false}) {
            for (int change = 0; change < 16; ++change) {
                const auto previous_port = client.local_port();
                if (active_migration) {
                    client.migrate();
                    record_dcid_prefix();
                } else {
                    client.rebind();
                }
                EXPECT_TRUE(client.local_port() != previous_port);
                const auto stream = client.start_request("GET", "/worker");
                EXPECT_EQ(stream, previous_stream + 4);
                const auto response = client.finish_response(stream);
                EXPECT_EQ(response.status_, 200);
                EXPECT_TRUE(!response.reset_error_);
                EXPECT_EQ(response.body_, initial.body_);
                EXPECT_TRUE(client.native() == connection);
                EXPECT_TRUE(!client.closed());
                previous_stream = stream;
            }
        }
        // RFC 9000 §9.5: server-issued CIDs for the same worker mask the owner
        // index per CID so path changes share no static wire prefix.
        EXPECT_GT(dcid_prefixes.size(), std::size_t{1});
    }

    // nghttp3 treats a request it cannot frame (here a :path that is no
    // origin-form target) as a connection error of type H3_MESSAGE_ERROR, as
    // RFC 9114 §8 permits.
    {
        auto raw = connect_raw(port, identity);
        EXPECT_THROW((void)raw.request({{":method", "GET"}, {":scheme", "https"}, {":authority", "localhost"}, {":path", "hello"}}), std::runtime_error);
        EXPECT_TRUE(raw.closed());
        const auto* close_error = ngtcp2_conn_get_ccerr2(raw.native());
        EXPECT_TRUE(close_error != nullptr && close_error->error_code == static_cast<std::uint64_t>(ruvia::http3_error_code::message_error));
    }

    // The HTTPS listener advertises the HTTP/3 service (RFC 7838 §3).
    const auto https = https_head(io, port, identity.ca_file_);
    EXPECT_TRUE(https.starts_with("HTTP/1.1 200 OK"));
    EXPECT_TRUE(https.find("\r\nalt-svc: h3=\":" + std::string(std::to_string(port)) + "\"; ma=86400") != std::string::npos || https.find("\r\nAlt-Svc: h3=\":" + std::string(std::to_string(port)) + "\"; ma=86400") != std::string::npos);
    for (const std::string_view streaming_path : {"/stream", "/events"}) {
        const auto streamed_head = https_head(io, port, identity.ca_file_, streaming_path);
        EXPECT_TRUE(streamed_head.starts_with("HTTP/1.1 200 OK")) << streaming_path;
        EXPECT_TRUE(streamed_head.find("\r\nalt-svc: h3=\":" + std::string(std::to_string(port)) + "\"; ma=86400") != std::string::npos || streamed_head.find("\r\nAlt-Svc: h3=\":" + std::string(std::to_string(port)) + "\"; ma=86400") != std::string::npos) << streaming_path;
    }

    // Fresh connections from fresh client ports: the kernel (POSIX) or the
    // acceptor (Windows) spreads them over the four workers, and each
    // connection's packets reach the worker that owns it.
    std::set<std::string> workers{};
    for (int connection = 0; connection < 50; ++connection) {
        auto client = connect(port, identity);
        const auto served = client.request("GET", "/worker");
        EXPECT_EQ(served.status_, 200);
        workers.insert(served.body_);
        client.close();
    }
    EXPECT_TRUE(workers.size() > 1);

    // High-concurrency mixed-protocol E2E stress across HTTP/1.1, HTTP/2,
    // HTTP/3, and Alt-Svc negotiation: buffered/streaming/file requests,
    // PRIORITY_UPDATE, WebSocket, TCP CONNECT, connect-udp datagrams,
    // mid-flight request cancellation, and live QUIC connection migration.
    {
        const std::string expected_file(file_content());
        std::string expected_stream{};
        for (int chunk = 0; chunk < stream_chunks; ++chunk) {
            expected_stream += "chunk-" + std::string(std::to_string(chunk)) + ";";
        }
        ruvia::blocking_pool client_blocking;
        ruvia::worker_pool client_loops({.loop_count_ = 4, .blocking_pool_ = &client_blocking});
        client_loops.start();
        try {
            std::atomic<std::size_t> completed_ops{0};
            std::vector<ruvia::root_task<void>> loop_futures{};
            loop_futures.reserve(4);
            for (std::size_t loop_idx = 0; loop_idx < 4; ++loop_idx) {
                auto loop = client_loops.loop(loop_idx);
                loop_futures.push_back(loop.submit(exercise_mixed_protocol_worker(loop, loop_idx, port, identity.ca_file_, expected_stream, expected_file, completed_ops)).take_value());
            }
            for (auto& fut : loop_futures) {
                std::move(fut).take_value();
            }
#ifdef RUVIA_ENABLE_HTTP2
            constexpr std::size_t lanes_per_worker = 2 + 4 + 4;
#else
            constexpr std::size_t lanes_per_worker = 2 + 4;
#endif
            EXPECT_EQ(completed_ops.load(), std::size_t{4 * lanes_per_worker * 3});
        } catch (...) {
            client_loops.request_stop();
            client_loops.join();
            throw;
        }
        client_loops.request_stop();
        client_loops.join();
    }

    // Direct disconnect: the stop closes the connection at once with
    // CONNECTION_CLOSE(H3_NO_ERROR) while its request is still in flight,
    // without GOAWAY.
    {
        auto client = connect(port, identity);
        (void)client.start_request("GET", "/slow");
        // The stop begins while the request's handler runs.
        EXPECT_TRUE(client.wait_until([] {
            return slow_entered().load();
        }, client_timeout));
        std::thread stopper([&app] {
            app.request_stop();
        });
        EXPECT_TRUE(client.wait_until([&client] {
            return client.closed();
        }, client_timeout));
        stopper.join();
        EXPECT_TRUE(client.goaway_ids().empty());
        EXPECT_EQ(client.application_error(), std::optional(ruvia::http3_error_code::no_error));
        EXPECT_FALSE(client.transport_error().has_value());
    }
    run.join();
    backends.finish();

    // A connection that reaches max_requests_per_connection_ still ends
    // gracefully (RFC 9114 §5.2): its requests are answered, the shutdown
    // notice and the final GOAWAY follow, then CONNECTION_CLOSE(H3_NO_ERROR).
    app.set_workers({.worker_count_ = 4}).set_server_config({.max_requests_per_connection_ = 2});
    ruvia::test::app_run capped(app);
    EXPECT_TRUE(started.try_acquire_for(10s));
    {
        auto client = connect(port, identity);
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);
        const auto last = client.start_request("GET", "/hello");
        const auto response = client.finish_response(last);
        EXPECT_EQ(response.status_, 200);
        EXPECT_EQ(response.body_, "hello over http/3");
        EXPECT_TRUE(client.wait_until([&client] {
            return client.closed();
        }, client_timeout));
        const auto& goaways = client.goaway_ids();
        EXPECT_EQ(goaways.size(), std::size_t{2});
        if (goaways.size() == 2) {
            EXPECT_FALSE(goaways.front().has_value());
            EXPECT_TRUE(goaways.back().has_value() && *goaways.back() > last);
        }
        EXPECT_EQ(client.application_error(), std::optional(ruvia::http3_error_code::no_error));
        EXPECT_FALSE(client.transport_error().has_value());
    }
    {
        ruvia::blocking_pool capped_blocking;
        ruvia::worker_pool capped_loops({.loop_count_ = 2, .blocking_pool_ = &capped_blocking});
        capped_loops.start();
        try {
            std::vector<ruvia::root_task<void>> futures{};
            futures.reserve(2);
            for (std::size_t idx = 0; idx < 2; ++idx) {
                auto loop = capped_loops.loop(idx);
                futures.push_back(loop.submit(exercise_capped_goaway_worker(loop, port, identity.ca_file_)).take_value());
            }
            for (auto& f : futures) {
                std::move(f).take_value();
            }
        } catch (...) {
            capped_loops.request_stop();
            capped_loops.join();
            throw;
        }
        capped_loops.request_stop();
        capped_loops.join();
    }
    app.request_stop();
    capped.join();

    // Rapid Reset (CVE-2023-44487), bounded as for HTTP/2: request streams the
    // peer abandons may run 1000 ahead of the responses its connection
    // completed; past that the connection closes with H3_EXCESSIVE_LOAD.
    app.set_workers({.worker_count_ = 4}).set_server_config({.max_requests_per_connection_ = std::nullopt});
    ruvia::test::app_run resetting(app);
    EXPECT_TRUE(started.try_acquire_for(10s));
    {
        auto client = connect(port, identity);
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);
        const auto abandon = [&client] {
            const auto stream_id = client.start_streaming_request("POST", "/echo");
            client.reset_request(stream_id, ruvia::http3_error_code::request_cancelled);
        };
        for (int round = 0; round != 1001; ++round) {
            abandon();
        }
        // 1001 abandoned against one completed response is within the bound.
        EXPECT_EQ(client.request("GET", "/hello").status_, 200);
        for (int round = 0; round != 2 && !client.closed(); ++round) {
            abandon();
        }
        EXPECT_TRUE(client.wait_until([&client] {
            return client.closed();
        }, client_timeout));
        EXPECT_EQ(client.application_error(), std::optional(ruvia::http3_error_code::excessive_load));
    }
    app.request_stop();
    resetting.join();
}

TEST(Ruvia, http3_client_udp_tunnel_shutdown_and_reused_connection_retry) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    const auto loop = attachment.loop();
    shared_port_reservation reservation(io);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");

    std::size_t retry_attempts = 0;
    std::size_t reset_attempts = 0;
    std::size_t post_attempts = 0;
    ruvia::worker_signal udp_server_ready(loop.worker());

    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server server(
            loop,
            {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            const auto path = stream.request().path();
            if (stream.tunnel_requested()) {
                auto* tunnel = co_await stream.accept_tunnel();
                if (tunnel == nullptr) {
                    co_return;
                }
                auto udp = tunnel->udp();
                if (const auto first = co_await udp.read()) {
                    co_await udp.write(first->text());
                    udp_server_ready.notify();
                }
                while (const auto next = co_await udp.read()) {
                    co_await udp.write(next->text());
                }
                co_return;
            }
            if (path == "/hello") {
                stream.respond(stream.text("hello"));
                co_return;
            }
            if (path == "/retry-once") {
                if (++retry_attempts == 1) {
                    stream.abort_connection();
                    co_return;
                }
                stream.respond(stream.text("retried-ok"));
                co_return;
            }
            if (path == "/single-reset") {
                ++reset_attempts;
                stream.reset_stream();
                co_return;
            }
            if (path == "/no-retry") {
                ++post_attempts;
                stream.abort_connection();
                co_return;
            }
            stream.respond(stream.text("missing", {.status_ = ruvia::http_status::not_found}));
        }});
        server.append_listener({
            .address_ = "127.0.0.1",
            .https_ = reservation.port(),
            .http3_ = reservation.port(),
            .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}},
            .dispatch_ = ruvia::listener_dispatch::request_stream,
        });

        const std::string base_url = "https://localhost:" + std::to_string(reservation.port());
        const auto make_h3_cfg = [&] {
            ruvia::http_client_config cfg{.base_url_ = base_url};
            cfg.versions_ = ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true};
            cfg.connection_limits_.max_open_ = 1;
            cfg.connect_timeout_ = 5s;
            cfg.acquire_timeout_ = 5s;
            cfg.read_timeout_ = 5s;
            cfg.write_timeout_ = 5s;
            cfg.request_timeout_ = 10s;
            cfg.tls_.ca_file_ = identity.ca_file_;
            return cfg;
        };

        std::exception_ptr failure;
        try {
            co_await server.start();

            // Part A: HTTP/3 client UDP tunnel datagram read/write safety across and after client.shutdown().
            {
                ruvia::http_client udp_client(loop, make_h3_cfg());
                auto opened1 = unwrap_client(co_await udp_client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open());
                auto opened2 = unwrap_client(co_await udp_client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open());
                auto opened3 = unwrap_client(co_await udp_client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open());
                auto* tunnel1 = opened1.tunnel();
                auto* tunnel2 = opened2.tunnel();
                auto* tunnel3 = opened3.tunnel();
                EXPECT_NE(tunnel1, nullptr);
                EXPECT_NE(tunnel2, nullptr);
                EXPECT_NE(tunnel3, nullptr);
                if (tunnel1 != nullptr && tunnel2 != nullptr && tunnel3 != nullptr) {
                    auto udp1 = tunnel1->stream().udp();
                    auto udp2 = tunnel2->stream().udp();
                    auto udp3 = tunnel3->stream().udp();
                    co_await udp1.write("ping");
                    const auto echoed = co_await udp1.read();
                    EXPECT_TRUE(echoed.has_value() && echoed->text() == "ping");

                    // Create cold datagram tasks before shutdown so they enter
                    // read_datagram/write_datagram after shutdown sets pool_ == nullptr.
                    auto deferred_read = udp2.read();
                    auto deferred_write = udp3.write("after-shutdown");

                    std::optional<std::error_code> suspended_read_error;
                    ruvia::task_group readers(loop.worker());
                    const auto run_reader = [&]() -> ruvia::task<void> {
                        try {
                            (void)co_await udp1.read();
                        } catch (const ruvia::http_client_error& error) {
                            suspended_read_error = error.code();
                        }
                    };
                    readers.spawn(run_reader());
                    (void)co_await ruvia::sleep_for(loop.worker(), 15ms);
                    co_await udp_client.shutdown();
                    co_await readers.join();
                    EXPECT_TRUE(suspended_read_error == std::make_error_code(std::errc::operation_canceled) || suspended_read_error == ruvia::make_error_code(ruvia::http_client_errc::closing));

                    // Awaiting deferred datagram tasks after shutdown (pool_ == nullptr) must fail cleanly, never SIGSEGV.
                    bool post_read_failed = false;
                    try {
                        (void)co_await std::move(deferred_read);
                    } catch (const std::logic_error&) {
                        post_read_failed = true;
                    } catch (const ruvia::http_client_error& error) {
                        post_read_failed = error.code() == std::make_error_code(std::errc::operation_canceled) || error.code() == ruvia::make_error_code(ruvia::http_client_errc::closing);
                    }
                    EXPECT_TRUE(post_read_failed);

                    bool post_write_failed = false;
                    try {
                        co_await std::move(deferred_write);
                    } catch (const std::logic_error&) {
                        post_write_failed = true;
                    } catch (const ruvia::http_client_error& error) {
                        post_write_failed = error.code() == ruvia::make_error_code(ruvia::http_client_errc::closing);
                    }
                    EXPECT_TRUE(post_write_failed);
                } else {
                    co_await udp_client.shutdown();
                }
            }

            // Part B: HTTP/3 reused-connection retry on connection abort, without retrying single-stream reset or POST.
            {
                ruvia::http_client retry_client(loop, make_h3_cfg());
                std::exception_ptr retry_failure;
                try {
                    auto warm = unwrap_client(co_await retry_client.executor().get("/hello").send());
                    EXPECT_EQ(warm.status(), ruvia::http_status::ok);
                    const auto first_conn_id = warm.connection_info().id_;
                    EXPECT_FALSE(warm.connection_info().reused_);
                    const auto warm_body = unwrap_client(co_await warm.bytes());
                    EXPECT_EQ(warm_body.text(), "hello");

                    auto retried = unwrap_client(co_await retry_client.executor().get("/retry-once").send());
                    EXPECT_EQ(retried.status(), ruvia::http_status::ok);
                    EXPECT_EQ(retry_attempts, 2U);
                    const auto second_conn_id = retried.connection_info().id_;
                    EXPECT_NE(second_conn_id, first_conn_id);
                    EXPECT_FALSE(retried.connection_info().reused_);
                    const auto retried_body = unwrap_client(co_await retried.bytes());
                    EXPECT_EQ(retried_body.text(), "retried-ok");

                    // Single-stream reset on a healthy QUIC connection must not retry or close the connection.
                    const auto reset_resp = co_await retry_client.executor().get("/single-reset").send();
                    EXPECT_FALSE(reset_resp.has_value());
                    EXPECT_EQ(reset_attempts, 1U);

                    auto still_same = unwrap_client(co_await retry_client.executor().get("/hello").send());
                    EXPECT_EQ(still_same.status(), ruvia::http_status::ok);
                    EXPECT_EQ(still_same.connection_info().id_, second_conn_id);
                    EXPECT_TRUE(still_same.connection_info().reused_);
                    const auto same_body = unwrap_client(co_await still_same.bytes());
                    EXPECT_EQ(same_body.text(), "hello");

                    // Non-idempotent POST must not retry on connection abort.
                    const auto post_resp = co_await retry_client.executor().post("/no-retry").body("payload").send();
                    EXPECT_FALSE(post_resp.has_value());
                    EXPECT_EQ(post_attempts, 1U);
                } catch (...) {
                    retry_failure = std::current_exception();
                }
                co_await retry_client.shutdown();
                if (retry_failure) {
                    std::rethrow_exception(retry_failure);
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

}  // namespace http3_serving_test
