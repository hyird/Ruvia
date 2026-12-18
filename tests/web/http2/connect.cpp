#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <asio.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/function_ref.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/middleware.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "support/http2_hpack_fixture.h"
#include "worker_task_fixture.h"
namespace http2_connect_tests {
struct connect_observation final {
    std::mutex mutex_;
    std::string received_{};
    std::atomic<bool> saw_eof_{};
    std::atomic<bool> stable_{true};
    std::atomic<bool> return_early_{};
    std::atomic<bool> halfclose_capsules_{};
    std::atomic<int> seen_urgency_{-1};
    std::atomic<bool> hold_push_{};
};
const auto observation = std::make_shared<connect_observation>();
[[maybe_unused]] const bool observation_registered = [] {
    ruvia::app().use_worker_state<std::shared_ptr<connect_observation>>([] {
        return observation;
    });
    return true;
}();

// Sleep before consuming so peer input (DATA filling the receive window, or a
// request half-close) is fully delivered before the server continues.
ruvia::task<void> hold_off(const ruvia::worker_ref& worker) {
    if (co_await ruvia::sleep_for(worker, std::chrono::milliseconds(200)) != ruvia::sleep_status::elapsed) {
        throw std::runtime_error("test hold-off sleep interrupted");
    }
}

class hold_off_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& context_value, ruvia::next& next_value) {
        co_await hold_off(context_value.worker());
        co_await next_value();
    }
};

// A rejected expectation is answered before the request content is read. The
// scoped error handler suspends while the peer keeps sending DATA, then reads
// the request body it was handed.
ruvia::task<ruvia::http_response> answer_rejected_expectation(ruvia::context& context_value, ruvia::http_error_view error) {
    co_await hold_off(context_value.worker());
    const auto body = co_await context_value.read_body_text_view();
    std::string text;
    text.append("body=");
    text.append(std::to_string(body.size()));
    co_return context_value.text(std::move(text), {.status_ = error.status()});
}
[[maybe_unused]] const bool expectation_handler_registered = [] {
    ruvia::app().on_error_at({.prefix_ = "/expect-rejected", .handler_ = &answer_rejected_expectation});
    return true;
}();

