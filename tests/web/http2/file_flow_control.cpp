#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio.hpp>
#include <gtest/gtest.h>

#include "file/response_file.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_client.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/static_root.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "support/http2_hpack_fixture.h"
#include "transport/asio_ip_endpoint.h"
#include "worker_task_fixture.h"

namespace http2_file_flow_control_test {
using namespace std::chrono_literals;
using ruvia::test::append_frame;
using ruvia::test::received_frame;

constexpr std::size_t file_size = 65535;
constexpr std::uintmax_t mutated_file_size = 64 * 1024;

const std::string buffered_body = [] {
    constexpr std::size_t chunk = 16 * 1024, total = 128 * 1024 + 37;
    std::string out;
    out.reserve(total);
    for (std::size_t off = 0; off < total; off += chunk) {
        out.append((std::min)(chunk, total - off), static_cast<char>('a' + off / chunk));
    }
    return out;
}();

struct test_file final {
    ruvia::test::scoped_temp_directory dir_{"ruvia-http2-file"};
    const std::filesystem::path path_ = dir_.path() / "body.bin";

    test_file() {
        std::ofstream(path_, std::ios::binary | std::ios::trunc) << std::string(file_size, 'f');
    }

    [[nodiscard]] std::filesystem::path mutated_file_path(std::string_view name) const {
        return dir_.path() / ("mutated-" + std::string(name) + ".bin");
    }
};

class file_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/http2-file-flow-control", &file_routes::file);
        r.get("/http2-file-tail/:name", &file_routes::file_tail);
        r.get("/http2-file-mutated/:name", &file_routes::mutated_file);
        r.get("/http2-file-ok", &file_routes::ok_text);
        r.get("/http2-buffered-credit", &file_routes::buffered);
    }

private:
    ruvia::task<ruvia::http_response> file(ruvia::buffered_context& c) {
        auto r = co_await c.response().file({.path_ = c.worker_state<test_file>().path_});
        r.header("x-file-backed", r.has_external_body() ? "yes" : "no");
        co_return r;
    }
    ruvia::task<ruvia::http_response> file_tail(ruvia::buffered_context& c) {
        const auto& source = c.worker_state<test_file>();
        ruvia::response_body_sequence body;
        const auto unchecked = ruvia::http_response_file_identity::unchecked();
        body.append_external(ruvia::detail::make_response_file_external_body(source.path_.native(), {file_size, 7, 5}, unchecked));
        body.append_external(ruvia::detail::make_response_file_external_body(source.path_.native(), {file_size, file_size, 0}, unchecked));
        if (c.request().param("name") == "missing") {
            body.append_external(ruvia::detail::make_response_file_external_body(source.mutated_file_path("absent").native(), {}, unchecked));
        }
        co_return ruvia::response::body(std::move(body));
    }
    ruvia::task<ruvia::http_response> mutated_file(ruvia::buffered_context& c) {
        const auto p = c.worker_state<test_file>().mutated_file_path(c.request().param("name").value_or(""));
        co_return co_await c.response().file({.path_ = p});
    }
    ruvia::task<ruvia::http_response> ok_text(ruvia::buffered_context&) {
        co_return ruvia::response::text("alive");
    }
    ruvia::task<ruvia::http_response> buffered(ruvia::buffered_context&) {
        co_return ruvia::response::text(buffered_body);
    }
};

class empty_file_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/http2-indexed-empty", &empty_file_routes::indexed_empty);
        r.get("/http2-empty-mutated", &empty_file_routes::mutated_empty);
    }

private:
    ruvia::task<ruvia::http_response> mutated_empty(ruvia::buffered_context& c) {
        const auto& path = c.worker_state<std::filesystem::path>();
        std::ofstream(path, std::ios::binary | std::ios::trunc);
        auto r = co_await c.response().file({.path_ = path});
        std::ofstream(path, std::ios::binary | std::ios::trunc) << "changed";
        co_return r;
    }
    ruvia::task<ruvia::http_response> indexed_empty(ruvia::buffered_context& c) {
        co_return co_await c.response().static_file(c.worker_state<ruvia::static_root_snapshot>(), {.relative_path_ = "body.bin"});
    }
};

ruvia::task<void> send_bytes(asio::ip::tcp::socket& s, std::string_view b) {
    if (const auto w = co_await ruvia::async_asio<std::size_t>([&](auto h) {
        asio::async_write(s, asio::buffer(b), std::move(h));
    });
        w.code()) {
        throw std::system_error(w.code());
    }
}

ruvia::task<received_frame> read_frame_or_ack(asio::ip::tcp::socket& s) {
    for (;;) {
        std::array<char, ruvia::http2_frame_header_bytes> hb{};
        if (const auto r = co_await ruvia::async_asio<std::size_t>([&](auto h) {
            asio::async_read(s, asio::buffer(hb), std::move(h));
        });
            r.code()) {
            throw std::system_error(r.code());
        }
        const auto hdr = ruvia::parse_http2_frame_header(std::as_bytes(std::span(hb)));
        if (!hdr) {
            throw std::runtime_error("invalid HTTP/2 frame header");
        }
        received_frame f{*hdr, std::string(hdr->length_, '\0')};
        if (!f.payload_.empty()) {
            if (const auto r = co_await ruvia::async_asio<std::size_t>([&](auto h) {
                asio::async_read(s, asio::buffer(f.payload_), std::move(h));
            });
                r.code()) {
                throw std::system_error(r.code());
            }
        }
        if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::settings) && (f.header_.flags_ & 0x1) == 0) {
            std::string ack;
            append_frame(ack, ruvia::http2_frame_type::settings, 0x1, 0, {});
            co_await send_bytes(s, ack);
            continue;
        }
        co_return f;
    }
}

