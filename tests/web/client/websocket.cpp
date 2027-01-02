#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>

#include "http_client_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_client.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/worker_ref.h"
#include "worker_task_fixture.h"

namespace websocket_client_tests {
using namespace ruvia::http_client_test;
using namespace ruvia::http_client_test::http_client_pool_test;
using namespace std::chrono_literals;

[[nodiscard]] std::string make_server_handshake_response(std::string_view request, ruvia::websocket_server_handshake_options options = {}) {
    ruvia::http1_server_request_parser parsed;
    if (!parsed.parse(request).holds<ruvia::decode_complete>()) {
        throw std::runtime_error("invalid WebSocket handshake request");
    }
    const auto handshake = ruvia::prepare_http1_websocket_handshake(parsed.request(), options);
    std::string response;
    handshake.for_each_response_part([&response](std::string_view part) {
        response.append(part);
    });
    return response;
}

struct client_frame final {
    unsigned char opcode_{};
    bool fin_{};
    std::uint64_t payload_bytes_{};
    std::string payload_{};
};

asio::awaitable<client_frame> read_client_frame(asio::ip::tcp::socket& socket, bool discard_payload = false) {
    std::array<unsigned char, 2> hdr{};
    co_await asio::async_read(socket, asio::buffer(hdr), asio::use_awaitable);
    if ((hdr[1] & 0x80) == 0) {
        throw std::runtime_error("expected masked client frames");
    }
    std::uint64_t len = hdr[1] & 0x7f;
    if (len >= 126) {
        std::array<unsigned char, 8> ext{};
        const std::size_t n = len == 126 ? 2 : 8;
        co_await asio::async_read(socket, asio::buffer(ext.data(), n), asio::use_awaitable);
        len = 0;
        for (std::size_t i = 0; i < n; ++i) {
            len = (len << 8) | ext[i];
        }
    }
    std::array<unsigned char, 4> mask{};
    co_await asio::async_read(socket, asio::buffer(mask), asio::use_awaitable);
    std::string payload;
    if (discard_payload) {
        std::vector<char> sink(64 * 1024);
        for (auto rem = len; rem != 0;) {
            const auto chunk = static_cast<std::size_t>((std::min<std::uint64_t>)(rem, sink.size()));
            co_await asio::async_read(socket, asio::buffer(sink.data(), chunk), asio::use_awaitable);
            rem -= chunk;
        }
    } else {
        payload.resize(static_cast<std::size_t>(len), '\0');
        if (!payload.empty()) {
            co_await asio::async_read(socket, asio::buffer(payload), asio::use_awaitable);
            for (std::size_t i = 0; i < payload.size(); ++i) {
                payload[i] = static_cast<char>(payload[i] ^ static_cast<char>(mask[i % 4]));
            }
        }
    }
    co_return client_frame{static_cast<unsigned char>(hdr[0] & 0x0f), (hdr[0] & 0x80) != 0, len, std::move(payload)};
}

asio::awaitable<void> answer_client_close(asio::ip::tcp::socket& socket) {
    constexpr std::array<unsigned char, 4> close{0x88, 2, 3, 0xe8};
    co_await asio::async_write(socket, asio::buffer(close), asio::use_awaitable);
    socket.shutdown(asio::ip::tcp::socket::shutdown_send);
}

// Drives an external-thread worker_attachment until the peer signals ready, then requests stop.
template <typename peer_coro_fn, typename client_fn_type>
bool run_stop_on_signal(peer_coro_fn&& start_peer, client_fn_type&& client_fn, std::chrono::seconds wait_budget = 5s) {
    asio::io_context io;
    ruvia::worker_attachment attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::promise<void> signal;
    auto ready_future = signal.get_future();
    std::exception_ptr peer_failure;
    asio::co_spawn(io, start_peer(peer, signal), [&peer_failure](std::exception_ptr e) {
        peer_failure = e;
    });
    const auto url = make_url(peer.local_endpoint().port());
    auto root = attachment.worker().submit(with_http_client(attachment.worker(), {.base_url_ = url}, std::forward<client_fn_type>(client_fn))).take_value();
    std::thread driver([&] {
        attachment.run();
    });
    const bool ready = ready_future.wait_for(wait_budget) == std::future_status::ready;
    attachment.request_stop();
    driver.join();
    std::move(root).take_value();
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
    return ready;
}

void check_peer_exchange(bool reply_close, bool truncated_frame = false) {
    bool saw_close = false;
    bool succeeded = false;
    bool eof_error = false;
    ruvia::websocket_termination termination{};
    std::uint64_t bytes_received = 0;
    std::uint64_t bytes_sent = 0;
    run_scripted(
        [&, reply_close, truncated_frame](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        std::string response = make_server_handshake_response(co_await read_http_head(socket));
        response.append(truncated_frame ? std::string_view("\x81\x05hi", 4) : std::string_view("\x82\x05hello", 7));
        co_await write_bytes(socket, response);
        if (truncated_frame) {
            socket.shutdown(asio::ip::tcp::socket::shutdown_send);
            co_return;
        }
        saw_close = (co_await read_client_frame(socket)).opcode_ == 0x8;
        if (reply_close) {
            co_await answer_client_close(socket);
        } else {
            socket.shutdown(asio::ip::tcp::socket::shutdown_send);
        }
    },
        [](ruvia::http_client_config&) {},
        [&, reply_close, truncated_frame](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto ws = unwrap_client(co_await client.executor().websocket("/").connect());
        const auto greeting = co_await ws.read();
        if (!greeting) {
            if (greeting.error() == ruvia::make_error_code(ruvia::http_client_errc::websocket_eof_before_close)) {
                eof_error = true;
            } else {
                throw std::system_error(greeting.error());
            }
        } else {
            EXPECT_FALSE(truncated_frame);
            if (!truncated_frame) {
                EXPECT_TRUE(*greeting && (*greeting)->text() == "hello");
                if (reply_close) {
                    ruvia::task_group closing(worker);
                    closing.spawn([](auto op) -> ruvia::task<void> {
                        check_client(co_await std::move(op));
                    }(ws.close({})));
                    EXPECT_TRUE(co_await throws_on_await<std::logic_error>(ws.read()));
                    EXPECT_TRUE(co_await throws_on_await<std::logic_error>(ws.text("overlap")));
                    EXPECT_TRUE(co_await throws_on_await<std::logic_error>(ws.close({})));
                    co_await closing.join();
                    succeeded = true;
                } else {
                    const auto closed = co_await ws.close({});
                    if (!closed) {
                        if (closed.error() == ruvia::make_error_code(ruvia::http_client_errc::websocket_eof_before_close)) {
                            eof_error = true;
                        } else {
                            throw std::system_error(closed.error());
                        }
                    } else {
                        succeeded = true;
                    }
                }
            }
        }
        termination = ws.termination();
        bytes_received = ws.bytes_received();
        bytes_sent = ws.bytes_sent();
    });
    if (truncated_frame) {
        EXPECT_TRUE(eof_error && termination == ruvia::websocket_termination::eof && bytes_received == 0U);
    } else {
        EXPECT_TRUE(saw_close && succeeded == reply_close && eof_error == !reply_close);
        EXPECT_EQ(termination, reply_close ? ruvia::websocket_termination::local_close : ruvia::websocket_termination::eof);
        EXPECT_TRUE(bytes_received == (reply_close ? 11U : 7U) && bytes_sent == 8U);
    }
}

// RFC 6455 §7.1.1: after the close handshake the server closes TCP first.
void check_server_closes_first(bool client_initiates, bool server_closes) {
    bool server_closed = false;
    bool client_eof = false;
    bool completed = false;
    bool completed_after_server_close = false;
    run_scripted(
        [&, client_initiates, server_closes](asio::io_context& io, scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        std::string response = make_server_handshake_response(co_await read_http_head(socket));
        constexpr std::string_view close_frame(
            "\x88\x05\x03\xe8"
            "bye",
            7);
        if (!client_initiates) {
            response.append(close_frame);
        }
        co_await write_bytes(socket, response);
        (void)co_await read_client_frame(socket);
        std::string after_close = client_initiates ? std::string(close_frame) : std::string();
        after_close.append("\x81\x01x", 3);
        co_await write_bytes(socket, after_close);
        asio::steady_timer delay(io, 50ms);
        co_await delay.async_wait(asio::use_awaitable);
        if (server_closes) {
            server_closed = true;
            std::error_code ignored;
            socket.shutdown(asio::ip::tcp::socket::shutdown_send, ignored);
        }
        (void)co_await drain_until_error(socket);
        client_eof = true;
    },
        [](ruvia::http_client_config&) {},
        [&, client_initiates, server_closes](ruvia::http_client& client) -> ruvia::task<void> {
        auto ws = unwrap_client(co_await client.executor().websocket("/").lifecycle({.close_handshake_timeout_ = server_closes ? 10000ms : 100ms}).connect());
        EXPECT_TRUE(ws.connected() && ws.subprotocol().empty());
        if (client_initiates) {
            check_client(co_await ws.close({}));
        } else {
            EXPECT_FALSE(unwrap_client(co_await ws.read()).has_value());
        }
        EXPECT_TRUE(!ws.connected() && ws.peer_close_code() == std::optional<ruvia::websocket_close_code>(ruvia::websocket_close_status::normal_closure) && ws.peer_close_reason() == "bye");
        EXPECT_EQ(ws.termination(), client_initiates ? ruvia::websocket_termination::local_close : ruvia::websocket_termination::peer_close);
        completed = true;
        completed_after_server_close = server_closed;
    });
    EXPECT_TRUE(completed && client_eof && completed_after_server_close == server_closes);
}

TEST(Ruvia, websocket_client_negotiates_deflate_and_enforces_single_lane_concurrency) {
    bool offered = false;
    bool compressed = false;
    bool uncompressed = false;
    const std::string payload(4096, 'a');
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        const auto request = co_await read_http_head(socket);
        offered = request.find("permessage-deflate") != std::string::npos;
        const auto response = make_server_handshake_response(request);
        const auto ext = response.find("permessage-deflate");
        EXPECT_TRUE(ext != std::string::npos && response.find("permessage-deflate", ext + 1) == std::string::npos);
        co_await write_bytes(socket, response);
        ruvia::http_io_buffer input;
        ruvia::websocket_protocol protocol(input, {.compression_ = {.enabled_ = true}});
        std::array<char, 8192> buf{};
        for (unsigned messages = 0; messages != 4;) {
            const auto count = co_await socket.async_read_some(asio::buffer(buf), asio::use_awaitable);
            if (messages == 0) {
                compressed = (static_cast<unsigned char>(buf[0]) & 0x40) != 0;
            } else if (messages == 1) {
                uncompressed = (static_cast<unsigned char>(buf[0]) & 0x40) == 0;
            }
            input.append(std::string_view(buf.data(), count));
            while (auto event = protocol.next_event()) {
                if (const auto* msg = event->message()) {
                    EXPECT_EQ(msg->text(), payload);
                    ++messages;
                    EXPECT_EQ(protocol.submit_frame(ruvia::websocket_opcode::text, msg->text()), ruvia::websocket_frame_submit_status::accepted);
                    const auto out = protocol.output_plan();
                    co_await write_bytes(socket, out.frame_text());
                    (void)protocol.consume_output(out.frame_text().size());
                }
            }
        }
    },
        [](ruvia::http_client_config&) {},
        [&payload](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        (void)client.executor().websocket("/").deflate({.compression_ = {.enabled_ = true}}).connect();
        auto ws = unwrap_client(co_await client.executor().websocket("/").deflate({.compression_ = {.enabled_ = true}}).connect());
        // Cold operations dropped unawaited must not claim lanes.
        (void)ws.text("discarded");
        (void)ws.binary(std::as_bytes(std::span(std::string_view("discarded"))));
        (void)ws.read();
        (void)ws.close();
        (void)ws.ping("discarded");
        (void)ws.pong();
        (void)ws.send_borrowed(ruvia::websocket_message::borrow(ruvia::websocket_opcode::text, "discarded"));

        std::string mutable_payload(payload);
        auto first = ws.text(mutable_payload);
        auto second = ws.text(std::string(payload), {.compress_ = false});
        mutable_payload.assign("changed before starting");
        auto first_read = ws.read();
        auto second_read = ws.read();
        std::string first_payload;
        {
            ruvia::task_group writing(worker);
            writing.spawn([](auto op) -> ruvia::task<void> {
                check_client(co_await std::move(op));
            }(std::move(first)));
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(ws.text("overlap")));
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(ws.close({})));
            ruvia::task_group reading(worker);
            reading.spawn([](auto op, std::string& out) -> ruvia::task<void> {
                const auto msg = unwrap_client(co_await std::move(op));
                if (msg) {
                    out.assign(msg->text());
                }
            }(std::move(first_read), first_payload));
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(ws.read()));
            EXPECT_TRUE(co_await throws_on_await<std::logic_error>(ws.close({})));
            co_await writing.join();
            co_await reading.join();
        }
        EXPECT_EQ(first_payload, payload);
        check_client(co_await std::move(second));
        const auto second_msg = unwrap_client(co_await std::move(second_read));
        EXPECT_TRUE(second_msg && second_msg->text() == payload);
        for (const bool borrowed : {true, false}) {
            const std::string src(payload);
            auto op = borrowed
                ? ws.send_borrowed(ruvia::websocket_message::borrow(ruvia::websocket_opcode::text, src))
                : ws.binary(std::as_bytes(std::span(std::string_view(src))));
            check_client(co_await std::move(op));
            const auto msg = unwrap_client(co_await ws.read());
            EXPECT_TRUE(msg && msg->text() == payload && ws.connected());
        }
        client.request_stop();
    });
    EXPECT_TRUE(offered && compressed && uncompressed);
}