class connect_routes final {
public:
    RUVIA_ROUTES_BEGIN(connect_routes)
    const ruvia::http_tunnel_route_config options{.peer_transport_fin_timeout_ = std::chrono::milliseconds(40)};
    RUVIA_CONNECT("target.test:443", echo, options);
    RUVIA_CONNECT_PROTOCOL("test-tunnel", "/udp/:host/:port", echo);
    RUVIA_CONNECT_PROTOCOL("slow-tunnel", "/slow-tunnel", slow_tunnel);
    const ruvia::http_tunnel_route_config capsule_options{.datagrams_ = true};
    RUVIA_CONNECT_PROTOCOL("capsule-tunnel", "/capsules", capsules, capsule_options);
    RUVIA_POST("/slow-upload", slow_upload);
    RUVIA_GET("/after", after);
    RUVIA_POST("/expect-rejected", expect_rejected);
    RUVIA_GET_WS("/late-fin-websocket", late_fin_websocket, hold_off_middleware);
    RUVIA_GET("/prio-idle", prio_idle);
    RUVIA_GET("/push-parent-cancel", push_parent_cancel);
    RUVIA_GET("/pushed-buffered-cancel", pushed_buffered_cancel);
    RUVIA_ROUTES_END
    ruvia::task<void> echo(ruvia::upgraded_context& context_value, ruvia::http_tunnel& tunnel);
    ruvia::task<void> slow_tunnel(ruvia::upgraded_context& context_value, ruvia::http_tunnel& tunnel);
    ruvia::task<void> capsules(ruvia::upgraded_context& context_value, ruvia::http_tunnel& tunnel);
    ruvia::task<ruvia::http_response> slow_upload(ruvia::context& context_value);
    ruvia::task<ruvia::http_response> after(ruvia::context& context_value) {
        co_return context_value.text("sibling");
    }
    ruvia::task<ruvia::http_response> expect_rejected(ruvia::context& context_value) {
        co_return context_value.text("unreachable");
    }
    ruvia::task<void> late_fin_websocket(ruvia::upgraded_context&, ruvia::websocket&) {
        co_return;
    }
    ruvia::task<ruvia::http_response> prio_idle(ruvia::context& context_value) {
        context_value.worker_state<std::shared_ptr<connect_observation>>()->seen_urgency_ = static_cast<int>(context_value.request().priority().urgency_.value());
        co_return context_value.text("ok");
    }
    ruvia::task<ruvia::http_response> push_parent_cancel(ruvia::context& context_value) {
        (void)context_value.push({.method_ = "GET", .scheme_ = "http", .authority_ = "localhost", .target_ = "/pushed-buffered-cancel"});
        co_return context_value.text("parent");
    }
    ruvia::task<ruvia::http_response> pushed_buffered_cancel(ruvia::context& context_value) {
        auto& obs = *context_value.worker_state<std::shared_ptr<connect_observation>>();
        while (obs.hold_push_) {
            (void)co_await ruvia::sleep_for(context_value.worker(), std::chrono::milliseconds(1), context_value.stop_token());
        }
        co_return context_value.text("pushed-body");
    }
};
ruvia::task<void> connect_routes::echo(ruvia::upgraded_context& context_value, ruvia::http_tunnel& tunnel) {
    auto& observation_value = *context_value.worker_state<std::shared_ptr<connect_observation>>();
    if (observation_value.return_early_) {
        co_return;
    }
    std::optional<std::string> retained;
    {
        auto cold = tunnel.read();
    }
    while (auto chunk = co_await tunnel.read()) {
        {
            std::lock_guard lock(observation_value.mutex_);
            observation_value.received_.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
        }
        if (!retained) {
            retained.emplace(reinterpret_cast<const char*>(chunk->data()), chunk->size());
        }
        auto output = tunnel.write(*chunk);
        co_await std::move(output);
        observation_value.stable_ = observation_value.stable_ && retained->find_first_not_of('t') == std::string_view::npos;
    }
    observation_value.saw_eof_ = true;
    co_await tunnel.finish();
}
ruvia::task<void> connect_routes::slow_tunnel(ruvia::upgraded_context& context_value, ruvia::http_tunnel& tunnel) {
    co_await hold_off(context_value.worker());
    std::size_t total = 0;
    while (auto chunk = co_await tunnel.read()) {
        total += chunk->size();
    }
    const auto total_text = std::string(std::to_string(total));
    co_await tunnel.write(std::string_view(total_text));
    co_await tunnel.finish();
}
// Reads capsules until the malformed input aborts the stream.
ruvia::task<void> connect_routes::capsules(ruvia::upgraded_context& context_value, ruvia::http_tunnel& tunnel) {
    auto& obs = *context_value.worker_state<std::shared_ptr<connect_observation>>();
    auto stream = tunnel.capsules();
    if (obs.halfclose_capsules_) {
        co_await stream.finish();
    }
    try {
        while (co_await stream.read()) {
        }
    } catch (const std::runtime_error&) {
    }
}
ruvia::task<ruvia::http_response> connect_routes::slow_upload(ruvia::context& context_value) {
    co_await hold_off(context_value.worker());
    std::size_t total = 0;
    auto& reader = context_value.body_stream();
    while (auto chunk = co_await reader.read_text()) {
        total += chunk->size();
    }
    std::string body;
    body = std::string(std::to_string(total));
    co_return context_value.text(std::move(body));
}

void check_io(std::error_code error) {
    if (error) {
        throw std::system_error(error);
    }
}