std::string get_headers_frame(std::uint32_t sid, std::string_view path, std::string_view range = {}) {
    std::string b, out;
    ruvia::test::hpack_encoder::encode_header(b, ":method", "GET");
    ruvia::test::hpack_encoder::encode_header(b, ":scheme", "http");
    ruvia::test::hpack_encoder::encode_header(b, ":authority", "localhost");
    ruvia::test::hpack_encoder::encode_header(b, ":path", path);
    if (!range.empty()) {
        ruvia::test::hpack_encoder::encode_header(b, "range", range);
    }
    append_frame(out, ruvia::http2_frame_type::headers, 0x5, sid, b);
    return out;
}

ruvia::task<void> send_window_update(asio::ip::tcp::socket& s, std::uint32_t sid, std::string_view inc4) {
    std::string f;
    append_frame(f, ruvia::http2_frame_type::window_update, 0, sid, inc4);
    co_await send_bytes(s, f);
}

struct stream_result final {
    std::string status_, body_;
    bool file_backed_{false}, ended_{false}, reset_{false};
};

template <typename on_h, typename on_d>
ruvia::task<stream_result> collect_stream(asio::ip::tcp::socket& s, ruvia::test::hpack_decoder& dec, std::uint32_t sid, on_h&& on_headers, on_d&& on_data) {
    stream_result r;
    while (!r.ended_ && !r.reset_) {
        const auto f = co_await read_frame_or_ack(s);
        if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway)) {
            throw std::runtime_error("unexpected GOAWAY");
        }
        if (f.header_.stream_id_ != sid) {
            continue;
        }
        if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers)) {
            (void)dec.decode(f.payload_, [&](std::string_view n, std::string_view v) {
                r.status_ = n == ":status" ? std::string(v) : r.status_;
                r.file_backed_ = r.file_backed_ || (n == "x-file-backed" && v == "yes");
                return true;
            });
            r.ended_ = (f.header_.flags_ & 0x1) != 0;
            co_await on_headers(f, r);
        } else if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) {
            r.body_.append(f.payload_);
            r.ended_ = (f.header_.flags_ & 0x1) != 0;
            co_await on_data(f, r);
        } else if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream)) {
            r.reset_ = true;
        }
    }
    co_return r;
}

template <typename server_type, typename fn_type>
void run_h2_wire_on(server_type& server, fn_type&& scenario, std::chrono::seconds timeout = 5s) {
    bool expired = false;
    ruvia::test::run_on_loop([&](asio::io_context& io, const ruvia::worker_ref&, const ruvia::worker_ref&) -> ruvia::task<void> {
        asio::ip::tcp::socket s(io);
        asio::steady_timer wd(io, timeout);
        wd.async_wait([&](std::error_code ec) {
            if (!ec) {
                expired = true;
                ruvia::close_socket(s);
            }
        });
        std::exception_ptr err;
        try {
            if (const auto c = co_await ruvia::async_asio([&](auto h) {
                s.async_connect(server.endpoint(), std::move(h));
            });
                c.code()) {
                throw std::system_error(c.code());
            }
            co_await scenario(s);
        } catch (...) {
            err = std::current_exception();
        }
        ruvia::close_socket(s);
        (void)wd.cancel();
        server.finish();
        if (err) {
            std::rethrow_exception(err);
        }
    });
    EXPECT_FALSE(expired);
}

class overrun_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/overrun", &overrun_routes::overrun);
    }

private:
    ruvia::task<void> overrun(ruvia::stream_context& c) {
        auto& rejected = c.worker_state<std::atomic<bool>>();
        constexpr std::array headers{ruvia::http_header_view{"Content-Length", "1"}};
        auto writer = co_await c.response().stream({.headers_ = headers}).commit();
        try {
            co_await writer->write("ab", {.timeout_ = 1s});
        } catch (const std::length_error&) {
            rejected = writer->aborted();
        }
    }
};

TEST(Ruvia, http2_stream_rejects_length_overrun_without_waiting_for_credit) {
    std::atomic<bool> rejected{};
    ruvia::test::standalone_server_runner server([&](ruvia::router& router) {
        router.bind_worker_state(rejected);
        router.controller<overrun_routes>();
    });
    run_h2_wire_on(server, [](asio::ip::tcp::socket& s) -> ruvia::task<void> {
        std::string wire(ruvia::http2_client_preface);
        append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\0", 6));
        wire.append(get_headers_frame(1, "/overrun"));
        co_await send_bytes(s, wire);
        ruvia::test::hpack_decoder dec;
        const auto noop = [](const received_frame&, stream_result&) -> ruvia::task<void> {
            co_return;
        };
        const auto result = co_await collect_stream(s, dec, 1, noop, noop);
        EXPECT_TRUE(result.reset_ && result.body_.empty());
    });
    EXPECT_TRUE(rejected);
}

struct send_state final {
    test_file file_;
    ruvia::stop_source cancel_;
    std::atomic<bool> sent_{}, cancelled_{}, changed_{};
};

class send_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/send/:case", &send_routes::send);
    }