TEST(Ruvia, websocket_client_handshake_large_head_subprotocols_user_agent_and_rejection) {
    // 1. Large head (>16 KiB), authority override, 103 Early Hints, and owned path/options.
    const std::string large_value(20 * 1024, 'v');
    bool received_large = false;
    bool received_route = false;
    bool received_informational = false;
    bool connected = false;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        const auto request = co_await read_http_head(socket);
        ruvia::http1_server_request_parser parsed;
        const auto ok = parsed.parse(request).holds<ruvia::decode_complete>();
        received_large = ok && parsed.request().header("x-large") == large_value;
        received_route = ok && parsed.request().header("host") == "socket.aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.test" && parsed.request().target() == "/owned/handshake";
        co_await write_bytes(socket, "HTTP/1.1 103 Early Hints\r\nX-Hint: owned\r\n\r\n" + make_server_handshake_response(request));
        (void)co_await drain_until_error(socket);
    },
        [](ruvia::http_client_config&) {},
        [&](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        const ruvia::http_header_view large_headers[]{{"X-Large", large_value}};
        auto pending = [&] {
            std::string path("/owned/handshake");
            ruvia::http_client_request_options opts{
                .timeouts_ = {.connect_ = 2s, .read_ = 2s},
                .informational_ = [&](ruvia::http_status_code status, const ruvia::http_header_block& fields, ruvia::stop_token) -> ruvia::task<void> {
                received_informational = status == ruvia::http_status::early_hints && fields.size() == 1 && fields.front().value() == "owned";
                co_return;
            },
                .authority_ = std::string("socket.aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.test"),
                .dial_host_ = std::string("127.0.0.1"),
                .dial_port_ = origin.port(),
            };
            return client.executor().websocket(path).headers(large_headers).configure(std::move(opts)).connect();
        }();
        connected = unwrap_client(co_await std::move(pending)).connected();
    });
    EXPECT_TRUE(received_large && received_route && received_informational && connected);

    // 2. Subprotocol offer order and optional selection.
    constexpr std::array<std::string_view, 2> offered{"mqtt", "Redfish"};
    constexpr std::array<std::string_view, 3> preferred{"redfish", "Redfish", "mqtt"};
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        const std::span<const std::string_view> supported(preferred);
        for (const auto protocols : {supported, supported.first(1)}) {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            const auto request = co_await read_http_head(socket);
            ruvia::http1_server_request_parser parsed;
            if (!parsed.parse(request).holds<ruvia::decode_complete>()) {
                throw std::runtime_error("invalid WebSocket handshake request");
            }
            std::size_t idx = 0;
            for (const auto& field : parsed.request().headers()) {
                if (ruvia::http_ascii_equals_ignore_case(field.name(), "sec-websocket-protocol")) {
                    EXPECT_EQ(ruvia::http_visit_token_list(field.value(), ruvia::http_field_list_role::sender, [&](std::string_view p) {
                        return idx < offered.size() && p == offered[idx++];
                    }),
                        ruvia::http_field_list_parse_status::ok);
                }
            }
            EXPECT_EQ(idx, offered.size());
            co_await write_bytes(socket, make_server_handshake_response(request, {.supported_subprotocols_ = protocols}));
        }
    },
        [](ruvia::http_client_config&) {},
        [&](ruvia::http_client& client) -> ruvia::task<void> {
        for (const auto expected : {offered.back(), std::string_view{}}) {
            auto ws = unwrap_client(co_await client.executor().websocket("/").subprotocol(offered[0]).subprotocol(offered[1]).configure({.timeouts_ = {.connect_ = 2s, .read_ = 2s}}).connect());
            EXPECT_TRUE(ws.connected() && ws.subprotocol() == expected);
        }
    });

    // 3. Default User-Agent override & suppression.
    struct ua_case final {
        std::span<const ruvia::http_header_view> headers_{};
        std::optional<std::string_view> user_agent_{};
        std::string_view expected_{};
    };
    const ruvia::http_header_view custom[]{{"User-Agent", "custom/1"}};
    for (const auto& tc : std::array{ua_case{.expected_ = "Ruvia"}, ua_case{.user_agent_ = "configured/2", .expected_ = "configured/2"}, ua_case{.headers_ = custom, .user_agent_ = "configured/2", .expected_ = "custom/1"}, ua_case{.user_agent_ = "", .expected_ = {}}}) {
        std::string request;
        run_scripted(
            [&request](scripted_origin& origin) -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            request = co_await read_http_head(socket);
            co_await write_bytes(socket, make_server_handshake_response(request));
            (void)co_await drain_until_error(socket);
        },
            [&tc](ruvia::http_client_config& cfg) {
            if (tc.user_agent_) {
                cfg.user_agent_ = *tc.user_agent_;
            }
        },
            [&tc](ruvia::http_client& client) -> ruvia::task<void> {
            (void)unwrap_client(co_await client.executor().websocket("/").headers(tc.headers_).connect());
        });
        ruvia::http1_server_request_parser parsed;
        EXPECT_TRUE(parsed.parse(request).holds<ruvia::decode_complete>());
        std::size_t count = 0;
        for (const auto& f : parsed.request().headers()) {
            if (ruvia::http_ascii_equals_ignore_case(f.name(), "user-agent")) {
                ++count;
                EXPECT_EQ(f.value(), tc.expected_);
            }
        }
        EXPECT_EQ(count, tc.expected_.empty() ? 0U : 1U);
    }

    // 4. Upstream HTTP rejection records status.
    run_with_head_peer({"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"}, [](ruvia::http_client& client) -> ruvia::task<void> {
        const auto res = co_await client.executor().websocket("/").connect();
        EXPECT_FALSE(res.has_value());
        if (!res) {
            EXPECT_TRUE(res.error().code() == ruvia::make_error_code(ruvia::http_client_errc::handshake_rejected) && res.error().status() == ruvia::http_status::unauthorized);
        }
    });
}

