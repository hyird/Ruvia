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
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_client.h"
#include "ruvia/http_response.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "support/http2_hpack_fixture.h"
#include "worker_task_fixture.h"

namespace http2_websocket_client_tests {
using namespace std::chrono_literals;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

template <typename fn_type>
void feed_all(ruvia::http2_connection& conn, std::string_view bytes, fn_type&& on_event) {
    for (;;) {
        const auto fed = conn.feed(bytes);
        EXPECT_NE(fed, ruvia::http2_feed_status::protocol_failure);
        while (auto ev = conn.next_event()) {
            on_event(*ev);
        }
        if (fed != ruvia::http2_feed_status::events_pending) {
            break;
        }
    }
}

template <typename serve_fn, typename client_fn>
void run_h2_peer(serve_fn&& serve_one, client_fn&& run_client, const ruvia::test::tls_identity* identity = nullptr) {
    std::exception_ptr peer_err;
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        asio::ip::tcp::acceptor peer(io, {asio::ip::make_address("127.0.0.1"), 0});
        ruvia::worker_signal peer_done(worker);
        bool peer_finished = false;
        asio::co_spawn(
            io,
            [](asio::ip::tcp::acceptor& acc, auto& serve) -> asio::awaitable<void> {
            auto sock = co_await acc.async_accept(asio::use_awaitable);
            co_await serve(std::move(sock));
        }(peer, serve_one),
            [&](std::exception_ptr e) {
            peer_err = e;
            peer_finished = true;
            peer_done.notify();
        });
        const std::string url((identity ? "https://127.0.0.1:" : "http://127.0.0.1:") + std::to_string(peer.local_endpoint().port()));
        ruvia::http_client_config cfg{.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .connect_timeout_ = 2s, .write_timeout_ = 2s, .read_timeout_ = 2s, .request_timeout_ = 2s, .versions_ = {.http1_ = false}};
        if (identity) {
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity->ca_file_};
            cfg.tls_.options_.server_name_ = "localhost";
        }
        ruvia::http_client client(loop, cfg);
        std::exception_ptr err;
        try {
            co_await run_client(client);
        } catch (...) {
            err = std::current_exception();
        }
        co_await client.shutdown();
        peer.close();
        while (!peer_finished) {
            co_await peer_done.wait();
        }
        if (err) {
            std::rethrow_exception(err);
        }
    });
    if (peer_err) {
        std::rethrow_exception(peer_err);
    }
}

