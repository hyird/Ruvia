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
#include <utility>

#include <asio.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/middleware.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_ref.h"
#include "support/http2_hpack_fixture.h"
#include "transport/asio_ip_endpoint.h"
#include "worker_task_fixture.h"

namespace http2_connect_tests {
using namespace std::chrono_literals;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

struct connect_obs final {
    std::mutex mutex_;
    std::string received_{};
    std::atomic<bool> saw_eof_{}, stable_{true}, return_early_{}, halfclose_capsules_{}, hold_push_{}, interim_reset_{};
    std::atomic<int> seen_urgency_{-1};
};

const auto obs = std::make_shared<connect_obs>();
[[maybe_unused]] const bool obs_reg = [] {
    ruvia::app().use_worker_state<std::shared_ptr<connect_obs>>([] {
        return obs;
    });
    return true;
}();

class hold_off_mw final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        (void)co_await ruvia::sleep_for(c.worker(), 150ms);
        co_await next();
    }
};

ruvia::task<ruvia::http_response> answer_rejected_expectation(ruvia::context& c, ruvia::http_error_view error) {
    (void)co_await ruvia::sleep_for(c.worker(), 150ms);
    const auto body = co_await c.body().read_text();
    co_return ruvia::response::text("body=" + std::to_string(body.size()), {.status_ = error.status()});
}

[[maybe_unused]] const bool expect_reg = [] {
    ruvia::app().on_error_at({.prefix_ = "/expect-rejected", .handler_ = &answer_rejected_expectation});
    return true;
}();

class connect_routes final {
public:
    static void routes(ruvia::routes& r) {
        const ruvia::http_tunnel_route_config options{.peer_transport_fin_timeout_ = 40ms};
        r.connect("target.test:443", &connect_routes::echo, options);
        r.connect_protocol("test-tunnel", "/udp/:host/:port", &connect_routes::echo);
        r.connect_protocol("slow-tunnel", "/slow-tunnel", &connect_routes::slow_tunnel);
        const ruvia::http_tunnel_route_config cap_opts{.datagrams_ = true};
        r.connect_protocol("capsule-tunnel", "/capsules", &connect_routes::capsules, cap_opts);
        r.post("/slow-upload", &connect_routes::slow_upload);
        r.get("/after", &connect_routes::after);
        r.post("/expect-rejected", &connect_routes::expect_rejected);
        r.websocket("/late-fin-websocket", &connect_routes::late_fin_websocket, hold_off_mw{});
        r.get("/prio-idle", &connect_routes::prio_idle);
        r.get("/push-parent-cancel", &connect_routes::push_parent_cancel);
        r.get("/pushed-buffered-cancel", &connect_routes::pushed_buffered_cancel);
        r.get("/pushed-interim-cancel", &connect_routes::pushed_buffered_cancel);
    }

private:
    ruvia::task<void> echo(ruvia::upgraded_context& c, ruvia::http_tunnel& t) {
        auto& o = *c.worker_state<std::shared_ptr<connect_obs>>();
        if (o.return_early_) {
            co_return;
        }
        std::optional<std::string> retained;
        (void)t.read();
        while (auto chunk = unwrap_client(co_await t.read())) {
            const auto text = ruvia::as_chars(*chunk);
            {
                std::lock_guard lock(o.mutex_);
                o.received_.append(text);
            }
            if (!retained) {
                retained.emplace(text);
            }
            check_client(co_await t.write(*chunk));
            o.stable_ = o.stable_ && retained->find_first_not_of('t') == std::string_view::npos;
        }
        o.saw_eof_ = true;
        check_client(co_await t.finish());
    }
    ruvia::task<void> slow_tunnel(ruvia::upgraded_context& c, ruvia::http_tunnel& t) {
        (void)co_await ruvia::sleep_for(c.worker(), 150ms);
        std::size_t n = 0;
        while (auto chunk = unwrap_client(co_await t.read())) {
            n += chunk->size();
        }
        const auto s = std::to_string(n);
        check_client(co_await t.write(std::string_view(s)));
        check_client(co_await t.finish());
    }
    ruvia::task<void> capsules(ruvia::upgraded_context& c, ruvia::http_tunnel& t) {
        auto stream = t.capsules();
        if (c.worker_state<std::shared_ptr<connect_obs>>()->halfclose_capsules_) {
            check_client(co_await stream.finish());
        }
        const auto cap = co_await stream.read();
        EXPECT_FALSE(cap.has_value());
        if (!cap) {
            EXPECT_EQ(cap.error(), std::errc::protocol_error);
        }
    }
    ruvia::task<ruvia::http_response> slow_upload(ruvia::buffered_context& c) {
        (void)co_await ruvia::sleep_for(c.worker(), 150ms);
        std::size_t n = 0;
        while (auto chunk = co_await c.body().stream().read_text()) {
            n += chunk->size();
        }
        co_return ruvia::response::text(std::to_string(n));
    }
    ruvia::task<ruvia::http_response> after(ruvia::buffered_context&) {
        co_return ruvia::response::text("sibling");
    }
    ruvia::task<ruvia::http_response> expect_rejected(ruvia::buffered_context&) {
        co_return ruvia::response::text("unreachable");
    }
    ruvia::task<void> late_fin_websocket(ruvia::upgraded_context&, ruvia::websocket&) {
        co_return;
    }
    ruvia::task<ruvia::http_response> prio_idle(ruvia::buffered_context& c) {
        c.worker_state<std::shared_ptr<connect_obs>>()->seen_urgency_ = static_cast<int>(c.request().priority().urgency_.value());
        co_return ruvia::response::text("ok");
    }
    ruvia::task<ruvia::http_response> push_parent_cancel(ruvia::buffered_context& c) {
        (void)c.transport().push({.method_ = "GET", .scheme_ = "http", .authority_ = "localhost", .target_ = "/pushed-buffered-cancel"});
        (void)c.transport().push({.method_ = "GET", .scheme_ = "http", .authority_ = "localhost", .target_ = "/pushed-interim-cancel"});
        co_return ruvia::response::text("parent");
    }
    ruvia::task<ruvia::http_response> pushed_buffered_cancel(ruvia::buffered_context& c) {
        auto& o = *c.worker_state<std::shared_ptr<connect_obs>>();
        while (o.hold_push_ && !c.stop_token().stop_requested()) {
            (void)co_await ruvia::sleep_for(c.worker(), 1ms, c.stop_token());
        }
        if (c.request().path() == "/pushed-interim-cancel") {
            try {
                co_await c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
            } catch (const std::system_error& error) {
                o.interim_reset_ = error.code() == std::errc::connection_reset;
                throw;
            }
        }
        co_return ruvia::response::text("pushed-body");
    }
};