void run_connected(ruvia::function_ref<ruvia::task<void>(asio::ip::tcp::socket&)> scenario) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    std::exception_ptr failure;
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket socket(io);
    bool expired = false;
    auto run = [&]() -> ruvia::task<void> {
        asio::steady_timer watchdog(io, std::chrono::seconds(5));
        watchdog.async_wait([&](std::error_code error) {
            if (!error) {
                expired = true;
                ruvia::close_socket(socket);
            }
        });
        try {
            const auto connected = co_await ruvia::async_asio([&](auto handler) {
                socket.async_connect(server.endpoint(), std::move(handler));
            });
            check_io(connected.code());
            co_await scenario(socket);
        } catch (...) {
            failure = std::current_exception();
        }
        ruvia::close_socket(socket);
        (void)watchdog.cancel();
        server.finish();
        EXPECT_TRUE(!expired);
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

struct frame_view final {
    ruvia::http2_frame_header header_;
    std::string_view payload_;
};

// Leave an incomplete frame in the input until the next socket read.
[[nodiscard]] std::optional<frame_view> next_frame(std::string_view& input) {
    const auto header = ruvia::parse_http2_frame_header(ruvia::as_bytes(input));
    if (!header || header->length_ > input.size() - ruvia::http2_frame_header_bytes) {
        return std::nullopt;
    }
    input.remove_prefix(ruvia::http2_frame_header_bytes);
    const auto payload = input.substr(0, header->length_);
    input.remove_prefix(header->length_);
    return frame_view{*header, payload};
}

[[nodiscard]] std::string request_block(std::string_view method, std::string_view path) {
    std::string block;
    ruvia::test::hpack_encoder::encode_header(block, ":method", method);
    ruvia::test::hpack_encoder::encode_header(block, ":scheme", "http");
    ruvia::test::hpack_encoder::encode_header(block, ":authority", "localhost");
    ruvia::test::hpack_encoder::encode_header(block, ":path", path);
    return block;
}

[[nodiscard]] auto write_wire(asio::ip::tcp::socket& socket, std::string_view wire) {
    return ruvia::async_asio<std::size_t>([&socket, wire](auto handler) {
        asio::async_write(socket, asio::buffer(wire), std::move(handler));
    });
}

struct client_peer final {
    asio::ip::tcp::socket& socket_;
    std::string_view name_;
    std::string* received_wire_{};
    std::array<char, 16384> input_{};
    ruvia::http2_connection connection_ = ruvia::http2_connection::client();

    ruvia::task<void> flush() {
        std::string bytes;
        while (connection_.wants_write()) {
            bytes.clear();
            (void)connection_.drain_output_batch(16384, bytes);
            check_io((co_await write_wire(socket_, bytes)).code());
        }
    }

    ruvia::task<void> pump() {
        const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
            socket_.async_read_some(asio::buffer(input_), std::move(handler));
        });
        check_io(read.code());
        const std::string_view bytes(input_.data(), read.value());
        if (received_wire_) {
            received_wire_->append(bytes);
        }
        if (connection_.feed(bytes) == ruvia::http2_feed_status::protocol_failure) {
            throw std::runtime_error(std::string(name_) + " peer protocol failure");
        }
    }

    ruvia::task<void> negotiate() {
        co_await flush();
        while (!connection_.peer_settings()) {
            co_await pump();
            while (connection_.next_event()) {
                if (connection_.connection_error()) {
                    throw std::runtime_error(std::string(name_) + " SETTINGS failure");
                }
            }
            co_await flush();
        }
    }

    [[nodiscard]] ruvia::http_stream_id submit(const ruvia::http_request_head_view& head, const char* error) {
        const auto request = connection_.submit_request_head(head);
        if (!request) {
            throw std::runtime_error(error);
        }
        return *request;
    }

    ruvia::task<std::string> exchange_body(ruvia::http_stream_id id, std::string_view payload, ruvia::http_stream_data_kind kind, const char* reset_error) {
        const auto submit_suffix = [&](std::string_view suffix) {
            const auto submitted = connection_.submit_data(id, suffix, ruvia::http_stream_end::end_stream, suffix.size());
            EXPECT_TRUE(submitted.status_ == ruvia::http_data_submit_status::complete || submitted.status_ == ruvia::http_data_submit_status::backpressured) << "stream " << id << ", remaining " << suffix.size();
            return submitted.consumed_bytes_;
        };
        auto consumed = submit_suffix(payload);
        co_await flush();
        std::string reply;
        bool ended = false;
        while (!ended) {
            co_await pump();
            while (auto event = connection_.next_event()) {
                if (kind == ruvia::http_stream_data_kind::message) {
                    if (const auto* head = event->response_head()) {
                        EXPECT_TRUE(head->head().status() == ruvia::http_status::ok);
                    }
                    if (event->message_end()) {
                        ended = true;
                    }
                } else if (const auto* end = event->tunnel_end()) {
                    EXPECT_TRUE(end->stream_id() == id);
                    ended = true;
                }
                if (auto* data = event->data(); data && (kind == ruvia::http_stream_data_kind::message || data->kind() == kind)) {
                    EXPECT_TRUE(data->stream_id() == id);
                    reply.append(data->text());
                    (void)std::move(*data).take_credit();
                }
                if (event->stream_closed() || connection_.connection_error()) {
                    throw std::runtime_error(reset_error);
                }
            }
            if (consumed != payload.size()) {
                consumed += submit_suffix(payload.substr(consumed));
            }
            co_await flush();
        }
        EXPECT_EQ(consumed, payload.size()) << "stream " << id;
        co_return reply;
    }
};