private:
    ruvia::task<void> send(ruvia::stream_context& c) {
        auto& state = c.worker_state<send_state>();
        const auto mode = c.request().param("case").value_or("");
        if (mode == "credit") {
            auto writer = co_await c.response().stream().commit();
            EXPECT_EQ(co_await writer->wait_writable(), 3U);
            co_await writer->write("abc");
            EXPECT_EQ(co_await writer->wait_writable(), 1U);
            const auto progress = c.response().send_progress();
            EXPECT_TRUE(progress.state_ == ruvia::response_send_state::sending && progress.body_bytes_ == 3 && progress.first_body_micros_);
            co_await std::move(*writer).finish();
            co_return;
        }
        try {
            const auto result = co_await c.response().send_file({.path_ = state.file_.path_}, {}, {.stop_token_ = mode == "stop" ? state.cancel_.token() : ruvia::stop_token{}});
            EXPECT_TRUE(mode == "ok" && result.status_ == ruvia::http_status::ok && result.body_bytes_ == file_size);
            state.sent_ = true;
        } catch (const std::system_error& e) {
            EXPECT_TRUE(mode == "stop" && e.code() == std::errc::operation_canceled);
            const auto progress = c.response().send_progress();
            EXPECT_TRUE(progress.state_ == ruvia::response_send_state::failed && progress.expected_body_bytes_ == file_size && progress.body_bytes_ == 0 && !progress.first_body_micros_);
            state.cancelled_ = true;
        } catch (const ruvia::http_protocol_error& e) {
            EXPECT_TRUE(mode == "change" && e.code() == "file_read_failed");
            const auto progress = c.response().send_progress();
            EXPECT_TRUE(progress.state_ == ruvia::response_send_state::failed && progress.expected_body_bytes_ == file_size && progress.body_bytes_ == 7 && progress.first_body_micros_);
            state.changed_ = true;
        }
    }
};

TEST(Ruvia, http2_awaited_file_waits_for_end_stream_and_fails_on_cancel_or_mutation) {
    send_state state;
    ruvia::blocking_pool blocking({.thread_count_ = 1});
    ruvia::test::standalone_server_runner server(
        [&](ruvia::router& router) {
        router.bind_worker_state(state);
        router.controller<send_routes>();
    },
        {.workers_ = {.worker_count_ = 1, .blocking_pool_ = &blocking}});
    run_h2_wire_on(server, [&](asio::ip::tcp::socket& s) -> ruvia::task<void> {
        std::string wire(ruvia::http2_client_preface);
        append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\0", 6));
        wire.append(get_headers_frame(1, "/send/stop"));
        co_await send_bytes(s, wire);
        ruvia::test::hpack_decoder dec;
        const auto noop = [](const received_frame&, stream_result&) -> ruvia::task<void> {
            co_return;
        };
        const auto stopped = co_await collect_stream(s, dec, 1, [&](const received_frame&, stream_result&) -> ruvia::task<void> {
            EXPECT_FALSE(state.sent_ || state.cancelled_);
            state.cancel_.request_stop();
            co_return;
        }, noop);
        EXPECT_TRUE(stopped.status_ == "200" && stopped.reset_ && stopped.body_.empty());
        co_await send_bytes(s, get_headers_frame(3, "/send/ok"));
        const auto ok = co_await collect_stream(s, dec, 3, [&](const received_frame&, stream_result&) -> ruvia::task<void> {
            EXPECT_FALSE(state.sent_);
            co_await send_window_update(s, 3, std::string_view("\0\0\xff\xff", 4));
        }, noop);
        EXPECT_TRUE(ok.ended_ && !ok.reset_ && ok.body_ == std::string(file_size, 'f'));
        co_await send_window_update(s, 0, std::string_view("\0\1\0\0", 4));
        co_await send_bytes(s, get_headers_frame(5, "/send/change"));
        const auto failed = co_await collect_stream(s, dec, 5, [&](const received_frame&, stream_result&) -> ruvia::task<void> {
            co_await send_window_update(s, 5, std::string_view("\0\0\0\7", 4));
        }, [&](const received_frame&, stream_result& result) -> ruvia::task<void> {
            if (result.body_.size() == 7) {
                std::filesystem::resize_file(state.file_.path_, 1);
                co_await send_window_update(s, 5, std::string_view("\0\0\xff\xff", 4));
            }
        });
        EXPECT_TRUE(failed.status_ == "200" && failed.reset_ && failed.body_ == "fffffff");
        co_await send_bytes(s, get_headers_frame(7, "/send/credit"));
        const auto credit = co_await collect_stream(s, dec, 7, [&](const received_frame&, stream_result&) -> ruvia::task<void> {
            co_await send_window_update(s, 7, std::string_view("\0\0\0\3", 4));
        }, [&](const received_frame&, stream_result& result) -> ruvia::task<void> {
            if (!result.ended_) {
                co_await send_window_update(s, 7, std::string_view("\0\0\0\1", 4));
            }
        });
        EXPECT_TRUE(credit.ended_ && !credit.reset_ && credit.body_ == "abc");
    });
    EXPECT_TRUE(state.cancelled_ && state.sent_ && state.changed_);
    EXPECT_EQ(server.stats().connection_failures_, 0U);
}

