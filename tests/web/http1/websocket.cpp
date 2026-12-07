#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_response.h"
#include "ruvia/streaming.h"
#include "ruvia/task_scope.h"
#include "ruvia/websocket_handshake.h"
#include "worker_task_fixture.h"

namespace http1_websocket_test {
struct websocket_eof_observation final {
    std::atomic<bool> first_message_{};
    std::atomic<bool> eof_{};
    std::atomic<bool> read_overlap_rejected_{};
    std::atomic<bool> write_overlap_rejected_{};
    std::atomic<bool> failed_{};
    std::atomic<bool> inform_rejected_{};
    std::atomic<bool> send_read_rejected_{};
    std::atomic<bool> send_close_rejected_{};
    std::atomic<bool> send_during_read_rejected_{};
    std::atomic<bool> send_echo_finished_{};
    std::promise<unsigned> close_rejections_;
    std::atomic<bool> close_completed_{};
};
const auto websocket_eof_observed = std::make_shared<websocket_eof_observation>();
[[maybe_unused]] const bool websocket_eof_observation_registered = [] {
    ruvia::app().use_worker_state<std::shared_ptr<websocket_eof_observation>>([] {
        return websocket_eof_observed;
    });
    return true;
}();

// Large enough that loopback socket buffers cannot absorb it, so the write
// stays active while the client does not read.
constexpr std::size_t stalled_payload_size = std::size_t{16} << 20;
constexpr std::size_t fair_handoff_messages = 33;

class http1_websocket_routes final {
    RUVIA_ROUTES_BEGIN(http1_websocket_routes)
    // Unsigned input beyond the signed millisecond range saturates before
    // normalization; the Pong timeout defaults to the saturated Ping interval.
    const auto longest_heartbeat = ruvia::websocket_route_config{.lifecycle_ = {.heartbeat_ = {.ping_interval_ = std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()}}}};
    const auto required_subprotocol = ruvia::websocket_route_config{.subprotocols_ = {"chat.v1"}, .require_subprotocol_ = true};
    const auto takeover_deflate = ruvia::websocket_route_config{.deflate_ = {.context_takeover_ = true, .deflater_ = {.mem_level_ = 4}}};
    // Short enough for a Ping and a lapsed Pong window inside the handler's
    // idle start, long enough that a tick write delayed by a busy CI host is
    // not mistaken for a stalled peer (that budget is interval + timeout).
    const auto short_heartbeat = ruvia::websocket_route_config{.lifecycle_ = {.heartbeat_ = {.ping_interval_ = std::chrono::milliseconds(100), .pong_timeout_ = std::chrono::milliseconds(150)}}};
    RUVIA_GET_WS("/http1-websocket-eof", read_until_eof);
    RUVIA_GET_WS("/http1-websocket-close-lanes", close_exclusively);
    RUVIA_GET_WS("/http1-websocket-longest-heartbeat", write_stalled, longest_heartbeat);
    RUVIA_GET_WS("/http1-websocket-write-only-heartbeat", write_without_reading, short_heartbeat);
    RUVIA_GET_WS("/http1-websocket-fair-handoff", write_with_pending_read, longest_heartbeat);
    RUVIA_GET_WS("/http1-websocket-required-subprotocol", accept_only, required_subprotocol);
    RUVIA_GET_WS("/http1-websocket-upstream-reset", fail_on_upstream_reset);
    RUVIA_GET_WS("/http1-websocket-echo-send", echo_send);
    RUVIA_GET_WS("/http1-websocket-deflate-echo", echo_all);
    RUVIA_GET_WS("/http1-websocket-deflate-takeover", echo_all, takeover_deflate);
    const auto small_message = ruvia::websocket_route_config{.max_message_bytes_ = ruvia::protocol_byte_limit::limited(256)};
    RUVIA_GET_WS("/http1-websocket-small-message", echo_all, small_message);
    RUVIA_ROUTES_END

    ruvia::task<void> echo_all(ruvia::context& context_value) {
        auto& websocket_value = context_value.websocket();
        for (;;) {
            auto message = co_await websocket_value.read();
            if (!message.has_value()) {
                co_return;
            }
            co_await websocket_value.send(std::move(*message));
        }
    }

    ruvia::task<void> accept_only(ruvia::context&) {
        co_return;
    }

    // Fails the way an awaited upstream request whose connection was reset
    // does; the inbound websocket itself is healthy.
    ruvia::task<void> fail_on_upstream_reset(ruvia::context& context_value) {
        const auto message = co_await context_value.websocket().read();
        if (message.has_value()) {
            throw std::system_error(asio::error::make_error_code(asio::error::connection_reset), "upstream request");
        }
    }

    ruvia::task<void> write_stalled(ruvia::context& context_value) {
        co_await context_value.websocket().binary(std::string(stalled_payload_size, 'w'));
    }

    ruvia::task<void> write_with_pending_read(ruvia::context& context_value) {
        auto& websocket_value = context_value.websocket();
        ruvia::task_scope writes(context_value.worker());
        const auto send = [&]() -> ruvia::task<void> {
            co_await websocket_value.binary(std::string(stalled_payload_size, 'w'));
            for (std::size_t index = 1; index != fair_handoff_messages; ++index) {
                co_await websocket_value.text("tick");
            }
        };
        // spawn() starts the first write up to its transport suspension before
        // read() reserves its turn. The peer has not drained any payload yet.
        writes.spawn(send());
        std::exception_ptr failure;
        try {
            while (co_await websocket_value.read()) {
            }
        } catch (...) {
            failure = std::current_exception();
            websocket_value.abort();
        }
        co_await writes.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
    }

    // Never reads, so no Pong is ever polled. Idle long enough for a Ping to
    // go out and its Pong window to lapse unobserved, then keep writing; the
    // peer answers every Ping.
    ruvia::task<void> write_without_reading(ruvia::context& context_value) {
        auto& websocket_value = context_value.websocket();
        if (co_await ruvia::sleep_for(context_value.worker(), std::chrono::milliseconds(300)) != ruvia::sleep_status::elapsed) {
            co_return;
        }
        for (int i = 0; i < 20; ++i) {
            co_await websocket_value.text("tick");
            if (co_await ruvia::sleep_for(context_value.worker(), std::chrono::milliseconds(10)) != ruvia::sleep_status::elapsed) {
                co_return;
            }
        }
        co_await websocket_value.close();
    }

