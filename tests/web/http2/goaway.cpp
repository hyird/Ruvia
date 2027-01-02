#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/socket_base.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_response.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/router.h"
#include "ruvia/streaming.h"
#include "support/http2_hpack_fixture.h"

namespace http2_goaway_test {
using namespace std::chrono_literals;
using ruvia::test::append_frame;
using frame = ruvia::test::received_frame;

struct obs final {
    std::atomic<bool> entered_{}, cancelled_{};
    std::atomic<int> uploads_{};
    std::atomic<std::size_t> uploaded_bytes_{};
};

class goaway_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/held", &goaway_routes::held);
        r.get("/brief", &goaway_routes::brief);
        r.get("/large", &goaway_routes::large);
        r.get("/segments", &goaway_routes::segments);
        r.get("/batch", &goaway_routes::batch);
        r.post("/upload", &goaway_routes::upload);
        r.get("/stalled", &goaway_routes::stalled);
    }

private:
    ruvia::task<ruvia::http_response> held(ruvia::buffered_context& c) {
        auto& state = c.worker_state<obs>();
        state.entered_ = true;
        state.cancelled_ = co_await ruvia::sleep_for(c.worker(), 3s, c.stop_token()) == ruvia::sleep_status::cancelled;
        co_return ruvia::response::text("held");
    }
    ruvia::task<ruvia::http_response> brief(ruvia::buffered_context&) {
        co_return ruvia::response::text("brief");
    }
    ruvia::task<ruvia::http_response> large(ruvia::buffered_context&) {
        co_return ruvia::response::text(std::string(64 * 1024, 'x'));
    }
    ruvia::task<ruvia::http_response> segments(ruvia::buffered_context&) {
        ruvia::response_body_sequence body;
        for (int i = 0; i < 128; ++i) {
            body.append("x");
        }
        co_return ruvia::response::body(std::move(body));
    }
    ruvia::task<void> batch(ruvia::stream_context& c) {
        auto writer = co_await c.response().stream_text().commit();
        if (writer) {
            std::vector<ruvia::outbound_bytes> chunks;
            chunks.reserve(128);
            for (int i = 0; i < 128; ++i) {
                chunks.emplace_back("x");
            }
            co_await writer->writev(std::move(chunks));
        }
    }
    ruvia::task<ruvia::http_response> upload(ruvia::buffered_context& c) {
        auto& state = c.worker_state<obs>();
        state.uploaded_bytes_ = (co_await c.body().read_text()).size();
        ++state.uploads_;
        co_return ruvia::response::text("uploaded");
    }
    ruvia::task<void> stalled(ruvia::stream_context& c) {
        auto& state = c.worker_state<obs>();
        auto w = co_await c.response().stream_text().commit();
        if (!w) {
            co_return;
        }
        co_await w->write("ready");
        try {
            (void)co_await w->sleep(30s);
        } catch (...) {
            state.cancelled_ = true;
            throw;
        }
    }
};

[[nodiscard]] std::string request(std::uint32_t sid, std::string_view path, std::string_view method = "GET") {
    std::string b, w;
    ruvia::test::hpack_encoder::encode_header(b, ":method", method);
    ruvia::test::hpack_encoder::encode_header(b, ":scheme", "http");
    ruvia::test::hpack_encoder::encode_header(b, ":authority", "localhost");
    ruvia::test::hpack_encoder::encode_header(b, ":path", path);
    append_frame(w, ruvia::http2_frame_type::headers, method == "GET" ? 0x5 : 0x4, sid, b);
    return w;
}

[[nodiscard]] std::string data_frame(std::uint32_t sid, std::string_view payload, bool fin) {
    std::string w;
    append_frame(w, ruvia::http2_frame_type::data, fin ? 0x1 : 0x0, sid, payload);
    return w;
}

[[nodiscard]] std::uint32_t uint32(std::string_view bytes) {
    std::uint32_t v = 0;
    for (unsigned i = 0; i != 4; ++i) {
        v = (v << 8) | static_cast<unsigned char>(bytes[i]);
    }
    return v;
}

[[nodiscard]] bool is_frame(const frame& f, ruvia::http2_frame_type t, std::uint32_t sid) {
    return f.header_.type_ == static_cast<std::uint8_t>(t) && f.header_.stream_id_ == sid;
}

// Isolated standalone http_server + router + connected HTTP/2 peer (zero ruvia::app()).
class silent_peer_run final {
public:
    silent_peer_run(ruvia::server_config cfg, std::string_view reqs, std::optional<std::string_view> settings = std::string_view{}) :
        server_([this](ruvia::router& r) {
            r.bind_worker_state(state_);
            r.controller<goaway_routes>();
        }, {.server_ = std::move(cfg)}),
        socket_(io_) {
        socket_.connect(server_.endpoint());
        std::string open(ruvia::http2_client_preface);
        if (settings) {
            append_frame(open, ruvia::http2_frame_type::settings, 0, 0, *settings);
        }
        open.append(reqs);
        asio::write(socket_, asio::buffer(open));
        socket_.non_blocking(true);
    }
    ~silent_peer_run() {
        asio::error_code ec;
        socket_.close(ec);
    }