ruvia::task<void> expect_stopped_read(ruvia::websocket& ws) {
    auto result = co_await ws.read();
    if (!result && (result.error() == std::errc::operation_canceled || result.error() == ruvia::make_error_code(ruvia::http_client_errc::closing))) {
        co_return;
    }
    EXPECT_FALSE(unwrap_client(std::move(result)));
}

TEST(Ruvia, websocket_client_event_loop_stop_joins_connect_heartbeat_and_blocked_write) {
    // 1. Pending connect cancelled on stop.
    bool connect_failed = false;
    EXPECT_TRUE(run_stop_on_signal(
        [](asio::ip::tcp::acceptor& p, std::promise<void>& sig) -> asio::awaitable<void> {
        auto socket = co_await p.async_accept(asio::use_awaitable);
        (void)co_await read_http_head(socket);
        sig.set_value();
        (void)co_await drain_until_error(socket);
    },
        [&connect_failed](ruvia::http_client& client) -> ruvia::task<void> {
        connect_failed = (co_await client_error_code(client.executor().websocket("/").connect())).has_value();
    }));
    EXPECT_TRUE(connect_failed);

    // 2. Connected heartbeat + pending read joined on stop.
    bool observed_close = false;
    bool connected = false;
    EXPECT_TRUE(run_stop_on_signal(
        [&observed_close](asio::ip::tcp::acceptor& p, std::promise<void>& sig) -> asio::awaitable<void> {
        return [](asio::ip::tcp::acceptor& acc, std::promise<void>& ready, bool& closed) -> asio::awaitable<void> {
            auto socket = co_await acc.async_accept(asio::use_awaitable);
            co_await write_bytes(socket, make_server_handshake_response(co_await read_http_head(socket)));
            const auto frame = co_await read_client_frame(socket);
            if (frame.opcode_ != 0x9 || frame.payload_bytes_ > 125) {
                throw std::runtime_error("expected a masked client heartbeat ping");
            }
            ready.set_value();
            closed = static_cast<bool>(co_await drain_until_error(socket));
        }(p, sig, observed_close);
    },
        [&connected](ruvia::http_client& client) -> ruvia::task<void> {
        auto ws = unwrap_client(co_await client.executor().websocket("/").lifecycle({.heartbeat_ = {.ping_interval_ = 20ms, .pong_timeout_ = 5s}}).connect());
        connected = ws.connected();
        co_await expect_stopped_read(ws);
    }));
    EXPECT_TRUE(connected && observed_close);

    // 3. Heartbeat pings resume after a blocked 16 MiB write completes.
    constexpr std::size_t payload_size = std::size_t{16} * 1024 * 1024;
    std::uint64_t message_bytes = 0;
    bool message_complete = false;
    bool wrote = false;
    EXPECT_TRUE(run_stop_on_signal(
        [&message_bytes, &message_complete](asio::ip::tcp::acceptor& p, std::promise<void>& sig) -> asio::awaitable<void> {
        return [](asio::ip::tcp::acceptor& acc, std::promise<void>& ready, std::uint64_t& bytes, bool& complete) -> asio::awaitable<void> {
            auto socket = co_await acc.async_accept(asio::use_awaitable);
            co_await write_bytes(socket, make_server_handshake_response(co_await read_http_head(socket)));
            asio::steady_timer pause(socket.get_executor(), 200ms);
            co_await pause.async_wait(asio::use_awaitable);
            for (;;) {
                const auto frame = co_await read_client_frame(socket, true);
                if (frame.opcode_ == 0x9) {
                    break;
                }
                if (frame.opcode_ != 0x2 && frame.opcode_ != 0x0) {
                    throw std::runtime_error("unexpected client frame before heartbeat ping");
                }
                bytes += frame.payload_bytes_;
                complete = frame.fin_;
            }
            ready.set_value();
            (void)co_await drain_until_error(socket);
        }(p, sig, message_bytes, message_complete);
    },
        [&wrote](ruvia::http_client& client) -> ruvia::task<void> {
        auto ws = unwrap_client(co_await client.executor().websocket("/").max_message_bytes(payload_size).lifecycle({.heartbeat_ = {.ping_interval_ = 20ms, .pong_timeout_ = 5s}}).connect());
        const std::string payload(payload_size, 'x');
        check_client(co_await ws.binary(std::as_bytes(std::span(std::string_view(payload)))));
        wrote = true;
        co_await expect_stopped_read(ws);
    },
        10s));
    EXPECT_TRUE(wrote && message_complete && message_bytes == std::uint64_t{payload_size});
}