    // send(websocket_message&&) borrows the read buffer, so it claims the read
    // lane at the call and holds it until the frame is written or dropped.
    ruvia::task<void> echo_send(ruvia::context& context_value) {
        auto& observed_value = *context_value.worker_state<std::shared_ptr<websocket_eof_observation>>();
        auto& websocket_value = context_value.websocket();
        try {
            auto first = co_await websocket_value.read();
            if (!first.has_value()) {
                throw std::runtime_error("missing first message");
            }
            auto echo = websocket_value.send(std::move(*first));
            try {
                auto overlap = websocket_value.read();
                static_cast<void>(co_await std::move(overlap));
            } catch (const std::logic_error&) {
                observed_value.send_read_rejected_ = true;
            }
            try {
                co_await websocket_value.close();
            } catch (const std::logic_error&) {
                observed_value.send_close_rejected_ = true;
            }
            co_await std::move(echo);
            {
                // A dropped, never-started send releases the read lane.
                auto dropped = websocket_value.send(ruvia::websocket_message::borrow(ruvia::websocket_opcode::text, "dropped"));
                static_cast<void>(dropped);
            }
            std::optional<ruvia::websocket_message> second;
            ruvia::task_scope reads(context_value.worker());
            const auto receive = [&]() -> ruvia::task<void> {
                second = co_await websocket_value.read();
            };
            reads.spawn(receive());
            try {
                static_cast<void>(websocket_value.send(ruvia::websocket_message::borrow(ruvia::websocket_opcode::text, "overlap")));
            } catch (const std::logic_error&) {
                observed_value.send_during_read_rejected_ = true;
            }
            co_await reads.join();
            if (!second.has_value()) {
                throw std::runtime_error("missing second message");
            }
            co_await websocket_value.send(std::move(*second));
            const auto end = co_await websocket_value.read();
            observed_value.send_echo_finished_ = !end.has_value();
        } catch (...) {
            observed_value.failed_ = true;
        }
    }

    ruvia::task<void> close_exclusively(ruvia::context& context_value) {
        auto& observed_value = *context_value.worker_state<std::shared_ptr<websocket_eof_observation>>();
        auto& websocket_value = context_value.websocket();
        ruvia::task_scope closing(context_value.worker());
        closing.spawn(websocket_value.close());
        unsigned rejected = 0;
        try {
            static_cast<void>(co_await websocket_value.read());
        } catch (const std::logic_error&) {
            ++rejected;
        }
        try {
            co_await websocket_value.text("must not be sent");
        } catch (const std::logic_error&) {
            ++rejected;
        }
        try {
            co_await websocket_value.close();
        } catch (const std::logic_error&) {
            ++rejected;
        }
        observed_value.close_rejections_.set_value(rejected);
        co_await closing.join();
        observed_value.close_completed_ = true;
    }

    ruvia::task<void> read_until_eof(ruvia::context& context_value) {
        auto& observed_value = *context_value.worker_state<std::shared_ptr<websocket_eof_observation>>();
        auto& websocket_value = context_value.websocket();
        // The 101 head is committed: a 1xx head written now would land inside
        // the frame stream.
        try {
            co_await context_value.inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
        } catch (const std::logic_error&) {
            observed_value.inform_rejected_ = true;
        }
        try {
            auto first_read = websocket_value.read();
            auto last_read = websocket_value.read();
            std::string payload("ready");
            auto first_write = websocket_value.text(payload);
            auto last_write = websocket_value.text("ack");
            payload.assign("changed");
            {
                auto discarded = websocket_value.text("discarded");
                static_cast<void>(discarded);
            }
            ruvia::task_scope reads(context_value.worker());
            const auto receive = [&]() -> ruvia::task<void> {
                const auto first = co_await std::move(first_read);
                observed_value.first_message_ = first.has_value() && first->payload() == std::string_view("hi");
            };
            reads.spawn(receive());
            try {
                auto overlap = websocket_value.read();
                static_cast<void>(co_await std::move(overlap));
            } catch (const std::logic_error&) {
                observed_value.read_overlap_rejected_ = true;
            }
            ruvia::task_scope writes(context_value.worker());
            const auto send = [&]() -> ruvia::task<void> {
                co_await std::move(first_write);
            };
            writes.spawn(send());
            try {
                auto overlap = websocket_value.ping("overlap");
                co_await std::move(overlap);
            } catch (const std::logic_error&) {
                observed_value.write_overlap_rejected_ = true;
            }
            co_await writes.join();
            co_await reads.join();
            co_await std::move(last_write);
            const auto end = co_await std::move(last_read);
            observed_value.eof_ = !end.has_value();
        } catch (...) {
            observed_value.failed_ = true;
        }
    }
};

bool zero_mask(void*, ruvia::websocket_mask_key_type& key) noexcept {
    key = {};
    return true;
}

// Compressible text that is not a single repeated byte.
std::string sample_message(std::size_t size, unsigned seed) {
    std::string message(size, '\0');
    unsigned state_value = seed * 2654435761U + 7U;
    for (std::size_t i = 0; i < size; ++i) {
        state_value = state_value * 1103515245U + 12345U;
        message[i] = static_cast<char>('a' + ((state_value >> 16U) % 5U) + ((i / 32U) % 4U));
    }
    return message;
}

// Bytes DEFLATE cannot shrink.
std::string noise_message(std::size_t size) {
    std::string message(size, '\0');
    std::uint32_t state_value = 1234567;
    for (auto& byte : message) {
        state_value ^= state_value << 13;
        state_value ^= state_value >> 17;
        state_value ^= state_value << 5;
        byte = static_cast<char>(state_value);
    }
    return message;
}