TEST(Ruvia, http2_file_and_buffered_flow_control_mutation_and_empty_validation) {
    test_file file;
    const ruvia::test::scoped_temp_directory empty_dir("ruvia-http2-empty-file");
    auto path = empty_dir.path() / "body.bin";
    std::ofstream(path, std::ios::binary | std::ios::trunc);
    ruvia::static_root_snapshot empty_root(empty_dir.path(), ruvia::static_root_options{.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt});
    ruvia::blocking_pool blocking({.thread_count_ = 1});
    ruvia::test::standalone_server_runner server(
        [&](ruvia::router& router) {
        router.bind_worker_state(file);
        router.bind_worker_state(path);
        router.bind_worker_state(empty_root);
        router.controller<file_routes>();
        router.controller<empty_file_routes>();
    },
        {.workers_ = {.worker_count_ = 1, .blocking_pool_ = &blocking}});
    const auto noop = [](const received_frame&, stream_result&) -> ruvia::task<void> {
        co_return;
    };
    // 1. The last file bytes exhaust one window. The client need not grant
    // more credit just to learn that the response has ended.
    for (const bool exhaust_conn : {true, false}) {
        stream_result res;
        run_h2_wire_on(server, [&](asio::ip::tcp::socket& s) -> ruvia::task<void> {
            std::string wire(ruvia::http2_client_preface);
            append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, exhaust_conn ? std::string_view("\0\4\0\1\xff\xfe", 6) : std::string_view("\0\4\0\0\xff\xff", 6));
            if (!exhaust_conn) {
                append_frame(wire, ruvia::http2_frame_type::window_update, 0, 0, std::string_view("\0\0\xff\xff", 4));
            }
            wire.append(get_headers_frame(1, "/http2-file-flow-control"));
            co_await send_bytes(s, wire);
            ruvia::test::hpack_decoder dec;
            res = co_await collect_stream(s, dec, 1, noop, noop);
        });
        EXPECT_TRUE(res.status_ == "200" && res.file_backed_ && res.ended_ && !res.reset_ && res.body_ == std::string(file_size, 'f'));
    }
    // A trailing empty range still names a file. A missing one prevents
    // success after HEADERS; its sibling can finish on the exact window.
    run_h2_wire_on(server, [&](asio::ip::tcp::socket& s) -> ruvia::task<void> {
        std::string wire(ruvia::http2_client_preface);
        append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\5", 6));
        wire.append(get_headers_frame(1, "/http2-file-tail/missing"));
        co_await send_bytes(s, wire);
        ruvia::test::hpack_decoder dec;
        const auto failed = co_await collect_stream(s, dec, 1, noop, noop);
        EXPECT_TRUE(failed.status_ == "200" && failed.reset_ && !failed.ended_ && failed.body_.size() < 5);
        co_await send_bytes(s, get_headers_frame(3, "/http2-file-tail/ok"));
        const auto ok = co_await collect_stream(s, dec, 3, noop, noop);
        EXPECT_TRUE(ok.status_ == "200" && ok.ended_ && !ok.reset_ && ok.body_ == "fffff");
    });
    // 2. Buffered response resumes after WINDOW_UPDATE; lazy file read resets on truncation before grant.
    {
        bool credited = false;
        stream_result res;
        run_h2_wire_on(server, [&](asio::ip::tcp::socket& s) -> ruvia::task<void> {
            std::string wire(ruvia::http2_client_preface);
            append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\1", 6));
            wire.append(get_headers_frame(1, "/http2-file-ok"));
            co_await send_bytes(s, wire);
            ruvia::test::hpack_decoder dec;
            res = co_await collect_stream(s, dec, 1, noop, [&](const received_frame&, stream_result& r) -> ruvia::task<void> {
                if (!credited && !r.body_.empty()) {
                    EXPECT_TRUE(r.body_ == "a" && !r.ended_);
                    credited = true;
                    co_await send_window_update(s, 1, std::string_view("\0\0\0\4", 4));
                }
            });
        });
        EXPECT_TRUE(res.status_ == "200" && res.body_ == "alive" && credited && res.ended_);
    }
    {
        stream_result res;
        run_h2_wire_on(server, [&](asio::ip::tcp::socket& s) -> ruvia::task<void> {
            std::string wire(ruvia::http2_client_preface);
            append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\0", 6));
            wire.append(get_headers_frame(1, "/http2-file-flow-control"));
            co_await send_bytes(s, wire);
            ruvia::test::hpack_decoder dec;
            res = co_await collect_stream(s, dec, 1, [&](const received_frame&, stream_result&) -> ruvia::task<void> {
                std::ofstream(file.path_, std::ios::binary | std::ios::trunc) << "x";
                co_await send_window_update(s, 1, std::string_view("\0\0\xff\xff", 4));
            }, noop);
        });
        EXPECT_TRUE(res.status_ == "200" && res.reset_ && res.body_.empty());
    }
    // 3. Mutated file writes release output budget slots; empty file validation precedes END_STREAM headers.
    for (std::uint32_t sid = 1; sid <= 9; sid += 2) {
        std::ofstream(file.mutated_file_path(std::to_string(sid)), std::ios::binary) << std::string(mutated_file_size, 'f');
    }
    std::size_t resets = 0;
    stream_result tail;
    run_h2_wire_on(server, [&](asio::ip::tcp::socket& s) -> ruvia::task<void> {
        std::string wire(ruvia::http2_client_preface);
        append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\x0a", 6));
        co_await send_bytes(s, wire);
        ruvia::test::hpack_decoder dec;
        for (std::uint32_t sid = 1; sid <= 9; sid += 2) {
            co_await send_bytes(s, get_headers_frame(sid, "/http2-file-mutated/" + std::to_string(sid), "bytes=0-3, 10-13"));
            const auto r = co_await collect_stream(s, dec, sid, [sid, &file](const received_frame&, stream_result&) -> ruvia::task<void> {
                std::filesystem::resize_file(file.mutated_file_path(std::to_string(sid)), mutated_file_size + 1);
                co_return;
            }, [&](const received_frame&, stream_result&) -> ruvia::task<void> {
                co_await send_window_update(s, sid, std::string_view("\0\0\x10\0", 4));
            });
            resets += r.reset_ && !r.ended_ ? 1U : 0U;
        }
        co_await send_bytes(s, get_headers_frame(11, "/http2-file-ok"));
        tail = co_await collect_stream(s, dec, 11, noop, noop);
    }, 15s);
    EXPECT_TRUE(resets == 5U && tail.status_ == "200" && tail.body_ == "alive");

    run_h2_wire_on(server, [&](asio::ip::tcp::socket& s) -> ruvia::task<void> {
        ruvia::test::hpack_decoder dec;
        std::string pre(ruvia::http2_client_preface);
        append_frame(pre, ruvia::http2_frame_type::settings, 0, 0, {});
        co_await send_bytes(s, pre);
        for (std::uint32_t sid = 1; sid <= 7; sid += 2) {
            if (sid == 3) {
                std::ofstream(path, std::ios::binary | std::ios::trunc) << "changed";
            }
            co_await send_bytes(s, get_headers_frame(sid, sid == 7 ? "/http2-file-ok" : (sid == 5 ? "/http2-empty-mutated" : "/http2-indexed-empty")));
            const auto r = co_await collect_stream(s, dec, sid, noop, noop);
            EXPECT_TRUE(r.ended_ && !r.reset_ && r.status_ == (sid == 3 || sid == 5 ? "500" : "200"));
        }
    });
}

