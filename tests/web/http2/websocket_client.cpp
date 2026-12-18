#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/redirect_error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_client.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/worker_signal.h"
#include "support/http2_hpack_fixture.h"
#include "worker_task_fixture.h"
namespace http2_websocket_client_tests {
void exercise_client(bool reset_peer, bool secure = false) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::optional<ruvia::test::tls_identity> identity;
    if (secure) {
        identity.emplace("localhost");
        SSL_CTX_set_alpn_select_cb(identity->context_.native_handle(), [](SSL*, const unsigned char** selected, unsigned char* selected_size, const unsigned char* offered, unsigned int offered_size, void*) {
            static constexpr unsigned char protocols[]{2, 'h', '2'};
            unsigned char* protocol = nullptr;
            if (SSL_select_next_proto(&protocol, selected_size, protocols, sizeof(protocols), offered, offered_size) != OPENSSL_NPN_NEGOTIATED) {
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
            *selected = protocol;
            return SSL_TLSEXT_ERR_OK;
        }, nullptr);
    }
    std::exception_ptr peer_failure;
    bool saw_extended_connect = false;
    bool saw_client_end = false;
    unsigned messages = 0;
    const std::string large(2200000, 'a');
    const auto serve_stream = [&](auto& socket) -> asio::awaitable<void> {
        auto connection = ruvia::http2_connection::server();
        ruvia::http_io_buffer websocket_input;
        std::optional<ruvia::websocket_protocol> websocket;
        std::optional<ruvia::http_stream_request_head_event> request_lease;
        std::string outbound{};
        bool finish_value = false;
        bool ended = false;
        std::array<char, 16384> bytes_value{};
        std::string wire;
        for (;;) {
            while (!outbound.empty()) {
                const auto count = (std::min<std::size_t>)(outbound.size(), 16384);
                const auto result_value = connection.submit_data(1, std::string_view(outbound.data(), count), ruvia::http_stream_end::keep_open, count);
                EXPECT_TRUE(result_value.status_ == ruvia::http_data_submit_status::complete || result_value.status_ == ruvia::http_data_submit_status::backpressured);
                outbound.erase(0, result_value.consumed_bytes_);
                if (result_value.status_ != ruvia::http_data_submit_status::complete) {
                    break;
                }
            }
            if (finish_value && outbound.empty() && !ended) {
                const auto result_value = connection.submit_data(1, {}, ruvia::http_stream_end::end_stream, 0);
                EXPECT_TRUE(result_value.status_ == ruvia::http_data_submit_status::complete);
                EXPECT_EQ(result_value.consumed_bytes_, std::size_t{0});
                ended = result_value.status_ == ruvia::http_data_submit_status::complete;
            }
            if (connection.wants_write()) {
                ruvia::test::drain_output(connection, wire);
                co_await asio::async_write(socket, asio::buffer(wire), asio::use_awaitable);
            }
            if (saw_client_end || (reset_peer && websocket)) {
                co_return;
            }
            const auto count = co_await socket.async_read_some(asio::buffer(bytes_value), asio::use_awaitable);
            const auto input = std::string_view(bytes_value.data(), count);
            for (;;) {
                const auto fed = connection.feed(input);
                EXPECT_TRUE(fed != ruvia::http2_feed_status::protocol_failure);
                while (auto event = connection.next_event()) {
                    if (auto* request = event->request_head()) {
                        const auto built_request = request->build_request();
                        EXPECT_TRUE(built_request.header("x-client") == "unified");
                        const auto request_view = request->request_view();
                        saw_extended_connect = request_view.method_ == "CONNECT" && request_view.protocol_ == "websocket";
                        const auto validation = connection.validate_websocket_handshake(request->stream_id(), built_request);
                        const auto submitted = connection.submit_websocket_handshake(request->stream_id(), built_request, validation, {.deflate_ = {.enabled_ = true}});
                        if (!submitted) {
                            throw std::runtime_error("HTTP/2 WebSocket handshake failed");
                        }
                        websocket.emplace(websocket_input, ruvia::websocket_protocol_options{.compression_ = submitted->compression()});
                        if (reset_peer) {
                            EXPECT_TRUE(connection.submit_reset(1, ruvia::http2_error_code::cancel) == ruvia::http_submit_status::accepted);
                        }
                        request_lease.emplace(std::move(*request));
                    } else if (auto* data = event->data(); data != nullptr && data->kind() == ruvia::http_stream_data_kind::tunnel) {
                        websocket_input.append(data->text());
                        (void)std::move(*data).take_credit();
                        while (auto ws_event = websocket->next_event()) {
                            if (auto* message = ws_event->message()) {
                                ++messages;
                                EXPECT_EQ(message->text(), std::string_view(large));
                                EXPECT_TRUE(websocket->submit_frame(ruvia::websocket_opcode::binary, message->text()) == ruvia::websocket_frame_submit_status::accepted);
                            } else if (ws_event->close()) {
                                finish_value = true;
                            } else if (ws_event->protocol_error()) {
                                throw std::runtime_error("invalid tunneled WebSocket frame");
                            }
                            const auto output = websocket->output_plan();
                            outbound.append(output.frame_text());
                            (void)websocket->consume_output(output.frame_text().size());
                            if (finish_value) {
                                break;
                            }
                        }
                    } else if (event->tunnel_end()) {
                        saw_client_end = true;
                    }
                }
                if (fed != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
        }
    };
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await peer.async_accept(asio::use_awaitable);
        if (identity) {
            asio::ssl::stream<asio::ip::tcp::socket> stream(std::move(socket), identity->context_);
            co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            const unsigned char* selected = nullptr;
            unsigned int selected_size = 0;
            SSL_get0_alpn_selected(stream.native_handle(), &selected, &selected_size);
            EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(selected), selected_size), std::string_view("h2"));
            co_await serve_stream(stream);
        } else {
            co_await serve_stream(socket);
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
    });
    bool reset_observed = false;
    const auto run = [&]() -> ruvia::task<void> {
        const std::array<ruvia::http_header_view, 1> headers{{{"X-Client", "unified"}}};
        const std::string base_url(std::string(secure ? "https://127.0.0.1:" : "http://127.0.0.1:") + std::string(std::to_string(peer.local_endpoint().port())));
        ruvia::http_client_config config{.base_url_ = base_url, .write_timeout_ = std::chrono::milliseconds(2000), .read_timeout_ = std::chrono::milliseconds(2000), .versions_ = ruvia::http_client_versions{.http1_ = false}};
        if (identity) {
            config.tls_.ca_file_ = identity->ca_file_;
            config.tls_.server_name_ = "localhost";
        }
        ruvia::http_client client(attachment.loop(), config);
        std::exception_ptr failure;
        try {
            auto websocket = (co_await client.executor().websocket("/").append_headers(headers).deflate({.compression_ = {.enabled_ = true}}).connect()).value();
            auto& client_task = websocket;
            if (reset_peer) {
                (void)co_await client_task.read();
            } else {
                for (const bool compress : {false, true}) {
                    co_await client_task.binary(std::as_bytes(std::span(std::string_view(large))), {.compress_ = compress});
                    const auto echo = co_await client_task.read();
                    EXPECT_TRUE(echo.has_value());
                    if (echo) {
                        EXPECT_EQ(echo->text(), std::string_view(large));
                    }
                }
                co_await client_task.close({});
            }
        } catch (const std::system_error&) {
            reset_observed = true;
            if (!reset_peer) {
                failure = std::current_exception();
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        peer.close();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
    EXPECT_TRUE(saw_extended_connect);
    if (reset_peer) {
        EXPECT_TRUE(reset_observed);
    } else {
        EXPECT_EQ(messages, 2U);
        EXPECT_TRUE(saw_client_end);
    }
}

enum class closing_peer : std::uint8_t { clean_release,
    no_close,
    no_close_after_end,
    cancel_after_close,
    error_after_close,
    error_after_end,
    end_without_close };

void exercise_closing_peer(closing_peer behavior) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::exception_ptr peer_failure;
    bool received_close = false;
    bool released_request = false;
    std::vector<ruvia::http2_frame_type> terminal_frames{};
    bool received_end_stream = false;
    std::optional<ruvia::http2_error_code> reset_error;
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await peer.async_accept(asio::use_awaitable);
        auto connection = ruvia::http2_connection::server();
        std::optional<ruvia::http_stream_request_head_event> request;
        ruvia::http_io_buffer websocket_input;
        std::optional<ruvia::websocket_protocol> websocket;
        std::array<char, 16384> input{};
        std::string output{};
        for (;;) {
            if (connection.wants_write()) {
                ruvia::test::drain_output(connection, output);
                co_await asio::async_write(socket, asio::buffer(output), asio::use_awaitable);
            }
            const auto count = co_await socket.async_read_some(asio::buffer(input), asio::use_awaitable);
            const auto bytes_value = std::string_view(input.data(), count);
            for (;;) {
                const auto fed = connection.feed(bytes_value);
                EXPECT_TRUE(fed != ruvia::http2_feed_status::protocol_failure);
                while (auto event = connection.next_event()) {
                    if (auto* head = event->request_head()) {
                        const auto built_request = head->build_request();
                        const auto validation = connection.validate_websocket_handshake(head->stream_id(), built_request);
                        const auto submitted = connection.submit_websocket_handshake(head->stream_id(), built_request, validation);
                        EXPECT_TRUE(submitted.has_value());
                        request.emplace(std::move(*head));
                        websocket.emplace(websocket_input);
                    } else if (auto* data = event->data(); data != nullptr && data->kind() == ruvia::http_stream_data_kind::tunnel) {
                        websocket_input.append(data->text());
                        (void)std::move(*data).take_credit();
                        while (auto frame = websocket->next_event()) {
                            if (const auto* close = frame->close()) {
                                received_close = true;
                                EXPECT_EQ(close->close_code(), ruvia::websocket_close_status::normal_closure);
                                EXPECT_EQ(close->reason(), std::string_view("complete"));
                                break;
                            }
                            EXPECT_TRUE(frame->protocol_error() == nullptr);
                        }
                    }
                }
                if (fed != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
            if (!received_close) {
                continue;
            }
            if (behavior != closing_peer::no_close && behavior != closing_peer::no_close_after_end && behavior != closing_peer::end_without_close) {
                const auto close = websocket->output_plan();
                EXPECT_TRUE(!close.frame_text().empty());
                EXPECT_TRUE(connection.submit_data(1, close.frame_text(), ruvia::http_stream_end::keep_open, 65535).status_ == ruvia::http_data_submit_status::complete);
                (void)websocket->consume_output(close.frame_text().size());
            }
            if (behavior == closing_peer::clean_release || behavior == closing_peer::end_without_close || behavior == closing_peer::no_close_after_end || behavior == closing_peer::error_after_end) {
                EXPECT_TRUE(connection.submit_data(1, {}, ruvia::http_stream_end::end_stream, 65535).status_ == ruvia::http_data_submit_status::complete);
            }
            // Publish the DATA/END_STREAM before resetting the half-open stream.
            // Its half-open retirement emits NO_ERROR, in the same socket write.
            ruvia::test::drain_output(connection, output);
            if (behavior == closing_peer::clean_release || behavior == closing_peer::no_close || behavior == closing_peer::no_close_after_end) {
                EXPECT_TRUE(connection.submit_reset(1, ruvia::http2_error_code::no_error) == ruvia::http_submit_status::accepted);
                released_request = true;
            } else if (behavior != closing_peer::end_without_close) {
                const auto error = behavior == closing_peer::cancel_after_close ? ruvia::http2_error_code::cancel : ruvia::http2_error_code::protocol_error;
                EXPECT_TRUE(connection.submit_reset(1, error) == ruvia::http_submit_status::accepted);
            }
            std::string retirement{};
            ruvia::test::drain_output(connection, retirement);
            output.append(retirement);
            for (std::size_t offset = 0; offset < output.size();) {
                const auto header_value = ruvia::parse_http2_frame_header(ruvia::as_bytes(std::string_view(output.data() + offset, ruvia::http2_frame_header_bytes)));
                EXPECT_TRUE(header_value.has_value());
                if (header_value->stream_id_ == 1) {
                    terminal_frames.push_back(static_cast<ruvia::http2_frame_type>(header_value->type_));
                    if (header_value->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data) && (header_value->flags_ & 0x1U) != 0) {
                        received_end_stream = true;
                    }
                    if (header_value->type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream)) {
                        EXPECT_EQ(header_value->length_, std::uint32_t{4});
                        const auto* code = output.data() + offset + ruvia::http2_frame_header_bytes;
                        const auto error = (std::uint32_t(static_cast<unsigned char>(code[0])) << 24) | (std::uint32_t(static_cast<unsigned char>(code[1])) << 16) | (std::uint32_t(static_cast<unsigned char>(code[2])) << 8) | std::uint32_t(static_cast<unsigned char>(code[3]));
                        reset_error = static_cast<ruvia::http2_error_code>(error);
                    }
                }
                offset += ruvia::http2_frame_header_bytes + header_value->length_;
            }
            co_await asio::async_write(socket, asio::buffer(output), asio::use_awaitable);
            co_return;
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
    });
    bool protocol_error = false;
    bool close_completed = false;
    const auto run = [&]() -> ruvia::task<void> {
        const std::string base_url("http://127.0.0.1:" + std::string(std::to_string(peer.local_endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = base_url, .versions_ = ruvia::http_client_versions{.http1_ = false}});
        std::exception_ptr failure;
        try {
            auto websocket = (co_await client.executor().websocket("/").connect()).value();
            auto& client_task = websocket;
            co_await client_task.close({.code_ = ruvia::websocket_close_status::normal_closure, .reason_ = "complete"});
            close_completed = client_task.termination() == ruvia::websocket_termination::local_close;
            protocol_error = client_task.termination() == ruvia::websocket_termination::eof;
        } catch (const std::system_error&) {
            protocol_error = true;
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
    EXPECT_TRUE(received_close);
    EXPECT_TRUE(close_completed == (behavior == closing_peer::clean_release));
    EXPECT_TRUE(protocol_error == (behavior != closing_peer::clean_release));
    if (behavior == closing_peer::clean_release) {
        EXPECT_TRUE(released_request);
        EXPECT_EQ(terminal_frames.size(), std::size_t{3});
        EXPECT_TRUE(terminal_frames[0] == ruvia::http2_frame_type::data);
        EXPECT_TRUE(terminal_frames[1] == ruvia::http2_frame_type::data);
        EXPECT_TRUE(terminal_frames[2] == ruvia::http2_frame_type::rst_stream);
        EXPECT_TRUE(received_end_stream);
        EXPECT_TRUE(reset_error == ruvia::http2_error_code::no_error);
    }
    if (behavior == closing_peer::cancel_after_close) {
        EXPECT_TRUE(reset_error == ruvia::http2_error_code::cancel);
    } else if (behavior == closing_peer::error_after_close || behavior == closing_peer::error_after_end) {
        EXPECT_TRUE(reset_error == ruvia::http2_error_code::protocol_error);
    } else if (behavior == closing_peer::no_close) {
        EXPECT_TRUE(reset_error == ruvia::http2_error_code::no_error);
        EXPECT_TRUE(!received_end_stream);
    } else if (behavior == closing_peer::no_close_after_end) {
        EXPECT_TRUE(released_request);
        EXPECT_TRUE(reset_error == ruvia::http2_error_code::no_error);
        EXPECT_TRUE(received_end_stream);
    }
    if (behavior == closing_peer::error_after_end) {
        EXPECT_TRUE(received_end_stream);
    }
}

enum class handshake_end : std::uint8_t { close_on_data,
    close_without_end_stream,
    end_on_headers };

// The peer answers the Extended CONNECT in one write: either 200 HEADERS
// followed by DATA carrying its Close frame and END_STREAM (RFC 8441 section 5
// orderly close), or 200 HEADERS that themselves carry END_STREAM. It then
// waits for the client connection to retire after shutdown.
void exercise_handshake_end(handshake_end mode) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    std::exception_ptr peer_failure;
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    ruvia::worker_signal peer_done(worker);
    bool reached_eof = false;
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await peer.async_accept(asio::use_awaitable);
        auto connection = ruvia::http2_connection::server();
        std::optional<ruvia::http_stream_request_head_event> request;
        std::array<char, 16384> input{};
        std::string output;
        for (;;) {
            if (connection.wants_write()) {
                ruvia::test::drain_output(connection, output);
                co_await asio::async_write(socket, asio::buffer(output), asio::use_awaitable);
            }
            std::size_t count = 0;
            try {
                count = co_await socket.async_read_some(asio::buffer(input), asio::use_awaitable);
            } catch (const std::system_error&) {
                reached_eof = true;
                co_return;
            }
            if (count == 0) {
                reached_eof = true;
                co_return;
            }
            if (request) {
                continue;
            }
            const auto bytes_value = std::string_view(input.data(), count);
            for (;;) {
                const auto fed = connection.feed(bytes_value);
                EXPECT_TRUE(fed != ruvia::http2_feed_status::protocol_failure);
                while (auto event = connection.next_event()) {
                    auto* head = event->request_head();
                    if (head == nullptr) {
                        continue;
                    }
                    if (mode == handshake_end::end_on_headers) {
                        ruvia::test::drain_output(connection, output);
                        std::string block;
                        ruvia::test::hpack_encoder::encode_status(block, ruvia::http_status::ok);
                        std::array<std::byte, ruvia::http2_frame_header_bytes> header{};
                        EXPECT_TRUE(ruvia::encode_http2_frame_header(header, static_cast<std::uint32_t>(block.size()), ruvia::http2_frame_type::headers, 0x5, static_cast<std::uint32_t>(head->stream_id())));
                        output.append(reinterpret_cast<const char*>(header.data()), header.size());
                        output.append(block);
                        co_await asio::async_write(socket, asio::buffer(output), asio::use_awaitable);
                    } else {
                        const auto built_request = head->build_request();
                        const auto validation = connection.validate_websocket_handshake(head->stream_id(), built_request);
                        const auto submitted = connection.submit_websocket_handshake(head->stream_id(), built_request, validation);
                        EXPECT_TRUE(submitted.has_value());
                        ruvia::http_io_buffer websocket_input;
                        ruvia::websocket_protocol websocket(websocket_input);
                        EXPECT_TRUE(websocket.submit_close(ruvia::websocket_close_status::normal_closure, "bye") == ruvia::websocket_close_submit_status::accepted);
                        const auto close = websocket.output_plan();
                        const auto end_flag = mode == handshake_end::close_without_end_stream ? ruvia::http_stream_end::keep_open : ruvia::http_stream_end::end_stream;
                        EXPECT_TRUE(connection.submit_data(head->stream_id(), close.frame_text(), end_flag, 65535).status_ == ruvia::http_data_submit_status::complete);
                    }
                    request.emplace(std::move(*head));
                }
                if (fed != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_done.notify();
    });
    bool connected = false;
    bool closed_by_peer = false;
    std::optional<std::error_code> connect_error;
    const auto run = [&]() -> ruvia::task<void> {
        const std::string base_url("http://127.0.0.1:" + std::string(std::to_string(peer.local_endpoint().port())));
        ruvia::http_client client(attachment.loop(), {.base_url_ = base_url, .versions_ = ruvia::http_client_versions{.http1_ = false}});
        std::exception_ptr failure;
        try {
            auto ws_result = co_await client.executor().websocket("/").lifecycle({.close_handshake_timeout_ = std::chrono::milliseconds(50)}).connect();
            if (!ws_result) {
                connect_error = ws_result.error().code();
            } else {
                auto& websocket = *ws_result;
                connected = true;
                auto& client_task = websocket;
                closed_by_peer = !(co_await client_task.read()) && client_task.peer_close_code() == ruvia::websocket_close_status::normal_closure && client_task.peer_close_reason() == std::string_view("bye") && websocket.peer_close_code() == ruvia::websocket_close_status::normal_closure && websocket.peer_close_reason() == std::string_view("bye");
            }
        } catch (const ruvia::http_client_error& error) {
            connect_error = error.code();
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await peer_done.wait();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
    if (mode != handshake_end::end_on_headers) {
        EXPECT_TRUE(connected);
        EXPECT_TRUE(closed_by_peer);
        EXPECT_TRUE(!connect_error.has_value());
    } else {
        EXPECT_TRUE(!connected);
        EXPECT_TRUE(connect_error == ruvia::make_error_code(ruvia::http_client_errc::handshake_rejected));
    }
    EXPECT_TRUE(reached_eof);
}

TEST(Ruvia, http2_websocket_client_drives_flow_control_deflate_and_end_stream) {
    exercise_client(false);
}

TEST(Ruvia, http2_websocket_wss_authenticates_and_exchanges_deflated_messages) {
    exercise_client(false, true);
}

TEST(Ruvia, http2_websocket_client_observes_peer_reset_and_joins_drivers) {
    exercise_client(true);
}

TEST(Ruvia, http2_websocket_normal_close_consumes_peer_close_before_clean_stream_retirement) {
    exercise_closing_peer(closing_peer::clean_release);
}

TEST(Ruvia, http2_websocket_no_error_reset_without_peer_close_is_not_a_close_handshake) {
    exercise_closing_peer(closing_peer::no_close);
}

TEST(Ruvia, http2_websocket_no_error_reset_after_end_stream_still_requires_peer_close) {
    exercise_closing_peer(closing_peer::no_close_after_end);
}

TEST(Ruvia, http2_websocket_cancel_reset_after_buffered_close_remains_an_error) {
    exercise_closing_peer(closing_peer::cancel_after_close);
}

TEST(Ruvia, http2_websocket_protocol_reset_after_buffered_close_remains_an_error) {
    exercise_closing_peer(closing_peer::error_after_close);
}

TEST(Ruvia, http2_websocket_protocol_reset_after_close_and_end_stream_remains_an_error) {
    exercise_closing_peer(closing_peer::error_after_end);
}

TEST(Ruvia, http2_websocket_end_stream_without_peer_close_is_not_a_close_handshake) {
    exercise_closing_peer(closing_peer::end_without_close);
}

TEST(Ruvia, http2_websocket_handshake_accepts_close_and_end_stream_in_the_same_read) {
    exercise_handshake_end(handshake_end::close_on_data);
}

TEST(Ruvia, http2_websocket_handshake_rejects_end_stream_on_response_headers_and_sends_goaway) {
    exercise_handshake_end(handshake_end::end_on_headers);
}

TEST(Ruvia, http2_websocket_close_handshake_timeout_sends_end_stream_before_goaway) {
    exercise_handshake_end(handshake_end::close_without_end_stream);
}

TEST(Ruvia, http2_websocket_negotiation_and_orderly_close_preserve_sibling_streams) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
    const auto loop = attachment.loop();
    ruvia::worker_signal peer_done(loop.worker());
    std::exception_ptr peer_failure;
    struct websocket_stream final {
        std::optional<ruvia::http_stream_request_head_event> request_;
        std::optional<ruvia::websocket_protocol> websocket_;
        bool received_message_{false};
        bool received_close_{false};
        bool received_end_{false};
    };
    std::array<websocket_stream, 2> streams{};
    const std::array<std::string_view, 2> paths{"/compressed", "/plain"};
    const std::array<std::string_view, 2> protocols{"chat.v2", "chat.v1"};
    const std::array greetings{std::string(512, 'a'), std::string(512, 'b')};
    const std::array<std::string_view, 2> close_reasons{"client finished", "server finished"};
    const std::string message(512, 'c');
    const auto serve = [&]() -> asio::awaitable<void> {
        auto socket = co_await peer.async_accept(asio::use_awaitable);
        auto connection = ruvia::http2_connection::server();
        const auto submit_frames = [&](ruvia::http_stream_id id, ruvia::websocket_protocol& websocket, ruvia::http_stream_end end) {
            const auto bytes = websocket.output_plan().frame_text();
            const auto submitted = connection.submit_data(id, bytes, end, 16384);
            if (submitted.status_ != ruvia::http_data_submit_status::complete || submitted.consumed_bytes_ != bytes.size()) {
                throw std::runtime_error("HTTP/2 peer could not send WebSocket frames");
            }
            (void)websocket.consume_output(bytes.size());
        };
        const auto stream_index = [&](ruvia::http_stream_id id) {
            const auto found = std::ranges::find_if(streams, [id](const auto& stream) {
                return stream.request_ && stream.request_->stream_id() == id;
            });
            if (found == streams.end()) {
                throw std::runtime_error("unexpected HTTP/2 WebSocket stream ID");
            }
            return static_cast<std::size_t>(found - streams.begin());
        };
        std::array<char, 16384> input{};
        std::string output;
        for (;;) {
            if (connection.wants_write()) {
                ruvia::test::drain_output(connection, output);
                co_await asio::async_write(socket, asio::buffer(output), asio::use_awaitable);
            }
            std::error_code error;
            const auto count = co_await socket.async_read_some(asio::buffer(input), asio::redirect_error(asio::use_awaitable, error));
            if (error == asio::error::eof) {
                co_return;
            }
            if (error) {
                throw std::system_error(error);
            }
            const std::string_view bytes(input.data(), count);
            for (;;) {
                const auto fed = connection.feed(bytes);
                if (fed == ruvia::http2_feed_status::protocol_failure) {
                    throw std::runtime_error("HTTP/2 WebSocket peer failed to decode input");
                }
                while (auto event = connection.next_event()) {
                    if (auto* head = event->request_head()) {
                        const auto id = head->stream_id();
                        const auto request = head->build_request();
                        if (request.known_method() == ruvia::http_known_method::get) {
                            EXPECT_EQ(request.path(), "/after");
                            ruvia::http_response response;
                            response.header("x-after", "ordinary response");
                            response.body("connection stayed open");
                            const auto plan = ruvia::plan_buffered_http_response_write(request.known_method(), response);
                            if (!connection.submit_response_head(id, response, plan) ||
                                connection.submit_data(id, response.body(), ruvia::http_stream_end::end_stream, 16384).status_ != ruvia::http_data_submit_status::complete) {
                                throw std::runtime_error("HTTP/2 peer could not answer the follow-up request");
                            }
                            continue;
                        }
                        const auto path = std::ranges::find(paths, request.path());
                        if (path == paths.end()) {
                            throw std::runtime_error("unexpected HTTP/2 WebSocket request path");
                        }
                        const auto index = static_cast<std::size_t>(path - paths.begin());
                        const auto request_view = head->request_view();
                        EXPECT_EQ(request_view.method_, "CONNECT");
                        EXPECT_EQ(request_view.protocol_, "websocket");
                        EXPECT_EQ(request.header("sec-websocket-version"), "13");
                        EXPECT_TRUE(request.header("sec-websocket-extensions").has_value());
                        const auto supported = std::span(protocols).subspan(index, 1);
                        const auto validation = connection.validate_websocket_handshake(id, request, {.supported_subprotocols_ = supported, .require_subprotocol_ = true});
                        const auto submitted = connection.submit_websocket_handshake(id, request, validation, {.supported_subprotocols_ = supported, .deflate_ = {.enabled_ = index == 0}});
                        if (!submitted) {
                            throw std::runtime_error("HTTP/2 WebSocket negotiation failed");
                        }
                        auto& stream = streams[index];
                        stream.request_.emplace(std::move(*head));
                        auto& websocket = stream.websocket_.emplace(ruvia::websocket_protocol_options{.compression_ = submitted->compression()});
                        EXPECT_TRUE(websocket.submit_frame(ruvia::websocket_opcode::text, greetings[index]) == ruvia::websocket_frame_submit_status::accepted);
                        // Queue DATA with the response HEADERS in the same socket write.
                        submit_frames(id, websocket, ruvia::http_stream_end::keep_open);
                    } else if (auto* data = event->data(); data != nullptr && data->kind() == ruvia::http_stream_data_kind::tunnel) {
                        const auto id = data->stream_id();
                        const auto index = stream_index(id);
                        auto& stream = streams[index];
                        auto& websocket = stream.websocket_.value();
                        EXPECT_TRUE(websocket.feed(data->text()) == ruvia::websocket_feed_status::accepted);
                        (void)std::move(*data).take_credit();
                        while (auto frame = websocket.next_event()) {
                            if (const auto* received = frame->message()) {
                                EXPECT_FALSE(stream.received_message_);
                                stream.received_message_ = true;
                                EXPECT_EQ(received->opcode(), ruvia::websocket_opcode::text);
                                EXPECT_EQ(received->text(), message);
                                EXPECT_TRUE(websocket.submit_frame(ruvia::websocket_opcode::text, "received") == ruvia::websocket_frame_submit_status::accepted);
                                if (index == 1) {
                                    EXPECT_TRUE(websocket.submit_close(ruvia::websocket_close_status::normal_closure, close_reasons[index]) == ruvia::websocket_close_submit_status::accepted);
                                }
                                submit_frames(id, websocket, ruvia::http_stream_end::keep_open);
                            } else if (const auto* close = frame->close()) {
                                EXPECT_TRUE(stream.received_message_);
                                stream.received_close_ = true;
                                EXPECT_EQ(close->close_code(), ruvia::websocket_close_status::normal_closure);
                                EXPECT_EQ(close->reason(), close_reasons[index]);
                                submit_frames(id, websocket, ruvia::http_stream_end::end_stream);
                                break;
                            } else {
                                throw std::runtime_error("expected a WebSocket message or Close");
                            }
                        }
                    } else if (const auto* end = event->tunnel_end()) {
                        auto& stream = streams[stream_index(end->stream_id())];
                        EXPECT_TRUE(stream.received_close_);
                        stream.received_end_ = true;
                        stream.request_.reset();
                    }
                }
                if (fed != ruvia::http2_feed_status::events_pending) {
                    break;
                }
            }
        }
    };
    asio::co_spawn(io, serve(), [&](std::exception_ptr failure) {
        peer_failure = failure;
        peer_done.notify();
    });
    const auto expect_text = [](ruvia::websocket& websocket, std::string_view text) -> ruvia::task<void> {
        const auto received = co_await websocket.read();
        if (!received) {
            throw std::runtime_error("WebSocket closed before its text message");
        }
        EXPECT_EQ(received->opcode(), ruvia::websocket_opcode::text);
        EXPECT_EQ(received->text(), text);
    };
    const auto run = [&]() -> ruvia::task<void> {
        const std::string base_url("http://127.0.0.1:" + std::to_string(peer.local_endpoint().port()));
        const auto timeout = std::chrono::seconds(2);
        ruvia::http_client client(loop, {.base_url_ = base_url, .connection_limits_ = {.max_open_ = 1}, .connect_timeout_ = timeout, .write_timeout_ = timeout, .read_timeout_ = timeout, .request_timeout_ = timeout, .versions_ = ruvia::http_client_versions{.http1_ = false}});
        const auto open = [&](std::string_view path) {
            return client.executor().websocket(path).subprotocol(protocols[1]).subprotocol(protocols[0]).deflate({.compression_ = {.enabled_ = true}}).lifecycle({.close_handshake_timeout_ = timeout}).connect();
        };
        std::exception_ptr failure;
        try {
            auto compressed = (co_await open(paths[0])).value();
            auto plain = (co_await open(paths[1])).value();
            EXPECT_EQ(compressed.subprotocol(), protocols[0]);
            EXPECT_EQ(plain.subprotocol(), protocols[1]);
            co_await expect_text(compressed, greetings[0]);
            co_await expect_text(plain, greetings[1]);
            EXPECT_LT(compressed.bytes_received(), greetings[0].size());
            EXPECT_GT(plain.bytes_received(), greetings[1].size());

            co_await compressed.text(message);
            EXPECT_LT(compressed.bytes_sent(), message.size());
            co_await expect_text(compressed, "received");
            co_await compressed.close({.reason_ = close_reasons[0]});
            EXPECT_EQ(compressed.termination(), ruvia::websocket_termination::local_close);
            EXPECT_EQ(compressed.peer_close_code(), ruvia::websocket_close_status::normal_closure);
            EXPECT_EQ(compressed.peer_close_reason(), close_reasons[0]);

            co_await plain.text(message);
            EXPECT_GT(plain.bytes_sent(), message.size());
            co_await expect_text(plain, "received");
            EXPECT_FALSE((co_await plain.read()).has_value());
            EXPECT_EQ(plain.termination(), ruvia::websocket_termination::peer_close);
            EXPECT_EQ(plain.peer_close_code(), ruvia::websocket_close_status::normal_closure);
            EXPECT_EQ(plain.peer_close_reason(), close_reasons[1]);

            auto response = (co_await client.executor().get("/after").send()).value();
            EXPECT_TRUE(response.status() == ruvia::http_status::ok);
            EXPECT_EQ(response.header("x-after"), "ordinary response");
            EXPECT_TRUE(response.connection_info().reused_);
            const auto body = (co_await response.bytes()).value();
            EXPECT_EQ(body.text(), "connection stayed open");
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        peer.close();
        co_await peer_done.wait();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = loop.submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
    EXPECT_TRUE(streams[0].received_end_);
    EXPECT_TRUE(streams[1].received_end_);
}

}  // namespace http2_websocket_client_tests