void check_echo(std::string_view payload) {
    EXPECT_TRUE(observation->saw_eof_ && observation->stable_);
    {
        std::lock_guard lock(observation->mutex_);
        EXPECT_TRUE(observation->received_ == payload);
        observation->received_.clear();
    }
    observation->saw_eof_ = false;
}

TEST(Ruvia, http2_connect_routes_echo_large_duplex_streams_and_leave_sibling_requests_available) {
    const auto run = [](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        std::string received_wire;
        client_peer client{socket, "CONNECT", &received_wire};
        auto& peer = client.connection_;
        co_await client.negotiate();
        for (unsigned round = 0; round != 3; ++round) {
            observation->return_early_ = round == 2;
            const auto request = round != 1
                ? ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "TARGET.TEST:443"}
                : ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "test-tunnel", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/udp/target.test/443"};
            const auto id = client.submit(request, "CONNECT request submission rejected");
            co_await client.flush();
            bool established = false;
            while (!established) {
                co_await client.pump();
                while (auto event = peer.next_event()) {
                    if (const auto* head = event->response_head()) {
                        EXPECT_TRUE(head->stream_id() == id);
                        EXPECT_TRUE(head->head().status() == ruvia::http_status::ok);
                        EXPECT_TRUE(std::ranges::none_of(head->head().headers(), [](const auto& header_value) {
                            return header_value.name() == "content-length";
                        }));
                        established = true;
                    }
                    if (event->stream_closed() || peer.connection_error()) {
                        throw std::runtime_error("CONNECT handshake reset");
                    }
                }
                co_await client.flush();
            }
            if (round == 2) {
                bool reset = false;
                while (!reset) {
                    co_await client.pump();
                    while (auto event = peer.next_event()) {
                        if (event->stream_closed()) {
                            reset = true;
                        }
                        EXPECT_TRUE(!peer.connection_error());
                    }
                    co_await client.flush();
                }
                bool sent_fin = false;
                std::string_view input(received_wire);
                while (const auto frame = next_frame(input)) {
                    const auto& header = frame->header_;
                    if (header.stream_id_ == id && header.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data) && (header.flags_ & 1U) != 0) {
                        sent_fin = true;
                        break;
                    }
                }
                EXPECT_TRUE(sent_fin);
                continue;
            }
            const std::string payload(100003, 't');
            const auto echoed = co_await client.exchange_body(id, payload, ruvia::http_stream_data_kind::tunnel, "CONNECT stream reset");
            EXPECT_TRUE(echoed == payload);
            check_echo(payload);
        }
        (void)client.submit({.scheme_ = "http", .authority_ = "proxy.test", .target_ = "/after"}, "sibling request failed");
        co_await client.flush();
        bool ended = false;
        std::string body{};
        while (!ended) {
            co_await client.pump();
            while (auto event = peer.next_event()) {
                if (auto* bytes = event->data()) {
                    body.append(bytes->text());
                }
                if (event->message_end()) {
                    ended = true;
                }
            }
            co_await client.flush();
        }
        EXPECT_TRUE(body == "sibling");
    };
    run_connected(run);
}