TEST(Ruvia, websocket_client_heartbeat_aborts_a_write_stalled_by_a_non_reading_peer) {
    constexpr std::size_t payload_size = std::size_t{16} * 1024 * 1024;
    std::optional<std::error_code> write_error;
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        co_await write_bytes(socket, make_server_handshake_response(co_await read_http_head(socket)));
        co_await origin.wait_for_release();
    },
        [](ruvia::http_client_config& cfg) {
        cfg.write_timeout_ = std::nullopt;
        cfg.request_timeout_ = std::nullopt;
    },
        [&write_error](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        release_on_exit unblock{origin};
        auto ws = unwrap_client(co_await client.executor().websocket("/").max_message_bytes(payload_size).lifecycle({.heartbeat_ = {.ping_interval_ = 50ms, .pong_timeout_ = 100ms}}).connect());
        const std::string payload(payload_size, 'x');
        write_error = co_await system_error_code(ws.binary(std::as_bytes(std::span(std::string_view(payload)))));
        origin.release();
    });
    EXPECT_EQ(write_error, std::make_error_code(std::errc::timed_out));
}

TEST(Ruvia, websocket_client_close_handshake_and_incomplete_frame_eof) {
    check_peer_exchange(false);
    check_peer_exchange(true);
    check_peer_exchange(false, true);
    for (const bool client_initiates : {false, true}) {
        check_server_closes_first(client_initiates, true);
        check_server_closes_first(client_initiates, false);
    }
}

