#include "realtime/websocket_runtime.h"

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <asio/ip/tcp.hpp>
#include <gtest/gtest.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_ref.h"
#include "transport/duplex_byte_transport.h"
#include "worker_task_fixture.h"

namespace {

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
                auto msg = co_await ws.read();
                if (!msg || !*msg) {
                    throw std::runtime_error("WebSocket message expected");
                }
                EXPECT_TRUE((co_await ws.send_borrowed(std::move(**msg))).has_value());
            }
            const auto eof = co_await ws.read();
            EXPECT_TRUE(eof.has_value() && !eof->has_value());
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
            EXPECT_TRUE((co_await ws.text("composed")).has_value());
            if (auto reply = co_await ws.read(); reply && *reply) {
                out.emplace((*reply)->text());
            }
            EXPECT_TRUE((co_await std::move(close)).has_value());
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
                const auto eof = co_await ws.read();
                EXPECT_TRUE(eof.has_value() && !eof->has_value());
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
            EXPECT_TRUE((co_await sess.close({.reason_ = "bye"})).has_value());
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
