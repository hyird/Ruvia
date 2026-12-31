#include <functional>
#include <future>
#include <map>

#include <asio/read_until.hpp>
#include <asio/ssl.hpp>

#include "request_stream_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_ref.h"
#include "transport/asio_ip_endpoint.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "support/http2_hpack_fixture.h"
#endif
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_test_client.h"
#endif

namespace standalone_websocket_test {
using namespace std::chrono_literals;
using namespace request_stream_test;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

struct target final {
    std::string origin_, authority_;
    ruvia::http_client_versions versions_;
    ruvia::http_protocol_version version_;
    asio::ip::tcp::endpoint endpoint_;
};

struct session_record final {
    ruvia::websocket_termination termination_{};
    std::uint64_t received_{}, sent_{};
};

struct observation final {
    unsigned entered_{}, retired_{}, refused_{}, exclusive_{}, cancelled_{};
    bool opening_received_{}, release_opening_{};
    std::string_view scenario_{"startup"};
    std::optional<ruvia::task<tl::expected<std::optional<ruvia::websocket_message>, std::error_code>>> expired_read_;
    std::optional<ruvia::websocket> expired_session_;
    std::optional<ruvia::task<ruvia::websocket_accept_result>> expired_accept_;
    std::map<std::string, ruvia::websocket_rejection, std::less<>> rejections_;
    std::map<std::string, session_record, std::less<>> sessions_;