TEST(Ruvia, websocket_client_abort_interrupts_pending_close_handshake) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        const auto request = co_await read_http_head(socket);
        co_await write_bytes(socket, make_server_handshake_response(request));
        EXPECT_EQ((co_await read_client_frame(socket)).opcode_, 0x8);
        origin.advance();
        const auto error = co_await drain_until_error(socket);
        EXPECT_TRUE(error == asio::error::eof || error == asio::error::connection_reset) << error.message();
    },
        [](ruvia::http_client_config&) {},
        [](ruvia::http_client& client, scripted_origin& origin, ruvia::task_group& requests) -> ruvia::task<void> {
        auto ws = unwrap_client(co_await client.executor().websocket("/").connect());
        requests.spawn([](auto closing) -> ruvia::task<void> {
            const auto result = co_await std::move(closing);
            EXPECT_TRUE(!result && result.error() == std::errc::operation_canceled);
        }(ws.close()));
        co_await origin.reach(1);
        ws.abort();
        EXPECT_EQ(ws.termination(), ruvia::websocket_termination::aborted);
    });
}

TEST(Ruvia, websocket_client_reads_large_frame_and_rejects_untrusted_tls_peer) {
    // 1. Frame above default message limit.
    std::string payload(ruvia::default_max_websocket_message_bytes + 1, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>('a' + i % 26);
    }
    bool saw_close = false;
    bool matched = false;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        std::string response = make_server_handshake_response(co_await read_http_head(socket));
        response.append("\x82\x7f", 2);
        const auto length = static_cast<std::uint64_t>(payload.size());
        for (int shift = 56; shift >= 0; shift -= 8) {
            response.push_back(static_cast<char>((length >> shift) & 0xffU));
        }
        response.append(payload);
        co_await write_bytes(socket, response);
        saw_close = (co_await read_client_frame(socket)).opcode_ == 0x8;
        co_await answer_client_close(socket);
    },
        [](ruvia::http_client_config& cfg) {
        cfg.read_timeout_ = 10s;
    },
        [&](ruvia::http_client& client) -> ruvia::task<void> {
        auto ws = unwrap_client(co_await client.executor().websocket("/").max_message_bytes(payload.size()).connect());
        const auto msg = unwrap_client(co_await ws.read());
        matched = msg && msg->text() == payload;
        check_client(co_await ws.close({}));
    });
    EXPECT_TRUE(matched && saw_close);

    // 2. Untrusted TLS peer rejected with tls_failed.
    ruvia::test::tls_identity identity("localhost");
    bool handshake_rejected = false;
    run_scripted(
        [&](scripted_origin& origin) -> asio::awaitable<void> {
        asio::ssl::stream<asio::ip::tcp::socket> stream(co_await origin.acceptor().async_accept(asio::use_awaitable), identity.context_);
        auto watched = origin.watch_scoped(stream.lowest_layer());
        std::error_code error;
        co_await stream.async_handshake(asio::ssl::stream_base::server, asio::redirect_error(asio::use_awaitable, error));
        handshake_rejected = static_cast<bool>(error);
    },
        [](ruvia::http_client_config& cfg, const scripted_origin& origin, std::string& url) {
        url = origin.url(true);
        cfg.base_url_ = url;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        EXPECT_EQ(co_await client_error_code(client.executor().websocket("/").connect()), ruvia::make_error_code(ruvia::http_client_errc::tls_failed));
    });
    EXPECT_TRUE(handshake_rejected);
}