void check_fair_handoff(bool peer_close) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    std::exception_ptr failure;
    std::size_t messages = 0;
    std::optional<std::size_t> pong_after;
    std::optional<std::size_t> close_after;
    auto run = [&]() -> ruvia::task<void> {
        asio::steady_timer watchdog(io, std::chrono::seconds(10));
        watchdog.async_wait([&](std::error_code error) {
            if (!error) {
                ruvia::close_socket(client);
            }
        });
        try {
            const auto send = [&](std::string_view bytes) -> ruvia::task<void> {
                const auto result = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    asio::async_write(client, asio::buffer(bytes), std::move(handler));
                });
                if (result.code()) {
                    throw std::system_error(result.code());
                }
            };
            const auto receive = [&](char* bytes, std::size_t size) -> ruvia::task<void> {
                const auto result = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    asio::async_read(client, asio::buffer(bytes, size), std::move(handler));
                });
                if (result.code()) {
                    throw std::system_error(result.code());
                }
            };
            // Send control frames with the upgrade, before draining the stalled
            // first message. Both are masked with the legal all-zero mask.
            constexpr std::array<char, 10> ping{'\x89', '\x84', '\0', '\0', '\0', '\0', 'f', 'a', 'i', 'r'};
            constexpr std::array<char, 8> close{'\x88', '\x82', '\0', '\0', '\0', '\0', '\x03', '\xe8'};
            std::string upgrade(
                "GET /http1-websocket-fair-handoff HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Connection: Upgrade\r\n"
                "Upgrade: websocket\r\n"
                "Sec-WebSocket-Version: 13\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
            upgrade.append(ping.data(), ping.size());
            if (peer_close) {
                upgrade.append(close.data(), close.size());
            }
            co_await send(upgrade);
            std::string head{};
            char byte{};
            while (!head.ends_with("\r\n\r\n")) {
                co_await receive(&byte, 1);
                head.push_back(byte);
            }
            EXPECT_TRUE(head.starts_with("HTTP/1.1 101 "));
            std::array<char, 65536> input{};
            bool close_sent = peer_close;
            while (!close_after.has_value()) {
                std::array<unsigned char, 2> frame{};
                co_await receive(reinterpret_cast<char*>(frame.data()), frame.size());
                EXPECT_TRUE((frame[0] & 0x80U) != 0);
                EXPECT_TRUE((frame[1] & 0x80U) == 0);
                std::uint64_t length = frame[1] & 0x7fU;
                if (length == 126 || length == 127) {
                    const std::size_t size = length == 126 ? 2 : 8;
                    std::array<unsigned char, 8> extended{};
                    co_await receive(reinterpret_cast<char*>(extended.data()), size);
                    length = 0;
                    for (std::size_t index = 0; index != size; ++index) {
                        length = (length << 8U) | extended[index];
                    }
                }
                const auto opcode = frame[0] & 0x0fU;
                if (opcode == 2) {
                    EXPECT_EQ(messages, std::size_t{0});
                    EXPECT_EQ(length, stalled_payload_size);
                    while (length != 0) {
                        const auto size = static_cast<std::size_t>((std::min<std::uint64_t>)(input.size(), length));
                        co_await receive(input.data(), size);
                        EXPECT_TRUE(std::string_view(input.data(), size).find_first_not_of('w') == std::string_view::npos);
                        length -= size;
                    }
                    ++messages;
                } else {
                    if (length > input.size()) {
                        throw std::runtime_error("unexpected WebSocket frame size");
                    }
                    co_await receive(input.data(), static_cast<std::size_t>(length));
                    const std::string_view payload(input.data(), static_cast<std::size_t>(length));
                    if (opcode == 1) {
                        EXPECT_EQ(payload, std::string_view("tick"));
                        ++messages;
                    } else if (opcode == 10) {
                        EXPECT_EQ(payload, std::string_view("fair"));
                        pong_after = messages;
                    } else if (opcode == 8) {
                        EXPECT_EQ(payload, std::string_view("\x03\xe8", 2));
                        close_after = messages;
                    } else {
                        throw std::runtime_error("unexpected WebSocket opcode");
                    }
                }
                if (!close_sent && messages == fair_handoff_messages && pong_after.has_value()) {
                    co_await send(std::string_view(close.data(), close.size()));
                    close_sent = true;
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        ruvia::close_socket(client);
        (void)watchdog.cancel();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_TRUE(pong_after.has_value());
    if (pong_after.has_value()) {
        EXPECT_TRUE(*pong_after < fair_handoff_messages);
    }
    EXPECT_TRUE(close_after.has_value());
    if (peer_close && close_after.has_value()) {
        EXPECT_TRUE(*close_after < fair_handoff_messages);
    } else if (!peer_close) {
        EXPECT_EQ(messages, fair_handoff_messages);
    }
}
}  // namespace http1_websocket_test

using http1_websocket_test::stalled_payload_size;
using http1_websocket_test::websocket_eof_observed;

// A reader blocked behind one complete application message gets a protocol
// poll and automatic Pong/Close flush before a sequential writer drains its
// entire finite burst. The peer keeps reading; there is no timer-based yield.
TEST(Ruvia, http1_websocket_fair_handoff_polls_ping_between_sequential_writes) {
    http1_websocket_test::check_fair_handoff(false);
}

TEST(Ruvia, http1_websocket_fair_handoff_flushes_peer_close_between_sequential_writes) {
    http1_websocket_test::check_fair_handoff(true);
}

// A peer that closes its TCP send direction without a Close frame ends the
// websocket read side (RFC 6455 7.1.5, abnormal closure); read() reports the
// end instead of failing as a transport read error.
TEST(Ruvia, http1_websocket_read_reports_orderly_peer_eof_as_end) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    websocket_eof_observed->first_message_ = false;
    websocket_eof_observed->eof_ = false;
    websocket_eof_observed->read_overlap_rejected_ = false;
    websocket_eof_observed->write_overlap_rejected_ = false;
    websocket_eof_observed->failed_ = false;
    websocket_eof_observed->inform_rejected_ = false;
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        asio::steady_timer watchdog_value(io, std::chrono::seconds(5));
        watchdog_value.async_wait([&](std::error_code timeout) {
            if (!timeout) {
                ruvia::close_socket(client);
            }
        });
        try {
            const auto send = [&](std::string_view bytes_value) -> ruvia::task<void> {
                const auto result_value = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    asio::async_write(client, asio::buffer(bytes_value), std::move(handler));
                });
                if (result_value.code()) {
                    throw std::system_error(result_value.code());
                }
            };
            co_await send(
                "GET /http1-websocket-eof HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Connection: Upgrade\r\n"
                "Upgrade: websocket\r\n"
                "Sec-WebSocket-Version: 13\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
            std::string head{};
            char byte{};
            while (!head.ends_with("\r\n\r\n")) {
                const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(&byte, 1), std::move(handler));
                });
                if (read.code()) {
                    throw std::system_error(read.code());
                }
                head.push_back(byte);
            }
            EXPECT_TRUE(head.starts_with("HTTP/1.1 101 "));
            std::array<char, 7> ready{};
            const auto ready_read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_read(client, asio::buffer(ready), std::move(handler));
            });
            if (ready_read.code()) {
                throw std::system_error(ready_read.code());
            }
            EXPECT_EQ(std::string_view(ready.data(), ready.size()), std::string_view("\x81\x05ready", 7));
            // One masked text frame (zero masking key), then FIN without Close.
            constexpr std::array<char, 8> frame{'\x81', '\x82', '\0', '\0', '\0', '\0', 'h', 'i'};
            co_await send(std::string_view(frame.data(), frame.size()));
            client.shutdown(asio::ip::tcp::socket::shutdown_send);
            std::array<char, 256> input{};
            for (;;) {
                const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(input), std::move(handler));
                });
                if (read.code()) {
                    break;
                }
            }
        } catch (...) {
            failure = std::current_exception();
            ruvia::close_socket(client);
        }
        (void)watchdog_value.cancel();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    ruvia::close_socket(client);
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_TRUE(websocket_eof_observed->first_message_);
    EXPECT_TRUE(websocket_eof_observed->eof_);
    EXPECT_TRUE(websocket_eof_observed->read_overlap_rejected_);
    EXPECT_TRUE(websocket_eof_observed->write_overlap_rejected_);
    EXPECT_TRUE(!websocket_eof_observed->failed_);
    EXPECT_TRUE(websocket_eof_observed->inform_rejected_);
}