[[maybe_unused]] const bool connect_routes_reg = [] {
    ruvia::app().controller<connect_routes>();
    return true;
}();

void check_io(std::error_code ec) {
    if (ec) {
        throw std::system_error(ec);
    }
}

template <typename fn_type>
void run_connected(fn_type&& scenario) {
    ruvia::test::http_server_fixture server;
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref&, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        asio::ip::tcp::socket sock(io);
        bool expired = false;
        asio::steady_timer wd(io, 5s);
        wd.async_wait([&](std::error_code ec) {
            if (!ec) {
                expired = true;
                ruvia::close_socket(sock);
            }
        });
        std::exception_ptr err;
        try {
            check_io((co_await ruvia::async_asio([&](auto h) {
                sock.async_connect(server.endpoint(), std::move(h));
            })).code());
            co_await scenario(sock, worker);
        } catch (...) {
            err = std::current_exception();
        }
        ruvia::close_socket(sock);
        (void)wd.cancel();
        server.finish();
        EXPECT_FALSE(expired);
        if (err) {
            std::rethrow_exception(err);
        }
    });
}

struct frame_view final {
    ruvia::http2_frame_header header_;
    std::string_view payload_;
};

[[nodiscard]] std::optional<frame_view> next_frame(std::string_view& input) {
    const auto h = ruvia::parse_http2_frame_header(ruvia::as_bytes(input));
    if (!h || h->length_ > input.size() - ruvia::http2_frame_header_bytes) {
        return std::nullopt;
    }
    input.remove_prefix(ruvia::http2_frame_header_bytes);
    const auto payload = input.substr(0, h->length_);
    input.remove_prefix(h->length_);
    return frame_view{*h, payload};
}

[[nodiscard]] std::string request_block(std::string_view method, std::string_view path) {
    std::string b;
    ruvia::test::hpack_encoder::encode_header(b, ":method", method);
    ruvia::test::hpack_encoder::encode_header(b, ":scheme", "http");
    ruvia::test::hpack_encoder::encode_header(b, ":authority", "localhost");
    ruvia::test::hpack_encoder::encode_header(b, ":path", path);
    return b;
}