    void record(std::string_view path, const ruvia::websocket& ws) {
        sessions_.insert_or_assign(std::string(path), session_record{ws.termination(), ws.bytes_received(), ws.bytes_sent()});
    }
    [[nodiscard]] session_record session(std::string_view path) const {
        return sessions_.at(std::string(path));
    }
};

struct request_retirement final {
    observation& obs_;
    explicit request_retirement(observation& obs) :
        obs_(obs) {
        ++obs_.entered_;
    }
    ~request_retirement() {
        ++obs_.retired_;
    }
};

ruvia::task<void> expect_read_errc(ruvia::task<tl::expected<std::optional<ruvia::websocket_message>, std::error_code>> op, std::errc expected, bool& matched) {
    matched = co_await fails_with_errc(std::move(op), expected);
}
ruvia::task<void> read_op_to_end(ruvia::task<tl::expected<std::optional<ruvia::websocket_message>, std::error_code>> op, bool* ended) {
    const auto res = co_await std::move(op);
    *ended = !res.has_value() || !res->has_value();
}

constexpr std::size_t fragment_count = 4;
std::string fragment_payload(std::size_t idx) {
    return std::string(3000, static_cast<char>('a' + idx));
}

ruvia::task<void> exchange_fragmented(ruvia::websocket& ws, bool is_client) {
    for (const bool compress : {false, true}) {
        const auto before = ws.bytes_sent();
        auto msg = is_client ? ws.begin_binary({.compress_ = compress}) : ws.begin_text({.compress_ = compress});
        auto moved = std::move(ws);
        EXPECT_TRUE(co_await throws_as<std::logic_error>([&] {
            return moved.text("overlap");
        }));
        for (std::size_t i = 0; i + 1 < fragment_count; ++i) {
            check_client(co_await msg.write(fragment_payload(i)));
            if (i == 0) {
                check_client(co_await moved.ping("between"));
            }
            EXPECT_GT(moved.bytes_sent(), before);
        }
        check_client(co_await std::move(msg).finish(fragment_payload(fragment_count - 1)));
        ws = std::move(moved);
    }
    std::string expected;
    for (std::size_t i = 0; i < fragment_count; ++i) {
        expected += fragment_payload(i);
    }
    for (unsigned i = 0; i != 2; ++i) {
        const auto msg = unwrap_client(co_await ws.read());
        EXPECT_TRUE(msg && msg->is_binary() != is_client && msg->text() == expected);
    }
}

ruvia::task<void> close_under_pending_read(ruvia::websocket& ws, const ruvia::worker_ref& worker) {
    const auto start = unwrap_client(co_await ws.read());
    EXPECT_TRUE(start && start->text() == "start");
    bool timed_out = false, cancelled = false;
    co_await expect_read_errc(ws.read({.timeout_ = 20ms}), std::errc::timed_out, timed_out);
    {
        ruvia::stop_source stop;
        ruvia::task_group reads(worker);
        reads.spawn(expect_read_errc(ws.read({.stop_token_ = stop.token()}), std::errc::operation_canceled, cancelled));
        stop.request_stop();
        co_await reads.join();
    }
    EXPECT_TRUE(timed_out && cancelled && ws.termination() == ruvia::websocket_termination::none);
    check_client(co_await ws.text("interrupted"));
    const auto resumed = unwrap_client(co_await ws.read());
    EXPECT_TRUE(resumed && resumed->text() == "resume");
    bool ended = false;
    ruvia::task_group reads(worker);
    reads.spawn(read_op_to_end(ws.read(), &ended));
    std::exception_ptr err;
    try {
        check_client(co_await ws.close({.code_ = ruvia::websocket_close_code(4001), .reason_ = "token expired"}));
    } catch (...) {
        err = std::current_exception();
        ws.abort();
    }
    co_await reads.join();
    if (err) {
        std::rethrow_exception(err);
    }
    EXPECT_TRUE(ended);
}

ruvia::task<void> serve(ruvia::request_stream& req, observation& obs) {
    request_retirement guard(obs);
    const auto path = req.request().path();
    if (path == "/hold-opening") {
        obs.opening_received_ = true;
        EXPECT_TRUE(co_await await_condition(req.worker(), [&obs] {
            return obs.release_opening_;
        }, req.stop_token()));
    }
    if (path == "/forbidden" || path == "/cold" || path == "/hold-opening" || path == "/ordinary") {
        if (path == "/cold") {
            obs.expired_accept_.emplace(req.accept_websocket());
        }
        co_await req.response().stream({.status_ = ruvia::http_status::forbidden}).finish();
        if (path == "/forbidden") {
            obs.exclusive_ += co_await throws_as<std::logic_error>([&] {
                return req.accept_websocket();
            });
        }
        co_return;
    }
    if (path == "/wire") {
        for (unsigned i = 0; i < 20; ++i) {
            req.response().overrides().header("X-Scatter-" + std::to_string(i), "owned-handshake-field");
        }
    } else if (path == "/exchange") {
        EXPECT_TRUE(co_await throws_as<std::invalid_argument>([&] {
            return req.accept_websocket({.subprotocols_ = {"dup", "dup"}});
        }));
    }
    ruvia::websocket_route_config cfg{.subprotocols_ = {"standalone.v1"}, .require_subprotocol_ = true, .deflate_ = {.context_takeover_ = true}};
    if (path == "/heartbeat") {
        cfg.lifecycle_.heartbeat_ = {.ping_interval_ = 20ms, .pong_timeout_ = 40ms};
    } else if (path == "/close") {
        cfg.lifecycle_.close_handshake_timeout_ = 40ms;
    } else if (path == "/limit") {
        cfg.max_message_bytes_ = ruvia::protocol_byte_limit::limited(256);
    }
    {
        auto discarded = req.accept_websocket(cfg);
    }
    auto accepting = req.accept_websocket(cfg);
    cfg.subprotocols_.clear();
    const auto accepted = co_await std::move(accepting);
    auto* ws = accepted.session();
    if (ws == nullptr) {
        ++obs.refused_;
        obs.rejections_.insert_or_assign(std::string(path), *accepted.rejection());
        co_return;
    }
    EXPECT_EQ(ws->subprotocol(), "standalone.v1");
    obs.exclusive_ += co_await throws_as<std::logic_error>([&] {
        return req.accept_tunnel();
    });
    obs.exclusive_ += co_await throws_as<std::logic_error>([&] {
        return req.accept_websocket();
    });
    obs.exclusive_ += co_await throws_as<std::logic_error>([&] {
        return req.response().stream().commit();
    });

    if (path == "/limit") {
        const auto first = unwrap_client(co_await ws->read());
        EXPECT_TRUE(first && first->text().size() == 256U);
        check_client(co_await ws->text(std::string(1024, 'r'), {.compress_ = false}));
        EXPECT_FALSE(unwrap_client(co_await ws->read()).has_value());
        obs.record(path, *ws);
    } else if (path == "/close") {
        co_return;
    } else if (path == "/moved") {
        obs.expired_session_.emplace(std::move(*ws));
    } else if (path == "/shared") {
        co_await exchange_fragmented(*ws, false);
        EXPECT_FALSE(unwrap_client(co_await ws->read()).has_value());
        obs.record(path, *ws);
    } else if (path == "/graceful") {
        co_await close_under_pending_read(*ws, req.worker());
        obs.record(path, *ws);
    } else if (path == "/abort") {
        EXPECT_TRUE(unwrap_client(co_await ws->read()).has_value());
        ws->abort();
        obs.record(path, *ws);
    } else if (path == "/eof" || path == "/invalid-frame") {
        EXPECT_FALSE(unwrap_client(co_await ws->read()).has_value());
        obs.record(path, *ws);
    } else if (path == "/fail") {
        throw std::runtime_error("private application failure");
    } else if (path == "/heartbeat" || path == "/cancel" || path == "/host") {
        const auto res = co_await ws->read();
        EXPECT_TRUE(!res.has_value() || !res->has_value());
        if (path == "/heartbeat") {
            obs.record(path, *ws);
        }
        obs.cancelled_ += req.stop_token().stop_requested();
    } else if (path == "/wire") {
        const auto msg = unwrap_client(co_await ws->read());
        EXPECT_TRUE(msg && msg->text() == "prebuffered");
        check_client(co_await ws->ping("probe"));
        check_client(co_await ws->text(std::string(2048, 'x')));
        EXPECT_FALSE(unwrap_client(co_await ws->read()).has_value());
        obs.expired_read_.emplace(ws->read());
    } else {
        auto msg = unwrap_client(co_await ws->read());
        EXPECT_TRUE(msg && msg->opcode() == ruvia::websocket_opcode::text && msg->text() == std::string(4096, 'z'));
        check_client(co_await ws->text("accepted:4096", {.compress_ = false}));
        check_client(co_await ws->binary(bytes_of("binary-response")));
        check_client(co_await ws->text(std::string(4096, 'x')));
        check_client(co_await ws->ping("server-control"));
        msg = unwrap_client(co_await ws->read());
        EXPECT_TRUE(msg && msg->opcode() == ruvia::websocket_opcode::binary && msg->text() == std::string_view("\0\1\2\3", 4));
        check_client(co_await ws->text("binary:4"));
        EXPECT_FALSE(unwrap_client(co_await ws->read()).has_value());
        obs.record(path, *ws);
    }
}

std::string masked_frame(unsigned opcode, std::string_view payload, bool final = true, bool compressed = false) {
    constexpr std::array<unsigned char, 4> mask{0x37, 0xfa, 0x21, 0x3d};
    std::string bytes;
    bytes.push_back(static_cast<char>((final ? 0x80U : 0U) | (compressed ? 0x40U : 0U) | opcode));
    if (payload.size() <= 125) {
        bytes.push_back(static_cast<char>(0x80U | payload.size()));
    } else {
        bytes.push_back(static_cast<char>(0xfe));
        bytes.push_back(static_cast<char>(payload.size() >> 8U));
        bytes.push_back(static_cast<char>(payload.size() & 0xffU));
    }
    for (const auto b : mask) {
        bytes.push_back(static_cast<char>(b));
    }
    for (std::size_t i = 0; i != payload.size(); ++i) {
        bytes.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^ mask[i % 4]));
    }
    return bytes;
}

