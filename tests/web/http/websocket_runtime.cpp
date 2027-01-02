#include "realtime/websocket_runtime.h"

#include <chrono>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/steady_timer.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/http_client_types.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_ref.h"
#include "transport/duplex_byte_transport.h"
#include "worker_task_fixture.h"

namespace {

using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

std::pair<asio::ip::tcp::socket, asio::ip::tcp::socket> make_socket_pair(asio::io_context& io) {
    asio::ip::tcp::acceptor acc(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket client(io);
    client.connect(acc.local_endpoint());
    return {acc.accept(), std::move(client)};
}

}  // namespace

TEST(Ruvia, websocket_session_runs_over_caller_owned_tcp_sockets) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    auto [srv_sock, cli_sock] = make_socket_pair(io);

    std::optional<std::string> echoed;
    ruvia::websocket_termination srv_end{}, cli_end{};
    constexpr std::string_view close_reason = "independent close reason";

    auto serve = [](asio::ip::tcp::socket& sock, ruvia::websocket_termination& term, std::string_view reason) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> tr(sock);
        ruvia::websocket_runtime sess(tr.transport(), ruvia::worker_ref::current(), {});
        auto ws = sess.open();
        std::exception_ptr err;
        try {
            {
                auto unread = ws.read();
                (void)unread;
                const auto first = unwrap_client(co_await ws.read());
                if (!first) {
                    throw std::runtime_error("first WebSocket message expected");
                }
                EXPECT_EQ(first->text(), "first");
                auto msg = unwrap_client(co_await ws.read());
                if (!msg) {
                    throw std::runtime_error("WebSocket message expected");
                }
                auto close = sess.close();
                auto echo = ws.send_borrowed(std::move(*msg));
                EXPECT_THROW((void)co_await std::move(close), std::logic_error);
                check_client(co_await std::move(echo));
            }
            EXPECT_FALSE(unwrap_client(co_await ws.read()));
            EXPECT_TRUE(ws.peer_close_code() == ruvia::websocket_close_status::normal_closure && ws.peer_close_reason() == reason);
            term = ws.termination();
        } catch (...) {
            err = std::current_exception();
        }
        co_await sess.join();
        sock.close();
        if (err) {
            std::rethrow_exception(err);
        }
    };
    auto connect = [](asio::ip::tcp::socket& sock, std::optional<std::string>& out, ruvia::websocket_termination& term, std::string_view reason) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> tr(sock);
        ruvia::websocket_runtime sess(tr.transport(), ruvia::worker_ref::current(), {.protocol_ = {.role_ = ruvia::websocket_protocol_role::client}});
        auto ws = sess.open();
        std::exception_ptr err;
        try {
            auto close = [&sess, reason] {
                const std::string r(reason);
                return sess.close({.reason_ = r});
            }();
            auto first = ws.begin_text();
            auto stale = first.write("stale");
            check_client(co_await std::move(first).finish("first"));
            auto whole = ws.text("other");
            auto borrowed = ws.send_borrowed(ruvia::websocket_message::borrow(ruvia::websocket_opcode::text, "borrowed"));
            auto current = ws.begin_text();
            check_client(co_await current.write("com"));
            EXPECT_THROW((void)co_await std::move(whole), std::logic_error);
            EXPECT_THROW((void)co_await std::move(borrowed), std::logic_error);
            EXPECT_THROW((void)co_await std::move(stale), std::logic_error);
            check_client(co_await ws.ping("between"));
            check_client(co_await std::move(current).finish("posed"));
            auto reply = unwrap_client(co_await ws.read());
            if (!reply) {
                throw std::runtime_error("WebSocket reply expected");
            }
            out.emplace(reply->text());
            check_client(co_await std::move(close));
            term = ws.termination();
        } catch (...) {
            err = std::current_exception();
        }
        co_await sess.join();
        if (err) {
            std::rethrow_exception(err);
        }
    };
    ruvia::test::run_worker_tasks(att, serve(srv_sock, srv_end, close_reason), connect(cli_sock, echoed, cli_end, close_reason));
    EXPECT_TRUE(echoed == "composed" && srv_end == ruvia::websocket_termination::peer_close && cli_end == ruvia::websocket_termination::local_close);
}