TEST(Ruvia, http2_concurrent_credit_waiters_survive_stream_abandonment) {
    test_file file;
    ruvia::blocking_pool blocking({.thread_count_ = 1});
    ruvia::test::standalone_server_runner server(
        [&](ruvia::router& router) {
        router.bind_worker_state(file);
        router.controller<file_routes>();
    },
        {.workers_ = {.worker_count_ = 1, .blocking_pool_ = &blocking}});
    const std::string exp_file(file_size, 'f');
    for (const auto& [target, expected] : std::array<std::pair<std::string_view, std::string_view>, 2>{{{"/http2-file-flow-control", exp_file}, {"/http2-buffered-credit", buffered_body}}}) {
        ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            const std::string url = "http://127.0.0.1:" + std::to_string(server.endpoint().port());
            ruvia::http_client client(loop, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = 5s, .versions_ = {.http1_ = false}});
            ruvia::task_group ops(worker);
            std::array<bool, 16> rx{};
            EXPECT_TRUE(ruvia::http_client_test::unwrap_client(co_await client.executor().get(target).send()).ok());
            for (std::size_t i = 0; i < rx.size(); ++i) {
                ops.spawn([](ruvia::http_executor ex, std::string_view t, std::string_view exp, std::size_t idx, std::array<bool, 16>& r) -> ruvia::task<void> {
                    auto resp = ruvia::http_client_test::unwrap_client(co_await ex.get(t).send());
                    if (idx % 3 != 0) {
                        const auto b = ruvia::http_client_test::unwrap_client(co_await resp.bytes());
                        r[idx] = resp.ok() && b.text() == exp;
                    }
                }(client.executor(), target, expected, i, rx));
            }
            co_await ops.join();
            co_await client.shutdown();
            for (std::size_t i = 0; i < rx.size(); ++i) {
                EXPECT_EQ(rx[i], i % 3 != 0);
            }
        });
        server.finish();
    }
}

}  // namespace http2_file_flow_control_test