// RFC 9113 section 8.5 / RFC 9298 section 5: DATA a client sends before the 2xx
// is tunnel data. The route consumes it once the tunnel is accepted.
TEST(Ruvia, http2_connect_route_receives_data_sent_before_the_response) {
    const auto run = [](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        observation->return_early_ = false;
        client_peer client{socket, "CONNECT"};
        auto& peer = client.connection_;
        co_await client.negotiate();
        const auto id = client.submit({.method_ = "CONNECT", .authority_ = "target.test:443"}, "CONNECT request submission rejected");
        co_await client.flush();
        // The client core only sends after the 2xx; write the optimistic
        // DATA frame directly behind its HEADERS.
        const std::string early(64, 't');
        std::string raw{};
        ruvia::test::append_frame(raw, ruvia::http2_frame_type::data, 0, id, early);
        check_io((co_await write_wire(socket, raw)).code());
        bool established = false;
        bool finished = false;
        bool ended = false;
        std::string echoed{};
        while (!ended) {
            co_await client.pump();
            while (auto event = peer.next_event()) {
                if (const auto* head = event->response_head()) {
                    EXPECT_TRUE(head->head().status() == ruvia::http_status::ok);
                    established = true;
                }
                if (auto* data = event->data(); data != nullptr && data->kind() == ruvia::http_stream_data_kind::tunnel) {
                    echoed.append(data->text());
                    (void)std::move(*data).take_credit();
                }
                if (event->tunnel_end()) {
                    ended = true;
                }
                if (event->stream_closed() || peer.connection_error()) {
                    throw std::runtime_error("CONNECT stream reset");
                }
            }
            if (established && !finished && echoed.size() == early.size()) {
                finished = true;
                const auto submitted = peer.submit_data(id, {}, ruvia::http_stream_end::end_stream, 0);
                EXPECT_TRUE(submitted.status_ == ruvia::http_data_submit_status::complete);
                EXPECT_EQ(submitted.consumed_bytes_, std::size_t{0});
            }
            co_await client.flush();
        }
        EXPECT_TRUE(echoed == early);
        check_echo(early);
    };
    run_connected(run);
}