class wire_peer final {
public:
    explicit wire_peer(asio::io_context& io) :
        socket_(io) {}
    ~wire_peer() {
        abort();
    }

    ruvia::task<void> open(ruvia::http_client& client, const target& dst, std::string_view path, bool prebuffer = false, bool invalid_version = false) {
        if (dst.version_ != ruvia::http_protocol_version::http11) {
            result_.emplace(unwrap_client(co_await client.executor().connect(dst.authority_).protocol("websocket").target(path).set_header("Sec-WebSocket-Version", "13").set_header("Sec-WebSocket-Protocol", "standalone.v1").set_header("Sec-WebSocket-Extensions", "permessage-deflate").open()));
            auto* t = result_->tunnel();
            if (t == nullptr) {
                throw std::runtime_error("extended CONNECT refused");
            }
            EXPECT_TRUE(t->status() == ruvia::http_status::ok && t->protocol_version() == dst.version_ && t->header("Sec-WebSocket-Protocol") == "standalone.v1" && t->header("Sec-WebSocket-Extensions").has_value());
            if (path == "/wire") {
                for (unsigned i = 0; i < 20; ++i) {
                    EXPECT_EQ(t->header("X-Scatter-" + std::to_string(i)), "owned-handshake-field");
                }
            }
            if (prebuffer) {
                co_await write(masked_frame(1, "prebuffered"));
            }
            co_return;
        }
        co_await async_connect_raw(socket_, dst.endpoint_);
        std::string head = "GET " + std::string(path) + " HTTP/1.1\r\nHost: " + dst.authority_ + "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: " + (invalid_version ? "12" : "13") + "\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Protocol: standalone.v1\r\nSec-WebSocket-Extensions: permessage-deflate\r\n\r\n";
        if (prebuffer) {
            head += masked_frame(1, "prebuffered");
        }
        co_await write(head);
        const auto rd = co_await ruvia::async_asio<std::size_t>([&](auto h) {
            asio::async_read_until(socket_, asio::dynamic_buffer(input_), "\r\n\r\n", std::move(h));
        });
        if (rd.code()) {
            throw std::system_error(rd.code());
        }
        const auto resp = input_.substr(0, rd.value());
        if (invalid_version) {
            EXPECT_TRUE(resp.starts_with("HTTP/1.1 400 ") && resp.find("Sec-WebSocket-Version: 13") != std::string::npos);
            co_return;
        }
        EXPECT_TRUE(resp.starts_with("HTTP/1.1 101 ") && resp.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != std::string::npos && resp.find("standalone.v1") != std::string::npos && resp.find("permessage-deflate") != std::string::npos);
        if (path == "/wire") {
            std::vector<ruvia::http_header_view> fields;
            fields.reserve(32);
            std::string_view rem(resp);
            rem.remove_prefix(rem.find("\r\n") + 2);
            for (auto end = rem.find("\r\n"); end != std::string_view::npos && end != 0; end = rem.find("\r\n")) {
                const auto line = rem.substr(0, end);
                if (const auto colon = line.find(':'); colon != std::string_view::npos) {
                    fields.emplace_back(line.substr(0, colon), ruvia::http_trim_ows(line.substr(colon + 1)));
                }
                rem.remove_prefix(end + 2);
            }
            for (unsigned i = 0; i < 20; ++i) {
                const auto found = ruvia::find_unique_http_header(fields, "X-Scatter-" + std::to_string(i));
                EXPECT_TRUE(found.status_ == ruvia::unique_lookup_status::found && found.value_ == "owned-handshake-field");
            }
        }
        input_.erase(0, rd.value());
    }