namespace http2_client_upload_test {
using namespace std::chrono_literals;
using ruvia::test::append_frame;
using ruvia::test::received_frame;

enum class response_mode : std::uint8_t { continued,
    rejected,
    reset,
    abandoned_pending,
    streaming,
    disconnected,
    refused,
    refused_always,
    goaway_upload };

constexpr std::size_t streaming_payload_bytes = 256 * 1024;

asio::awaitable<void> expect_preface(asio::ip::tcp::socket& s) {
    std::array<char, ruvia::http2_client_preface.size()> p{};
    co_await asio::async_read(s, asio::buffer(p), asio::use_awaitable);
    if (std::string_view(p.data(), p.size()) != ruvia::http2_client_preface) {
        throw std::runtime_error("missing H2 preface");
    }
}

asio::awaitable<received_frame> read_frame_co(asio::ip::tcp::socket& s) {
    std::array<char, ruvia::http2_frame_header_bytes> b{};
    co_await asio::async_read(s, asio::buffer(b), asio::use_awaitable);
    const auto h = ruvia::parse_http2_frame_header(std::as_bytes(std::span(b))).value();
    received_frame f{h, std::string(h.length_, '\0')};
    if (!f.payload_.empty()) {
        co_await asio::async_read(s, asio::buffer(f.payload_), asio::use_awaitable);
    }
    co_return f;
}

class early_final_peer final {
public:
    early_final_peer(asio::io_context& io, const ruvia::worker_ref& worker, response_mode mode) :
        acceptor_(io, {asio::ip::make_address("127.0.0.1"), 0}),
        socket_(io),
        done_(worker),
        mode_(mode) {}
    std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }
    void start() {
        asio::co_spawn(acceptor_.get_executor(), run(), [this](std::exception_ptr err) {
            if (!stopping_) {
                failure_ = err;
            }
            finished_ = true;
            done_.notify();
        });
    }
    void stop() {
        stopping_ = true;
        std::error_code ec;
        acceptor_.close(ec);
        socket_.close(ec);
    }
    ruvia::task<void> join() {
        while (!finished_) {
            co_await done_.wait();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
    }

    std::string received_{};
    bool request_ended_{false}, request_reset_{false};
    unsigned requests_{0};

private:
    asio::awaitable<void> run() {
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        co_await expect_preface(socket_);
        if (mode_ == response_mode::goaway_upload) {
            std::string wire;
            append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\3\0\0\0\0", 6));
            append_frame(wire, ruvia::http2_frame_type::ping, 0, 0, std::string_view("\0\0\0\0\0\0\0\0", 8));
            co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
            for (;;) {
                const auto f = co_await read_frame_co(socket_);
                if (static_cast<ruvia::http2_frame_type>(f.header_.type_) == ruvia::http2_frame_type::ping && (f.header_.flags_ & 1U) != 0) {
                    break;
                }
            }
            wire.clear();
            append_frame(wire, ruvia::http2_frame_type::goaway, 0, 0, std::string_view("\0\0\0\0\0\0\0\0", 8));
            co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
            std::array<char, 1024> rem{};
            std::error_code ec;
            do {
                co_await socket_.async_read_some(asio::buffer(rem), asio::redirect_error(asio::use_awaitable, ec));
            } while (!ec);
            socket_.close();
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
            co_await expect_preface(socket_);
        }
        std::string wire;
        append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\3\0\0\0\1", 6));
        if (mode_ == response_mode::disconnected) {
            append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\0", 6));
        }
        co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
        ruvia::test::hpack_decoder dec;
        std::uint32_t first_sid = 0;
        for (;;) {
            const auto f = co_await read_frame_co(socket_);
            wire.clear();
            const auto type = static_cast<ruvia::http2_frame_type>(f.header_.type_);
            if (type == ruvia::http2_frame_type::settings && (f.header_.flags_ & 1U) == 0) {
                append_frame(wire, type, 1, 0, {});
            } else if (type == ruvia::http2_frame_type::headers) {
                std::string path;
                (void)dec.decode(f.payload_, [&](std::string_view n, std::string_view v) {
                    path = n == ":path" ? std::string(v) : path;
                    return true;
                });
                ++requests_;
                if ((requests_ == 1 && mode_ == response_mode::refused) || mode_ == response_mode::refused_always) {
                    first_sid = f.header_.stream_id_;
                    append_frame(wire, ruvia::http2_frame_type::rst_stream, 0, first_sid, std::string_view("\0\0\0\x07", 4));
                    co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
                    continue;
                }
                if (requests_ == 1) {
                    first_sid = f.header_.stream_id_;
                    if (mode_ == response_mode::continued) {
                        std::string interim;
                        ruvia::test::hpack_encoder::encode_header(interim, ":status", "100");
                        append_frame(wire, type, 4, first_sid, interim);
                    }
                } else if (requests_ != 2 || path != "/next" || f.header_.stream_id_ != first_sid + 2 || (!request_ended_ && !request_reset_ && mode_ != response_mode::reset && mode_ != response_mode::refused)) {
                    throw std::runtime_error("previous request half not retired");
                }
                const bool rej = requests_ == 1 && mode_ == response_mode::rejected;
                const bool empty = requests_ == 1 && mode_ == response_mode::streaming;
                const std::string_view body = requests_ == 2 ? "next" : (rej ? "no" : "ok");
                std::string fields;
                ruvia::test::hpack_encoder::encode_header(fields, ":status", empty ? "204" : (rej ? "413" : "200"));
                if (!empty) {
                    ruvia::test::hpack_encoder::encode_header(fields, "content-length", std::to_string(body.size()));
                }
                append_frame(wire, type, empty ? 5 : 4, f.header_.stream_id_, fields);
                if (!empty && (requests_ != 1 || mode_ != response_mode::abandoned_pending)) {
                    append_frame(wire, ruvia::http2_frame_type::data, 1, f.header_.stream_id_, body);
                }
                if (requests_ == 1 && mode_ == response_mode::reset) {
                    append_frame(wire, ruvia::http2_frame_type::rst_stream, 0, first_sid, std::string_view("\0\0\0\0", 4));
                }
            } else if (f.header_.stream_id_ == first_sid && type == ruvia::http2_frame_type::data) {
                received_.append(f.payload_);
                request_ended_ = (f.header_.flags_ & 1U) != 0;
                if (mode_ == response_mode::streaming && !f.payload_.empty()) {
                    const auto v = static_cast<std::uint32_t>(f.payload_.size());
                    const std::array<char, 4> inc{static_cast<char>((v >> 24U) & 0x7fU), static_cast<char>((v >> 16U) & 0xffU), static_cast<char>((v >> 8U) & 0xffU), static_cast<char>(v & 0xffU)};
                    append_frame(wire, ruvia::http2_frame_type::window_update, 0, 0, {inc.data(), 4});
                    append_frame(wire, ruvia::http2_frame_type::window_update, 0, first_sid, {inc.data(), 4});
                }
            } else if (f.header_.stream_id_ == first_sid && type == ruvia::http2_frame_type::rst_stream) {
                request_reset_ = true;
            }
            if (!wire.empty()) {
                co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
            }
            if (requests_ == 2 || (requests_ == 1 && (mode_ == response_mode::disconnected || (mode_ == response_mode::goaway_upload && request_ended_)))) {
                co_return;
            }
        }
    }

    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_;
    ruvia::worker_signal done_;
    response_mode mode_;
    std::exception_ptr failure_;
    bool stopping_{false}, finished_{false};
};

TEST(Ruvia, http2_client_early_final_upload_flow_control_and_retries) {
    for (const auto mode : {response_mode::continued, response_mode::rejected, response_mode::reset, response_mode::abandoned_pending, response_mode::streaming, response_mode::disconnected, response_mode::refused, response_mode::refused_always, response_mode::goaway_upload}) {
        ruvia::test::run_on_loop([mode](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            early_final_peer peer(io, worker, mode);
            peer.start();
            const std::string url = "http://127.0.0.1:" + std::to_string(peer.port());
            ruvia::http_client client(loop, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = 2s, .versions_ = {.http1_ = false}});
            std::exception_ptr err;
            try {
                if (mode == response_mode::refused_always) {
                    const auto res = co_await client.executor().get("/next").send();
                    EXPECT_TRUE(!res && res.error().code() == ruvia::http_client_errc::protocol_error && res.error().request_written() && peer.requests_ == 2U);
                } else if (mode == response_mode::refused) {
                } else if (mode == response_mode::goaway_upload) {
                    auto ex = ruvia::http_client_test::unwrap_client(co_await client.executor().post("/upload").configure({.allow_replay_ = false}).upload({.content_length_ = 7}));
                    EXPECT_TRUE((co_await ex.body().write("payload")).has_value() && (co_await ex.body().finish()).has_value());
                    auto resp = ruvia::http_client_test::unwrap_client(co_await ex.response());
                    const auto rb = ruvia::http_client_test::unwrap_client(co_await resp.bytes());
                    EXPECT_EQ(rb.text(), "ok");
                    co_await peer.join();
                    EXPECT_TRUE(peer.requests_ == 1U && peer.received_ == "payload" && peer.request_ended_);
                } else if (mode == response_mode::abandoned_pending) {
                    std::optional<ruvia::http_client_response> retained;
                    {
                        auto ex = ruvia::http_client_test::unwrap_client(co_await client.executor().post("/upload").upload({.content_length_ = 7}));
                        retained.emplace(ruvia::http_client_test::unwrap_client(co_await ex.response()));
                        const auto comp = retained->body().verify_complete();
                        EXPECT_TRUE(retained->status() == ruvia::http_status::ok && comp && !*comp);
                    }
                    const auto col = co_await retained->bytes();
                    EXPECT_TRUE(!col && col.error().code() == std::make_error_code(std::errc::operation_canceled));
                } else if (mode == response_mode::streaming) {
                    const std::string payload(streaming_payload_bytes, 's');
                    auto ex = ruvia::http_client_test::unwrap_client(co_await client.executor().request("POST", "/upload").upload({.content_length_ = payload.size(), .max_chunk_bytes_ = payload.size()}));
                    auto resp = ruvia::http_client_test::unwrap_client(co_await ex.response());
                    const auto rb = ruvia::http_client_test::unwrap_client(co_await resp.bytes());
                    EXPECT_TRUE(resp.status() == ruvia::http_status::no_content && rb.bytes().empty() && (co_await ex.body().write(payload)).has_value() && (co_await ex.body().finish()).has_value());
                } else {
                    const bool expect = mode == response_mode::continued || mode == response_mode::rejected;
                    auto ex = ruvia::http_client_test::unwrap_client(co_await client.executor().request("POST", "/upload").upload({.content_length_ = 7, .expectation_ = expect ? ruvia::http_client_request_expectation::continue_ : ruvia::http_client_request_expectation::none}));
                    auto resp = ruvia::http_client_test::unwrap_client(co_await ex.response());
                    const auto rb = ruvia::http_client_test::unwrap_client(co_await resp.bytes());
                    EXPECT_TRUE(resp.status().value() == (mode == response_mode::rejected ? 413 : 200) && rb.text() == (mode == response_mode::rejected ? "no" : "ok"));
                    if (mode == response_mode::disconnected) {
                        ruvia::worker_signal started(worker);
                        auto waiting = started.wait();
                        std::optional<std::error_code> werr;
                        ruvia::task_group writers(worker);
                        writers.spawn([](ruvia::worker_signal& s, auto& up, std::optional<std::error_code>& out) -> ruvia::task<void> {
                            s.notify();
                            if (const auto w = co_await up.body().write("payload"); !w) {
                                out = w.error().code();
                            }
                        }(started, ex, werr));
                        co_await std::move(waiting);
                        peer.stop();
                        co_await writers.join();
                        EXPECT_EQ(werr, std::optional(ruvia::make_error_code(ruvia::http_client_errc::io_error)));
                    } else if (mode == response_mode::continued) {
                        EXPECT_TRUE((co_await ex.body().write("payload")).has_value() && (co_await ex.body().finish()).has_value());
                    } else {
                        const auto w = co_await ex.body().write("payload");
                        EXPECT_TRUE(!w && w.error().code() == std::make_error_code(std::errc::operation_canceled));
                    }
                }
                if (mode != response_mode::disconnected && mode != response_mode::goaway_upload && mode != response_mode::refused_always) {
                    auto next = ruvia::http_client_test::unwrap_client(co_await client.executor().get("/next").send());
                    const auto nb = ruvia::http_client_test::unwrap_client(co_await next.bytes());
                    EXPECT_EQ(nb.text(), "next");
                    co_await peer.join();
                    EXPECT_EQ(peer.requests_, 2U);
                    if (mode == response_mode::continued || mode == response_mode::streaming) {
                        EXPECT_TRUE(peer.received_ == (mode == response_mode::streaming ? std::string(streaming_payload_bytes, 's') : std::string("payload")) && peer.request_ended_);
                    } else if (mode == response_mode::refused) {
                        EXPECT_TRUE(peer.received_.empty() && !peer.request_reset_);
                    } else {
                        EXPECT_TRUE(peer.received_.empty() && (mode == response_mode::reset || peer.request_reset_));
                    }
                }
            } catch (...) {
                err = std::current_exception();
            }
            co_await client.shutdown();
            peer.stop();
            try {
                co_await peer.join();
            } catch (...) {
                if (!err) {
                    err = std::current_exception();
                }
            }
            if (err) {
                std::rethrow_exception(err);
            }
        });
    }
}