[[nodiscard]] auto write_wire(asio::ip::tcp::socket& s, std::string_view wire) {
    return ruvia::async_asio<std::size_t>([&s, wire](auto h) {
        asio::async_write(s, asio::buffer(wire), std::move(h));
    });
}

struct client_peer final {
    asio::ip::tcp::socket& socket_;
    std::string* wire_log_{};
    std::array<char, 16384> in_{};
    ruvia::http2_connection conn_ = ruvia::http2_connection::client();

    ruvia::task<void> flush() {
        std::string out;
        while (conn_.wants_write()) {
            out.clear();
            (void)conn_.drain_output_batch(16384, out);
            check_io((co_await write_wire(socket_, out)).code());
        }
    }
    ruvia::task<void> pump() {
        const auto r = co_await ruvia::async_asio<std::size_t>([&](auto h) {
            socket_.async_read_some(asio::buffer(in_), std::move(h));
        });
        check_io(r.code());
        if (r.value() == 0) {
            throw std::runtime_error("H2 peer EOF");
        }
        const std::string_view bytes(in_.data(), r.value());
        if (wire_log_) {
            wire_log_->append(bytes);
        }
        const auto feed_status = conn_.feed(bytes);
        if (feed_status != ruvia::http2_feed_status::accepted) {
            throw std::runtime_error("H2 peer feed failed");
        }
    }
    ruvia::task<void> negotiate() {
        co_await flush();
        while (!conn_.peer_settings()) {
            co_await pump();
            while (conn_.next_event()) {
            }
            co_await flush();
        }
    }
    [[nodiscard]] ruvia::http_stream_id submit(const ruvia::http_request_head_view& head) {
        const auto submitted = conn_.submit_request_head(head);
        if (!submitted) {
            throw std::runtime_error("H2 peer request rejected: " + std::to_string(static_cast<int>(submitted.error())));
        }
        return *submitted;
    }
    ruvia::task<ruvia::http_status_code> wait_head(ruvia::http_stream_id id, bool no_cl = false, bool* saw_closed = nullptr) {
        std::optional<ruvia::http_status_code> status;
        while (!status) {
            co_await pump();
            while (auto ev = conn_.next_event()) {
                if (const auto* head = ev->response_head()) {
                    EXPECT_EQ(head->stream_id(), id);
                    if (no_cl) {
                        EXPECT_TRUE(std::ranges::none_of(head->head().headers(), [](const auto& h) {
                            return h.name() == "content-length";
                        }));
                    }
                    status = head->head().status();
                } else if (ev->stream_closed() || conn_.connection_error()) {
                    if (saw_closed != nullptr && ev->stream_closed() && !conn_.connection_error()) {
                        *saw_closed = true;
                    } else if (!status) {
                        throw std::runtime_error("handshake reset");
                    }
                }
            }
            co_await flush();
        }
        co_return *status;
    }
    ruvia::task<std::string> exchange(ruvia::http_stream_id id, std::string_view payload, ruvia::http_stream_data_kind kind) {
        std::size_t consumed = 0;
        if (!payload.empty() || kind != ruvia::http_stream_data_kind::message) {
            consumed = conn_.submit_data(id, payload, ruvia::http_stream_end::end_stream, payload.size()).consumed_bytes_;
        }
        co_await flush();
        std::string reply;
        for (bool ended = false; !ended;) {
            co_await pump();
            while (auto ev = conn_.next_event()) {
                if (kind == ruvia::http_stream_data_kind::message) {
                    ended = ended || ev->message_end() != nullptr;
                } else if (ev->tunnel_end()) {
                    ended = true;
                }
                if (auto* d = ev->data(); d && (kind == ruvia::http_stream_data_kind::message || d->kind() == kind)) {
                    reply.append(d->text());
                    (void)std::move(*d).take_credit();
                }
                if (ev->stream_closed() || conn_.connection_error()) {
                    throw std::runtime_error("stream reset");
                }
            }
            if (consumed != payload.size()) {
                consumed += conn_.submit_data(id, payload.substr(consumed), ruvia::http_stream_end::end_stream, payload.size() - consumed).consumed_bytes_;
            }
            co_await flush();
        }
        EXPECT_EQ(consumed, payload.size());
        co_return reply;
    }
};