    frame next() {
        return ruvia::test::read_frame(socket_, std::chrono::steady_clock::now() + 3s);
    }
    frame next_of(ruvia::http2_frame_type t) {
        frame f;
        do {
            f = next();
        } while (f.header_.type_ != static_cast<std::uint8_t>(t) || (t == ruvia::http2_frame_type::ping && (f.header_.flags_ & 0x1) != 0));
        return f;
    }
    bool ended() {
        asio::error_code ec;
        char b{};
        (void)socket_.read_some(asio::buffer(&b, 1), ec);
        return ec == asio::error::eof || ec == asio::error::connection_reset;
    }
    void expect_round_trip_and_final(std::uint32_t last_sid, bool expect_opening = true) {
        if (expect_opening) {
            EXPECT_EQ(uint32(next_of(ruvia::http2_frame_type::goaway).payload_) & 0x7fffffffU, 0x7fffffffU);
            (void)next_of(ruvia::http2_frame_type::ping);
        }
        const auto last = next_of(ruvia::http2_frame_type::goaway);
        EXPECT_TRUE((uint32(last.payload_) & 0x7fffffffU) == last_sid && uint32(std::string_view(last.payload_).substr(4)) == 0U);
        ruvia::test::wait_until([this] {
            return ended();
        }, 3s);
    }
    void expect_stream_end(std::uint32_t sid) {
        for (;;) {
            const auto f = next();
            EXPECT_FALSE(is_frame(f, ruvia::http2_frame_type::goaway, 0) || is_frame(f, ruvia::http2_frame_type::rst_stream, sid));
            if ((is_frame(f, ruvia::http2_frame_type::headers, sid) || is_frame(f, ruvia::http2_frame_type::data, sid)) && (f.header_.flags_ & 0x1) != 0) {
                return;
            }
        }
    }
    template <typename pred_type>
    std::vector<frame> send_until(std::string_view traffic, bool with_ping, pred_type done) {
        std::vector<frame> seen;
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        for (std::uint8_t tag = 1;; ++tag) {
            if (std::chrono::steady_clock::now() >= deadline) {
                throw std::runtime_error("HTTP/2 deadline did not fire");
            }
            asio::write(socket_, asio::buffer(traffic));
            bool finished = false;
            if (with_ping) {
                const std::string opaque(8, static_cast<char>(tag));
                std::string w;
                append_frame(w, ruvia::http2_frame_type::ping, 0, 0, opaque);
                asio::write(socket_, asio::buffer(w));
                for (;;) {
                    auto f = next();
                    const bool stop = (is_frame(f, ruvia::http2_frame_type::ping, 0) && (f.header_.flags_ & 0x1) != 0 && f.payload_ == opaque) || is_frame(f, ruvia::http2_frame_type::goaway, 0);
                    finished = finished || done(f);
                    seen.push_back(std::move(f));
                    if (stop) {
                        break;
                    }
                }
            } else {
                while (socket_.available() != 0 && !finished) {
                    auto f = next();
                    finished = finished || done(f);
                    seen.push_back(std::move(f));
                }
            }
            if (finished) {
                return seen;
            }
            std::this_thread::sleep_for(50ms);
        }
    }

    obs state_;
    ruvia::test::standalone_server_runner server_;
    asio::io_context io_;
    asio::ip::tcp::socket socket_;
};

std::uint32_t reset_code(const std::vector<frame>& frames, std::uint32_t sid) {
    std::uint32_t code = 0xffffffffU;
    for (const auto& f : frames) {
        EXPECT_FALSE(is_frame(f, ruvia::http2_frame_type::goaway, 0));
        if (is_frame(f, ruvia::http2_frame_type::rst_stream, sid)) {
            code = uint32(f.payload_);
        }
    }
    return code;
}

TEST(Ruvia, http2_server_stop_closes_connection_without_goaway) {
    silent_peer_run run({.connection_scan_interval_ = 5ms}, request(1, "/held"));
    (void)run.next_of(ruvia::http2_frame_type::settings);
    ruvia::test::wait_until([&] {
        return run.state_.entered_.load();
    }, 3s);
    const auto t0 = std::chrono::steady_clock::now();
    run.server_.request_stop();
    for (;;) {
        frame f;
        try {
            f = run.next();
        } catch (const std::system_error&) {
            break;
        }
        EXPECT_TRUE(f.header_.type_ != static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway) && f.header_.stream_id_ != 1U);
    }
    run.server_.shutdown();
    EXPECT_TRUE(std::chrono::steady_clock::now() - t0 < 3s && run.state_.cancelled_.load());
}