TEST(Ruvia, websocket_expired_operations_preserve_buffered_input_and_do_not_send_frames) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment att(io);
    auto [client, peer] = make_socket_pair(io);
    auto run = [](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {.protocol_ = {.role_ = ruvia::websocket_protocol_role::client}, .initial_bytes_ = "\x81\x02ok"});
        auto ws = session.open();
        const ruvia::operation_options expired{.timeout_ = ruvia::operation_timeout(ruvia::operation_timeout::clock_type::time_point{})};
        const auto read = co_await ws.read(expired);
        EXPECT_TRUE(!read && read.error() == std::errc::timed_out);
        const auto write = co_await ws.text("lost", {}, expired);
        EXPECT_TRUE(!write && write.error() == std::errc::timed_out);
        const auto close = co_await ws.close({}, expired);
        EXPECT_TRUE(!close && close.error() == std::errc::timed_out);
        EXPECT_TRUE(ws.connected());
        EXPECT_EQ(ws.bytes_sent(), 0U);
        const auto next = co_await ws.read({.timeout_ = std::chrono::seconds(1)});
        EXPECT_TRUE(next && *next && (*next)->text() == "ok");
        co_await session.join();
    };
    ruvia::test::run_worker_tasks(att, run(client));
    EXPECT_EQ(peer.available(), 0U);
}

TEST(Ruvia, websocket_native_client_reports_eof_before_peer_close) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment att(io);
    auto [client, peer] = make_socket_pair(io);
    peer.shutdown(asio::ip::tcp::socket::shutdown_send);
    auto run = [](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {.protocol_ = {.role_ = ruvia::websocket_protocol_role::client}});
        auto ws = session.open();
        const auto expected = ruvia::make_error_code(ruvia::http_client_errc::websocket_eof_before_close);
        const auto read = co_await ws.read({.timeout_ = std::chrono::seconds(1)});
        EXPECT_TRUE(!read && read.error() == expected);
        EXPECT_EQ(ws.termination(), ruvia::websocket_termination::eof);
        const auto close = co_await ws.close();
        EXPECT_TRUE(!close && close.error() == expected);
        co_await session.join();
    };
    ruvia::test::run_worker_tasks(att, run(client));
}

TEST(Ruvia, websocket_cancelled_read_leaves_queued_eof_for_the_next_read) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment att(io);
    auto [server, peer] = make_socket_pair(io);
    peer.shutdown(asio::ip::tcp::socket::shutdown_send);
    server.wait(asio::ip::tcp::socket::wait_read);
    auto serve = [](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {});
        auto ws = session.open();
        ruvia::stop_source stop;
        ruvia::task_group reads(ws.worker());
        // Start the read with FIN already available, but cancel on the same
        // worker before Asio dispatches its completion.
        reads.spawn([](ruvia::websocket& connection, ruvia::stop_token token) -> ruvia::task<void> {
            const auto result = co_await connection.read({.stop_token_ = token});
            EXPECT_TRUE(!result && result.error() == std::errc::operation_canceled);
        }(ws, stop.token()));
        stop.request_stop();
        co_await reads.join();
        EXPECT_TRUE(ws.connected());
        const auto next = co_await ws.read({.timeout_ = std::chrono::seconds(1)});
        EXPECT_TRUE(next && !*next);
        EXPECT_EQ(ws.termination(), ruvia::websocket_termination::eof);
        co_await session.join();
    };
    ruvia::test::run_worker_tasks(att, serve(server));
}

TEST(Ruvia, websocket_cancelled_read_preserves_the_peer_close_reply) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment att(io);
    auto [server, peer] = make_socket_pair(io);
    auto serve = [](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {.initial_bytes_ = "\x88\x80mask"});
        auto ws = session.open();
        ruvia::stop_source stop;
        ruvia::task_group reads(ws.worker());
        // The peer Close is buffered, so the first suspension is the
        // automatic reply. Stop before Asio dispatches its completion.
        reads.spawn([](ruvia::websocket& connection, ruvia::stop_token token) -> ruvia::task<void> {
            const auto result = co_await connection.read({.stop_token_ = token});
            EXPECT_TRUE(!result && result.error() == std::errc::operation_canceled);
        }(ws, stop.token()));
        stop.request_stop();
        co_await reads.join();
        EXPECT_EQ(ws.termination(), ruvia::websocket_termination::peer_close);
        co_await session.join();
        socket.close();
    };
    ruvia::test::run_worker_tasks(att, serve(server));
    std::string wire;
    std::error_code ec;
    asio::read(peer, asio::dynamic_buffer(wire), ec);
    EXPECT_EQ(ec, asio::error::eof);
    EXPECT_EQ(wire, std::string_view("\x88\x00", 2));
}