void check_echo(std::string_view payload) {
    EXPECT_TRUE(obs->saw_eof_ && obs->stable_);
    {
        std::lock_guard lock(obs->mutex_);
        EXPECT_EQ(obs->received_, payload);
        obs->received_.clear();
    }
    obs->saw_eof_ = false;
}

TEST(Ruvia, http2_connect_duplex_early_data_slow_consumers_and_early_return) {
    run_connected([](asio::ip::tcp::socket& sock, const ruvia::worker_ref&) -> ruvia::task<void> {
        std::string wire_log;
        client_peer cli{sock, &wire_log};
        co_await cli.negotiate();
        // 1. Authority CONNECT, extended CONNECT, and early handler return (FIN + RST).
        for (unsigned round = 0; round != 3; ++round) {
            obs->return_early_ = round == 2;
            const auto req = round != 1 ? ruvia::http_request_head_view{.method_ = "CONNECT", .authority_ = "TARGET.TEST:443"} : ruvia::http_request_head_view{.method_ = "CONNECT", .protocol_ = "test-tunnel", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/udp/target.test/443"};
            const auto id = cli.submit(req);
            co_await cli.flush();
            bool reset = false;
            EXPECT_EQ(co_await cli.wait_head(id, true, round == 2 ? &reset : nullptr), ruvia::http_status::ok);
            if (round == 2) {
                while (!reset) {
                    co_await cli.pump();
                    while (auto ev = cli.conn_.next_event()) {
                        reset = reset || ev->stream_closed() != nullptr;
                    }
                    co_await cli.flush();
                }
                bool saw_fin = false;
                for (std::string_view in(wire_log); const auto f = next_frame(in);) {
                    saw_fin = saw_fin || (f->header_.stream_id_ == id && f->header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data) && (f->header_.flags_ & 1U) != 0);
                }
                EXPECT_TRUE(saw_fin);
                continue;
            }
            const std::string payload(100003, 't');
            EXPECT_EQ(co_await cli.exchange(id, payload, ruvia::http_stream_data_kind::tunnel), payload);
            check_echo(payload);
        }
        // 3. Slow tunnel & slow upload (>3 MiB) return receive window without extra peer frames + sibling GET.
        const std::string large(std::size_t{3} * 1024 * 1024 + 7, 'w');
        const auto exp = std::to_string(large.size());
        const auto tid = cli.submit({.method_ = "CONNECT", .protocol_ = "slow-tunnel", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/slow-tunnel"});
        co_await cli.flush();
        EXPECT_EQ(co_await cli.wait_head(tid), ruvia::http_status::ok);
        EXPECT_EQ(co_await cli.exchange(tid, large, ruvia::http_stream_data_kind::tunnel), exp);
        const auto uid = cli.submit({.method_ = "POST", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/slow-upload", .content_ = ruvia::http_request_content_plan::streaming()});
        EXPECT_EQ(co_await cli.exchange(uid, large, ruvia::http_stream_data_kind::message), exp);
        const auto sib = cli.submit({.scheme_ = "http", .authority_ = "proxy.test", .target_ = "/after"});
        EXPECT_EQ(co_await cli.exchange(sib, {}, ruvia::http_stream_data_kind::message), "sibling");
    });

    // 2. Optimistic DATA sent raw before 200 response head (separate connection so raw frame does not desync flow window).
    run_connected([](asio::ip::tcp::socket& sock, const ruvia::worker_ref&) -> ruvia::task<void> {
        client_peer cli{sock};
        co_await cli.negotiate();
        obs->return_early_ = false;
        const auto eid = cli.submit({.method_ = "CONNECT", .authority_ = "target.test:443"});
        co_await cli.flush();
        const std::string early(64, 't');
        std::string raw;
        ruvia::test::append_frame(raw, ruvia::http2_frame_type::data, 0, eid, early);
        check_io((co_await write_wire(sock, raw)).code());
        std::string echoed;
        for (bool est = false, fin = false, end = false; !end;) {
            co_await cli.pump();
            while (auto ev = cli.conn_.next_event()) {
                est = est || (ev->response_head() && ev->response_head()->head().status() == ruvia::http_status::ok);
                if (auto* d = ev->data(); d && d->kind() == ruvia::http_stream_data_kind::tunnel) {
                    echoed.append(d->text());
                    (void)std::move(*d).take_credit();
                }
                end = end || ev->tunnel_end() != nullptr;
            }
            if (est && !fin && echoed.size() == early.size()) {
                fin = true;
                (void)cli.conn_.submit_data(eid, {}, ruvia::http_stream_end::end_stream, 0);
            }
            co_await cli.flush();
        }
        EXPECT_EQ(echoed, early);
        check_echo(early);
    });
}

TEST(Ruvia, http2_half_closed_ws_rejected_expectation_and_truncated_capsules) {
    // 1. Half-closed WebSocket before handshake + truncated capsule (open -> RST_STREAM PROTOCOL_ERROR).
    std::optional<ruvia::http2_error_code> cap_rst;
    const ruvia::http_request_head_view cap_req{.method_ = "CONNECT", .protocol_ = "capsule-tunnel", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/capsules"};
    constexpr std::string_view truncated("\x00\x0a\x61\x62", 4);
    obs->halfclose_capsules_ = false;
    run_connected([&](asio::ip::tcp::socket& sock, const ruvia::worker_ref&) -> ruvia::task<void> {
        client_peer cli{sock};
        co_await cli.negotiate();
        const std::array headers{ruvia::http_header_view("sec-websocket-version", "13")};
        const auto wsid = cli.submit({.method_ = "CONNECT", .protocol_ = "websocket", .scheme_ = "http", .authority_ = "proxy.test", .target_ = "/late-fin-websocket", .headers_ = headers});
        co_await cli.flush();
        std::string hc;
        ruvia::test::append_frame(hc, ruvia::http2_frame_type::data, 1, wsid, {});
        check_io((co_await write_wire(sock, hc)).code());
        EXPECT_NE(co_await cli.wait_head(wsid), ruvia::http_status::ok);

        const auto cid = cli.submit(cap_req);
        co_await cli.flush();
        EXPECT_EQ(co_await cli.wait_head(cid), ruvia::http_status::ok);
        (void)cli.conn_.submit_data(cid, truncated, ruvia::http_stream_end::end_stream, 65535);
        co_await cli.flush();
        while (!cap_rst) {
            co_await cli.pump();
            while (auto ev = cli.conn_.next_event()) {
                if (const auto* cl = ev->stream_closed()) {
                    cap_rst = cl->error();
                }
            }
            co_await cli.flush();
        }
    });
    EXPECT_EQ(cap_rst, std::optional(ruvia::http2_error_code::protocol_error));

    // 2. Server half-closed capsule stream: truncated capsule emits no RST_STREAM/GOAWAY and PING still works.
    std::string raw_log;
    const auto ping_acked = [&] {
        for (std::string_view in(raw_log); const auto f = next_frame(in);) {
            if (f->header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::ping) && (f->header_.flags_ & 0x1) != 0 && f->payload_ == "12345678") {
                return true;
            }
        }
        return false;
    };
    obs->halfclose_capsules_ = true;
    run_connected([&](asio::ip::tcp::socket& sock, const ruvia::worker_ref& w) -> ruvia::task<void> {
        client_peer cli{sock, &raw_log};
        co_await cli.negotiate();
        const auto cid = cli.submit(cap_req);
        co_await cli.flush();
        for (bool end = false; !end;) {
            co_await cli.pump();
            while (auto ev = cli.conn_.next_event()) {
                end = end || ev->tunnel_end() != nullptr;
            }
            co_await cli.flush();
        }
        (void)cli.conn_.submit_data(cid, truncated, ruvia::http_stream_end::end_stream, 65535);
        co_await cli.flush();
        (void)co_await ruvia::sleep_for(w, 30ms);
        std::string ping;
        ruvia::test::append_frame(ping, ruvia::http2_frame_type::ping, 0, 0, "12345678");
        check_io((co_await write_wire(sock, ping)).code());
        while (!ping_acked()) {
            co_await cli.pump();
        }
    });
    obs->halfclose_capsules_ = false;
    EXPECT_TRUE(ping_acked());
    for (std::string_view in(raw_log); const auto f = next_frame(in);) {
        EXPECT_TRUE(f->header_.type_ != static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream) && f->header_.type_ != static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway));
    }

    // 3. Rejected Expect discards optimistic request DATA during error handler.
    std::string body;
    run_connected([&body](asio::ip::tcp::socket& sock, const ruvia::worker_ref&) -> ruvia::task<void> {
        auto blk = request_block("POST", "/expect-rejected");
        ruvia::test::hpack_encoder::encode_header(blk, "expect", "x-unknown");
        std::string wire(ruvia::http2_client_preface);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 1, blk);
        const std::string chunk(16384, 'd');
        for (int i = 0; i < 3; ++i) {
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 0, 1, chunk);
        }
        check_io((co_await write_wire(sock, wire)).code());
        std::string rx;
        std::array<char, 16384> buf{};
        for (;;) {
            const auto r = co_await ruvia::async_asio<std::size_t>([&](auto h) {
                sock.async_read_some(asio::buffer(buf), std::move(h));
            });
            check_io(r.code());
            rx.append(buf.data(), r.value());
            std::string_view rem(rx);
            while (const auto f = next_frame(rem)) {
                if (f->header_.stream_id_ == 1 && f->header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) {
                    body.append(f->payload_);
                    if ((f->header_.flags_ & 1U) != 0) {
                        co_return;
                    }
                } else if ((f->header_.stream_id_ == 1 && f->header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream)) || f->header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway)) {
                    throw std::runtime_error("stream reset before error response");
                }
            }
            rx.erase(0, rx.size() - rem.size());
        }
    });
    EXPECT_EQ(body, "body=0");
}