TEST(Ruvia, http1_websocket_close_excludes_reads_writes_and_another_close) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    websocket_eof_observed->close_rejections_ = std::promise<unsigned>();
    auto rejections = websocket_eof_observed->close_rejections_.get_future();
    websocket_eof_observed->close_completed_ = false;
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    constexpr std::string_view request =
        "GET /http1-websocket-close-lanes HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    asio::write(client, asio::buffer(request));
    std::string response{};
    asio::read_until(client, asio::dynamic_buffer(response), "\r\n\r\n");
    ASSERT_TRUE(response.starts_with("HTTP/1.1 101 "));
    const auto head_end = response.find("\r\n\r\n") + 4;
    // Keep the handshake pending until all overlap attempts have completed.
    ASSERT_EQ(rejections.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(rejections.get(), 3U);
    constexpr std::array<char, 8> close_frame{'\x88', '\x82', '\0', '\0', '\0', '\0', '\x03', '\xe8'};
    asio::write(client, asio::buffer(close_frame));
    client.shutdown(asio::ip::tcp::socket::shutdown_send);
    std::error_code error;
    asio::read(client, asio::dynamic_buffer(response), error);
    EXPECT_EQ(error, asio::error::eof);
    EXPECT_EQ(std::string_view(response).substr(head_end), std::string_view("\x88\x02\x03\xe8", 4));
    ruvia::close_socket(client);
    server.finish();
    EXPECT_TRUE(websocket_eof_observed->close_completed_);
}

// send(websocket_message&&) echoes the borrowed read payload with its own
// opcode, and no read or close can run until that frame is written.
TEST(Ruvia, http1_websocket_send_echoes_borrowed_message_while_holding_read_lane) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    websocket_eof_observed->send_read_rejected_ = false;
    websocket_eof_observed->send_close_rejected_ = false;
    websocket_eof_observed->send_during_read_rejected_ = false;
    websocket_eof_observed->send_echo_finished_ = false;
    websocket_eof_observed->failed_ = false;
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        asio::steady_timer watchdog_value(io, std::chrono::seconds(5));
        watchdog_value.async_wait([&](std::error_code timeout) {
            if (!timeout) {
                ruvia::close_socket(client);
            }
        });
        try {
            const auto send = [&](std::string_view bytes_value) -> ruvia::task<void> {
                const auto result_value = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    asio::async_write(client, asio::buffer(bytes_value), std::move(handler));
                });
                if (result_value.code()) {
                    throw std::system_error(result_value.code());
                }
            };
            const auto expect = [&](std::string_view expected) -> ruvia::task<void> {
                std::string received(expected.size(), '\0');
                const auto result_value = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    asio::async_read(client, asio::buffer(received), std::move(handler));
                });
                if (result_value.code()) {
                    throw std::system_error(result_value.code());
                }
                EXPECT_EQ(received, expected);
            };
            co_await send(
                "GET /http1-websocket-echo-send HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Connection: Upgrade\r\n"
                "Upgrade: websocket\r\n"
                "Sec-WebSocket-Version: 13\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n");
            std::string head{};
            char byte{};
            while (!head.ends_with("\r\n\r\n")) {
                const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(&byte, 1), std::move(handler));
                });
                if (read.code()) {
                    throw std::system_error(read.code());
                }
                head.push_back(byte);
            }
            EXPECT_TRUE(head.starts_with("HTTP/1.1 101 "));
            // Masked frames with a zero masking key: text "hi", then binary "abc".
            constexpr std::array<char, 8> text_frame{'\x81', '\x82', '\0', '\0', '\0', '\0', 'h', 'i'};
            co_await send(std::string_view(text_frame.data(), text_frame.size()));
            co_await expect(std::string_view("\x81\x02hi", 4));
            constexpr std::array<char, 9> binary_frame{'\x82', '\x83', '\0', '\0', '\0', '\0', 'a', 'b', 'c'};
            co_await send(std::string_view(binary_frame.data(), binary_frame.size()));
            co_await expect(
                std::string_view("\x82\x03"
                                 "abc",
                    5));
            client.shutdown(asio::ip::tcp::socket::shutdown_send);
            std::array<char, 256> input{};
            for (;;) {
                const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(input), std::move(handler));
                });
                if (read.code()) {
                    break;
                }
            }
        } catch (...) {
            failure = std::current_exception();
            ruvia::close_socket(client);
        }
        (void)watchdog_value.cancel();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    ruvia::close_socket(client);
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_TRUE(websocket_eof_observed->send_read_rejected_);
    EXPECT_TRUE(websocket_eof_observed->send_close_rejected_);
    EXPECT_TRUE(websocket_eof_observed->send_during_read_rejected_);
    EXPECT_TRUE(websocket_eof_observed->send_echo_finished_);
    EXPECT_TRUE(!websocket_eof_observed->failed_);
}