TEST(Ruvia, http2_slow_body_and_tunnel_consumers_return_receive_window_without_peer_input) {
    const auto run = [](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        client_peer client{socket, "slow consumer"};
        auto& peer = client.connection_;
        co_await client.negotiate();
        // Three times the server's 1 MiB stream/connection receive window.
        const std::string payload(std::size_t{3} * 1024 * 1024 + 7, 'w');
        const auto expected = std::to_string(payload.size());

        const auto tunnel_id = client.submit({.method_ = "CONNECT", .protocol_ = "slow-tunnel", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/slow-tunnel"}, "slow tunnel request submission rejected");
        co_await client.flush();
        bool established = false;
        while (!established) {
            co_await client.pump();
            while (auto event = peer.next_event()) {
                if (const auto* head = event->response_head()) {
                    EXPECT_TRUE(head->head().status() == ruvia::http_status::ok);
                    established = true;
                }
                if (event->stream_closed() || peer.connection_error()) {
                    throw std::runtime_error("slow tunnel handshake reset");
                }
            }
            co_await client.flush();
        }
        const auto tunnel_reply = co_await client.exchange_body(tunnel_id, payload, ruvia::http_stream_data_kind::tunnel, "slow tunnel stream reset");
        EXPECT_TRUE(tunnel_reply == expected);

        const auto upload_id = client.submit({.method_ = "POST", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/slow-upload", .content_ = ruvia::http_request_content_plan::streaming()}, "slow upload request submission rejected");
        const auto upload_reply = co_await client.exchange_body(upload_id, payload, ruvia::http_stream_data_kind::message, "slow upload stream reset");
        EXPECT_TRUE(upload_reply == expected);
    };
    run_connected(run);
}

TEST(Ruvia, http2_websocket_request_half_closed_before_handshake_receives_error_response) {
    const auto run = [](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        client_peer client{socket, "websocket"};
        auto& peer = client.connection_;
        co_await client.negotiate();
        const std::array<ruvia::http_header_view, 1> headers{ruvia::http_header_view("sec-websocket-version", "13")};
        const auto id = client.submit({.method_ = "CONNECT", .protocol_ = "websocket", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/late-fin-websocket", .headers_ = headers}, "websocket request submission rejected");
        co_await client.flush();
        // The client API cannot half-close before the handshake decision, so
        // write the empty DATA(END_STREAM) frame directly. The route
        // middleware delays the handshake until this half-close has arrived.
        std::string half_close;
        ruvia::test::append_frame(half_close, ruvia::http2_frame_type::data, 1, id, {});
        check_io((co_await write_wire(socket, half_close)).code());
        bool answered = false;
        while (!answered) {
            co_await client.pump();
            while (auto event = peer.next_event()) {
                if (const auto* head = event->response_head()) {
                    EXPECT_TRUE(head->stream_id() == id);
                    EXPECT_TRUE(head->head().status() != ruvia::http_status::ok);
                    answered = true;
                }
                if (peer.connection_error()) {
                    throw std::runtime_error("websocket connection failure");
                }
            }
            co_await client.flush();
        }
    };
    run_connected(run);
}

// RFC 9110 §10.1.1: the server answers an unsupported expectation without
// processing the request content. DATA arriving while the suspended error
// handler runs is discarded, so the request it reads stays stable and empty.
TEST(Ruvia, http2_rejected_expectation_discards_request_content_received_during_error_handler) {
    std::string body;
    const auto run = [&body](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        // The client API generates Expect only for 100-continue, so frame the
        // request directly with DATA that keeps arriving after dispatch.
        auto block = request_block("POST", "/expect-rejected");
        ruvia::test::hpack_encoder::encode_header(block, "expect", "x-unknown");
        std::string wire(ruvia::http2_client_preface);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, block);
        const std::string chunk(16384, 'd');
        for (int index = 0; index < 3; ++index) {
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 0, 1, chunk);
        }
        check_io((co_await write_wire(socket, wire)).code());
        std::string received;
        std::array<char, 16384> input{};
        for (;;) {
            const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                socket.async_read_some(asio::buffer(input), std::move(handler));
            });
            check_io(read.code());
            received.append(input.data(), read.value());
            std::string_view pending(received);
            while (const auto frame = next_frame(pending)) {
                const auto& header = frame->header_;
                if (header.stream_id_ == 1 && header.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) {
                    body.append(frame->payload_);
                    if ((header.flags_ & 1U) != 0) {
                        co_return;
                    }
                } else if ((header.stream_id_ == 1 && header.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream)) || header.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway)) {
                    throw std::runtime_error("rejected expectation stream was reset before its response");
                }
            }
            received.erase(0, received.size() - pending.size());
        }
    };
    run_connected(run);
    EXPECT_EQ(body, std::string("body=0"));
}