void exercise_client(bool reset_peer, bool secure = false) {
    std::optional<ruvia::test::tls_identity> identity;
    if (secure) {
        identity.emplace("localhost");
        SSL_CTX_set_alpn_select_cb(identity->context_.native_handle(), [](SSL*, const unsigned char** sel, unsigned char* len, const unsigned char* off, unsigned int off_len, void*) {
            static constexpr unsigned char protos[]{2, 'h', '2'};
            unsigned char* p = nullptr;
            if (SSL_select_next_proto(&p, len, protos, sizeof(protos), off, off_len) != OPENSSL_NPN_NEGOTIATED) {
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
            *sel = p;
            return SSL_TLSEXT_ERR_OK;
        }, nullptr);
    }
    bool saw_ext = false, saw_end = false, reset_obs = false;
    unsigned messages = 0;
    const std::string large(2200000, 'a');
    const auto serve_stream = [&](auto& socket) -> asio::awaitable<void> {
        auto conn = ruvia::http2_connection::server();
        ruvia::http_io_buffer ws_in;
        std::optional<ruvia::websocket_protocol> ws;
        std::optional<ruvia::http_stream_request_head_event> req;
        std::string out, wire;
        bool finish = false, ended = false;
        std::array<char, 16384> buf{};
        for (;;) {
            while (!out.empty()) {
                const auto n = (std::min<std::size_t>)(out.size(), 16384);
                const auto r = conn.submit_data(1, std::string_view(out.data(), n), ruvia::http_stream_end::keep_open, n);
                out.erase(0, r.consumed_bytes_);
                if (r.status_ != ruvia::http_data_submit_status::complete) {
                    break;
                }
            }
            if (finish && out.empty() && !ended) {
                ended = conn.submit_data(1, {}, ruvia::http_stream_end::end_stream, 0).status_ == ruvia::http_data_submit_status::complete;
            }
            if (conn.wants_write()) {
                ruvia::test::drain_output(conn, wire);
                co_await asio::async_write(socket, asio::buffer(wire), asio::use_awaitable);
            }
            if (saw_end || (reset_peer && ws)) {
                co_return;
            }
            const auto count = co_await socket.async_read_some(asio::buffer(buf), asio::use_awaitable);
            feed_all(conn, {buf.data(), count}, [&](ruvia::http2_event& ev) {
                if (auto* h = ev.request_head()) {
                    const auto built = h->build_request();
                    EXPECT_EQ(built.header("x-client"), "unified");
                    saw_ext = h->request_view().method_ == "CONNECT" && h->request_view().protocol_ == "websocket";
                    const auto sub = conn.submit_websocket_handshake(h->stream_id(), built, conn.validate_websocket_handshake(h->stream_id(), built), {.deflate_ = {.enabled_ = true}});
                    if (!sub) {
                        throw std::runtime_error("HTTP/2 peer failed to accept WebSocket handshake");
                    }
                    ws.emplace(ws_in, ruvia::websocket_protocol_options{.compression_ = sub->compression()});
                    if (reset_peer) {
                        EXPECT_EQ(conn.submit_reset(1, ruvia::http2_error_code::cancel), ruvia::http_submit_status::accepted);
                    }
                    req.emplace(std::move(*h));
                } else if (auto* d = ev.data(); d && d->kind() == ruvia::http_stream_data_kind::tunnel) {
                    ws_in.append(d->text());
                    (void)std::move(*d).take_credit();
                    while (auto wev = ws->next_event()) {
                        if (auto* msg = wev->message()) {
                            ++messages;
                            EXPECT_EQ(msg->text(), large);
                            EXPECT_EQ(ws->submit_frame(ruvia::websocket_opcode::binary, msg->text()), ruvia::websocket_frame_submit_status::accepted);
                        } else if (wev->close()) {
                            finish = true;
                        } else if (wev->protocol_error()) {
                            throw std::runtime_error("invalid tunneled WS frame");
                        }
                        const auto p = ws->output_plan();
                        out.append(p.frame_text());
                        (void)ws->consume_output(p.frame_text().size());
                        if (finish) {
                            break;
                        }
                    }
                } else if (ev.tunnel_end()) {
                    saw_end = true;
                }
            });
        }
    };
    run_h2_peer([&](asio::ip::tcp::socket sock) -> asio::awaitable<void> {
        if (identity) {
            asio::ssl::stream<asio::ip::tcp::socket> tls(std::move(sock), identity->context_);
            co_await tls.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
            const unsigned char* sel = nullptr;
            unsigned int len = 0;
            SSL_get0_alpn_selected(tls.native_handle(), &sel, &len);
            EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(sel), len), "h2");
            co_await serve_stream(tls);
        } else {
            co_await serve_stream(sock);
        }
    }, [&](ruvia::http_client& client) -> ruvia::task<void> {
        const std::array<ruvia::http_header_view, 1> hdr{{{"X-Client", "unified"}}};
        auto ws = unwrap_client(co_await client.executor().websocket("/").headers(hdr).deflate({.compression_ = {.enabled_ = true}}).connect());
        if (reset_peer) {
            const auto read = co_await ws.read();
            reset_obs = !read && read.error() == std::errc::io_error;
        } else {
            for (const bool comp : {false, true}) {
                check_client(co_await ws.binary(std::as_bytes(std::span(std::string_view(large))), {.compress_ = comp}));
                const auto echo = unwrap_client(co_await ws.read());
                EXPECT_TRUE(echo && echo->text() == large);
            }
            check_client(co_await ws.close({}));
        }
    }, identity ? &*identity : nullptr);
    EXPECT_TRUE(saw_ext && (reset_peer ? reset_obs : (messages == 2U && saw_end)));
}

TEST(Ruvia, http2_websocket_client_flow_control_wss_deflate_and_peer_reset) {
    exercise_client(false, false);
    exercise_client(false, true);
    exercise_client(true, false);
}