TEST(Ruvia, websocket_client_serializes_openings_by_resolved_endpoint_across_aliases) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto first = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watch_first = origin.watch_scoped(first.lowest_layer());
        const auto offer = co_await read_http_head(first);
        origin.advance();
        // The cancelled and timed-out attempts must not even dial. The next
        // socket must be the ordinary request, before we answer the upgrade.
        {
            auto plain = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watch = origin.watch_scoped(plain.lowest_layer());
            EXPECT_TRUE((co_await read_http_head(plain)).starts_with("GET /ordinary "));
            co_await write_bytes(plain, http_ok("ok", true));
        }
        co_await origin.wait_for_release();
        co_await write_bytes(first, make_server_handshake_response(offer));
        {
            auto rejected = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watch = origin.watch_scoped(rejected.lowest_layer());
            EXPECT_TRUE((co_await read_http_head(rejected)).starts_with("GET /rejected "));
            co_await write_bytes(rejected, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
        origin.advance();
        auto last = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watch_last = origin.watch_scoped(last.lowest_layer());
        const auto request = co_await read_http_head(last);
        EXPECT_TRUE(request.starts_with("GET /last "));
        // An OPEN connection no longer holds the endpoint.
        co_await write_bytes(first, "\x81\x02ok");
        EXPECT_EQ((co_await read_client_frame(first)).opcode_, 0x8);
        co_await answer_client_close(first);
        co_await write_bytes(last, make_server_handshake_response(request));
        EXPECT_EQ((co_await read_client_frame(last)).opcode_, 0x8);
        co_await answer_client_close(last);
    },
        [](ruvia::http_client_config& config) {
        config.versions_.http2_ = false;
    },
        [](ruvia::http_client& client, scripted_origin& origin, ruvia::task_group& requests, asio::io_context& io, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        requests.spawn([](ruvia::http_executor executor) -> ruvia::task<void> {
            auto ws = unwrap_client(co_await executor.websocket("/first").connect());
            const auto message = unwrap_client(co_await ws.read({.timeout_ = 3s}));
            EXPECT_TRUE(message && message->text() == "ok");
            check_client(co_await ws.close());
        }(client.executor()));
        co_await origin.reach(1);
        co_await client.upsert({.alias_ = "mirror", .base_url_ = "http://mirror.test", .dial_host_ = "127.0.0.1", .request_timeout_ = 3s, .versions_ = {.http2_ = false}});
        const auto mirror = client.executor("mirror");
        mirror.update_dns({ruvia::ip_endpoint(ruvia::ip_address("::ffff:127.0.0.1"), origin.port())});
        ruvia::stop_source cancel;
        requests.spawn([](ruvia::http_executor executor) -> ruvia::task<void> {
            const auto cancelled = co_await executor.websocket("/cancel").connect();
            EXPECT_TRUE(!cancelled && cancelled.error().code() == std::errc::operation_canceled && !cancelled.error().request_written());
        }(mirror.with_options({.stop_token_ = cancel.token()})));
        co_await yield_turns(io);
        EXPECT_EQ(mirror.stats().in_flight_requests_, 1U);
        cancel.request_stop();

        scripted_head_peer other(io, worker, {"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n"});
        // Only the second candidate overlaps, via an IPv4-mapped address.
        mirror.update_dns({ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), other.port()), ruvia::ip_endpoint(ruvia::ip_address("::ffff:127.0.0.1"), origin.port())});
        const auto timeout = co_await mirror.websocket("/timeout").configure({.timeouts_ = {.connect_ = 30ms}}).connect();
        EXPECT_TRUE(!timeout && timeout.error().code() == std::errc::timed_out && !timeout.error().request_written());
        other.start();
        const auto separate = co_await client_error_code(client.executor().websocket("/separate").configure({.dial_port_ = other.port()}).connect());
        co_await other.wait();
        EXPECT_EQ(separate, ruvia::make_error_code(ruvia::http_client_errc::handshake_rejected));
        auto plain = unwrap_client(co_await client.executor().get("/ordinary").send());
        EXPECT_EQ(response_text(unwrap_client(co_await plain.bytes())), "ok");

        mirror.update_dns({ruvia::ip_endpoint(ruvia::ip_address("127.0.0.1"), origin.port())});
        requests.spawn([](ruvia::http_executor executor) -> ruvia::task<void> {
            EXPECT_EQ(co_await client_error_code(executor.websocket("/rejected").connect()), ruvia::make_error_code(ruvia::http_client_errc::handshake_rejected));
        }(mirror));
        co_await yield_turns(io);
        origin.release();
        co_await origin.reach(2);
        auto last = unwrap_client(co_await client.executor().websocket("/last").connect());
        check_client(co_await last.close());
    });
}