TEST(Ruvia, websocket_cancelled_write_counts_the_transmitted_frame_prefix) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment att(io);
    auto [server, peer] = make_socket_pair(io);
    server.set_option(asio::socket_base::send_buffer_size(16384));
    peer.set_option(asio::socket_base::receive_buffer_size(65536));
    auto serve = [](asio::ip::tcp::socket& socket, asio::ip::tcp::socket& receiver) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {});
        auto ws = session.open();
        ruvia::stop_source stop;
        ruvia::task_group writes(ws.worker());
        writes.spawn([](ruvia::websocket& connection, ruvia::stop_token token) -> ruvia::task<void> {
            const auto result = co_await connection.binary(std::string(4 * 1024 * 1024, 'x'), {}, {.timeout_ = std::chrono::seconds(5), .stop_token_ = token});
            EXPECT_TRUE(!result && result.error() == std::errc::operation_canceled);
        }(ws, stop.token()));
        // Read past a single Asio write step, then leave the rest blocked.
        std::string prefix(128 * 1024, '\0');
        const auto read = co_await ruvia::async_asio<std::size_t>([&receiver, &prefix](auto handler) {
            asio::async_read(receiver, asio::buffer(prefix), std::move(handler));
        });
        stop.request_stop();
        co_await writes.join();
        EXPECT_FALSE(read.code()) << read.code();
        EXPECT_EQ(ws.termination(), ruvia::websocket_termination::aborted);
        EXPECT_GE(ws.bytes_sent(), 65536U);
        EXPECT_LT(ws.bytes_sent(), 4U * 1024 * 1024);
        const auto next = co_await ws.text("new");
        EXPECT_TRUE(!next && next.error() == std::errc::not_connected);
        co_await session.join();
    };
    ruvia::test::run_worker_tasks(att, serve(server, peer));
}

TEST(Ruvia, websocket_cancelled_final_fragment_cannot_absorb_the_next_message) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment att(io);
    auto [server, peer] = make_socket_pair(io);
    auto serve = [](asio::ip::tcp::socket& socket) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {});
        auto ws = session.open();
        ruvia::stop_source stop;
        auto message = ws.begin_text();
        check_client(co_await message.write("part"));
        auto finish = std::move(message).finish("end", {.stop_token_ = stop.token()});
        stop.request_stop();
        const auto cancelled = co_await std::move(finish);
        EXPECT_TRUE(!cancelled && cancelled.error() == std::errc::operation_canceled);
        EXPECT_EQ(ws.termination(), ruvia::websocket_termination::aborted);
        const auto next = co_await ws.text("new");
        EXPECT_TRUE(!next && next.error() == std::errc::not_connected);
        co_await session.join();
    };
    ruvia::test::run_worker_tasks(att, serve(server));
    ASSERT_FALSE(server.is_open());
    std::string wire;
    std::error_code ec;
    asio::read(peer, asio::dynamic_buffer(wire), ec);
    EXPECT_EQ(ec, asio::error::eof);
    EXPECT_EQ(wire, "\x01\x04part");
}

TEST(Ruvia, websocket_session_closes_native_transport_after_protocol_failure) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    auto [srv_sock, cli_sock] = make_socket_pair(io);
    // An unmasked client frame must fail the connection without waiting
    // for another read, a peer Close or destruction of the socket owner.
    asio::write(cli_sock, asio::buffer(std::string_view("\x81\x00", 2)));
    auto serve = [](asio::ip::tcp::socket& server) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(server);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {});
        auto ws = session.open();
        const auto read = co_await ws.read();
        EXPECT_TRUE(read.has_value() && !read->has_value());
        EXPECT_EQ(ws.termination(), ruvia::websocket_termination::protocol_error);
        EXPECT_FALSE(server.is_open());
        co_await session.join();
    };
    ruvia::test::run_worker_tasks(att, serve(srv_sock));
    ASSERT_FALSE(srv_sock.is_open());
    std::string response;
    std::error_code ec;
    asio::read(cli_sock, asio::dynamic_buffer(response), ec);
    EXPECT_EQ(ec, asio::error::eof);
    EXPECT_EQ(response, "\x88\x02\x03\xea");
}