TEST(Ruvia, http2_websocket_close_handshake_reset_and_handshake_end_modes) {
    // 1. Peer close/reset variants: clean_release(0), no_close_after_end(1), cancel_after_close(2), end_without_close(3), reset_with_pending_read(4).
    for (int mode = 0; mode != 5; ++mode) {
        SCOPED_TRACE(mode);
        bool rx_close = false, proto_err = false, clean = false;
        run_h2_peer([&](asio::ip::tcp::socket sock) -> asio::awaitable<void> {
            auto conn = ruvia::http2_connection::server();
            std::optional<ruvia::http_stream_request_head_event> req;
            ruvia::http_io_buffer ws_in;
            std::optional<ruvia::websocket_protocol> ws;
            std::array<char, 16384> in{};
            std::string out;
            for (;;) {
                if (conn.wants_write()) {
                    ruvia::test::drain_output(conn, out);
                    co_await asio::async_write(sock, asio::buffer(out), asio::use_awaitable);
                }
                const auto n = co_await sock.async_read_some(asio::buffer(in), asio::use_awaitable);
                feed_all(conn, {in.data(), n}, [&](ruvia::http2_event& ev) {
                    if (auto* h = ev.request_head()) {
                        const auto b = h->build_request();
                        if (!conn.submit_websocket_handshake(h->stream_id(), b, conn.validate_websocket_handshake(h->stream_id(), b))) {
                            throw std::runtime_error("HTTP/2 peer failed to accept WebSocket handshake");
                        }
                        req.emplace(std::move(*h));
                        ws.emplace(ws_in);
                    } else if (auto* d = ev.data(); d && d->kind() == ruvia::http_stream_data_kind::tunnel) {
                        ws_in.append(d->text());
                        (void)std::move(*d).take_credit();
                        while (auto f = ws->next_event()) {
                            if (const auto* cl = f->close()) {
                                rx_close = cl->close_code() == ruvia::websocket_close_status::normal_closure && cl->reason() == "complete";
                                break;
                            }
                        }
                    }
                });
                if (!rx_close) {
                    continue;
                }
                if (mode == 0 || mode == 2) {
                    const auto cl = ws->output_plan();
                    (void)conn.submit_data(1, cl.frame_text(), ruvia::http_stream_end::keep_open, 65535);
                    (void)ws->consume_output(cl.frame_text().size());
                }
                const bool cancel = mode == 2 || mode == 4;
                if (!cancel) {
                    (void)conn.submit_data(1, {}, ruvia::http_stream_end::end_stream, 65535);
                }
                ruvia::test::drain_output(conn, out);
                if (mode != 3) {
                    (void)conn.submit_reset(1, cancel ? ruvia::http2_error_code::cancel : ruvia::http2_error_code::no_error);
                }
                std::string ret;
                ruvia::test::drain_output(conn, ret);
                out.append(ret);
                co_await asio::async_write(sock, asio::buffer(out), asio::use_awaitable);
                co_return;
            }
        }, [&](ruvia::http_client& client) -> ruvia::task<void> {
            auto ws = unwrap_client(co_await client.executor().websocket("/").connect());
            ruvia::task_group reads(ws.worker());
            if (mode == 4) {
                reads.spawn([](ruvia::websocket& socket) -> ruvia::task<void> {
                    const auto read = co_await socket.read();
                    EXPECT_TRUE(!read && read.error() == std::errc::io_error);
                }(ws));
            }
            const auto closed = co_await ws.close({.code_ = ruvia::websocket_close_status::normal_closure, .reason_ = "complete"});
            co_await reads.join();
            if (mode == 4) {
                EXPECT_TRUE(!closed && closed.error() == std::errc::io_error);
            }
            if (!closed) {
                proto_err = true;
            } else {
                clean = ws.termination() == ruvia::websocket_termination::local_close;
                proto_err = ws.termination() == ruvia::websocket_termination::eof;
            }
        });
        EXPECT_TRUE(rx_close && clean == (mode == 0) && proto_err == (mode != 0));
    }
    // 2. Peer immediate close on DATA / without END_STREAM / END_STREAM on HEADERS.
    for (int mode = 0; mode != 3; ++mode) {
        SCOPED_TRACE(mode);
        bool eof = false, connected = false, closed_by_peer = false;
        std::optional<std::error_code> conn_err;
        run_h2_peer([&](asio::ip::tcp::socket sock) -> asio::awaitable<void> {
            auto conn = ruvia::http2_connection::server();
            std::optional<ruvia::http_stream_request_head_event> req;
            std::array<char, 16384> in{};
            std::string out;
            for (;;) {
                if (conn.wants_write()) {
                    ruvia::test::drain_output(conn, out);
                    co_await asio::async_write(sock, asio::buffer(out), asio::use_awaitable);
                    out.clear();
                }
                std::error_code ec;
                const auto n = co_await sock.async_read_some(asio::buffer(in), asio::redirect_error(asio::use_awaitable, ec));
                if (ec == asio::error::eof || ec == asio::error::connection_reset) {
                    eof = true;
                    co_return;
                }
                if (ec) {
                    throw std::system_error(ec, "reading HTTP/2 peer shutdown");
                }
                if (req) {
                    continue;
                }
                std::string end_headers;
                feed_all(conn, {in.data(), n}, [&](ruvia::http2_event& ev) {
                    auto* h = ev.request_head();
                    if (!h) {
                        return;
                    }
                    if (mode == 2) {
                        ruvia::test::drain_output(conn, end_headers);
                        std::string blk;
                        ruvia::test::hpack_encoder::encode_status(blk, ruvia::http_status::ok);
                        ruvia::test::append_frame(end_headers, ruvia::http2_frame_type::headers, 0x5, h->stream_id(), blk);
                    } else {
                        const auto b = h->build_request();
                        if (!conn.submit_websocket_handshake(h->stream_id(), b, conn.validate_websocket_handshake(h->stream_id(), b))) {
                            throw std::runtime_error("HTTP/2 peer failed to accept WebSocket handshake");
                        }
                        ruvia::http_io_buffer ws_in;
                        ruvia::websocket_protocol ws(ws_in);
                        (void)ws.submit_close(ruvia::websocket_close_status::normal_closure, "bye");
                        (void)conn.submit_data(h->stream_id(), ws.output_plan().frame_text(), mode == 1 ? ruvia::http_stream_end::keep_open : ruvia::http_stream_end::end_stream, 65535);
                    }
                    req.emplace(std::move(*h));
                });
                if (!end_headers.empty()) {
                    co_await asio::async_write(sock, asio::buffer(end_headers), asio::use_awaitable);
                }
            }
        }, [&](ruvia::http_client& client) -> ruvia::task<void> {
            auto res = co_await client.executor().websocket("/").lifecycle({.close_handshake_timeout_ = 50ms}).connect();
            if (!res) {
                conn_err = res.error().code();
            } else {
                connected = true;
                const auto msg = co_await res->read();
                closed_by_peer = msg && !msg->has_value() && res->peer_close_code() == ruvia::websocket_close_status::normal_closure && res->peer_close_reason() == "bye";
            }
        });
        EXPECT_TRUE(eof && (mode != 2 ? (connected && closed_by_peer && !conn_err) : (!connected && conn_err == ruvia::make_error_code(ruvia::http_client_errc::handshake_rejected))));
    }
}