TEST(Ruvia, websocket_client_opening_limits_do_not_bound_messages_or_disable_http_read_timeout) {
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            co_await write_bytes(socket, make_server_handshake_response(co_await read_http_head(socket)));
            unsigned pings = 0;
            for (;;) {
                const auto frame = co_await read_client_frame(socket);
                if (frame.opcode_ == 0x8) {
                    co_await answer_client_close(socket);
                    break;
                }
                EXPECT_EQ(frame.opcode_, 0x9);
                std::string pong({static_cast<char>(0x8a), static_cast<char>(frame.payload_.size())});
                pong.append(frame.payload_);
                if (++pings == 8) {
                    pong.append("\x81\x05ready", 7);
                }
                co_await write_bytes(socket, pong);
            }
        }
        // Withhold two opening responses (opening deadline, then read
        // inactivity) and the following ordinary HTTP head.
        for (int i = 0; i < 3; ++i) {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            (void)co_await read_http_head(socket);
            (void)co_await drain_until_error(socket);
        }
    },
        [](ruvia::http_client_config& cfg) {
        cfg.read_timeout_ = 80ms;
    },
        [](ruvia::http_client& client) -> ruvia::task<void> {
        auto ws = unwrap_client(co_await client.executor().with_options({.timeout_ = 100ms}).websocket("/").configure({.timeouts_ = {.read_ = 60ms}}).lifecycle({.heartbeat_ = {.ping_interval_ = 20ms, .pong_timeout_ = 1s}}).connect());
        const auto message = unwrap_client(co_await ws.read({.timeout_ = 2s}));
        EXPECT_TRUE(message && message->text() == "ready");
        EXPECT_EQ(co_await system_error_code(ws.read({.timeout_ = 10ms})), std::make_error_code(std::errc::timed_out));
        EXPECT_TRUE(ws.connected());
        check_client(co_await ws.close());
        const auto start = std::chrono::steady_clock::now();
        const auto expired = co_await client.executor().websocket("/").configure({.timeouts_ = {.connect_ = 40ms}}).connect();
        EXPECT_TRUE(!expired && expired.error().code() == std::errc::timed_out && expired.error().request_written() && expired.error().connection_info());
        EXPECT_EQ(co_await client_error_code(client.executor().websocket("/").configure({.timeouts_ = {.read_ = 40ms}}).connect()), std::make_error_code(std::errc::timed_out));
        EXPECT_EQ(co_await client_error_code(client.executor().get("/").send()), std::make_error_code(std::errc::timed_out));
        EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
    });
}