    ruvia::task<void> write(std::string_view bytes) {
        if (result_) {
            check_client(co_await result_->tunnel()->stream().write(bytes));
        } else {
            co_await async_write_raw(socket_, bytes);
        }
    }

    struct frame final {
        unsigned opcode_;
        bool compressed_;
        std::string payload_;
        bool final_;
    };

    ruvia::task<std::optional<frame>> read_frame() {
        if (!(co_await fill(2))) {
            co_return std::nullopt;
        }
        const auto b0 = static_cast<unsigned char>(input_[0]), b1 = static_cast<unsigned char>(input_[1]);
        EXPECT_EQ(b1 & 0x80U, 0U);
        std::size_t size = b1 & 0x7fU, off = 2;
        if (size == 126) {
            if (!(co_await fill(4))) {
                throw std::runtime_error("truncated frame length");
            }
            size = (static_cast<unsigned char>(input_[2]) << 8U) | static_cast<unsigned char>(input_[3]);
            off = 4;
        }
        if (!(co_await fill(off + size))) {
            throw std::runtime_error("truncated frame payload");
        }
        frame out{b0 & 0x0fU, (b0 & 0x40U) != 0, input_.substr(off, size), (b0 & 0x80U) != 0};
        input_.erase(0, off + size);
        co_return out;
    }

    ruvia::task<void> finish() {
        if (result_) {
            check_client(co_await result_->tunnel()->stream().finish());
        } else {
            std::error_code ec;
            socket_.shutdown(asio::ip::tcp::socket::shutdown_send, ec);
        }
    }
    void abort() {
        if (result_ && result_->tunnel()) {
            result_->tunnel()->stream().abort();
        }
        ruvia::close_socket(socket_);
    }

private:
    ruvia::task<bool> fill(std::size_t n) {
        while (input_.size() < n) {
            if (result_) {
                auto c = unwrap_client(co_await result_->tunnel()->stream().read_text());
                if (!c) {
                    co_return false;
                }
                input_.append(*c);
            } else {
                std::array<char, 4096> buf;
                const auto rd = co_await ruvia::async_asio<std::size_t>([&](auto h) {
                    socket_.async_read_some(asio::buffer(buf), std::move(h));
                });
                input_.append(buf.data(), rd.value());
                if (rd.code() == asio::error::eof) {
                    co_return input_.size() >= n;
                }
                if (rd.code()) {
                    throw std::system_error(rd.code());
                }
            }
        }
        co_return true;
    }

    asio::ip::tcp::socket socket_;
    std::optional<ruvia::http_client_tunnel_result> result_;
    std::string input_;
};

ruvia::task<void> await_retirement(ruvia::http_server& server, const observation& obs) {
    EXPECT_TRUE(co_await request_stream_test::await_condition(server.worker(), [&] {
        return obs.entered_ == obs.retired_;
    }, {}, 3000));
}