TEST(Ruvia, http2_web_idle_priority_update_and_push_limit_before_first_response_head) {
    obs->seen_urgency_ = -1;
    obs->hold_push_ = true;
    obs->interim_reset_ = false;
    run_connected([](asio::ip::tcp::socket& sock, const ruvia::worker_ref&) -> ruvia::task<void> {
        std::string wire(ruvia::http2_client_preface);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\x00\x02\x00\x00\x00\x01\x00\x03\x00\x00\x00\x02", 12));
        std::array<std::byte, 32> prio{};
        const auto encoded = ruvia::encode_http2_priority_update(prio, 1, {.urgency_ = 1, .incremental_ = false});
        if (!encoded) {
            throw std::runtime_error("H2 priority update encoding failed");
        }
        wire.append(ruvia::as_chars(std::span<const std::byte>(prio)).data(), *encoded);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 1, request_block("GET", "/prio-idle"));
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 0x5, 3, request_block("GET", "/push-parent-cancel"));
        check_io((co_await write_wire(sock, wire)).code());

        // Withdraw capacity only after both promises, then wait for the
        // SETTINGS ACK before allowing either handler to send its first head.
        unsigned promises = 0, acknowledgements = 0;
        bool withdrawn = false, parent_ended = false;
        std::array<bool, 2> cancelled{};
        std::string input, parent;
        while (!parent_ended || !cancelled[0] || !cancelled[1]) {
            std::array<char, 4096> bytes{};
            const auto received = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
                sock.async_read_some(asio::buffer(bytes), std::move(handler));
            });
            check_io(received.code());
            input.append(bytes.data(), received.value());
            std::string_view pending(input);
            while (const auto f = next_frame(pending)) {
                const auto type = static_cast<ruvia::http2_frame_type>(f->header_.type_);
                const auto id = f->header_.stream_id_;
                if (type == ruvia::http2_frame_type::push_promise) {
                    ++promises;
                } else if (type == ruvia::http2_frame_type::settings && (f->header_.flags_ & 1) != 0) {
                    if (++acknowledgements == 2) {
                        obs->hold_push_ = false;
                    }
                } else if (type == ruvia::http2_frame_type::data && id == 3) {
                    parent.append(f->payload_);
                    parent_ended = (f->header_.flags_ & 1) != 0;
                } else if (id == 2 || id == 4) {
                    EXPECT_EQ(type, ruvia::http2_frame_type::rst_stream);
                    EXPECT_EQ(f->payload_, std::string_view("\x00\x00\x00\x08", 4));
                    cancelled[id / 2 - 1] = true;
                }
            }
            input.erase(0, input.size() - pending.size());
            if (promises == 2 && !withdrawn) {
                wire.clear();
                ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\x00\x03\x00\x00\x00\x00", 6));
                check_io((co_await write_wire(sock, wire)).code());
                withdrawn = true;
            }
        }
        EXPECT_EQ(parent, "parent");
    });
    EXPECT_EQ(obs->seen_urgency_.load(), 1);
    EXPECT_TRUE(obs->interim_reset_);
}

}  // namespace http2_connect_tests