TEST(Ruvia, http2_idle_readiness_eof_and_non_progress_traffic_end_with_final_goaway) {
    // 1. Idle (empty + stalled), peer EOF, and header_completion_timeout_ without client SETTINGS.
    for (const bool stalled : {false, true}) {
        silent_peer_run run({.idle_timeout_ = 300ms, .connection_scan_interval_ = 5ms}, stalled ? request(1, "/stalled") : std::string());
        run.expect_round_trip_and_final(stalled ? 1U : 0U);
        run.socket_.close();
        if (stalled) {
            ruvia::test::wait_until([&] {
                return run.state_.cancelled_.load();
            }, 3s);
        }
    }
    {
        silent_peer_run run({.connection_scan_interval_ = 5ms}, {});
        (void)run.next_of(ruvia::http2_frame_type::settings);
        run.socket_.shutdown(asio::ip::tcp::socket::shutdown_send);
        run.expect_round_trip_and_final(0, false);
    }
    {
        silent_peer_run run({.connection_scan_interval_ = 5ms, .header_completion_timeout_ = 300ms}, {}, std::nullopt);
        run.expect_round_trip_and_final(0);
    }
    // 2. PINGs, non-progress WINDOW_UPDATE, and retired-stream DATA do not renew idle timeout.
    for (int kind = 0; kind != 3; ++kind) {
        silent_peer_run run({.idle_timeout_ = 300ms, .connection_scan_interval_ = 5ms}, request(1, kind == 1 ? "/stalled" : "/brief"));
        if (kind != 1) {
            run.expect_stream_end(1);
        }
        std::string traffic;
        if (kind == 1) {
            append_frame(traffic, ruvia::http2_frame_type::window_update, 0, 0, std::string_view("\x00\x00\x00\x01", 4));
        } else if (kind == 2) {
            traffic = data_frame(1, {}, false) + data_frame(1, "x", false);
        }
        const auto frames = run.send_until(traffic, kind == 0, [](const frame& f) {
            return is_frame(f, ruvia::http2_frame_type::goaway, 0);
        });
        EXPECT_EQ(uint32(frames.back().payload_) & 0x7fffffffU, 0x7fffffffU);
        if (kind == 2) {
            for (const auto& f : frames) {
                EXPECT_FALSE(is_frame(f, ruvia::http2_frame_type::rst_stream, 1));
            }
        }
        run.expect_round_trip_and_final(1, false);
        run.socket_.close();
        if (kind == 1) {
            ruvia::test::wait_until([&] {
                return run.state_.cancelled_.load();
            }, 3s);
        }
    }
}

TEST(Ruvia, http2_handler_timeout_resets_only_the_stalled_stream) {
    silent_peer_run run({.connection_scan_interval_ = 5ms, .handler_timeout_ = 100ms}, request(1, "/held"));
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    for (;;) {
        const auto f = ruvia::test::read_frame(run.socket_, deadline);
        ASSERT_FALSE(is_frame(f, ruvia::http2_frame_type::goaway, 0));
        if (f.header_.stream_id_ == 0) {
            continue;
        }
        ASSERT_TRUE(is_frame(f, ruvia::http2_frame_type::rst_stream, 1));
        ASSERT_EQ(f.payload_.size(), 4U);
        EXPECT_EQ(uint32(f.payload_), 8U);
        break;
    }
    ruvia::test::wait_until([&] {
        return run.state_.cancelled_.load();
    }, 3s);

    asio::write(run.socket_, asio::buffer(request(3, "/brief")));
    ruvia::test::hpack_decoder decoder;
    std::string status, body;
    for (;;) {
        const auto f = ruvia::test::read_frame(run.socket_, deadline);
        ASSERT_FALSE(is_frame(f, ruvia::http2_frame_type::goaway, 0));
        if (is_frame(f, ruvia::http2_frame_type::headers, 3)) {
            ASSERT_EQ(decoder.decode(f.payload_, [&](std::string_view name, std::string_view value) {
                if (name == ":status") {
                    status = value;
                }
                return true;
            }),
                ruvia::test::hpack_decode_status::accepted);
        } else if (is_frame(f, ruvia::http2_frame_type::data, 3)) {
            body.append(f.payload_);
        } else {
            ASSERT_EQ(f.header_.stream_id_, 0U);
            continue;
        }
        if ((f.header_.flags_ & 0x1) != 0) {
            break;
        }
    }
    EXPECT_EQ(status, "200");
    EXPECT_EQ(body, "brief");
}