void reject_invalid_extended_connect([[maybe_unused]] const target& dst, [[maybe_unused]] const std::filesystem::path& ca_file) {
#if defined(RUVIA_ENABLE_HTTP2)
    if (dst.version_ == ruvia::http_protocol_version::http2) {
        asio::io_context io;
        auto tls = make_tls_client_ctx(&ca_file);
        auto s = dial_tls_client(io, tls, dst.endpoint_, "127.0.0.1", "\x02h2", nullptr, true);
        std::string wire(ruvia::http2_client_preface);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
        asio::write(s, asio::buffer(wire));
        const auto dl = std::chrono::steady_clock::now() + 3s;
        for (;;) {
            const auto f = ruvia::test::read_frame(s, dl);
            if (f.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::settings) && (f.header_.flags_ & 1U) == 0) {
                break;
            }
        }
        wire.clear();
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 1, 0, {});
        std::string block;
        for (const auto& [k, v] : std::array<std::pair<std::string_view, std::string_view>, 7>{{{":method", "CONNECT"}, {":protocol", "websocket"}, {":scheme", "https"}, {":authority", dst.authority_}, {":path", "/invalid-version"}, {"sec-websocket-version", "12"}, {"sec-websocket-protocol", "standalone.v1"}}}) {
            ruvia::test::hpack_encoder::encode_header(block, k, v);
        }
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, 1, block);
        asio::write(s, asio::buffer(wire));
        block.clear();
        ruvia::test::hpack_decoder dec;
        bool ended = false;
        for (;;) {
            const auto f = ruvia::test::read_frame(s, dl);
            if (f.header_.stream_id_ != 1) {
                continue;
            }
            if (f.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::headers)) {
                ended = (f.header_.flags_ & 1U) != 0;
            }
            block.append(f.payload_);
            if ((f.header_.flags_ & 4U) == 0) {
                continue;
            }
            bool got_status = false, got_ver = false;
            EXPECT_EQ(dec.decode(block, [&](std::string_view k, std::string_view v) {
                got_status |= k == ":status" && v == "400";
                got_ver |= k == "sec-websocket-version" && v == "13";
                return true;
            }),
                ruvia::test::hpack_decode_status::accepted);
            EXPECT_TRUE(got_status && got_ver);
            while (!ended) {
                const auto body = ruvia::test::read_frame(s, dl);
                ended = body.header_.stream_id_ == 1 && (body.header_.flags_ & 1U) != 0;
            }
            return;
        }
    }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    if (dst.version_ == ruvia::http_protocol_version::http3) {
        const auto port = static_cast<std::uint16_t>(std::stoul(dst.authority_.substr(dst.authority_.rfind(':') + 1)));
        ruvia::test::http3_raw_request_client peer({asio::ip::address_v4::loopback(), port}, ca_file, "127.0.0.1", 3s);
        const auto resp = peer.request({{":method", "CONNECT"}, {":protocol", "websocket"}, {":scheme", "https"}, {":authority", dst.authority_}, {":path", "/invalid-version"}, {"sec-websocket-version", "12"}, {"sec-websocket-protocol", "standalone.v1"}}, false);
        EXPECT_TRUE(resp.status_ == 400 && resp.header("sec-websocket-version") == "13");
        return;
    }
#endif
    throw std::logic_error("malformed extended CONNECT needs HTTP/2 or HTTP/3");
}