// The stalled-write budget is the ping interval plus the Pong timeout. At the
// longest configurable heartbeat that budget is effectively unbounded, so a
// write the client takes a while to drain is never aborted.
TEST(Ruvia, http1_websocket_longest_heartbeat_never_aborts_a_slow_write) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    std::exception_ptr failure;
    std::size_t received = 0;
    bool payload_intact = true;
    auto run = [&]() -> ruvia::task<void> {
        asio::steady_timer watchdog_value(io, std::chrono::seconds(10));
        watchdog_value.async_wait([&](std::error_code timeout) {
            if (!timeout) {
                ruvia::close_socket(client);
            }
        });
        try {
            constexpr std::string_view upgrade =
                "GET /http1-websocket-longest-heartbeat HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Connection: Upgrade\r\n"
                "Upgrade: websocket\r\n"
                "Sec-WebSocket-Version: 13\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
            const auto sent = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(client, asio::buffer(upgrade), std::move(handler));
            });
            if (sent.code()) {
                throw std::system_error(sent.code());
            }
            std::string head{};
            char byte{};
            while (!head.ends_with("\r\n\r\n")) {
                const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(&byte, 1), std::move(handler));
                });
                if (read.code()) {
                    throw std::system_error(read.code());
                }
                head.push_back(byte);
            }
            EXPECT_TRUE(head.starts_with("HTTP/1.1 101 "));
            // Leave the server's write blocked across many connection scans.
            asio::steady_timer stall(io, std::chrono::milliseconds(300));
            (void)co_await ruvia::async_asio([&](auto handler) {
                stall.async_wait(std::move(handler));
            });
            std::array<unsigned char, 10> frame_head{};
            const auto head_read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_read(client, asio::buffer(frame_head), std::move(handler));
            });
            if (head_read.code()) {
                throw std::system_error(head_read.code());
            }
            EXPECT_EQ(frame_head[0], static_cast<unsigned char>(0x82));
            EXPECT_EQ(frame_head[1], static_cast<unsigned char>(127));
            std::size_t length = 0;
            for (std::size_t index = 2; index != frame_head.size(); ++index) {
                length = (length << 8) | frame_head[index];
            }
            EXPECT_EQ(length, stalled_payload_size);
            std::array<char, 65536> input{};
            while (received < stalled_payload_size) {
                const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(input.data(), (std::min)(input.size(), stalled_payload_size - received)), std::move(handler));
                });
                if (read.code()) {
                    throw std::system_error(read.code());
                }
                payload_intact = payload_intact && std::string_view(input.data(), read.value()).find_first_not_of('w') == std::string_view::npos;
                received += read.value();
            }
        } catch (...) {
            failure = std::current_exception();
        }
        ruvia::close_socket(client);
        (void)watchdog_value.cancel();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_EQ(received, stalled_payload_size);
    EXPECT_TRUE(payload_intact);
}

// A handler that only writes never polls the Pong the peer sends. The Pong
// window counts only while a read can observe it, so a responsive peer keeps
// the connection until the handler's own Close instead of being aborted once
// the ping interval plus Pong timeout have elapsed.
TEST(Ruvia, http1_websocket_heartbeat_does_not_abort_an_unread_responsive_peer) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    constexpr std::string_view upgrade =
        "GET /http1-websocket-write-only-heartbeat HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Connection: Upgrade\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    asio::write(client, asio::buffer(upgrade));
    std::string head{};
    char byte{};
    while (!head.ends_with("\r\n\r\n")) {
        asio::read(client, asio::buffer(&byte, 1));
        head.push_back(byte);
    }
    EXPECT_TRUE(head.starts_with("HTTP/1.1 101 "));
    ruvia::http_io_buffer peer_input;
    ruvia::websocket_connection peer(peer_input, {.role_ = ruvia::websocket_connection_role::client, .mask_key_generator_ = &http1_websocket_test::zero_mask});
    const auto flush = [&] {
        const std::string bytes_value(peer.output_plan().bytes());
        if (!bytes_value.empty()) {
            asio::write(client, asio::buffer(bytes_value));
        }
        EXPECT_TRUE(peer.consume_output(bytes_value.size()) == ruvia::websocket_output_consume_status::drained);
    };
    std::size_t messages = 0;
    std::size_t pings = 0;
    std::optional<std::uint16_t> close_code;
    std::array<char, 4096> input{};
    asio::error_code end;
    while (!close_code.has_value() && !end) {
        if (const auto event = peer.next_event()) {
            if (event->message() != nullptr) {
                ++messages;
            } else if (event->ping() != nullptr) {
                // The core queued the Pong; the peer answers promptly.
                ++pings;
                flush();
            } else if (const auto* close = event->close()) {
                close_code = close->close_code();
                flush();
            } else {
                break;
            }
            continue;
        }
        const auto read = client.read_some(asio::buffer(input), end);
        if (!end) {
            peer_input.append(std::string_view(input.data(), read));
        }
    }
    // A Ping went out during the 300 ms idle start and was answered, and
    // the server still ended the session with its own Close, not an abort.
    EXPECT_EQ(messages, std::size_t{20});
    EXPECT_TRUE(pings != 0);
    EXPECT_TRUE(close_code.has_value());
    if (close_code.has_value()) {
        EXPECT_EQ(*close_code, std::uint16_t{1000});
    }
    client.close();
    server.finish();
}