TEST(Ruvia, http2_immediate_upload_reset_does_not_block_sibling_or_connection_close) {
    // The reset may arrive before dispatch or while the handler awaits more
    // body bytes. Neither ordering may leave a live stream behind.
    auto batch = request(1, "/upload", "POST") + data_frame(1, "partial", false);
    append_frame(batch, ruvia::http2_frame_type::rst_stream, 0, 1, std::string_view("\0\0\0\x08", 4));
    batch.append(request(3, "/brief"));
    silent_peer_run run({}, batch);
    run.expect_stream_end(3);
    run.socket_.shutdown(asio::ip::tcp::socket::shutdown_send);
    run.expect_round_trip_and_final(3, false);
    EXPECT_EQ(run.state_.uploads_.load(), 0);
}

TEST(Ruvia, http2_body_deadlines_start_at_each_head_and_only_data_renews_inactivity) {
    // Keep the connection in the active phase but let the last read age past
    // a whole body timeout before opening two more streams.
    silent_peer_run run({.connection_scan_interval_ = 5ms, .request_body_timeout_ = 300ms}, request(1, "/held"));
    ruvia::test::wait_until([&run] {
        return run.state_.entered_.load();
    }, 3s);
    std::this_thread::sleep_for(350ms);
    const auto heads = request(3, "/upload", "POST") + request(5, "/upload", "POST");
    const auto start = std::chrono::steady_clock::now();
    asio::write(run.socket_, asio::buffer(heads));
    const auto frames = run.send_until(data_frame(3, {}, false) + data_frame(5, "b", false), true, [](const frame& f) {
        return is_frame(f, ruvia::http2_frame_type::rst_stream, 3);
    });
    EXPECT_GE(std::chrono::steady_clock::now() - start, 290ms);
    EXPECT_EQ(reset_code(frames, 3), 8U);
    ASSERT_EQ(reset_code(frames, 5), 0xffffffffU);
    asio::write(run.socket_, asio::buffer(data_frame(5, {}, true)));
    run.expect_stream_end(5);
    EXPECT_EQ(run.state_.uploads_.load(), 1);
    const auto sent = std::count_if(frames.begin(), frames.end(), [](const frame& f) {
        return is_frame(f, ruvia::http2_frame_type::ping, 0) && (f.header_.flags_ & 0x1) != 0;
    });
    EXPECT_EQ(run.state_.uploaded_bytes_.load(), static_cast<std::size_t>(sent));
    EXPECT_FALSE(run.state_.cancelled_.load());
}

TEST(Ruvia, http2_body_completion_deadline_bounds_a_continuous_upload) {
    silent_peer_run run({.connection_scan_interval_ = 5ms, .request_body_timeout_ = std::nullopt, .body_completion_timeout_ = 300ms}, request(1, "/upload", "POST"));
    const auto frames = run.send_until(data_frame(1, "a", false), true, [](const frame& f) {
        return is_frame(f, ruvia::http2_frame_type::rst_stream, 1);
    });
    EXPECT_EQ(reset_code(frames, 1), 8U);
    EXPECT_EQ(run.state_.uploads_.load(), 0);
    asio::write(run.socket_, asio::buffer(request(3, "/brief")));
    run.expect_stream_end(3);
}

TEST(Ruvia, http2_write_timeouts_reset_only_the_stalled_stream) {
    // One byte of credit completes a whole memory segment or writev element,
    // but must not restart the write's absolute completion deadline.
    for (const std::string_view path : {"/brief", "/large", "/batch", "/segments"}) {
        const bool trickle = path != "/brief";
        ruvia::server_config cfg{.connection_scan_interval_ = 5ms, .write_timeout_ = 300ms};
        if (trickle) {
            cfg.write_completion_timeout_ = 600ms;
        }
        silent_peer_run run(cfg, request(1, path), std::string_view("\x00\x04\x00\x00\x00\x00", 6));
        std::string grant;
        if (trickle) {
            append_frame(grant, ruvia::http2_frame_type::window_update, 0, 1, std::string_view("\x00\x00\x00\x01", 4));
        }
        const auto frames = run.send_until(grant, !trickle, [](const frame& f) {
            return is_frame(f, ruvia::http2_frame_type::rst_stream, 1);
        });
        EXPECT_EQ(reset_code(frames, 1), 8U);
        if (trickle) {
            std::size_t delivered = 0;
            for (const auto& f : frames) {
                if (is_frame(f, ruvia::http2_frame_type::data, 1)) {
                    delivered += f.payload_.size();
                }
            }
            EXPECT_GT(delivered, 1U);
        }
        std::string reopened;
        append_frame(reopened, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\x00\x04\x00\x00\xff\xff", 6));
        reopened.append(request(3, "/brief"));
        asio::write(run.socket_, asio::buffer(reopened));
        run.expect_stream_end(3);
    }
}

}  // namespace http2_goaway_test