const ruvia::http_request_head_view capsule_request{.method_ = "CONNECT", .protocol_ = "capsule-tunnel", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/capsules"};
// DATAGRAM capsule declaring 10 payload bytes, ended after 2.
constexpr std::string_view truncated_capsule("\x00\x0a\x61\x62", 4);

// RFC 9297 section 3.3 / RFC 9113 section 8.1.1: a truncated capsule makes the
// tunnel request malformed, so the server resets its stream with PROTOCOL_ERROR.
TEST(Ruvia, http2_capsule_route_resets_truncated_capsule_with_protocol_error) {
    std::optional<ruvia::http2_error_code> reset_error;
    const auto run = [&reset_error](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        client_peer client{socket, "capsule"};
        auto& peer = client.connection_;
        co_await client.negotiate();
        const auto id = client.submit(capsule_request, "capsule request submission rejected");
        co_await client.flush();
        bool sent = false;
        while (!reset_error) {
            co_await client.pump();
            while (auto event = peer.next_event()) {
                if (const auto* head = event->response_head()) {
                    EXPECT_TRUE(head->head().status() == ruvia::http_status::ok);
                    const auto submitted = peer.submit_data(id, truncated_capsule, ruvia::http_stream_end::end_stream, 65535);
                    EXPECT_TRUE(submitted.status_ == ruvia::http_data_submit_status::complete);
                    EXPECT_EQ(submitted.consumed_bytes_, std::size_t{4});
                    sent = true;
                }
                if (const auto* closed = event->stream_closed()) {
                    EXPECT_TRUE(closed->stream_id() == id);
                    reset_error = closed->try_http2_error();
                }
                EXPECT_TRUE(!peer.connection_error());
            }
            co_await client.flush();
        }
        EXPECT_TRUE(sent);
    };
    run_connected(run);
    EXPECT_TRUE(reset_error == ruvia::http2_error_code::protocol_error);
}

// WST-01 (server): When the server half-closes its capsule stream first and the
// client subsequently sends a truncated capsule on DATA(END_STREAM), the server
// rejects the capsule. Both END_STREAM flags closed the stream, so no
// RST_STREAM follows (RFC 9113 section 5.1 forbids frames on a closed stream)
// and the connection keeps serving.
TEST(Ruvia, http2_capsule_route_closed_stream_rejects_truncated_capsule_without_reset) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    observation->halfclose_capsules_ = true;
    ruvia::test::http_server_fixture server;
    std::string raw_from_server{};
    const auto ping_acknowledged = [&] {
        std::string_view input(raw_from_server);
        while (const auto frame = next_frame(input)) {
            const auto& header = frame->header_;
            if (header.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::ping) && (header.flags_ & 0x1) != 0 && frame->payload_ == "12345678") {
                return true;
            }
        }
        return false;
    };
    auto run = [&]() -> ruvia::task<void> {
        asio::ip::tcp::socket socket(io);
        (void)co_await ruvia::async_asio([&](auto h) {
            socket.async_connect(server.endpoint(), std::move(h));
        });
        client_peer client{socket, "capsule"};
        auto& peer = client.connection_;
        auto pump = [&]() -> ruvia::task<bool> {
            auto r = co_await ruvia::async_asio<std::size_t>([&](auto h) {
                socket.async_read_some(asio::buffer(client.input_), std::move(h));
            });
            if (r.code() || r.value() == 0) {
                co_return false;
            }
            raw_from_server.append(client.input_.data(), r.value());
            (void)peer.feed(std::string_view(client.input_.data(), r.value()));
            co_return true;
        };
        co_await client.flush();
        while (!peer.peer_settings().has_value()) {
            const bool pumped = co_await pump();
            EXPECT_TRUE(pumped);
            if (!pumped) {
                break;
            }
            while (peer.next_event()) {
            }
            co_await client.flush();
        }
        const auto id = peer.submit_request_head(capsule_request).value();
        co_await client.flush();
        bool saw_server_end = false;
        while (!saw_server_end) {
            const bool pumped = co_await pump();
            EXPECT_TRUE(pumped);
            if (!pumped) {
                break;
            }
            while (auto ev = peer.next_event()) {
                if (ev->tunnel_end()) {
                    saw_server_end = true;
                }
            }
            co_await client.flush();
        }
        (void)peer.submit_data(id, truncated_capsule, ruvia::http_stream_end::end_stream, 65535);
        co_await client.flush();
        const auto loop_for_worker_value = attachment.loop();
        const auto& worker_value = loop_for_worker_value.worker();
        (void)co_await ruvia::sleep_for(worker_value, std::chrono::milliseconds(30));
        std::string ping_frame{};
        ruvia::test::append_frame(ping_frame, ruvia::http2_frame_type::ping, 0, 0, "12345678");
        (void)co_await write_wire(socket, ping_frame);
        while (!ping_acknowledged() && co_await pump()) {
        }
        ruvia::close_socket(socket);
        server.finish();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    observation->halfclose_capsules_ = false;

    EXPECT_TRUE(ping_acknowledged());
    std::string_view input(raw_from_server);
    while (const auto frame = next_frame(input)) {
        const auto type = frame->header_.type_;
        EXPECT_TRUE(type != static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream));
        EXPECT_TRUE(type != static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway));
    }
}