// A route that requires a subprotocol refuses an upgrade offering none of its
// own with 400 instead of switching protocols, and still selects one that is
// offered alongside unknown entries.
TEST(Ruvia, http1_websocket_required_subprotocol_refuses_offers_without_one) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::http_server_fixture server;
    std::exception_ptr failure;
    std::array<std::string, 3> heads{std::string{}, std::string{}, std::string{}};
    auto run = [&]() -> ruvia::task<void> {
        constexpr std::array<std::string_view, 3> offers{"", "Sec-WebSocket-Protocol: other\r\n", "Sec-WebSocket-Protocol: other, chat.v1\r\n"};
        for (std::size_t index = 0; index != offers.size(); ++index) {
            asio::ip::tcp::socket client(io);
            asio::steady_timer watchdog_value(io, std::chrono::seconds(5));
            watchdog_value.async_wait([&](std::error_code timeout) {
                if (!timeout) {
                    ruvia::close_socket(client);
                }
            });
            try {
                client.connect(server.endpoint());
                const std::string upgrade(std::string("GET /http1-websocket-required-subprotocol HTTP/1.1\r\n"
                                                      "Host: 127.0.0.1\r\n"
                                                      "Connection: Upgrade\r\n"
                                                      "Upgrade: websocket\r\n"
                                                      "Sec-WebSocket-Version: 13\r\n"
                                                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n") +
                    std::string(offers[index]) + "\r\n");
                const auto sent = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    asio::async_write(client, asio::buffer(upgrade), std::move(handler));
                });
                if (sent.code()) {
                    throw std::system_error(sent.code());
                }
                char byte{};
                while (!heads[index].ends_with("\r\n\r\n")) {
                    const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                        client.async_read_some(asio::buffer(&byte, 1), std::move(handler));
                    });
                    if (read.code()) {
                        throw std::system_error(read.code());
                    }
                    heads[index].push_back(byte);
                }
            } catch (...) {
                failure = std::current_exception();
            }
            ruvia::close_socket(client);
            (void)watchdog_value.cancel();
            if (failure) {
                break;
            }
        }
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_TRUE(heads[0].starts_with("HTTP/1.1 400 "));
    EXPECT_TRUE(heads[1].starts_with("HTTP/1.1 400 "));
    EXPECT_TRUE(heads[0].find("Sec-WebSocket-Accept") == std::string::npos);
    EXPECT_TRUE(heads[2].starts_with("HTTP/1.1 101 "));
    EXPECT_TRUE(heads[2].find("\r\nSec-WebSocket-Protocol: chat.v1\r\n") != std::string::npos);
}

// RFC 9110 section 7.8: a server that receives Upgrade together with
// Expect: 100-continue MUST send 100 (Continue) before 101 (Switching Protocols).
TEST(Ruvia, http1_websocket_upgrade_with_continue_expectation_sends_100_before_101) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::http_server_fixture server;
    std::exception_ptr failure;
    std::array<std::string, 2> heads{std::string{}, std::string{}};
    auto run = [&]() -> ruvia::task<void> {
        asio::ip::tcp::socket client(io);
        asio::steady_timer watchdog_value(io, std::chrono::seconds(5));
        watchdog_value.async_wait([&](std::error_code timeout) {
            if (!timeout) {
                ruvia::close_socket(client);
            }
        });
        try {
            client.connect(server.endpoint());
            constexpr std::string_view upgrade =
                "GET /http1-websocket-required-subprotocol HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                "Connection: Upgrade\r\n"
                "Upgrade: websocket\r\n"
                "Expect: 100-continue\r\n"
                "Sec-WebSocket-Version: 13\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                "Sec-WebSocket-Protocol: chat.v1\r\n\r\n";
            const auto sent = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(client, asio::buffer(upgrade), std::move(handler));
            });
            if (sent.code()) {
                throw std::system_error(sent.code());
            }
            for (auto& head : heads) {
                char byte{};
                while (!head.ends_with("\r\n\r\n")) {
                    const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                        client.async_read_some(asio::buffer(&byte, 1), std::move(handler));
                    });
                    if (read.code()) {
                        throw std::system_error(read.code());
                    }
                    head.push_back(byte);
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        ruvia::close_socket(client);
        (void)watchdog_value.cancel();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_EQ(heads[0], "HTTP/1.1 100 Continue\r\n\r\n");
    EXPECT_TRUE(heads[1].starts_with("HTTP/1.1 101 "));
}

// A websocket handler failure is reported even when it carries a code an
// ending inbound connection also produces, while a peer that resets instead of
// answering the resulting 1011 Close ends the connection normally: exactly one
// failure is counted.
TEST(Ruvia, http1_websocket_handler_failure_is_reported_and_a_close_reset_is_not) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    const auto failures_before = ruvia::app().stats().connection_failures_;
    {
        asio::ip::tcp::socket client(io);
        client.connect(server.endpoint());
        constexpr std::string_view upgrade =
            "GET /http1-websocket-upstream-reset HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Connection: Upgrade\r\n"
            "Upgrade: websocket\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
        asio::write(client, asio::buffer(upgrade));
        std::string head{};
        char byte{};
        while (!head.ends_with("\r\n\r\n")) {
            asio::read(client, asio::buffer(&byte, 1));
            head.push_back(byte);
        }
        EXPECT_TRUE(head.starts_with("HTTP/1.1 101 "));
        // One masked text frame (zero masking key).
        constexpr std::array<char, 8> frame{'\x81', '\x82', '\0', '\0', '\0', '\0', 'g', 'o'};
        asio::write(client, asio::buffer(frame));
        // The server's Close: code 1011 followed by its reason.
        std::array<char, 4> close_head{};
        asio::read(client, asio::buffer(close_head));
        EXPECT_EQ(close_head[0], '\x88');
        EXPECT_EQ(close_head[2], '\x03');
        EXPECT_EQ(close_head[3], '\xf3');
        // SO_LINGER 0 turns close() into a reset instead of a Close answer.
        client.set_option(asio::socket_base::linger(true, 0));
        client.close();
    }
    server.finish();
    EXPECT_EQ(ruvia::app().stats().connection_failures_, failures_before + 1);
}