TEST(Ruvia, http2_abandoned_unsubmitted_upload_retires_while_older_stream_drains) {
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
        asio::ip::tcp::socket socket(io);
        asio::steady_timer start_drain(io, asio::steady_timer::time_point::max());
        ruvia::worker_signal ready(worker), done(worker);
        bool draining = false, stopping = false, finished = false;
        std::exception_ptr peer_err;
        asio::co_spawn(
            io,
            [](asio::ip::tcp::acceptor& acc, asio::ip::tcp::socket& sock, asio::steady_timer& drain_timer, ruvia::worker_signal& rdy, bool& is_draining, bool& is_stopping) -> asio::awaitable<void> {
            co_await acc.async_accept(sock, asio::use_awaitable);
            co_await expect_preface(sock);
            std::string w;
            append_frame(w, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\3\0\0\0\1", 6));
            co_await asio::async_write(sock, asio::buffer(w), asio::use_awaitable);
            std::uint32_t sid1 = 0;
            while (sid1 == 0) {
                if (const auto f = co_await read_frame_co(sock); static_cast<ruvia::http2_frame_type>(f.header_.type_) == ruvia::http2_frame_type::headers) {
                    sid1 = f.header_.stream_id_;
                }
            }
            w.clear();
            append_frame(w, ruvia::http2_frame_type::headers, 4, sid1, std::string_view("\x88", 1));
            co_await asio::async_write(sock, asio::buffer(w), asio::use_awaitable);
            std::error_code ec;
            co_await drain_timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            if (is_stopping) {
                co_return;
            }
            w.clear();
            const std::array<char, 8> goaway{0, 0, 0, static_cast<char>(sid1), 0, 0, 0, 0};
            append_frame(w, ruvia::http2_frame_type::goaway, 0, 0, {goaway.data(), 8});
            append_frame(w, ruvia::http2_frame_type::ping, 0, 0, std::string_view("\0\0\0\0\0\0\0\0", 8));
            co_await asio::async_write(sock, asio::buffer(w), asio::use_awaitable);
            for (;;) {
                const auto f = co_await read_frame_co(sock);
                if (static_cast<ruvia::http2_frame_type>(f.header_.type_) == ruvia::http2_frame_type::headers) {
                    throw std::runtime_error("second request submitted despite limit");
                }
                if (static_cast<ruvia::http2_frame_type>(f.header_.type_) == ruvia::http2_frame_type::ping && (f.header_.flags_ & 1U) != 0) {
                    is_draining = true;
                    rdy.notify();
                    break;
                }
            }
            std::array<char, 1024> rem{};
            do {
                co_await sock.async_read_some(asio::buffer(rem), asio::redirect_error(asio::use_awaitable, ec));
            } while (!ec);
        }(acceptor, socket, start_drain, ready, draining, stopping),
            [&](std::exception_ptr e) {
            if (!stopping) {
                peer_err = e;
            }
            finished = true;
            ready.notify();
            done.notify();
        });
        const std::string url = "http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port());
        ruvia::http_client client(loop, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = 5s, .versions_ = {.http1_ = false}});
        auto held = ruvia::http_client_test::unwrap_client(co_await client.executor().get("/hold").send());
        EXPECT_EQ(held.status(), ruvia::http_status::ok);
        {
            auto ex = ruvia::http_client_test::unwrap_client(co_await client.executor().post("/abandon").upload({.content_length_ = 7}));
            for (unsigned i = 0; i != 100 && client.executor().stats().buffered_requests_ != 1; ++i) {
                (void)co_await ruvia::sleep_for(worker, 10ms);
            }
            EXPECT_TRUE(client.executor().stats().buffered_requests_ == 1U && client.executor().stats().in_flight_requests_ == 1U);
            start_drain.expires_at(asio::steady_timer::time_point::min());
            while (!draining && !finished) {
                co_await ready.wait();
            }
            (void)co_await ruvia::sleep_for(worker, 30ms);
        }
        for (unsigned i = 0; i != 100 && client.executor().stats().buffered_requests_ != 0; ++i) {
            (void)co_await ruvia::sleep_for(worker, 10ms);
        }
        const auto hc = held.body().verify_complete();
        EXPECT_TRUE(client.executor().stats().in_flight_requests_ == 1U && client.executor().stats().buffered_requests_ == 0U && hc && !*hc);
        stopping = true;
        std::error_code ec;
        start_drain.cancel();
        socket.close(ec);
        acceptor.close(ec);
        co_await client.shutdown();
        while (!finished) {
            co_await done.wait();
        }
        if (peer_err) {
            std::rethrow_exception(peer_err);
        }
    });
}

}  // namespace http2_client_upload_test