ruvia::task<void> exercise(ruvia::http_client& client, const target& dst, ruvia::http_server& server, observation& obs, asio::io_context& io, const std::filesystem::path& ca_file) {
    // 1) Receive-only 256B limit: exact 256B deflate accepted, oversized 1024B reply sent, deflate overflow -> 1009.
    {
        obs.scenario_ = "/limit";
        wire_peer peer(io);
        co_await peer.open(client, dst, "/limit");
        ruvia::websocket_deflate_encoder encoder({.compression_level_ = 6, .window_bits_ = 15});
        const auto deflate_frame = [&](std::string_view p) {
            std::string enc;
            EXPECT_TRUE(encoder.deflate_message(p, enc) && enc.size() < 256U);
            return masked_frame(1, enc, true, true);
        };
        co_await peer.write(deflate_frame(std::string(256, 'a')));
        const auto reply = co_await peer.read_frame();
        EXPECT_TRUE(reply && reply->opcode_ == 1U && !reply->compressed_ && reply->payload_ == std::string(1024, 'r'));
        co_await peer.write(deflate_frame(std::string(8192, 'a')));
        const auto close = co_await peer.read_frame();
        EXPECT_TRUE(close && close->opcode_ == 8U && !close->compressed_ && close->payload_ == std::string("\x03\xf1", 2));
        co_await await_retirement(server, obs);
        EXPECT_EQ(obs.session("/limit").termination_, ruvia::websocket_termination::message_too_large);
    }

    if (dst.version_ != ruvia::http_protocol_version::http11) {
        // A new Extended CONNECT on a reused session waits for the previous
        // handshake, without sending HEADERS or blocking ordinary streams.
        obs.scenario_ = "/hold-opening";
        ruvia::task_group pending(server.worker());
        pending.spawn([](ruvia::http_executor executor) -> ruvia::task<void> {
            const auto held = co_await executor.websocket("/hold-opening").connect();
            EXPECT_TRUE(!held && held.error().code() == ruvia::http_client_errc::handshake_rejected && held.error().status() == ruvia::http_status::forbidden);
        }(client.executor()));
        std::exception_ptr failure;
        try {
            EXPECT_TRUE(co_await await_condition(server.worker(), [&obs] {
                return obs.opening_received_;
            }));
            const auto blocked = co_await client.executor().websocket("/forbidden").configure({.timeouts_ = {.connect_ = 50ms}}).connect();
            EXPECT_TRUE(!blocked && blocked.error().code() == std::errc::timed_out && !blocked.error().request_written());
            auto ordinary = unwrap_client(co_await client.executor().get("/ordinary").send());
            EXPECT_TRUE(ordinary.status() == ruvia::http_status::forbidden && ordinary.connection_info().reused_);
        } catch (...) {
            failure = std::current_exception();
        }
        obs.release_opening_ = true;
        co_await pending.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        co_await await_retirement(server, obs);
    }

    // 2) Fragmented text/binary + deflate + interleaved Ping + abandoned message + expired moved session.
    {
        obs.scenario_ = "/shared";
        auto ws = unwrap_client(co_await client.executor().websocket("/shared").subprotocol("standalone.v1").deflate({.compression_ = {.enabled_ = true}}).connect());
        co_await exchange_fragmented(ws, true);
        {
            auto abandoned = ws.begin_text();
            check_client(co_await abandoned.write("partial"));
        }
        EXPECT_EQ(ws.termination(), ruvia::websocket_termination::aborted);
        co_await await_retirement(server, obs);
    }
    {
        obs.scenario_ = "/moved";
        auto ws = unwrap_client(co_await client.executor().websocket("/moved").subprotocol("standalone.v1").connect());
        EXPECT_FALSE(unwrap_client(co_await ws.read()).has_value());
        co_await await_retirement(server, obs);
        EXPECT_TRUE(co_await throws_as<std::logic_error>([&] {
            return obs.expired_session_->read();
        }));
        obs.expired_session_.reset();
    }

    // 3) Full exchange: text/binary/deflate/ping/close + wire byte counters.
    {
        obs.scenario_ = "/exchange";
        auto ws = unwrap_client(co_await client.executor().websocket("/exchange").subprotocol("standalone.v1").deflate({.compression_ = {.enabled_ = true}}).connect());
        EXPECT_EQ(ws.subprotocol(), "standalone.v1");
        check_client(co_await ws.text(std::string(4096, 'z')));
        const auto m1 = unwrap_client(co_await ws.read());
        EXPECT_TRUE(m1 && m1->text() == "accepted:4096");
        const auto m2 = unwrap_client(co_await ws.read());
        EXPECT_TRUE(m2 && m2->opcode() == ruvia::websocket_opcode::binary && m2->text() == "binary-response");
        const auto m3 = unwrap_client(co_await ws.read());
        EXPECT_TRUE(m3 && m3->text() == std::string(4096, 'x'));
        check_client(co_await ws.ping("client-control"));
        check_client(co_await ws.binary(bytes_of(std::string_view("\0\1\2\3", 4)), {.compress_ = false}));
        auto m4 = unwrap_client(co_await ws.read());
        EXPECT_TRUE(m4 && m4->text() == "binary:4");
        check_client(co_await ws.close());
        co_await await_retirement(server, obs);
        const auto rec = obs.session("/exchange");
        EXPECT_TRUE(ws.peer_close_code() == ruvia::websocket_close_status::normal_closure && ws.termination() == ruvia::websocket_termination::local_close && rec.termination_ == ruvia::websocket_termination::peer_close && ws.bytes_sent() == rec.received_ && ws.bytes_received() == rec.sent_ && ws.bytes_sent() < 4096U && ws.bytes_received() < 4096U);
    }

    // 4) Graceful read timeout/cancellation + close(4001) under pending read.
    {
        obs.scenario_ = "/graceful";
        auto orig = unwrap_client(co_await client.executor().websocket("/graceful").subprotocol("standalone.v1").connect());
        auto cold_read = orig.read({.timeout_ = 20ms});
        auto ws = std::move(orig);
        bool timed_out = false, cancelled = false;
        co_await expect_read_errc(std::move(cold_read), std::errc::timed_out, timed_out);
        {
            ruvia::stop_source stop;
            ruvia::task_group reads(ws.worker());
            reads.spawn(expect_read_errc(ws.read({.stop_token_ = stop.token()}), std::errc::operation_canceled, cancelled));
            auto moved = std::move(ws);
            stop.request_stop();
            co_await reads.join();
            ws = std::move(moved);
        }
        EXPECT_TRUE(timed_out && cancelled && ws.connected());
        check_client(co_await ws.text("start"));
        const auto mid = unwrap_client(co_await ws.read());
        EXPECT_TRUE(mid && mid->text() == "interrupted");
        check_client(co_await ws.text("resume"));
        EXPECT_FALSE(unwrap_client(co_await ws.read()).has_value());
        co_await await_retirement(server, obs);
        EXPECT_TRUE(ws.peer_close_code() == ruvia::websocket_close_code(4001) && ws.peer_close_reason() == "token expired" && ws.termination() == ruvia::websocket_termination::peer_close && obs.session("/graceful").termination_ == ruvia::websocket_termination::local_close);
    }

    // 5) Handshake rejections, expired cold accept, and invalid WebSocket version.
    for (const auto path : {"/forbidden", "/missing-subprotocol", "/cold"}) {
        obs.scenario_ = path;
        const auto opened = co_await client.executor().websocket(path).connect();
        EXPECT_TRUE(!opened && opened.error().code() == ruvia::make_error_code(ruvia::http_client_errc::handshake_rejected) && opened.error().status() == (path == std::string_view("/missing-subprotocol") ? ruvia::http_status::bad_request : ruvia::http_status::forbidden));
    }
    EXPECT_TRUE(obs.expired_accept_.has_value() && co_await throws_as<std::logic_error>(std::move(*obs.expired_accept_)));
    obs.expired_accept_.reset();
    obs.scenario_ = "/invalid-version";
    if (dst.version_ == ruvia::http_protocol_version::http11) {
        wire_peer invalid(io);
        co_await invalid.open(client, dst, "/invalid-version", false, true);
    } else {
        auto fut = std::async(std::launch::async, [&] {
            reject_invalid_extended_connect(dst, ca_file);
        });
        while (fut.wait_for(0s) != std::future_status::ready) {
            (void)co_await ruvia::sleep_for(server.worker(), 1ms);
        }
        fut.get();
    }
    co_await await_retirement(server, obs);
    EXPECT_TRUE(obs.rejections_.at("/invalid-version").code_ == "unsupported_websocket_version" && obs.rejections_.at("/missing-subprotocol").code_ == "unsupported_websocket_subprotocol");
    obs.rejections_.clear();

    // 6) Wire handshake scatter headers, prebuffered frame, auto Pong, expired read, handler 1011.
    {
        obs.scenario_ = "/wire";
        wire_peer peer(io);
        co_await peer.open(client, dst, "/wire", true);
        const auto ping = co_await peer.read_frame();
        EXPECT_TRUE(ping && ping->opcode_ == 9U && ping->payload_ == "probe");
        if (ping) {
            co_await peer.write(masked_frame(10, ping->payload_));
        }
        const auto comp = co_await peer.read_frame();
        co_await peer.write(masked_frame(9, "wire-control"));
        const auto pong = co_await peer.read_frame();
        co_await peer.write(masked_frame(8, std::string_view("\x03\xe8", 2)));
        const auto close = co_await peer.read_frame();
        EXPECT_TRUE(comp && comp->opcode_ == 1U && comp->compressed_ && comp->payload_.size() < 2048U && pong && pong->opcode_ == 10U && !pong->compressed_ && pong->payload_ == "wire-control" && close && close->opcode_ == 8U && close->payload_ == std::string_view("\x03\xe8", 2));
        co_await await_retirement(server, obs);
        EXPECT_TRUE(obs.expired_read_.has_value() && co_await throws_as<std::logic_error>(std::move(*obs.expired_read_)));
        obs.expired_read_.reset();
    }
    {
        obs.scenario_ = "/fail";
        wire_peer peer(io);
        co_await peer.open(client, dst, "/fail");
        const auto close = co_await peer.read_frame();
        EXPECT_TRUE(close && close->opcode_ == 8U && close->payload_ == std::string_view("\x03\xf3internal server error", 23));
        co_await peer.write(masked_frame(8, std::string_view("\x03\xf3", 2)));
        co_await await_retirement(server, obs);
    }

    // 7) Client reset, heartbeat/close timeouts, abrupt abort, EOF, and 1002 protocol failure.
    {
        obs.scenario_ = "/cancel";
        std::optional<ruvia::websocket> ws(unwrap_client(co_await client.executor().websocket("/cancel").subprotocol("standalone.v1").connect()));
        auto cold = ws->read();
        bool ended = false;
        ruvia::task_group reads(client.worker());
        reads.spawn(read_op_to_end(ws->read(), &ended));
        ws.reset();
        co_await reads.join();
        EXPECT_TRUE(ended && co_await throws_as<std::logic_error>(std::move(cold)));
        co_await await_retirement(server, obs);
    }
    for (const auto path : {"/heartbeat", "/close"}) {
        obs.scenario_ = path;
        wire_peer peer(io);
        co_await peer.open(client, dst, path);
        const auto t0 = std::chrono::steady_clock::now();
        const auto ctrl = co_await peer.read_frame();
        EXPECT_TRUE(ctrl && ctrl->opcode_ == (path == std::string_view("/heartbeat") ? 9U : 8U));
        bool retired = false;
        try {
            retired = !(co_await peer.read_frame()).has_value();
        } catch (const std::system_error&) {
            retired = true;
        }
        EXPECT_TRUE(retired && std::chrono::steady_clock::now() - t0 < 2s);
        co_await await_retirement(server, obs);
        if (path == std::string_view("/heartbeat")) {
            EXPECT_EQ(obs.session(path).termination_, ruvia::websocket_termination::timeout);
        }
    }
    struct term_case final {
        std::string_view path_;
        std::string payload_, close_code_;
        ruvia::websocket_termination term_;
    };
    for (const auto& tc : std::array{
             term_case{"/cancel", "", "", ruvia::websocket_termination::none},
             term_case{"/abort", masked_frame(1, "abort"), "", ruvia::websocket_termination::aborted},
             term_case{"/eof", "", "", ruvia::websocket_termination::eof},
             term_case{"/invalid-frame", std::string("\x81\x01x", 3), std::string("\x03\xea", 2), ruvia::websocket_termination::protocol_error},
         }) {
        obs.scenario_ = tc.path_;
        wire_peer p(io);
        co_await p.open(client, dst, tc.path_);
        if (tc.path_ == "/cancel") {
            p.abort();
        } else if (tc.path_ == "/eof") {
            co_await p.finish();
        } else {
            co_await p.write(tc.payload_);
        }
        if (!tc.close_code_.empty()) {
            const auto close = co_await p.read_frame();
            EXPECT_TRUE(close && close->opcode_ == 8U && close->payload_ == tc.close_code_);
        }
        co_await await_retirement(server, obs);
        if (tc.path_ != "/cancel") {
            EXPECT_EQ(obs.session(tc.path_).termination_, tc.term_);
        }
    }
}