// H2-07 & H2-09: PRIORITY_UPDATE on an idle stream is observed by the route handler
// once HEADERS opens the stream, and a buffered push stream resets with CANCEL when
// the client lowers SETTINGS_MAX_CONCURRENT_STREAMS to 0.
TEST(Ruvia, http2_web_idle_priority_update_and_buffered_push_stream_limit_cancel) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    observation->seen_urgency_ = -1;
    observation->hold_push_ = true;
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket sock(io);
    sock.connect(server.endpoint());

    std::string wire(ruvia::http2_client_preface);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\x00\x02\x00\x00\x00\x01\x00\x03\x00\x00\x00\x01", 12));
    std::array<std::byte, 32> prio_buf{};
    const auto prio_sz = ruvia::encode_http2_priority_update(prio_buf, 1, {.urgency_ = 1, .incremental_ = false}).value();
    wire.append(ruvia::as_chars(std::span<const std::byte>(prio_buf)).data(), prio_sz);
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, request_block("GET", "/prio-idle"));
    ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 3, request_block("GET", "/push-parent-cancel"));
    asio::write(sock, asio::buffer(wire));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (observation->seen_urgency_ == -1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(observation->seen_urgency_.load(), 1);

    std::string wire2{};
    ruvia::test::append_frame(wire2, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\x00\x03\x00\x00\x00\x00", 6));
    asio::write(sock, asio::buffer(wire2));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    observation->hold_push_ = false;

    sock.non_blocking(true);
    std::string in_buf{};
    std::uint32_t push_rst_code = 0xffffffffU;
    const auto read_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (push_rst_code == 0xffffffffU && std::chrono::steady_clock::now() < read_deadline) {
        std::array<char, 4096> tmp{};
        asio::error_code ec;
        const auto n = sock.read_some(asio::buffer(tmp), ec);
        if (n > 0) {
            in_buf.append(tmp.data(), n);
            std::string_view pending(in_buf);
            while (const auto frame = next_frame(pending)) {
                const auto& header = frame->header_;
                if (header.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream) && header.stream_id_ == 2 && header.length_ == 4) {
                    push_rst_code = 0;
                    for (const auto byte : frame->payload_) {
                        push_rst_code = (push_rst_code << 8) | static_cast<unsigned char>(byte);
                    }
                }
            }
            in_buf.erase(0, in_buf.size() - pending.size());
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    EXPECT_EQ(push_rst_code, static_cast<std::uint32_t>(ruvia::http2_error_code::cancel));
    sock.close();
    server.finish();
}

}  // namespace http2_connect_tests