TEST(Ruvia, websocket_client_heartbeat_policy_and_failure_termination) {
    for (const bool enabled : {true, false}) {
        std::size_t pings = 0;
        run_scripted(
            [&pings](scripted_origin& origin) -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            co_await write_bytes(socket, make_server_handshake_response(co_await read_http_head(socket)));
            try {
                for (;;) {
                    const auto f = co_await read_client_frame(socket);
                    if (f.opcode_ == 0x8) {
                        co_await answer_client_close(socket);
                        co_return;
                    }
                    if (f.opcode_ == 0x9) {
                        ++pings;
                    } else if (f.opcode_ == 0x1) {
                        co_await write_bytes(socket, "\x81\x05ready");
                    }
                }
            } catch (const std::system_error& e) {
                if (e.code() != asio::error::eof && e.code() != asio::error::connection_reset) {
                    throw;
                }
            }
        },
            [](ruvia::http_client_config& cfg) {
            cfg.read_timeout_ = 5s;
            cfg.request_timeout_ = std::nullopt;
        },
            [enabled](ruvia::http_client& client) -> ruvia::task<void> {
            ruvia::websocket_lifecycle_options lc;
            lc.heartbeat_.ping_interval_ = enabled ? std::optional(20ms) : std::nullopt;
            lc.heartbeat_.pong_timeout_ = enabled ? std::optional(50ms) : std::nullopt;
            auto ws = unwrap_client(co_await client.executor().websocket("/").lifecycle(lc).connect());
            if (!enabled) {
                (void)co_await ruvia::sleep_for(ws.worker(), 200ms);
                EXPECT_TRUE(ws.connected());
            }
            check_client(co_await ws.text("check"));
            const auto ready = unwrap_client(co_await ws.read());
            EXPECT_TRUE(ready && ready->text() == "ready");
            if (enabled) {
                const auto started = std::chrono::steady_clock::now();
                EXPECT_FALSE(unwrap_client(co_await ws.read()).has_value());
                EXPECT_TRUE(std::chrono::steady_clock::now() - started < 2s && ws.termination() == ruvia::websocket_termination::timeout);
            } else {
                check_client(co_await ws.close());
                EXPECT_EQ(ws.termination(), ruvia::websocket_termination::local_close);
            }
        });
        EXPECT_EQ(pings != 0, enabled);
    }

    enum class scenario_t : std::uint8_t { protocol_error,
        message_too_large,
        aborted };
    for (const auto scenario : {scenario_t::protocol_error, scenario_t::message_too_large, scenario_t::aborted}) {
        std::string close_payload;
        ruvia::websocket_termination termination{};
        std::uint64_t rx = 0;
        std::uint64_t tx = 0;
        run_scripted(
            [&, scenario](scripted_origin& origin) -> asio::awaitable<void> {
            auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
            auto watched = origin.watch_scoped(socket.lowest_layer());
            std::string response = make_server_handshake_response(co_await read_http_head(socket));
            if (scenario == scenario_t::protocol_error) {
                response.append("\x83\x00", 2);
            } else if (scenario == scenario_t::message_too_large) {
                response.append("\x81\x05hello", 7);
            }
            co_await write_bytes(socket, response);
            try {
                for (;;) {
                    auto f = co_await read_client_frame(socket);
                    if (f.opcode_ == 0x8) {
                        close_payload = std::move(f.payload_);
                    }
                }
            } catch (const std::system_error& e) {
                if (e.code() != asio::error::eof && e.code() != asio::error::connection_reset) {
                    throw;
                }
            }
        },
            [](ruvia::http_client_config& cfg) {
            cfg.read_timeout_ = 5s;
        },
            [&, scenario](ruvia::http_client& client) -> ruvia::task<void> {
            auto ws = unwrap_client(co_await client.executor().websocket("/").max_message_bytes(4).connect());
            EXPECT_EQ(ws.termination(), ruvia::websocket_termination::none);
            if (scenario == scenario_t::aborted) {
                ws.abort();
            } else {
                EXPECT_FALSE(unwrap_client(co_await ws.read()).has_value());
            }
            ws.abort();  // Later abort keeps the first cause.
            termination = ws.termination();
            rx = ws.bytes_received();
            tx = ws.bytes_sent();
        });
        EXPECT_EQ(rx, 0U);
        if (scenario == scenario_t::protocol_error) {
            EXPECT_TRUE(termination == ruvia::websocket_termination::protocol_error && close_payload == std::string_view("\x03\xea", 2) && tx == 8U);
        } else if (scenario == scenario_t::message_too_large) {
            EXPECT_TRUE(termination == ruvia::websocket_termination::message_too_large && close_payload == std::string_view("\x03\xf1", 2) && tx == 8U);
        } else {
            EXPECT_TRUE(termination == ruvia::websocket_termination::aborted && close_payload.empty() && tx == 0U);
        }
    }
}

TEST(Ruvia, websocket_client_pong_progress_while_idle_and_read_progress_during_writes) {
    // 1. Peer pong processed before caller starts next read().
    bool connected_before_read = false;
    bool received = false;
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        co_await write_bytes(socket, make_server_handshake_response(co_await read_http_head(socket)));
        bool answered = false;
        for (;;) {
            const auto f = co_await read_client_frame(socket);
            if (f.opcode_ == 0x8) {
                co_await answer_client_close(socket);
                co_return;
            }
            if (f.opcode_ != 0x9) {
                continue;
            }
            std::string pong({static_cast<char>(0x8a), static_cast<char>(f.payload_.size())});
            pong.append(f.payload_);
            if (!answered) {
                pong.append("\x81\x05ready", 7);
                answered = true;
            }
            co_await write_bytes(socket, pong);
        }
    },
        [](ruvia::http_client_config&) {},
        [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto ws = unwrap_client(co_await client.executor().websocket("/").lifecycle({.heartbeat_ = {.ping_interval_ = 20ms, .pong_timeout_ = 50ms}}).connect());
        (void)co_await ruvia::sleep_for(worker, 300ms);
        connected_before_read = ws.connected();
        const auto msg = unwrap_client(co_await ws.read());
        received = msg && msg->text() == "ready";
        check_client(co_await ws.close({}));
    });
    EXPECT_TRUE(connected_before_read && received);

    // 2. Concurrent read progresses between back-to-back writes.
    constexpr std::size_t write_count = 1000;
    std::size_t writes = 0;
    std::size_t writes_before_read = write_count;
    bool read_received = false;
    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
        auto watched = origin.watch_scoped(socket.lowest_layer());
        co_await write_bytes(socket, make_server_handshake_response(co_await read_http_head(socket)));
        bool answered = false;
        for (;;) {
            const auto f = co_await read_client_frame(socket);
            if (f.opcode_ == 0x8) {
                co_await answer_client_close(socket);
                co_return;
            }
            if (!answered) {
                co_await write_bytes(socket, "\x81\x05hello");
                answered = true;
            }
        }
    },
        [](ruvia::http_client_config&) {},
        [&](ruvia::http_client& client, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        auto ws = unwrap_client(co_await client.executor().websocket("/").connect());
        ruvia::task_group reader(worker);
        reader.spawn([](ruvia::websocket& s, std::size_t& w, std::size_t& w_before, bool& rec) -> ruvia::task<void> {
            const auto msg = unwrap_client(co_await s.read());
            w_before = w;
            rec = msg && msg->text() == "hello";
        }(ws, writes, writes_before_read, read_received));
        for (; writes != write_count; ++writes) {
            check_client(co_await ws.binary(std::as_bytes(std::span(std::string_view("x")))));
        }
        co_await reader.join();
        check_client(co_await ws.close({}));
    });
    EXPECT_TRUE(read_received && writes_before_read < write_count);
}

}  // namespace websocket_client_tests