TEST(Ruvia, http2_websocket_negotiation_and_orderly_close_preserve_sibling_streams) {
    struct ws_stream final {
        std::optional<ruvia::http_stream_request_head_event> req_;
        std::optional<ruvia::websocket_protocol> ws_;
        bool msg_{false}, close_{false}, end_{false};
    };
    std::array<ws_stream, 2> streams{};
    constexpr std::array<std::string_view, 2> paths{"/compressed", "/plain"}, protos{"chat.v2", "chat.v1"}, reasons{"client finished", "server finished"};
    const std::array greetings{std::string(512, 'a'), std::string(512, 'b')};
    const std::string message(512, 'c');
    run_h2_peer([&](asio::ip::tcp::socket sock) -> asio::awaitable<void> {
        auto conn = ruvia::http2_connection::server();
        const auto send_ws = [&](ruvia::http_stream_id id, ruvia::websocket_protocol& ws, ruvia::http_stream_end end) {
            const auto bytes = ws.output_plan().frame_text();
            (void)conn.submit_data(id, bytes, end, 16384);
            (void)ws.consume_output(bytes.size());
        };
        const auto idx_of = [&](ruvia::http_stream_id id) {
            return static_cast<std::size_t>(std::ranges::find_if(streams, [id](const auto& s) {
                return s.req_ && s.req_->stream_id() == id;
            }) - streams.begin());
        };
        std::array<char, 16384> in{};
        std::string out;
        for (;;) {
            if (conn.wants_write()) {
                ruvia::test::drain_output(conn, out);
                co_await asio::async_write(sock, asio::buffer(out), asio::use_awaitable);
            }
            std::error_code ec;
            const auto n = co_await sock.async_read_some(asio::buffer(in), asio::redirect_error(asio::use_awaitable, ec));
            if (ec == asio::error::eof) {
                co_return;
            }
            if (ec) {
                throw std::system_error(ec);
            }
            feed_all(conn, {in.data(), n}, [&](ruvia::http2_event& ev) {
                if (auto* h = ev.request_head()) {
                    const auto id = h->stream_id();
                    const auto req = h->build_request();
                    if (req.known_method() == ruvia::http_known_method::get) {
                        ruvia::http_response resp;
                        resp.header("x-after", "ordinary response");
                        resp.body("connection stayed open");
                        EXPECT_TRUE(conn.submit_response_head(id, resp).has_value());
                        (void)conn.submit_data(id, resp.body(), ruvia::http_stream_end::end_stream, 16384);
                        return;
                    }
                    const auto i = static_cast<std::size_t>(std::ranges::find(paths, req.path()) - paths.begin());
                    if (i == paths.size()) {
                        throw std::runtime_error("unexpected WebSocket request path");
                    }
                    const auto sup = std::span(protos).subspan(i, 1);
                    const auto sub = conn.submit_websocket_handshake(id, req, conn.validate_websocket_handshake(id, req, {.supported_subprotocols_ = sup, .require_subprotocol_ = true}), {.supported_subprotocols_ = sup, .deflate_ = {.enabled_ = i == 0}});
                    if (!sub) {
                        throw std::runtime_error("HTTP/2 peer failed to negotiate WebSocket subprotocol");
                    }
                    streams[i].req_.emplace(std::move(*h));
                    auto& ws = streams[i].ws_.emplace(ruvia::websocket_protocol_options{.compression_ = sub->compression()});
                    (void)ws.submit_frame(ruvia::websocket_opcode::text, greetings[i]);
                    send_ws(id, ws, ruvia::http_stream_end::keep_open);
                } else if (auto* d = ev.data(); d && d->kind() == ruvia::http_stream_data_kind::tunnel) {
                    const auto id = d->stream_id();
                    const auto i = idx_of(id);
                    auto& ws = *streams[i].ws_;
                    EXPECT_EQ(ws.feed(d->text()), ruvia::websocket_feed_status::accepted);
                    (void)std::move(*d).take_credit();
                    while (auto f = ws.next_event()) {
                        if (const auto* m = f->message()) {
                            streams[i].msg_ = m->text() == message;
                            (void)ws.submit_frame(ruvia::websocket_opcode::text, "received");
                            if (i == 1) {
                                (void)ws.submit_close(ruvia::websocket_close_status::normal_closure, reasons[i]);
                            }
                            send_ws(id, ws, ruvia::http_stream_end::keep_open);
                        } else if (const auto* cl = f->close()) {
                            streams[i].close_ = cl->reason() == reasons[i];
                            send_ws(id, ws, ruvia::http_stream_end::end_stream);
                            break;
                        }
                    }
                } else if (const auto* end = ev.tunnel_end()) {
                    auto& s = streams[idx_of(end->stream_id())];
                    s.end_ = true;
                    s.req_.reset();
                }
            });
        }
    }, [&](ruvia::http_client& client) -> ruvia::task<void> {
        const auto open = [&](std::string_view p) {
            return client.executor().websocket(p).subprotocol(protos[1]).subprotocol(protos[0]).deflate({.compression_ = {.enabled_ = true}}).lifecycle({.close_handshake_timeout_ = 2s}).connect();
        };
        auto comp = unwrap_client(co_await open(paths[0]));
        auto plain = unwrap_client(co_await open(paths[1]));
        EXPECT_TRUE(comp.subprotocol() == protos[0] && plain.subprotocol() == protos[1]);
        const auto compressed_greeting = unwrap_client(co_await comp.read());
        const auto plain_greeting = unwrap_client(co_await plain.read());
        EXPECT_TRUE(compressed_greeting && compressed_greeting->text() == greetings[0]);
        EXPECT_TRUE(plain_greeting && plain_greeting->text() == greetings[1]);
        EXPECT_TRUE(comp.bytes_received() < greetings[0].size() && plain.bytes_received() > greetings[1].size());

        check_client(co_await comp.text(message));
        const auto compressed_reply = unwrap_client(co_await comp.read());
        EXPECT_TRUE(comp.bytes_sent() < message.size() && compressed_reply && compressed_reply->text() == "received");
        check_client(co_await comp.close({.reason_ = reasons[0]}));
        EXPECT_TRUE(comp.termination() == ruvia::websocket_termination::local_close && comp.peer_close_reason() == reasons[0]);

        check_client(co_await plain.text(message));
        const auto plain_rx = unwrap_client(co_await plain.read());
        EXPECT_TRUE(plain.bytes_sent() > message.size() && plain_rx && plain_rx->text() == "received");
        const auto plain_end = unwrap_client(co_await plain.read());
        EXPECT_TRUE(!plain_end && plain.termination() == ruvia::websocket_termination::peer_close && plain.peer_close_reason() == reasons[1]);

        auto resp = unwrap_client(co_await client.executor().get("/after").send());
        const auto body = unwrap_client(co_await resp.bytes());
        EXPECT_TRUE(resp.status() == ruvia::http_status::ok && resp.header("x-after") == "ordinary response" && resp.connection_info().reused_ && body.text() == "connection stayed open");
    });
    for (const auto& s : streams) {
        EXPECT_TRUE(s.msg_ && s.close_ && s.end_);
    }
}

}  // namespace http2_websocket_client_tests