// Server permessage-deflate echoes messages of every size. Without context
// takeover the connection borrows the worker's shared codecs, so a repeated
// message compresses to the same frame; with opt-in takeover each direction
// keeps its own dictionary, so the repeat shrinks.
TEST(Ruvia, http1_websocket_deflate_echoes_with_shared_and_takeover_codecs) {
    using http1_websocket_test::noise_message;
    using http1_websocket_test::sample_message;
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    for (const bool takeover : {false, true}) {
        asio::ip::tcp::socket client(io);
        client.connect(server.endpoint());
        const std::string upgrade(std::string("GET ") + (takeover ? "/http1-websocket-deflate-takeover" : "/http1-websocket-deflate-echo") +
            " HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Connection: Upgrade\r\n"
            "Upgrade: websocket\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Extensions: permessage-deflate\r\n\r\n");
        asio::write(client, asio::buffer(upgrade));
        std::string head{};
        char byte{};
        while (!head.ends_with("\r\n\r\n")) {
            asio::read(client, asio::buffer(&byte, 1));
            head.push_back(byte);
        }
        EXPECT_TRUE(head.starts_with("HTTP/1.1 101 "));
        EXPECT_TRUE(head.find("permessage-deflate") != std::string::npos);
        EXPECT_TRUE((head.find("server_no_context_takeover") == std::string::npos) == takeover);
        ruvia::http_io_buffer peer_input;
        ruvia::websocket_connection peer(peer_input, {.message_limit_ = ruvia::protocol_byte_limit::unlimited(), .compression_ = {.enabled_ = true, .server_no_context_takeover_ = !takeover, .client_no_context_takeover_ = !takeover}, .role_ = ruvia::websocket_connection_role::client, .mask_key_generator_ = &http1_websocket_test::zero_mask});
        const auto flush = [&] {
            const std::string bytes_value(peer.output_plan().bytes());
            asio::write(client, asio::buffer(bytes_value));
            EXPECT_TRUE(peer.consume_output(bytes_value.size()) == ruvia::websocket_output_consume_status::drained);
        };
        // Returns the wire bytes of the echoed frame.
        const auto echo = [&](const std::string& payload) {
            EXPECT_TRUE(peer.submit_frame(ruvia::websocket_opcode::binary, payload) == ruvia::websocket_frame_submit_status::accepted);
            flush();
            std::size_t wire_bytes = 0;
            std::array<char, 16384> input{};
            for (;;) {
                if (const auto event = peer.next_event()) {
                    if (const auto* message = event->message()) {
                        EXPECT_TRUE(message->payload() == payload);
                        return wire_bytes;
                    }
                    // A heartbeat Ping queues its Pong.
                    flush();
                    continue;
                }
                const auto read = client.read_some(asio::buffer(input));
                wire_bytes += read;
                peer_input.append(std::string_view(input.data(), read));
            }
        };
        // Small, mid-size, past 64 KiB, incompressible, then small again.
        for (const auto& payload : {sample_message(32, 1), sample_message(4096, 2), sample_message(70'000, 3), noise_message(70'000), sample_message(32, 4)}) {
            static_cast<void>(echo(payload));
        }
        const auto repeated = sample_message(2000, 5);
        const auto first = echo(repeated);
        const auto second = echo(repeated);
        EXPECT_TRUE(takeover ? second < first : second == first);
        client.shutdown(asio::ip::tcp::socket::shutdown_send);
        std::array<char, 256> rest{};
        asio::error_code end;
        while (!end) {
            static_cast<void>(client.read_some(asio::buffer(rest), end));
        }
    }
    server.finish();
}

TEST(Ruvia, websocket_route_receive_limit_rejects_before_payload) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    constexpr std::string_view upgrade =
        "GET /http1-websocket-small-message HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    asio::write(client, asio::buffer(upgrade));
    std::string head;
    char byte;
    while (!head.ends_with("\r\n\r\n")) {
        asio::read(client, asio::buffer(&byte, 1));
        head.push_back(byte);
    }
    EXPECT_TRUE(head.starts_with("HTTP/1.1 101 "));
    const std::string declared("\x82\xfe\x01\x01\0\0\0\0", 8);
    asio::write(client, asio::buffer(declared));
    std::array<unsigned char, 4> close{};
    asio::read(client, asio::buffer(close));
    EXPECT_EQ(close[0], 0x88);
    EXPECT_EQ(close[1], 2);
    EXPECT_EQ((static_cast<unsigned>(close[2]) << 8) | close[3], 1009U);
    client.close();
    server.finish();
}

namespace http1_connect_websocket_tests {
struct observation final {
    std::mutex mutex_;
    std::string bytes_{};
    std::atomic<bool> finish_first_{};
    std::atomic<bool> ended_{};
    std::atomic<bool> retained_stable_{true};
};
const auto observed = std::make_shared<observation>();
[[maybe_unused]] const bool observation_registered = [] {
    ruvia::app().use_worker_state<std::shared_ptr<observation>>([] {
        return observed;
    });
    return true;
}();

class http1_tunnel_routes final {
    RUVIA_ROUTES_BEGIN(http1_tunnel_routes)
    RUVIA_CONNECT("http1-target.test:443", tunnel);
    RUVIA_ROUTES_END

    ruvia::task<void> tunnel(ruvia::context& context_value) {
        auto& observed_value = *context_value.worker_state<std::shared_ptr<observation>>();
        auto& tunnel_value = context_value.tunnel();
        if (observed_value.finish_first_) {
            co_await tunnel_value.finish();
        }
        std::optional<std::string> retained;
        while (auto bytes = co_await tunnel_value.read()) {
            {
                std::lock_guard lock(observed_value.mutex_);
                observed_value.bytes_.append(reinterpret_cast<const char*>(bytes->data()), bytes->size());
            }
            if (!retained) {
                retained.emplace(reinterpret_cast<const char*>(bytes->data()), bytes->size());
            }
            if (!observed_value.finish_first_) {
                auto output = tunnel_value.write(*bytes);
                co_await std::move(output);
            }
            observed_value.retained_stable_ = observed_value.retained_stable_ && retained->find_first_not_of('t') == std::string_view::npos;
        }
        observed_value.ended_ = true;
        co_await tunnel_value.finish();
    }
};

void exercise_connect(bool finish_first) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    {
        std::lock_guard lock(observed->mutex_);
        observed->bytes_.clear();
    }
    observed->finish_first_ = finish_first;
    observed->ended_ = false;
    observed->retained_stable_ = true;
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    const std::string initial_value(5007, 't');
    const std::string additional(100003, 't');
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        asio::steady_timer watchdog_value(io, std::chrono::seconds(5));
        watchdog_value.async_wait([&](std::error_code timeout) {
            if (!timeout) {
                ruvia::close_socket(client);
            }
        });
        try {
            const auto send = [&](std::string_view bytes_value) -> ruvia::task<void> {
                const auto result_value = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    asio::async_write(client, asio::buffer(bytes_value), std::move(handler));
                });
                if (result_value.code()) {
                    throw std::system_error(result_value.code());
                }
            };
            const std::string request(std::string("CONNECT HTTP1-TARGET.TEST:0443 HTTP/1.1\r\nHost: HTTP1-TARGET.TEST:0443\r\n\r\n") + initial_value);
            co_await send(request);
            std::string head{};
            char byte{};
            while (!head.ends_with("\r\n\r\n")) {
                const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(&byte, 1), std::move(handler));
                });
                if (read.code()) {
                    throw std::system_error(read.code());
                }
                head.push_back(byte);
            }
            EXPECT_TRUE(head.starts_with("HTTP/1.1 200 "));
            EXPECT_TRUE(head.find("Content-Length:") == std::string::npos);
            EXPECT_TRUE(head.find("Transfer-Encoding:") == std::string::npos);
            std::array<char, 4096> input{};
            std::string echoed{};
            if (!finish_first) {
                co_await send(additional);
                client.shutdown(asio::ip::tcp::socket::shutdown_send);
            }
            for (;;) {
                const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(input), std::move(handler));
                });
                if (read.code() == asio::error::eof) {
                    break;
                }
                if (read.code()) {
                    throw std::system_error(read.code());
                }
                echoed.append(input.data(), read.value());
            }
            EXPECT_TRUE(echoed == (finish_first ? std::string{} : std::string(initial_value) + additional));
            if (finish_first) {
                co_await send(additional);
                client.shutdown(asio::ip::tcp::socket::shutdown_send);
            }
        } catch (...) {
            failure = std::current_exception();
            ruvia::close_socket(client);
        }
        (void)watchdog_value.cancel();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    server.finish();
    ruvia::close_socket(client);
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_TRUE(observed->ended_ && observed->retained_stable_);
    {
        std::lock_guard lock(observed->mutex_);
        EXPECT_TRUE(observed->bytes_ == std::string(initial_value) + additional);
    }
}