TEST(Ruvia, websocket_close_without_open_bounds_the_peer_handshake) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment att(io);
    auto [server, peer] = make_socket_pair(io);
    // A silent peer must not hold close() open. EOF from the watchdog is
    // distinguishable from the configured handshake timeout.
    asio::steady_timer watchdog(io, std::chrono::seconds(2));
    watchdog.async_wait([&peer](std::error_code error) {
        if (!error) {
            std::error_code ignored;
            peer.close(ignored);
        }
    });
    auto serve = [](asio::ip::tcp::socket& socket, asio::steady_timer& timer) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {.lifecycle_ = {.close_handshake_timeout_ = std::chrono::milliseconds(20)}});
        const auto result = co_await session.close();
        timer.cancel();
        EXPECT_TRUE(!result && result.error() == std::errc::timed_out);
        EXPECT_FALSE(socket.is_open());
        co_await session.join();
    };
    ruvia::test::run_worker_tasks(att, serve(server, watchdog));
}

TEST(Ruvia, websocket_session_retires_unawaited_close_and_join_cold_tasks_on_teardown) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto att = ruvia::worker_attachment(io);
    auto [srv_sock, cli_sock] = make_socket_pair(io);

    auto serve = [](asio::ip::tcp::socket& sock) -> ruvia::task<void> {
        std::optional<ruvia::task<tl::expected<void, std::error_code>>> drop_c, await_c;
        std::optional<ruvia::task<void>> drop_j, await_j;
        {
            ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> tr(sock);
            ruvia::websocket_runtime sess(tr.transport(), ruvia::worker_ref::current(), {});
            auto ws = sess.open();
            auto pre_c = sess.close({.reason_ = "pre-join"});
            auto pre_j = sess.join();
            drop_c.emplace(sess.close({.reason_ = "drop"}));
            drop_j.emplace(sess.join());
            await_c.emplace(sess.close({.reason_ = "await"}));
            await_j.emplace(sess.join());
            std::exception_ptr err;
            try {
                EXPECT_FALSE(unwrap_client(co_await ws.read()));
            } catch (...) {
                err = std::current_exception();
            }
            co_await sess.join();
            sock.close();
            if (err) {
                std::rethrow_exception(err);
            }
            EXPECT_THROW((void)co_await std::move(pre_c), std::logic_error);
            EXPECT_THROW(co_await std::move(pre_j), std::logic_error);
            EXPECT_THROW((void)co_await sess.close(), std::logic_error);
            EXPECT_THROW(co_await sess.join(), std::logic_error);
        }
        EXPECT_THROW((void)co_await std::move(*await_c), std::logic_error);
        EXPECT_THROW(co_await std::move(*await_j), std::logic_error);
        drop_c.reset();
        drop_j.reset();

        asio::ip::tcp::socket unopened(sock.get_executor());
        std::optional<ruvia::task<tl::expected<void, std::error_code>>> uc, udc;
        std::optional<ruvia::task<void>> uj, udj;
        {
            ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> tr(unopened);
            ruvia::websocket_runtime sess(tr.transport(), ruvia::worker_ref::current(), {});
            uc.emplace(sess.close());
            uj.emplace(sess.join());
            udc.emplace(sess.close());
            udj.emplace(sess.join());
        }
        EXPECT_THROW((void)co_await std::move(*uc), std::logic_error);
        EXPECT_THROW(co_await std::move(*uj), std::logic_error);
        udc.reset();
        udj.reset();
    };
    auto connect = [](asio::ip::tcp::socket& sock) -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> tr(sock);
        ruvia::websocket_runtime sess(tr.transport(), ruvia::worker_ref::current(), {.protocol_ = {.role_ = ruvia::websocket_protocol_role::client}});
        (void)sess.open();
        std::exception_ptr err;
        try {
            check_client(co_await sess.close({.reason_ = "bye"}));
        } catch (...) {
            err = std::current_exception();
        }
        co_await sess.join();
        if (err) {
            std::rethrow_exception(err);
        }
    };
    ruvia::test::run_worker_tasks(att, serve(srv_sock), connect(cli_sock));
}
