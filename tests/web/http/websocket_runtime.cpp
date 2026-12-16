#include "ruvia/websocket_runtime.h"

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <asio/ip/tcp.hpp>
#include <gtest/gtest.h>

#include "ruvia/duplex_byte_transport.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_ref.h"
#include "worker_task_fixture.h"

// Both ends of one loopback TCP connection run the public session over the
// caller's own sockets: framing, masking, the close handshake and teardown
// need no server route or HTTP client.
TEST(Ruvia, websocket_session_runs_over_caller_owned_tcp_sockets) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket client_socket(io);
    client_socket.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();

    std::optional<std::string> echoed;
    ruvia::websocket_termination server_end{};
    ruvia::websocket_termination client_end{};
    const std::string_view close_reason = "independent close reason";
    auto serve = [&server_socket, &server_end, close_reason]() -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(server_socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {});
        auto websocket = session.open();
        std::exception_ptr failure;
        try {
            {
                // Creating a read does not reserve the lane for a cold task.
                auto unread = websocket.read();
                auto message = co_await websocket.read();
                if (!message) {
                    throw std::runtime_error("WebSocket message expected");
                }
                co_await websocket.send_borrowed(std::move(*message));
            }
            EXPECT_FALSE(co_await websocket.read());
            EXPECT_EQ(websocket.peer_close_code(), std::optional<ruvia::websocket_close_code>(ruvia::websocket_close_status::normal_closure));
            EXPECT_EQ(websocket.peer_close_reason(), close_reason);
            server_end = websocket.termination();
        } catch (...) {
            failure = std::current_exception();
        }
        co_await session.join();
        // The ended session leaves the borrowed socket to its owner; the
        // server closes the TCP connection first (RFC 6455 section 7.1.1).
        server_socket.close();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto connect = [&client_socket, &echoed, &client_end, close_reason]() -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(client_socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {.protocol_ = {.role_ = ruvia::websocket_protocol_role::client}});
        auto websocket = session.open();
        std::exception_ptr failure;
        try {
            auto close = [&session, close_reason] {
                const std::string reason(close_reason);
                return session.close({.reason_ = reason});
            }();
            co_await websocket.text("composed");
            if (auto reply = co_await websocket.read()) {
                echoed.emplace(reply->text());
            }
            co_await std::move(close);
            client_end = websocket.termination();
        } catch (...) {
            failure = std::current_exception();
        }
        co_await session.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, serve(), connect());

    EXPECT_EQ(echoed, "composed");
    EXPECT_EQ(server_end, ruvia::websocket_termination::peer_close);
    EXPECT_EQ(client_end, ruvia::websocket_termination::local_close);
}

TEST(Ruvia, websocket_session_retires_unawaited_close_and_join_cold_tasks_on_teardown) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor acceptor(io, {asio::ip::address_v4::loopback(), 0});
    asio::ip::tcp::socket client_socket(io);
    client_socket.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();

    auto serve = [&server_socket]() -> ruvia::task<void> {
        std::optional<ruvia::task<void>> dropped_close_after_destroy;
        std::optional<ruvia::task<void>> dropped_join_after_destroy;
        std::optional<ruvia::task<void>> awaited_close_after_destroy;
        std::optional<ruvia::task<void>> awaited_join_after_destroy;
        {
            ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(server_socket);
            ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {});
            auto websocket = session.open();

            auto cold_close_after_join = session.close({.reason_ = "unstarted-before-join"});
            auto cold_join_after_join = session.join();
            dropped_close_after_destroy.emplace(session.close({.reason_ = "dropped-after-destroy"}));
            dropped_join_after_destroy.emplace(session.join());
            awaited_close_after_destroy.emplace(session.close({.reason_ = "awaited-after-destroy"}));
            awaited_join_after_destroy.emplace(session.join());

            std::exception_ptr failure;
            try {
                EXPECT_FALSE(co_await websocket.read());
            } catch (...) {
                failure = std::current_exception();
            }
            co_await session.join();
            server_socket.close();
            if (failure) {
                std::rethrow_exception(failure);
            }

            // Once join() seals and closes the session scopes, unstarted cold tasks are retired.
            EXPECT_THROW(co_await std::move(cold_close_after_join), std::logic_error);
            EXPECT_THROW(co_await std::move(cold_join_after_join), std::logic_error);
            EXPECT_THROW(co_await session.close(), std::logic_error);
            EXPECT_THROW(co_await session.join(), std::logic_error);
        }

        // After websocket_runtime and its transport adapter are destroyed, awaiting or
        // dropping previously created cold tasks touches no freed session state.
        EXPECT_THROW(co_await std::move(*awaited_close_after_destroy), std::logic_error);
        EXPECT_THROW(co_await std::move(*awaited_join_after_destroy), std::logic_error);
        dropped_close_after_destroy.reset();
        dropped_join_after_destroy.reset();

        // Also verify an unopened websocket_runtime retires unawaited cold tasks in its destructor.
        asio::ip::tcp::socket unopened_socket(server_socket.get_executor());
        std::optional<ruvia::task<void>> unopened_awaited_close;
        std::optional<ruvia::task<void>> unopened_awaited_join;
        std::optional<ruvia::task<void>> unopened_dropped_close;
        std::optional<ruvia::task<void>> unopened_dropped_join;
        {
            ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> unopened_transport(unopened_socket);
            ruvia::websocket_runtime unopened_session(unopened_transport.transport(), ruvia::worker_ref::current(), {});
            unopened_awaited_close.emplace(unopened_session.close());
            unopened_awaited_join.emplace(unopened_session.join());
            unopened_dropped_close.emplace(unopened_session.close());
            unopened_dropped_join.emplace(unopened_session.join());
        }
        EXPECT_THROW(co_await std::move(*unopened_awaited_close), std::logic_error);
        EXPECT_THROW(co_await std::move(*unopened_awaited_join), std::logic_error);
        unopened_dropped_close.reset();
        unopened_dropped_join.reset();
    };

    auto connect = [&client_socket]() -> ruvia::task<void> {
        ruvia::native_duplex_byte_transport<asio::ip::tcp::socket> transport(client_socket);
        ruvia::websocket_runtime session(transport.transport(), ruvia::worker_ref::current(), {.protocol_ = {.role_ = ruvia::websocket_protocol_role::client}});
        auto websocket = session.open();
        (void)websocket;
        std::exception_ptr failure;
        try {
            co_await session.close({.reason_ = "bye"});
        } catch (...) {
            failure = std::current_exception();
        }
        co_await session.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };

    ruvia::test::run_worker_tasks(attachment, serve(), connect());
}