class http1_interim_routes final {
    RUVIA_ROUTES_BEGIN(http1_interim_routes)
    RUVIA_GET("/http1-early-hints", hints);
    RUVIA_GET("/http1-cold-hints", cold_hints);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> hints(ruvia::context& context_value) {
        std::string link_value("</asset>; rel=preload");
        const std::array<ruvia::http_header_view, 1> links{{{"link", link_value}}};
        auto first = context_value.inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints, links));
        auto second = context_value.inform(ruvia::http_interim_response_head(ruvia::http_status::processing));
        link_value.assign("changed before starting the operation");
        if (context_value.request().protocol_version() == ruvia::http_protocol_version::http11) {
            ruvia::task_scope output(context_value.worker());
            const auto send_first = [&]() -> ruvia::task<void> {
                co_await std::move(first);
            };
            output.spawn(send_first());
            unsigned rejected = 0;
            for (unsigned attempt = 0; attempt < 2; ++attempt) {
                try {
                    co_await context_value.inform(ruvia::http_interim_response_head(ruvia::http_status::processing));
                } catch (const std::logic_error&) {
                    ++rejected;
                }
            }
            co_await output.join();
            if (rejected != 2) {
                throw std::logic_error("interim response output accepted concurrent operations");
            }
        } else {
            co_await std::move(first);
        }
        co_await std::move(second);
        co_return context_value.text("final");
    }

    ruvia::task<void> cold_hints(ruvia::context& context_value) {
        auto cold = context_value.inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
        auto another = context_value.inform(ruvia::http_interim_response_head(ruvia::http_status::processing));
        if (co_await context_value.stream().commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        co_await context_value.stream().write("cold-final");
        bool rejected_after_final = false;
        try {
            co_await std::move(cold);
        } catch (const std::logic_error&) {
            rejected_after_final = true;
        }
        if (!rejected_after_final) {
            throw std::logic_error("interim response started after final response commit");
        }
    }
};

// Sends one closing request and returns every byte the server wrote until EOF.
std::string exchange_closing_request(std::string_view request) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::http_server_fixture server;
    asio::ip::tcp::socket client(io);
    client.connect(server.endpoint());
    std::string received{};
    std::exception_ptr failure;
    auto run = [&]() -> ruvia::task<void> {
        asio::steady_timer watchdog_value(io, std::chrono::seconds(5));
        watchdog_value.async_wait([&](std::error_code timeout) {
            if (!timeout) {
                ruvia::close_socket(client);
            }
        });
        try {
            const auto written = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                asio::async_write(client, asio::buffer(request), std::move(handler));
            });
            if (written.code()) {
                throw std::system_error(written.code());
            }
            std::array<char, 4096> input{};
            for (;;) {
                const auto read = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                    client.async_read_some(asio::buffer(input), std::move(handler));
                });
                if (read.code() == asio::error::eof) {
                    break;
                }
                if (read.code()) {
                    throw std::system_error(read.code());
                }
                received.append(input.data(), read.value());
            }
        } catch (...) {
            failure = std::current_exception();
        }
        (void)watchdog_value.cancel();
        attachment.request_stop();
    };
    auto root = attachment.loop().submit(run()).take_value();
    io.run();
    std::move(root).take_value();
    ruvia::close_socket(client);
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
    return received;
}

TEST(Ruvia, http1_connect_routes_transfer_buffered_bytes_and_keep_receive_direction_after_send_fin) {
    exercise_connect(false);
    exercise_connect(true);
}

TEST(Ruvia, http1_interim_responses_reach_http11_clients_but_never_http10_clients) {
    const auto http11 = exchange_closing_request("GET /http1-early-hints HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(http11.starts_with("HTTP/1.1 103 "));
    EXPECT_TRUE(http11.find("link: </asset>; rel=preload\r\n") != std::string::npos);
    EXPECT_TRUE(http11.find("\r\n\r\nHTTP/1.1 102 ") != std::string::npos);
    EXPECT_TRUE(http11.find("\r\n\r\nHTTP/1.1 200 ") != std::string::npos);
    EXPECT_TRUE(http11.ends_with("final"));

    // RFC 9110 15.2: an HTTP/1.0 client would take the 1xx head as the final
    // response, so the server omits it and sends only the final response.
    const auto http10 = exchange_closing_request("GET /http1-early-hints HTTP/1.0\r\nHost: localhost\r\n\r\n");
    EXPECT_TRUE(http10.find(" 103 ") == std::string::npos);
    EXPECT_TRUE(http10.find(" 102 ") == std::string::npos);
    EXPECT_TRUE(std::string_view(http10).substr(0, http10.find("\r\n")).find(" 200 ") != std::string::npos);
    EXPECT_TRUE(http10.ends_with("final"));
}

TEST(Ruvia, http1_unstarted_interim_responses_do_not_block_the_final_response) {
    const auto response = exchange_closing_request("GET /http1-cold-hints HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200 "));
    EXPECT_TRUE(response.find(" 103 ") == std::string::npos);
    EXPECT_TRUE(response.find(" 102 ") == std::string::npos);
    EXPECT_TRUE(response.find("cold-final") != std::string::npos);
}

}  // namespace http1_connect_websocket_tests