ruvia::task<void> run_protocol(asio::io_context& io, const ruvia::worker_ref& loop, ruvia::http_client_versions protocol) {
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    const ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    observation obs;
    ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& req) {
        return serve(req, obs);
    }},
        {.connection_scan_interval_ = 5ms});
    add_multi_proto_listeners(server, plain.endpoint().port(), secure.endpoint().port(), udp.endpoint().port(), identity);
    const auto auth_of = [](std::uint16_t p) {
        return "127.0.0.1:" + std::to_string(p);
    };
    std::exception_ptr err;
    try {
        co_await server.start();
        std::vector<target> dsts{{"http://" + auth_of(plain.endpoint().port()), auth_of(plain.endpoint().port()), {.http2_ = false}, ruvia::http_protocol_version::http11, plain.endpoint()}};
#if defined(RUVIA_ENABLE_HTTP2)
        dsts.push_back({"https://" + auth_of(secure.endpoint().port()), auth_of(secure.endpoint().port()), {.http1_ = false}, ruvia::http_protocol_version::http2, secure.endpoint()});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
        dsts.push_back({"https://" + auth_of(udp.endpoint().port()), auth_of(udp.endpoint().port()), {.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, {}});
#endif
        for (const auto& dst : dsts) {
            if (dst.versions_ != protocol) {
                continue;
            }
            const client_target ct{dst.origin_, dst.versions_, dst.version_, ""};
            co_await with_client_for_target(loop, ct, identity.ca_file_, 20s, [&](ruvia::http_client& client, const client_target&) -> ruvia::task<void> {
                try {
                    co_await exercise(client, dst, server, obs, io, identity.ca_file_);
                    obs.scenario_ = "/host";
                    wire_peer pending(io);
                    co_await pending.open(client, dst, "/host");
                    server.request_stop();
                    co_await server.shutdown();
                    EXPECT_TRUE(obs.entered_ == obs.retired_ && server.stats().active_connections_ == 0U);
                } catch (const std::exception& e) {
                    throw std::runtime_error(std::string(obs.scenario_) + ": " + e.what());
                }
            });
        }
    } catch (...) {
        err = std::current_exception();
    }
    co_await server.shutdown();
    EXPECT_TRUE(obs.entered_ == obs.retired_ && obs.refused_ > 0U && obs.exclusive_ >= 4U && obs.cancelled_ > 0U);
    if (err) {
        std::rethrow_exception(err);
    }
}

void exercise_protocol(ruvia::http_client_versions protocol) {
    ruvia::blocking_pool prep({.thread_count_ = 1});
    ruvia::test::run_on_loop([protocol](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref&) {
        return run_protocol(io, loop, protocol);
    }, {.blocking_pool_ = &prep});
}

}  // namespace standalone_websocket_test

TEST(Ruvia, independent_http1_websocket_handshake_frames_liveness_and_retirement) {
    standalone_websocket_test::exercise_protocol(ruvia::http_client_versions{.http2_ = false});
}
#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, independent_http2_websocket_handshake_frames_liveness_and_retirement) {
    standalone_websocket_test::exercise_protocol(ruvia::http_client_versions{.http1_ = false});
}
#endif
#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, independent_http3_websocket_handshake_frames_liveness_and_retirement) {
    standalone_websocket_test::exercise_protocol(ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true});
}
#endif
