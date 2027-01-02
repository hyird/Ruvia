#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio.hpp>
#include <gtest/gtest.h>
#include <zlib.h>

#include "content_decoding_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/operation_options.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "transport/asio_ip_endpoint.h"
#include "worker_task_fixture.h"

namespace {

template <typename T>
concept stream_commit = requires(T&& value) { std::move(value).commit(); };

template <typename T>
concept stream_bytes = requires(T& value) { value.write("chunk"); };

template <typename T>
concept stream_line = requires(T& value) { value.writeln("chunk"); };

template <typename T>
concept stream_event = requires(T& value) { value.write(ruvia::sse_message{}); };

template <typename T>
concept stream_sleep = requires(T& value) { value.sleep(std::chrono::milliseconds(1)); };

template <typename T>
concept stream_aborted = requires(T& value) { value.aborted(); };

template <typename T>
concept stream_lvalue_finish = requires(T& value) { value.finish(); };

template <typename T>
concept consuming_stream = std::move_constructible<T> && !std::copy_constructible<T> && !stream_lvalue_finish<T> && requires(T&& value, const ruvia::response_headers& fields, ruvia::borrowed_response_headers borrowed) {
    { std::move(value).finish() } -> std::same_as<ruvia::task<void>>;
    { std::move(value).finish(fields) } -> std::same_as<ruvia::task<void>>;
    { std::move(value).finish(borrowed) } -> std::same_as<ruvia::task<void>>;
    { std::move(value).finish({{"X-End", "yes"}}) } -> std::same_as<ruvia::task<void>>;
    { std::move(value).finish(std::array{ruvia::http_header_view{"X-End", "yes"}}) } -> std::same_as<ruvia::task<void>>;
};

template <typename H, typename W>
concept stream_phases = consuming_stream<H> && consuming_stream<W> && !stream_bytes<H> && !stream_line<H> && !stream_event<H> && !stream_sleep<H> && !stream_aborted<H> && !stream_commit<W> && stream_sleep<W> && stream_aborted<W> && requires(H&& head) {
    { std::move(head).commit() } -> std::same_as<ruvia::task<std::optional<W>>>;
};

static_assert(stream_phases<ruvia::response_stream_head, ruvia::response_stream_writer>);
static_assert(stream_phases<ruvia::sse_head, ruvia::sse_writer>);
static_assert(stream_bytes<ruvia::response_stream_writer> && stream_line<ruvia::response_stream_writer> && !stream_event<ruvia::response_stream_writer>);
static_assert(stream_event<ruvia::sse_writer> && !stream_bytes<ruvia::sse_writer>);

template <typename ex, typename fn>
bool throws_ex(fn&& f) {
    try {
        f();
        return false;
    } catch (const ex&) {
        return true;
    }
}

template <typename ex, typename task_t>
ruvia::task<bool> co_throws(task_t op) {
    try {
        (void)co_await std::move(op);
        co_return false;
    } catch (const ex&) {
        co_return true;
    }
}

template <typename task_t>
ruvia::task<bool> co_throws_errc(task_t op, std::errc code) {
    try {
        (void)co_await std::move(op);
        co_return false;
    } catch (const std::system_error& e) {
        co_return e.code() == code;
    }
}

[[nodiscard]] std::pair<std::string_view, std::string_view> split_head(std::string_view wire) {
    const auto pos = wire.find("\r\n\r\n");
    return pos == std::string_view::npos ? std::pair{std::string_view{}, std::string_view{}} : std::pair{wire.substr(0, pos + 4), wire.substr(pos + 4)};
}

[[nodiscard]] std::optional<std::string> read_until_close(const asio::ip::tcp::endpoint& ep, std::string_view req) {
    asio::io_context io;
    asio::ip::tcp::socket sock(io);
    sock.connect(ep);
    asio::write(sock, asio::buffer(req));
    std::string out;
    bool closed = false;
    asio::async_read(sock, asio::dynamic_buffer(out), [&closed](const std::error_code&, std::size_t) {
        closed = true;
    });
    io.run_for(std::chrono::seconds(5));
    return closed ? std::optional<std::string>(std::move(out)) : std::nullopt;
}

[[nodiscard]] std::string exchange_raw_request(std::string_view head, std::string_view body, std::string_view info_prefix = {}, bool shutdown_send = false) {
    ruvia::test::http_server_fixture server;
    asio::io_context io;
    asio::ip::tcp::socket sock(io);
    sock.connect(server.endpoint());
    std::string response;
    std::exception_ptr failure;
    bool done = false;
    asio::steady_timer wd(io, std::chrono::seconds(5));
    wd.async_wait([&](std::error_code ec) {
        if (!ec) {
            ruvia::close_socket(sock);
        }
    });
    auto run = [](asio::ip::tcp::socket& s, asio::steady_timer& timer, std::string_view h, std::string_view b, std::string_view info, bool shut, std::string& out, bool& finished, std::exception_ptr& err) -> asio::awaitable<void> {
        try {
            co_await asio::async_write(s, asio::buffer(h), asio::use_awaitable);
            if (!info.empty()) {
                std::string interim;
                const auto n = co_await asio::async_read_until(s, asio::dynamic_buffer(interim), "\r\n\r\n", asio::use_awaitable);
                if (!std::string_view(interim.data(), n).starts_with(info)) {
                    throw std::runtime_error("unexpected informational head: " + interim.substr(0, n));
                }
                out.append(interim.data() + n, interim.size() - n);
            }
            if (!b.empty()) {
                co_await asio::async_write(s, asio::buffer(b), asio::use_awaitable);
            }
            if (shut) {
                s.shutdown(asio::ip::tcp::socket::shutdown_send);
            }
            std::error_code ec;
            co_await asio::async_read(s, asio::dynamic_buffer(out), asio::redirect_error(asio::use_awaitable, ec));
            if (ec && ec != asio::error::eof) {
                throw std::system_error(ec);
            }
            finished = true;
        } catch (...) {
            err = std::current_exception();
        }
        (void)timer.cancel();
        ruvia::close_socket(s);
    };
    asio::co_spawn(io, run(sock, wd, head, body, info_prefix, shutdown_send, response, done, failure), asio::detached);
    io.run();
    server.finish();
    if (failure) {
        std::rethrow_exception(failure);
    }
    EXPECT_TRUE(done);
    return response;
}

}  // namespace

namespace response_stream_test {

constexpr std::size_t pending_stream_bytes = 8 * 1024 * 1024;
constexpr std::size_t retained_trailer_count = 12;
constexpr std::string_view retained_trailer_value = "retained after the trailer source was destroyed";

struct stream_lane_observation final {
    std::atomic<bool> write_overlap_rejected_{}, end_overlap_rejected_{}, overlap_checked_{}, completed_{};
    std::atomic<bool> moved_writer_rejected_{}, repeated_commit_rejected_{}, endless_write_failed_{};
    std::atomic<bool> uaf_route_done_{}, uaf_failed_{}, head_candidate_rejected_{}, sse_content_type_rejected_{};
    std::atomic<int> committed_metadata_rejected_{}, uaf_phase_{};
    std::atomic<std::size_t> uaf_decoded_bytes_{};
    void reset() noexcept {
        write_overlap_rejected_ = end_overlap_rejected_ = overlap_checked_ = completed_ = false;
        moved_writer_rejected_ = repeated_commit_rejected_ = endless_write_failed_ = false;
        uaf_route_done_ = uaf_failed_ = head_candidate_rejected_ = sse_content_type_rejected_ = false;
        committed_metadata_rejected_ = uaf_phase_ = 0;
        uaf_decoded_bytes_ = 0;
    }
};

struct stream_early_respond_middleware final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next&) {
        c.response().set(ruvia::response::text("early:" + std::string(co_await c.body().read_text())));
    }
};

const auto stream_lane_observed = std::make_shared<stream_lane_observation>();

class stream_lane_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/server-lazy-stream-output", &stream_lane_controller::output);
        r.get("/server-endless-stream", &stream_lane_controller::endless);
        r.get("/server-upstream-timeout-stream", &stream_lane_controller::upstream_timeout);
        r.get("/server-stream-then-read-body", &stream_lane_controller::stream_then_read_body);
        r.get("/server-uaf-head-stream", &stream_lane_controller::uaf_head_stream);
        r.post("/server-stream-early-respond", &stream_lane_controller::never_stream, stream_early_respond_middleware{});
        r.get("/server-stream-plain", &stream_lane_controller::plain);
        r.get("/server-stream-length/:mode", &stream_lane_controller::length_stream);
        r.get("/server-stream-head-atomic", &stream_lane_controller::atomic_head);
        r.get("/server-stream-head-typed", &stream_lane_controller::typed_head);
        r.get("/server-stream-head-sse", &stream_lane_controller::sse_head);
        r.get("/server-stream-trailer-budget", &stream_lane_controller::trailer_budget);
    }

private:
    ruvia::task<void> output(ruvia::stream_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<stream_lane_observation>>();
        auto head = c.response().stream_text();
        auto duplicate = c.response().stream().commit();
        auto stale_end = c.response().stream().finish();
        auto policy = c.response().overrides();
        auto commit = std::move(head).commit();
        EXPECT_THROW((void)std::move(head).finish(), std::logic_error);
        auto writer = co_await std::move(commit);
        if (!writer) {
            co_return;
        }
        obs.repeated_commit_rejected_ = co_await co_throws<std::logic_error>(std::move(duplicate));
        EXPECT_TRUE(co_await co_throws<std::logic_error>(std::move(stale_end)));
        obs.committed_metadata_rejected_ += throws_ex<std::logic_error>([&] {
            policy.header("X-Too-Late", "forbidden");
        });
        std::string payload = "first" + std::string(pending_stream_bytes, 'f');
        auto first = writer->write(payload), last = writer->writeln("second");
        auto w = std::move(*writer);
        obs.moved_writer_rejected_ = throws_ex<std::logic_error>([&] {
            (void)writer->write("moved");
        });
        payload.assign("changed");
        payload.shrink_to_fit();
        (void)w.write("discarded");
        ruvia::task_group writes(c.worker());
        writes.spawn([](ruvia::task<void> op) -> ruvia::task<void> {
            co_await std::move(op);
        }(std::move(first)));
        obs.write_overlap_rejected_ = co_await co_throws<std::logic_error>(w.writeln("overlap"));
        obs.end_overlap_rejected_ = co_await co_throws<std::logic_error>(std::move(w).finish());
        EXPECT_THROW((void)w.write("consumed"), std::logic_error);
        obs.overlap_checked_ = true;
        co_await writes.join();
        co_await std::move(last);
        obs.completed_ = !c.stop_token().stop_requested();
    }

    ruvia::task<void> endless(ruvia::stream_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<stream_lane_observation>>();
        auto w = co_await c.response().stream_text().commit();
        if (!w) {
            co_return;
        }
        const std::string chunk(16384, 'x');
        try {
            for (;;) {
                co_await w->write(chunk);
            }
        } catch (...) {
            obs.endless_write_failed_ = true;
            throw;
        }
    }

    ruvia::task<void> upstream_timeout(ruvia::stream_context& c) {
        auto writer = co_await c.response().stream_text().commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("partial");
        throw std::system_error(asio::error::make_error_code(asio::error::timed_out), "upstream request");
    }

    ruvia::task<void> stream_then_read_body(ruvia::stream_context& c) {
        auto w = co_await c.response().stream_text().commit();
        if (!w) {
            co_return;
        }
        co_await w->write("x");
        co_await w->write(co_await c.body().read_text());
    }

    ruvia::task<void> never_stream(ruvia::stream_context& c) {
        if (auto writer = co_await c.response().stream_text().commit()) {
            co_await writer->write("never");
        }
    }

    ruvia::task<ruvia::http_response> plain(ruvia::buffered_context&) {
        co_return ruvia::response::text("plain-ok");
    }

    ruvia::task<void> length_stream(ruvia::stream_context& c) {
        const auto mode = c.request().param("mode").value_or("");
        const std::array h{ruvia::http_header_view{"Content-Length", mode == "over" ? "4" : "10"}};
        auto w = co_await c.response().stream_text({.headers_ = h}).commit();
        if (!w) {
            co_return;
        }
        if (mode == "exact") {
            co_await w->write("01234");
            co_await w->write("56789");
        } else {
            co_await w->write(mode == "over" ? "abcdef" : "xyz");
        }
        co_await std::move(*w).finish();
    }

    ruvia::task<void> atomic_head(ruvia::stream_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<stream_lane_observation>>();
        const std::array invalid{ruvia::http_header_view{"X-Candidate", "staged"}, ruvia::http_header_view{"Bad Name", "value"}};
        obs.head_candidate_rejected_ = throws_ex<std::invalid_argument>([&] {
            (void)c.response().stream({.headers_ = invalid});
        }) &&
            !c.response().committed();
        if (auto w = co_await c.response().stream_text().commit()) {
            co_await w->write("atomic");
            co_await std::move(*w).finish();
        }
    }

    ruvia::task<void> typed_head(ruvia::stream_context& c) {
        const std::array initial{ruvia::http_header_view{"X-Tag", "first"}, ruvia::http_header_view{"Content-Type", "application/json"}};
        auto head = c.response().stream({.status_ = ruvia::http_status::created, .headers_ = initial});
        {
            const std::string extra = "second occurrence from the temporary head";
            const std::array h{ruvia::http_header_view{"Content-Type", "text/csv"}, ruvia::http_header_view{"X-Content-Type-Options", "nosniff"}, ruvia::http_header_view{"x-tag", "first"}, ruvia::http_header_view{"X-Tag", extra}};
            (void)c.response().stream_text({.headers_ = h});
        }
        if (auto w = co_await std::move(head).commit()) {
            co_await w->write("a,b\n");
            co_await std::move(*w).finish();
        }
    }

    ruvia::task<void> sse_head(ruvia::stream_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<stream_lane_observation>>();
        const std::array ct{ruvia::http_header_view{"Content-Type", "text/plain"}};
        obs.sse_content_type_rejected_ = throws_ex<std::invalid_argument>([&] {
            (void)c.response().stream_sse({.headers_ = ct});
        }) &&
            !c.response().committed();
        const std::array cc{ruvia::http_header_view{"Cache-Control", "no-store"}};
        if (auto w = co_await c.response().stream_sse({.headers_ = cc}).commit()) {
            co_await w->write({.data_ = "tick"});
            auto finish = [&w] {
                ruvia::response_headers trailers;
                trailers.append("X-Event", "first");
                trailers.forward("Accept-Ranges", ", bytes,");
                trailers.append("X-Event", "last");
                return std::move(*w).finish(trailers);
            }();
            co_await std::move(finish);
        }
    }

    ruvia::task<void> trailer_budget(ruvia::stream_context& c) {
        auto w = c.response().stream_text();
        const std::vector<ruvia::http_header_view> too_many(ruvia::max_http_header_fields + 1, {"X-Trailer", "v"});
        EXPECT_THROW((void)std::move(w).finish(too_many), std::invalid_argument);
        const std::string val(ruvia::max_http_header_bytes / 2, 'v');
        const std::array too_large{ruvia::http_header_view{"X-One", val}, ruvia::http_header_view{"X-Two", val}};
        EXPECT_THROW((void)std::move(w).finish(too_large), std::invalid_argument);
        EXPECT_FALSE(c.response().committed());
        auto finish = [&w] {
            const std::string v(retained_trailer_value);
            return std::move(w).finish(std::vector<ruvia::http_header_view>(retained_trailer_count, {"X-Trailer", v}));
        }();
        co_await std::move(finish);
    }

    ruvia::task<void> uaf_head_stream(ruvia::stream_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<stream_lane_observation>>();
        auto& reader = c.body().stream();
        try {
            auto out = co_await c.response().stream_text().commit();
            const auto step = [](std::optional<ruvia::response_stream_writer>& s, stream_lane_observation& o, ruvia::worker_ref w, int phase, std::string_view tag) -> ruvia::task<void> {
                if (s) {
                    co_await s->write(tag);
                }
                o.uaf_phase_.store(phase);
                (void)co_await ruvia::sleep_for(w, std::chrono::milliseconds(25));
            };
            co_await step(out, obs, c.worker(), 1, "head");
            auto r1 = co_await reader.read(), r2 = co_await reader.read();
            co_await step(out, obs, c.worker(), 2, "body1");
            auto r3 = co_await reader.read();
            co_await step(out, obs, c.worker(), 3, "body2");
            std::size_t total = (r1 ? r1->size() : 0) + (r2 ? r2->size() : 0) + (r3 ? r3->size() : 0);
            while (auto ch = co_await reader.read()) {
                total += ch->size();
            }
            obs.uaf_decoded_bytes_.store(total);
        } catch (...) {
            obs.uaf_failed_.store(true);
        }
        obs.uaf_route_done_.store(true);
    }
};

[[maybe_unused]] const bool stream_lane_registered = [] {
    ruvia::app().use_worker_state<std::shared_ptr<stream_lane_observation>>([] {
        return stream_lane_observed;
    }).controller<stream_lane_controller>();
    return true;
}();

}  // namespace response_stream_test

using response_stream_test::stream_lane_observed;

TEST(Ruvia, response_stream_lane_reset_fault_continue_and_pipelined_head_contracts) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    stream_lane_observed->reset();

    // 1. Cold outputs share lane only when started; moved writer, repeated commit & post-commit metadata rejected.
    {
        ruvia::test::http_server_fixture server;
        std::string resp;
        resp.reserve(response_stream_test::pending_stream_bytes + 1024);
        {
            asio::ip::tcp::socket client(io);
            client.open(asio::ip::tcp::v4());
            client.set_option(asio::socket_base::receive_buffer_size(64 * 1024));
            client.connect(server.endpoint());
            asio::write(client, asio::buffer(std::string_view("GET /server-lazy-stream-output HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
            ruvia::test::wait_until([] {
                return stream_lane_observed->overlap_checked_.load();
            }, std::chrono::seconds(5));
            resp = ruvia::test::read_to_end(client);
        }
        server.finish();
        const auto first = resp.find("first");
        ASSERT_TRUE(resp.starts_with("HTTP/1.1 200 ") && first != std::string::npos);
        EXPECT_EQ(std::string_view(resp).substr(first, response_stream_test::pending_stream_bytes + 5), "first" + std::string(response_stream_test::pending_stream_bytes, 'f'));
        EXPECT_NE(resp.find("second\n", first), std::string::npos);
        EXPECT_TRUE(stream_lane_observed->write_overlap_rejected_ && stream_lane_observed->end_overlap_rejected_ && stream_lane_observed->completed_ && stream_lane_observed->moved_writer_rejected_ && stream_lane_observed->repeated_commit_rejected_ && stream_lane_observed->committed_metadata_rejected_.load() == 1);
    }

    // 2. Peer RST is not a connection failure; post-commit handler transport error IS a connection failure.
    {
        ruvia::test::http_server_fixture server;
        const auto fail0 = ruvia::app().stats().connection_failures_;
        {
            asio::ip::tcp::socket client(io);
            client.connect(server.endpoint());
            asio::write(client, asio::buffer(std::string_view("GET /server-endless-stream HTTP/1.1\r\nHost: localhost\r\n\r\n")));
            std::array<char, 10> head{};
            asio::read(client, asio::buffer(head));
            EXPECT_EQ(std::string_view(head.data(), head.size()), "HTTP/1.1 2");
            client.set_option(asio::socket_base::linger(true, 0));
            client.close();
        }
        ruvia::test::wait_until([] {
            return stream_lane_observed->endless_write_failed_.load();
        }, std::chrono::seconds(5));
        const auto timeout_resp = read_until_close(server.endpoint(), "GET /server-upstream-timeout-stream HTTP/1.1\r\nHost: localhost\r\n\r\n");
        server.finish();
        EXPECT_TRUE(stream_lane_observed->endless_write_failed_ && timeout_resp && timeout_resp->starts_with("HTTP/1.1 200 "));
        EXPECT_EQ(ruvia::app().stats().connection_failures_, fail0 + 1);
    }

    // 3. Body read after commit sends no 100 Continue; middleware short-circuit keeps pipeline.
    {
        ruvia::test::http_server_fixture server;
        std::string resp;
        {
            asio::ip::tcp::socket client(io);
            client.connect(server.endpoint());
            asio::write(client, asio::buffer(std::string_view("GET /server-stream-then-read-body HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n")));
            std::array<char, 1024> buf{};
            std::error_code ec;
            while (!ec && resp.find("\r\n\r\n1\r\nx\r\n") == std::string::npos) {
                resp.append(buf.data(), client.read_some(asio::buffer(buf), ec));
            }
            asio::write(client, asio::buffer(std::string_view("abcd")), ec);
            while (!ec) {
                resp.append(buf.data(), client.read_some(asio::buffer(buf), ec));
            }
        }
        const auto pipe = read_until_close(server.endpoint(), "POST /server-stream-early-respond HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nhelloGET /server-stream-plain HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        server.finish();
        EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 ") && resp.find("100 Continue") == std::string::npos && resp.ends_with("\r\n\r\n1\r\nx\r\n4\r\nabcd\r\n0\r\n\r\n"));
        EXPECT_TRUE(pipe && pipe->find("early:hello") != std::string::npos && pipe->find("plain-ok") != std::string::npos);
    }

    // 4. Completed HEAD preserves transfer-coded gzip,chunked request body consumption.
    {
        const auto chunk_gz = [](std::string_view in, int level) {
            z_stream zs{};
            if (deflateInit2(&zs, level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
                throw std::runtime_error("deflateInit2 failed");
            }
            std::string gz(deflateBound(&zs, static_cast<uLong>(in.size())) + 64, '\0');
            zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
            zs.avail_in = static_cast<uInt>(in.size());
            zs.next_out = reinterpret_cast<Bytef*>(gz.data());
            zs.avail_out = static_cast<uInt>(gz.size());
            const int rc = deflate(&zs, Z_FINISH);
            gz.resize(zs.total_out);
            deflateEnd(&zs);
            if (rc != Z_STREAM_END) {
                throw std::runtime_error("deflate failed");
            }
            std::string out;
            ruvia::append_http1_chunk(out, gz);
            return out;
        };
        const std::string p1(8000, 'X'), p2(100000, 'A');
        const auto c1a = chunk_gz(p1, Z_NO_COMPRESSION), c1b = chunk_gz(p1, Z_NO_COMPRESSION), c2 = chunk_gz(p2, Z_BEST_COMPRESSION), c3a = chunk_gz(p1, Z_NO_COMPRESSION), c3b = chunk_gz(p1, Z_NO_COMPRESSION) + "0\r\n\r\n";
        ruvia::test::http_server_fixture server({.connection_scan_interval_ = std::chrono::milliseconds(5)});
        asio::ip::tcp::socket sock(io);
        sock.connect(server.endpoint());
        asio::write(sock, asio::buffer("HEAD /server-uaf-head-stream HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: gzip, chunked\r\n\r\n" + c1a));
        std::string head;
        asio::read_until(sock, asio::dynamic_buffer(head), "\r\n\r\n");
        EXPECT_TRUE(head.starts_with("HTTP/1.1 200 "));
        for (const auto& [phase, bytes] : {std::pair{1, c1b}, std::pair{2, c2 + c3a}, std::pair{3, c3b}}) {
            ruvia::test::wait_until([phase] {
                return stream_lane_observed->uaf_phase_.load() >= phase;
            }, std::chrono::seconds(5));
            asio::write(sock, asio::buffer(bytes));
        }
        ruvia::test::wait_until([] {
            return stream_lane_observed->uaf_route_done_.load();
        }, std::chrono::seconds(5));
        sock.close();
        server.finish();
        EXPECT_TRUE(!stream_lane_observed->uaf_failed_.load() && stream_lane_observed->uaf_decoded_bytes_.load() == std::size_t{4 * 8000 + 100000});
    }
}

TEST(Ruvia, response_stream_declared_length_head_atomicity_typed_sse_and_trailers) {
    stream_lane_observed->reset();
    ruvia::test::http_server_fixture server;
    const auto ep = server.endpoint();

    const auto exact = read_until_close(ep, "GET /server-stream-length/exact HTTP/1.1\r\nHost: localhost\r\n\r\nGET /server-stream-plain HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(exact.has_value());
    const auto [e_head, e_rest] = split_head(*exact);
    EXPECT_TRUE(e_head.starts_with("HTTP/1.1 200 ") && e_head.find("Content-Length: 10\r\n") != std::string_view::npos && e_head.find("Transfer-Encoding") == std::string_view::npos && e_head.find("Connection: close") == std::string_view::npos && e_rest.starts_with("0123456789HTTP/1.1 200 ") && e_rest.ends_with("plain-ok"));

    const auto over = read_until_close(ep, "GET /server-stream-length/over HTTP/1.1\r\nHost: localhost\r\n\r\nGET /server-stream-plain HTTP/1.1\r\nHost: localhost\r\n\r\n");
    EXPECT_EQ(over, std::optional<std::string>(""));

    const auto shrt = read_until_close(ep, "GET /server-stream-length/short HTTP/1.1\r\nHost: localhost\r\n\r\nGET /server-stream-plain HTTP/1.1\r\nHost: localhost\r\n\r\n");
    ASSERT_TRUE(shrt.has_value());
    const auto [s_head, s_rest] = split_head(*shrt);
    EXPECT_TRUE(s_head.find("Content-Length: 10") != std::string_view::npos && s_rest == "xyz");

    const auto atom = read_until_close(ep, "GET /server-stream-head-atomic HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(atom.has_value());
    const auto [a_head, a_rest] = split_head(*atom);
    EXPECT_TRUE(stream_lane_observed->head_candidate_rejected_ && a_head.starts_with("HTTP/1.1 200 ") && a_head.find("X-Candidate") == std::string_view::npos && a_head.find("Content-Type: text/plain; charset=UTF-8") != std::string_view::npos && a_rest.find("atomic") != std::string_view::npos);

    const auto tr = read_until_close(ep, "GET /server-stream-trailer-budget HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(tr.has_value());
    std::string exp_tail{"0\r\n"};
    for (std::size_t i = 0; i < response_stream_test::retained_trailer_count; ++i) {
        exp_tail.append("X-Trailer: ").append(response_stream_test::retained_trailer_value).append("\r\n");
    }
    EXPECT_TRUE(tr->starts_with("HTTP/1.1 200 ") && tr->ends_with(exp_tail + "\r\n"));

    const auto typed = read_until_close(ep, "GET /server-stream-head-typed HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(typed.has_value());
    const auto [t_head, t_rest] = split_head(*typed);
    const auto nosniff = t_head.find("X-Content-Type-Options: nosniff\r\n"), tag1 = t_head.find("X-Tag: first\r\n");
    EXPECT_TRUE(t_head.starts_with("HTTP/1.1 201 ") && t_head.find("Content-Type: text/csv\r\n") != std::string_view::npos && t_head.find("text/plain") == std::string_view::npos && nosniff != std::string_view::npos && t_head.find("X-Content-Type-Options", nosniff + 1) == std::string_view::npos && tag1 != std::string_view::npos && t_head.find("x-tag: first\r\n") == std::string_view::npos && t_head.find("X-Tag: second occurrence from the temporary head\r\n", tag1 + 1) != std::string_view::npos && t_rest.find("a,b\n") != std::string_view::npos);

    const auto sse = read_until_close(ep, "GET /server-stream-head-sse HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(sse.has_value());
    const auto [sse_head, sse_rest] = split_head(*sse);
    EXPECT_TRUE(stream_lane_observed->sse_content_type_rejected_ && sse_head.find("Content-Type: text/event-stream") != std::string_view::npos && sse_head.find("Cache-Control: no-store\r\n") != std::string_view::npos && sse_head.find("no-cache") == std::string_view::npos && sse_rest.find("data: tick") != std::string_view::npos);
    EXPECT_TRUE(sse_rest.ends_with("0\r\nX-Event: first\r\nAccept-Ranges: , bytes,\r\nX-Event: last\r\n\r\n"));

    server.finish();
}

namespace file_response_transfer_test {

namespace fs = std::filesystem;
constexpr std::size_t small_size = 100, medium_size = 20 * 1024, large_size = 300 * 1024 + 17;

[[nodiscard]] const fs::path& transfer_dir() {
    static const ruvia::test::scoped_temp_directory directory("ruvia-file-response-transfer");
    static const fs::path active = directory.path() / "active";
    return active;
}

[[nodiscard]] std::string file_bytes(std::size_t size, char seed) {
    std::string b(size, '\0');
    for (std::size_t i = 0; i < size; ++i) {
        b[i] = static_cast<char>(seed + static_cast<char>(i % 23));
    }
    return b;
}

void write_file(const fs::path& path, std::string_view bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void reset_transfer_dir() {
    std::error_code ec;
    fs::remove_all(transfer_dir(), ec);
    fs::create_directories(transfer_dir());
}

std::unique_ptr<ruvia::static_root_snapshot> indexed_root;
std::binary_semaphore held_response_framed{0};
std::atomic<bool> rewritten{false};

void open_indexed_root() {
    indexed_root = std::make_unique<ruvia::static_root_snapshot>(transfer_dir(), ruvia::static_root_options{.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt});
}

class file_transfer_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/file-transfer/f/:name", &file_transfer_controller::direct_file);
        r.get("/file-transfer/i/:name", &file_transfer_controller::indexed_file);
        r.get("/file-transfer/text", &file_transfer_controller::text);
        r.get("/file-transfer/held/:name", &file_transfer_controller::held);
    }

private:
    ruvia::task<ruvia::http_response> direct_file(ruvia::buffered_context& c) {
        const auto p = transfer_dir() / std::string(c.request().param("name").value_or(""));
        co_return co_await c.response().file({.path_ = p});
    }
    ruvia::task<ruvia::http_response> indexed_file(ruvia::buffered_context& c) {
        co_return co_await c.response().static_file(*indexed_root, {.relative_path_ = c.request().param("name").value_or("")});
    }
    ruvia::task<ruvia::http_response> text(ruvia::buffered_context&) {
        co_return ruvia::response::text("between");
    }
    ruvia::task<ruvia::http_response> held(ruvia::buffered_context& c) {
        const auto p = transfer_dir() / std::string(c.request().param("name").value_or(""));
        auto response = co_await c.response().file({.path_ = p});
        held_response_framed.release();
        for (int wait = 0; wait < 1000 && !rewritten.load(); ++wait) {
            (void)co_await ruvia::sleep_for(c.worker(), std::chrono::milliseconds(5));
        }
        co_return response;
    }
};

[[maybe_unused]] const bool file_transfer_registered = [] {
    ruvia::app().controller<file_transfer_controller>();
    return true;
}();

struct parsed_response final {
    std::string status_{}, head_{}, body_{};
};

[[nodiscard]] std::optional<std::size_t> content_length(std::string_view head) {
    constexpr std::string_view name = "\r\nContent-Length: ";
    const auto pos = head.find(name);
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    std::size_t val = 0;
    for (auto i = pos + name.size(); i < head.size() && head[i] >= '0' && head[i] <= '9'; ++i) {
        val = val * 10 + static_cast<std::size_t>(head[i] - '0');
    }
    return val;
}

[[nodiscard]] std::vector<parsed_response> split_responses(std::string_view stream, std::initializer_list<bool> bodyless) {
    std::vector<parsed_response> out;
    const auto total = stream.size();
    std::size_t consumed = 0;
    for (const bool no_body : bodyless) {
        const auto end = stream.find("\r\n\r\n");
        if (end == std::string_view::npos) {
            break;
        }
        parsed_response r{.status_ = std::string(stream.substr(9, 3)), .head_ = std::string(stream.substr(0, end + 2))};
        stream.remove_prefix(end + 4);
        const auto len = no_body ? std::optional<std::size_t>(0) : content_length(r.head_);
        if (!len || *len > stream.size()) {
            break;
        }
        r.body_.assign(stream.substr(0, *len));
        stream.remove_prefix(*len);
        consumed += r.head_.size() + 2 + r.body_.size();
        out.push_back(std::move(r));
    }
    if (out.size() == bodyless.size()) {
        EXPECT_EQ(consumed, total);
    }
    return out;
}

[[nodiscard]] std::string req_str(std::string_view method, std::string_view target, std::string_view extra = {}) {
    return std::string(method) + " " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\n" + std::string(extra) + "\r\n";
}

TEST(Ruvia, pipelined_and_empty_file_responses_preserve_framing_and_order) {
    reset_transfer_dir();
    const auto small_b = file_bytes(small_size, 'a'), medium_b = file_bytes(medium_size, 'b'), large_b = file_bytes(large_size, 'c');
    write_file(transfer_dir() / "small.bin", small_b);
    write_file(transfer_dir() / "medium.bin", medium_b);
    write_file(transfer_dir() / "large.bin", large_b);
    open_indexed_root();

    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    const std::string reqs = req_str("GET", "/file-transfer/f/small.bin") + req_str("GET", "/file-transfer/f/large.bin") + req_str("GET", "/file-transfer/text") + req_str("GET", "/file-transfer/f/medium.bin") + req_str("GET", "/file-transfer/f/large.bin", "Range: bytes=10-19\r\n") + req_str("GET", "/file-transfer/f/large.bin", "Range: bytes=100000-299999\r\n") + req_str("GET", "/file-transfer/f/medium.bin", "Range: bytes=0-4,4096-8191\r\n") + req_str("HEAD", "/file-transfer/f/large.bin") + req_str("GET", "/file-transfer/i/small.bin") + req_str("GET", "/file-transfer/i/large.bin", "Connection: close\r\n");
    const auto rs = split_responses(ruvia::test::exchange(io, server.endpoint(), reqs), {false, false, false, false, false, false, false, true, false, false});
    ASSERT_EQ(rs.size(), 10U);
    EXPECT_TRUE(rs[0].status_ == "200" && rs[0].body_ == small_b && rs[1].body_ == large_b && rs[2].body_ == "between" && rs[3].body_ == medium_b && rs[4].status_ == "206" && rs[4].body_ == std::string_view(large_b).substr(10, 10) && rs[5].status_ == "206" && rs[5].body_ == std::string_view(large_b).substr(100000, 200000));
    const auto m_tot = std::to_string(medium_b.size());
    EXPECT_TRUE(rs[6].status_ == "206" && rs[6].head_.find("multipart/byteranges") != std::string::npos && rs[6].body_.find("Content-Range: bytes 0-4/" + m_tot + "\r\n\r\n" + medium_b.substr(0, 5) + "\r\n") != std::string::npos && rs[6].body_.find("Content-Range: bytes 4096-8191/" + m_tot + "\r\n\r\n" + medium_b.substr(4096, 4096) + "\r\n") != std::string::npos);
    EXPECT_TRUE(rs[7].status_ == "200" && content_length(rs[7].head_) == large_size && rs[8].body_ == small_b && rs[9].body_ == large_b);

    // Empty file pipeline framing.
    write_file(transfer_dir() / "small.bin", "");
    open_indexed_root();
    const auto emp_reqs = req_str("GET", "/file-transfer/f/small.bin") + req_str("GET", "/file-transfer/i/small.bin") + req_str("HEAD", "/file-transfer/f/small.bin") + req_str("HEAD", "/file-transfer/i/small.bin") + req_str("GET", "/file-transfer/text", "Connection: close\r\n");
    const auto emp = split_responses(ruvia::test::exchange(io, server.endpoint(), emp_reqs), {false, false, true, true, false});
    ASSERT_EQ(emp.size(), 5U);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_TRUE(emp[i].status_ == "200" && content_length(emp[i].head_) == 0U && emp[i].body_.empty());
    }
    EXPECT_TRUE(emp[4].status_ == "200" && emp[4].body_ == "between");

    // Abandoned large file response does not hold the worker.
    const auto big = file_bytes(4 * 1024 * 1024, 'a');
    write_file(transfer_dir() / "large.bin", big);
    {
        asio::ip::tcp::socket sock(io);
        sock.open(asio::ip::tcp::v4());
        sock.set_option(asio::socket_base::receive_buffer_size(1024));
        sock.connect(server.endpoint());
        asio::write(sock, asio::buffer(req_str("GET", "/file-transfer/f/large.bin")));
        std::array<char, 1024> pfx{};
        EXPECT_NE(sock.read_some(asio::buffer(pfx)), 0U);
        sock.close();
    }
    EXPECT_EQ(split_responses(ruvia::test::exchange(io, server.endpoint(), req_str("GET", "/file-transfer/text", "Connection: close\r\n")), {false})[0].body_, "between");
    const auto resumed = split_responses(ruvia::test::exchange(io, server.endpoint(), req_str("GET", "/file-transfer/f/large.bin", "Range: bytes=100000-299999\r\nConnection: close\r\n")), {false});
    ASSERT_EQ(resumed.size(), 1U);
    EXPECT_TRUE(resumed[0].status_ == "206" && resumed[0].body_ == std::string_view(big).substr(100000, 200000));

    server.finish();
    indexed_root.reset();
    std::error_code ec;
    fs::remove_all(transfer_dir(), ec);
}

TEST(Ruvia, modified_or_deleted_files_after_framing_or_indexing_fail_closed) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    std::error_code ec;

    for (const bool remove : {false, true}) {
        reset_transfer_dir();
        const auto p = transfer_dir() / "small.bin";
        write_file(p, "");
        open_indexed_root();
        if (remove) {
            EXPECT_TRUE(fs::remove(p));
        } else {
            write_file(p, "changed");
        }
        EXPECT_TRUE(ruvia::test::exchange(io, server.endpoint(), req_str("GET", "/file-transfer/i/small.bin", "Connection: close\r\n")).starts_with("HTTP/1.1 500 "));
        EXPECT_TRUE(ruvia::test::exchange(io, server.endpoint(), req_str("HEAD", "/file-transfer/i/small.bin", "Connection: close\r\n")).starts_with("HTTP/1.1 500 "));
        indexed_root.reset();
    }

    reset_transfer_dir();
    write_file(transfer_dir() / "small.bin", file_bytes(small_size, 'a'));
    write_file(transfer_dir() / "large.bin", file_bytes(large_size, 'c'));
    open_indexed_root();
    write_file(transfer_dir() / "small.bin", file_bytes(small_size + 1, 'x'));
    write_file(transfer_dir() / "large.bin", file_bytes(large_size + 1, 'y'));
    for (const auto target : {"/file-transfer/i/small.bin", "/file-transfer/i/large.bin"}) {
        EXPECT_TRUE(ruvia::test::exchange(io, server.endpoint(), req_str("GET", target, "Connection: close\r\n")).starts_with("HTTP/1.1 500 "));
    }
    indexed_root.reset();

    const auto run_held = [&](std::string_view wire, auto&& mutate) {
        rewritten = false;
        asio::ip::tcp::socket sock(io);
        sock.connect(server.endpoint());
        asio::write(sock, asio::buffer(wire));
        EXPECT_TRUE(held_response_framed.try_acquire_for(std::chrono::seconds(5)));
        mutate();
        rewritten = true;
        return ruvia::test::read_to_end(sock);
    };

    reset_transfer_dir();
    write_file(transfer_dir() / "empty.bin", "");
    write_file(transfer_dir() / "small.bin", file_bytes(small_size, 'a'));
    write_file(transfer_dir() / "large.bin", file_bytes(large_size, 'c'));
    const auto emp_wire = run_held(req_str("GET", "/file-transfer/held/empty.bin") + req_str("GET", "/file-transfer/text", "Connection: close\r\n"), [] {
        write_file(transfer_dir() / "empty.bin", "changed");
    });
    const auto emp_rs = split_responses(emp_wire, {false});
    EXPECT_TRUE(emp_rs.size() == 1U && emp_rs[0].status_ == "500" && emp_wire.find("between") == std::string::npos);

    for (const auto& [name, sz] : {std::pair<std::string_view, std::size_t>{"small.bin", small_size}, std::pair<std::string_view, std::size_t>{"large.bin", large_size}}) {
        const auto repl = file_bytes(sz, 'x');
        const auto wire = run_held(req_str("GET", "/file-transfer/held/" + std::string(name), "Connection: close\r\n"), [&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            std::fstream(transfer_dir() / std::string(name), std::ios::binary | std::ios::in | std::ios::out).write(repl.data(), static_cast<std::streamsize>(repl.size()));
        });
        EXPECT_TRUE(wire.starts_with("HTTP/1.1 500 ") && wire.find(std::string_view(repl).substr(0, 64)) == std::string::npos);
    }

#if !defined(_WIN32)
    const auto prev_dir = transfer_dir().parent_path() / "previous";
    fs::remove_all(prev_dir, ec);
    reset_transfer_dir();
    const auto orig = file_bytes(large_size, 'a');
    const auto owned_p = transfer_dir() / "owned.bin";
    write_file(owned_p, orig);
    const auto rs = split_responses(run_held(req_str("GET", "/file-transfer/held/owned.bin", "Connection: close\r\n"), [&] {
        fs::rename(transfer_dir(), prev_dir);
        fs::create_directories(transfer_dir());
        write_file(owned_p, file_bytes(large_size, 'x'));
    }),
        {false});
    ASSERT_EQ(rs.size(), 1U);
    EXPECT_TRUE(rs[0].status_ == "200" && rs[0].body_ == orig);
    fs::remove_all(prev_dir, ec);
#endif
    server.finish();
    fs::remove_all(transfer_dir(), ec);
}

}  // namespace file_response_transfer_test

namespace request_body_limits_test {

using namespace ruvia::test;

struct body_lane_observation final {
    std::atomic<bool> first_read_{}, eof_{}, overlap_rejected_{}, multipart_eof_{}, multipart_overlap_rejected_{};
    std::atomic<bool> truncated_read_failed_{}, truncated_reread_rejected_{}, truncated_reread_yielded_{};
    std::atomic<bool> multipart_rejected_{}, multipart_prestopped_{}, multipart_waiting_{}, buffered_waiting_{};
    std::atomic<unsigned> multipart_reader_parts_{}, buffered_rejected_{}, buffered_prestopped_{};
    void reset() noexcept {
        first_read_ = eof_ = overlap_rejected_ = multipart_eof_ = multipart_overlap_rejected_ = false;
        truncated_read_failed_ = truncated_reread_rejected_ = truncated_reread_yielded_ = false;
        multipart_rejected_ = multipart_prestopped_ = multipart_waiting_ = buffered_waiting_ = false;
        multipart_reader_parts_ = buffered_rejected_ = buffered_prestopped_ = 0;
    }
};

const auto body_lane_observed = std::make_shared<body_lane_observation>();

class body_lane_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.post("/server-lazy-body-read", &body_lane_controller::read);
        r.post("/server-lazy-multipart-read", &body_lane_controller::read_multipart);
        r.post("/server-multipart-reader", &body_lane_controller::read_multipart_reader);
        r.post("/server-multipart-interrupted", &body_lane_controller::read_interrupted_multipart);
        r.post("/server-buffered-interrupted", &body_lane_controller::read_interrupted_buffered);
        r.post("/server-truncated-body-reread", &body_lane_controller::reread_truncated);
        r.post("/server-small-chunk-body", &body_lane_controller::read_small_chunks);
        r.get("/server-small-chunk-next", &body_lane_controller::small_chunk_next);
        r.post("/server-pipelined-echo", &body_lane_controller::pipelined_echo);
        r.post("/server-bounded-chunked-body", &body_lane_controller::pipelined_echo, ruvia::body_limit{16});
        r.post("/server-buffered-body/:operation", &body_lane_controller::consume_buffered);
        r.post("/server-buffered-body-failure/:operation", &body_lane_controller::fail_buffered);
    }

private:
    ruvia::task<ruvia::http_response> read_multipart_reader(ruvia::buffered_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<body_lane_observation>>();
        auto reader = c.body().multipart_stream();
        std::string body;
        while (auto part = co_await reader.read()) {
            obs.multipart_reader_parts_.fetch_add(1);
            body.append(part->body());
        }
        co_return ruvia::response::text(std::move(body));
    }

    ruvia::task<ruvia::http_response> read_interrupted_multipart(ruvia::buffered_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<body_lane_observation>>();
        ruvia::multipart_reader reader(c.body().stream(), {.boundary_ = make_multipart_boundary("cut")});
        obs.multipart_rejected_ = throws_ex<std::invalid_argument>([&] {
            (void)reader.read({.timeout_ = std::chrono::milliseconds(0)});
        });
        ruvia::stop_source stopped;
        stopped.request_stop();
        obs.multipart_prestopped_ = co_await co_throws_errc(reader.read({.stop_token_ = stopped.token()}), std::errc::operation_canceled);
        std::string body;
        for (;;) {
            ruvia::operation_options op;
            if (!obs.multipart_waiting_) {
                op.timeout_ = std::chrono::milliseconds(100);
            }
            try {
                auto part = co_await reader.read(op);
                if (!part) {
                    break;
                }
                body.append(part->body());
            } catch (const std::system_error& e) {
                if (e.code() != std::errc::timed_out || obs.multipart_waiting_) {
                    throw;
                }
                obs.multipart_waiting_ = true;
            }
        }
        co_return ruvia::response::text(std::move(body));
    }

    ruvia::task<ruvia::http_response> read_interrupted_buffered(ruvia::buffered_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<body_lane_observation>>();
        obs.buffered_rejected_ += throws_ex<std::invalid_argument>([&] {
            (void)c.body().read_text({.timeout_ = std::chrono::milliseconds(0)});
        });
        ruvia::stop_source stopped;
        stopped.request_stop();
        obs.buffered_prestopped_ += co_await co_throws_errc(c.body().read_text({.stop_token_ = stopped.token()}), std::errc::operation_canceled);
        obs.buffered_waiting_ = co_await co_throws_errc(c.body().read_text({.timeout_ = std::chrono::milliseconds(100)}), std::errc::timed_out);
        co_return ruvia::response::text(co_await c.body().read_text());
    }

    ruvia::task<ruvia::http_response> read(ruvia::buffered_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<body_lane_observation>>();
        auto& r = c.body().stream();
        (void)r.read();
        auto first = r.read_text();
        auto last = r.read();
        ruvia::task_group reads(c.worker());
        reads.spawn([](ruvia::task<std::optional<std::string_view>> op, body_lane_observation& o) -> ruvia::task<void> {
            const auto ch = co_await std::move(op);
            o.first_read_ = ch && *ch == "body";
        }(std::move(first), obs));
        obs.overlap_rejected_ = co_await co_throws<std::logic_error>(r.read());
        co_await c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
        co_await reads.join();
        obs.eof_ = !(co_await std::move(last));
        co_return ruvia::response::text("read-complete");
    }

    ruvia::task<ruvia::http_response> read_multipart(ruvia::buffered_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<body_lane_observation>>();
        ruvia::multipart_reader reader(c.body().stream(), {.boundary_ = make_multipart_boundary("lazy")});
        auto first = reader.read(), last = reader.read();
        std::string body;
        ruvia::task_group reads(c.worker());
        reads.spawn([](decltype(first) op, std::string& out) -> ruvia::task<void> {
            if (const auto part = co_await std::move(op)) {
                out.append(part->name()).append(":").append(part->body());
            }
        }(std::move(first), body));
        obs.multipart_overlap_rejected_ = co_await co_throws<std::logic_error>(reader.read());
        co_await c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
        co_await reads.join();
        for (auto p = co_await std::move(last); p; p = co_await reader.read()) {
            body.append(p->body());
        }
        obs.multipart_eof_ = true;
        co_return ruvia::response::text(std::move(body));
    }

    ruvia::task<ruvia::http_response> reread_truncated(ruvia::buffered_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<body_lane_observation>>();
        auto& r = c.body().stream();
        obs.truncated_read_failed_ = co_await co_throws<ruvia::http_protocol_error>(r.read());
        try {
            obs.truncated_reread_yielded_ = (co_await r.read()).has_value();
        } catch (const std::logic_error&) {
            obs.truncated_reread_rejected_ = true;
        }
        co_return ruvia::response::text("reread-observed");
    }

    ruvia::task<ruvia::http_response> read_small_chunks(ruvia::buffered_context& c) {
        std::string body;
        while (const auto ch = co_await c.body().stream().read_text()) {
            body.append(*ch);
        }
        co_return ruvia::response::text(body + ";" + std::string(c.body().trailer("X-Sum").value_or("missing")));
    }

    ruvia::task<ruvia::http_response> small_chunk_next(ruvia::buffered_context&) {
        co_return ruvia::response::text("next");
    }

    ruvia::task<ruvia::http_response> pipelined_echo(ruvia::buffered_context& c) {
        co_return ruvia::response::text(co_await c.body().read_text());
    }

    ruvia::task<ruvia::http_response> consume_buffered(ruvia::buffered_context& c) {
        const bool discard = c.request().param("operation") == "discard";
        std::string_view buffered;
        ruvia::task_group consumers(c.worker());
        consumers.spawn([](ruvia::buffered_context& ctx, bool disc, std::string_view& out) -> ruvia::task<void> {
            if (disc) {
                co_await ctx.body().discard();
            } else {
                out = co_await ctx.body().read_text();
            }
        }(c, discard, buffered));
        const bool ov1 = co_await co_throws<std::logic_error>(c.body().read_text());
        const bool ov2 = co_await co_throws<std::logic_error>(c.body().discard());
        co_await c.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints));
        co_await consumers.join();
        co_await c.body().discard();
        if (discard) {
            const bool reread_rej = co_await co_throws<std::logic_error>(c.body().read_text());
            co_return ruvia::response::text(ov1 && ov2 && reread_rej ? "discarded" : "invalid-discard");
        }
        const auto retained = co_await c.body().read_text();
        co_return ruvia::response::text(ov1 && ov2 && retained == buffered ? retained : std::string_view("invalid-read"));
    }

    ruvia::task<ruvia::http_response> fail_buffered(ruvia::buffered_context& c) {
        const bool disc = c.request().param("operation") == "discard";
        const bool failed = disc ? co_await co_throws<ruvia::http_protocol_error>(c.body().discard()) : co_await co_throws<ruvia::http_protocol_error>(c.body().read_text());
        const bool r1 = co_await co_throws<std::logic_error>(c.body().read_text());
        const bool r2 = co_await co_throws<std::logic_error>(c.body().discard());
        co_return ruvia::response::text(failed && r1 && r2 ? "failed" : "invalid-failure");
    }
};

[[maybe_unused]] const bool body_lane_registered = [] {
    ruvia::app().use_worker_state<std::shared_ptr<body_lane_observation>>([] {
        return body_lane_observed;
    }).controller<body_lane_controller>();
    return true;
}();

void exercise_lazy_body_reads(std::string_view target, std::string_view body, std::string_view expected) {
    const auto resp = exchange_raw_request("POST " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n", body, "HTTP/1.1 103 ");
    EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 ") && resp.ends_with(expected));
}

std::string exchange_split_wait(std::string_view head_and_first, std::string_view rest, const std::atomic<bool>& waiting_flag) {
    decltype(auto) io = new_test_io_context();
    http_server_fixture server;
    std::string resp;
    {
        asio::ip::tcp::socket client(io);
        client.connect(server.endpoint());
        asio::write(client, asio::buffer(head_and_first));
        wait_until([&waiting_flag] {
            return waiting_flag.load();
        }, std::chrono::seconds(5));
        asio::write(client, asio::buffer(rest));
        resp = read_to_end(client);
    }
    server.finish();
    return resp;
}

TEST(Ruvia, web_request_decode_gzip_stack_stop_eof_and_expired_scope) {
    for (const std::size_t sz : {std::size_t{0}, std::size_t{2048}, std::size_t{96 * 1024}}) {
        const std::string plain(sz, 'x');
        (void)with_context(ruvia::test_request::post("/").set_header("Content-Encoding", "gzip").body(sz == 0 ? std::string{} : gzip_compress(plain)), [&](ruvia::context& c) -> ruvia::task<void> {
            EXPECT_EQ(co_await c.body().read_text(), plain);
        });
    }
    {
        const std::string plain(8192, 'm');
        const auto gz = ruvia::encode_http_content(ruvia::http_content_coding::gzip, plain, {.max_encoded_bytes_ = plain.size()});
        ASSERT_TRUE(gz.has_value());
        const auto enc = ruvia::encode_http_content(ruvia::http_content_coding::deflate, *gz, {.max_encoded_bytes_ = plain.size()});
        ASSERT_TRUE(enc.has_value());
        (void)with_context(ruvia::test_request::post("/").set_header("Content-Encoding", "gzip, deflate").body(*enc), [&](ruvia::context& c) -> ruvia::task<void> {
            EXPECT_EQ(co_await c.body().read_text(), plain);
        });
    }

    // Pre-stopped read preserves pending decoder output and never reports EOF.
    {
        const std::string plain(96 * 1024, 'x');
        const auto resp = with_context(ruvia::test_request::post("/").set_header("Content-Encoding", "gzip").body(gzip_compress(plain)), [](ruvia::context& c) -> ruvia::task<void> {
            auto& r = c.body().stream();
            const auto first = co_await r.read_text();
            EXPECT_TRUE(first.has_value());
            if (!first) {
                co_return;
            }
            std::string body(*first);
            ruvia::stop_source stopped;
            stopped.request_stop();
            EXPECT_TRUE(co_await co_throws_errc(r.read_text({.stop_token_ = stopped.token()}), std::errc::operation_canceled));
            body.append(co_await c.body().read_text());
            EXPECT_TRUE(co_await co_throws_errc(r.read({.stop_token_ = stopped.token()}), std::errc::operation_canceled));
            EXPECT_FALSE((co_await r.read()).has_value());
            c.response().set(ruvia::response::text(std::move(body)));
        });
        EXPECT_TRUE(resp.status() == ruvia::http_status::ok && resp.body() == plain);
    }

    // Buffering after decoded EOF returns empty remainder immediately; expired scope rejects cold op.
    const auto eof_resp = with_context(ruvia::test_request::post("/").set_header("Content-Encoding", "gzip").body(gzip_compress("already consumed")), [](ruvia::context& c) -> ruvia::task<void> {
        std::string consumed;
        while (const auto ch = co_await c.body().stream().read_text()) {
            consumed.append(*ch);
        }
        const auto rem = co_await c.body().read_text({.timeout_ = std::chrono::seconds(1)});
        c.response().set(ruvia::response::text(consumed + "|" + std::string(rem) + "|" + co_await c.body().read_string()));
    });
    EXPECT_TRUE(eof_resp.status() == ruvia::http_status::ok && eof_resp.body() == "already consumed||");

    std::unique_ptr<ruvia::task<std::string_view>> op;
    (void)with_context(ruvia::test_request::post("/").body("body"), [&](ruvia::context& c) -> ruvia::task<void> {
        op = std::make_unique<ruvia::task<std::string_view>>(c.body().read_text());
        co_return;
    });
    bool rejected = false;
    run_on_loop([&op, &rejected](ruvia::worker_ref) {
        return [](ruvia::task<std::string_view>& t, bool& rej) -> ruvia::task<void> {
            rej = co_await co_throws<std::logic_error>(std::move(t));
        }(*op, rejected);
    });
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, multipart_expired_read_preserves_buffered_part_and_eof) {
    constexpr std::string_view body = "--cut\r\nContent-Disposition: form-data; name=a\r\n\r\none\r\n--cut\r\nContent-Disposition: form-data; name=b\r\n\r\ntwo\r\n--cut--\r\n";
    const auto response = with_context(ruvia::test_request::post("/").body(std::string(body)), [](ruvia::context& c) -> ruvia::task<void> {
        ruvia::multipart_reader reader(c.body().stream(), {.boundary_ = make_multipart_boundary("cut")});
        const ruvia::operation_options expired{.timeout_ = ruvia::operation_timeout(ruvia::operation_timeout::clock_type::time_point{})};
        const auto first = co_await reader.read();
        EXPECT_TRUE(first && first->body() == "one");
        EXPECT_TRUE(co_await co_throws_errc(reader.read(expired), std::errc::timed_out));
        const auto second = co_await reader.read();
        EXPECT_TRUE(second && second->body() == "two");
        EXPECT_FALSE(co_await reader.read());
        EXPECT_TRUE(co_await co_throws_errc(reader.read(expired), std::errc::timed_out));
        EXPECT_FALSE(co_await reader.read());
        c.response().set(ruvia::response::text("done"));
    });
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
}

TEST(Ruvia, request_body_lazy_lanes_interruptions_truncation_and_buffered_exclusion) {
    body_lane_observed->reset();
    exercise_lazy_body_reads("/server-lazy-body-read", "body", "read-complete");
    EXPECT_TRUE(body_lane_observed->first_read_ && body_lane_observed->eof_ && body_lane_observed->overlap_rejected_);

    exercise_lazy_body_reads("/server-lazy-multipart-read", "--lazy\r\nContent-Disposition: form-data; name=field\r\n\r\nvalue\r\n--lazy--\r\n", "field:value");
    EXPECT_TRUE(body_lane_observed->multipart_eof_ && body_lane_observed->multipart_overlap_rejected_);
    exercise_lazy_body_reads("/server-buffered-body/read", "retained-body", "retained-body");
    exercise_lazy_body_reads("/server-buffered-body/discard", "discarded-body", "discarded");

    constexpr std::string_view mp1 = "--cut\r\nContent-Disposition: form-data; name=field\r\n\r\nval", mp2 = "ue\r\n--cut--\r\n";
    const auto mp_resp = exchange_split_wait("POST /server-multipart-interrupted HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: " + std::to_string(mp1.size() + mp2.size()) + "\r\n\r\n" + std::string(mp1), mp2, body_lane_observed->multipart_waiting_);
    EXPECT_TRUE(body_lane_observed->multipart_rejected_ && body_lane_observed->multipart_prestopped_ && body_lane_observed->multipart_waiting_ && mp_resp.starts_with("HTTP/1.1 200 ") && mp_resp.ends_with("\r\n\r\nvalue"));

    for (const bool chunked : {false, true}) {
        body_lane_observed->reset();
        const std::string p1 = chunked ? "POST /server-buffered-interrupted HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n" : "POST /server-buffered-interrupted HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: 10\r\n\r\nhello";
        const auto resp = exchange_split_wait(p1, chunked ? "5\r\nworld\r\n0\r\n\r\n" : "world", body_lane_observed->buffered_waiting_);
        EXPECT_TRUE(body_lane_observed->buffered_rejected_.load() == 1U && body_lane_observed->buffered_prestopped_.load() == 1U && resp.starts_with("HTTP/1.1 200 ") && resp.ends_with("\r\n\r\nhelloworld"));
    }

    body_lane_observed->reset();
    const auto trunc = exchange_raw_request("POST /server-truncated-body-reread HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\n", {}, {}, true);
    EXPECT_TRUE(body_lane_observed->truncated_read_failed_ && body_lane_observed->truncated_reread_rejected_ && !body_lane_observed->truncated_reread_yielded_ && trunc.starts_with("HTTP/1.1 200 ") && trunc.find("\r\nConnection: close\r\n") != std::string::npos && trunc.ends_with("reread-observed"));

    for (const std::string_view op : {"read", "discard"}) {
        const auto fail_r = exchange_raw_request("POST /server-buffered-body-failure/" + std::string(op) + " HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\n", {}, {}, true);
        EXPECT_TRUE(fail_r.starts_with("HTTP/1.1 200 ") && fail_r.ends_with("\r\n\r\nfailed"));
    }
}

TEST(Ruvia, request_body_chunked_limits_pipelining_and_framed_content_decoding) {
    // 1. Small 1-byte chunks + trailer + pipelined next (reduced under ASan where non-TCO symmetric transfer grows stack).
#if defined(__SANITIZE_ADDRESS__)
    constexpr std::size_t small_chunk_count = 128;
#else
    constexpr std::size_t small_chunk_count = 3000;
#endif
    std::string exp, body;
    for (std::size_t i = 0; i < small_chunk_count; ++i) {
        const auto ch = static_cast<char>('a' + i % 26);
        exp.push_back(ch);
        body.append("1\r\n").push_back(ch);
        body.append("\r\n");
    }
    body.append("0\r\nX-Sum: ok\r\n\r\nGET /server-small-chunk-next HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    const auto small_ch = exchange_raw_request("POST /server-small-chunk-body HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nExpect: 100-continue\r\n\r\n", body, "HTTP/1.1 100 ");
    const auto first_end = small_ch.find(exp + ";ok");
    EXPECT_TRUE(small_ch.starts_with("HTTP/1.1 200 ") && first_end != std::string::npos && small_ch.find("HTTP/1.1 200 ", first_end) != std::string::npos && small_ch.ends_with("next"));

    // 2. Cumulative chunked route body limit (16B).
    constexpr std::string_view lim_head = "POST /server-bounded-chunked-body HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n";
    const auto at_lim = exchange_raw_request(lim_head, "8\r\n01234567\r\n8\r\n89abcdef\r\n0\r\n\r\n", "HTTP/1.1 100 ");
    const auto over_lim = exchange_raw_request(lim_head, "8\r\n01234567\r\n9\r\n", "HTTP/1.1 100 ");
    EXPECT_TRUE(at_lim.starts_with("HTTP/1.1 200 ") && at_lim.ends_with("\r\n\r\n0123456789abcdef") && over_lim.starts_with("HTTP/1.1 413 ") && over_lim.find("request_body_too_large") != std::string::npos);

    // 3. Known-length pipelining (streamed after 100-continue, burst, and 200KiB buffered).
    const auto kl_stream = exchange_raw_request("POST /server-small-chunk-body HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\nExpect: 100-continue\r\n\r\nprefix", "tailGET /server-small-chunk-next HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", "HTTP/1.1 100 ");
    const auto [kl_h, kl_b] = split_head(kl_stream);
    EXPECT_TRUE(kl_h.starts_with("HTTP/1.1 200 ") && kl_b.starts_with("prefixtail;missingHTTP/1.1 200 ") && kl_b.ends_with("\r\n\r\nnext"));

    const auto burst = exchange_raw_request("GET /server-small-chunk-next HTTP/1.1\r\nHost: localhost\r\n\r\nPOST /server-pipelined-echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 6\r\n\r\nfirst!POST /server-pipelined-echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 7\r\n\r\nsecond!GET /server-small-chunk-next HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", {});
    std::size_t pos = 0;
    for (const std::string_view b : {"next", "first!", "second!", "next"}) {
        pos = burst.find("HTTP/1.1 200 ", pos);
        ASSERT_NE(pos, std::string::npos);
        pos = burst.find("\r\n\r\n", pos);
        ASSERT_NE(pos, std::string::npos);
        EXPECT_EQ(std::string_view(burst).substr(pos += 4, b.size()), b);
    }
    EXPECT_EQ(pos + 4, burst.size());

    std::string big(200 * 1024 + 7, '\0');
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<char>('a' + i % 23);
    }
    const auto big_r = exchange_raw_request("POST /server-pipelined-echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(big.size()) + "\r\nExpect: 100-continue\r\n\r\n", big + "GET /server-small-chunk-next HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", "HTTP/1.1 100 ");
    const auto [b_h, b_b] = split_head(big_r);
    EXPECT_TRUE(b_h.starts_with("HTTP/1.1 200 ") && b_b.starts_with(big) && b_b.substr(big.size()).starts_with("HTTP/1.1 200 ") && b_b.ends_with("next"));

    // 4. Streamed content decoding framing & multipart content-coding refusal.
    const auto ex_coded = [](std::string_view codings, std::initializer_list<std::string_view> chunks, bool framed_end = true) {
        std::string b;
        for (const auto ch : chunks) {
            ruvia::append_http1_chunk(b, ch);
        }
        if (framed_end) {
            b.append("0\r\nX-Sum: ok\r\n\r\n");
        }
        return exchange_raw_request("POST /server-small-chunk-body HTTP/1.1\r\nHost: localhost\r\nContent-Encoding: " + std::string(codings) + "\r\nTransfer-Encoding: chunked\r\nTrailer: X-Sum\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n", b, "HTTP/1.1 100 ", !framed_end);
    };
    const auto deflated = zlib_deflate_compress("payload"), member = gzip_compress(deflated), members = zlib_deflate_compress(gzip_compress("pay") + gzip_compress("load"));
    EXPECT_TRUE(ex_coded("deflate", {deflated}).ends_with("\r\n\r\npayload;ok") && ex_coded("gzip, deflate", {members}).ends_with("\r\n\r\npayload;ok") && ex_coded("deflate, gzip", {}).ends_with("\r\n\r\n;ok"));
    const auto inc = ex_coded("deflate", {deflated}, false);
    EXPECT_TRUE(inc.starts_with("HTTP/1.1 400 ") && inc.find("incomplete_request_body") != std::string::npos);
    for (const auto& r : {ex_coded("deflate", {deflated, "!"}), ex_coded("deflate, gzip", {member, gzip_compress("!")}), ex_coded("deflate, gzip", {std::string_view(member).substr(0, member.size() - 1)}), ex_coded("deflate, gzip", {gzip_compress("")})}) {
        EXPECT_TRUE(r.starts_with("HTTP/1.1 400 ") && r.find("invalid_content_coding") != std::string::npos) << r;
    }

    constexpr std::string_view mp_body = "--lazy\r\nContent-Disposition: form-data (part roles; field); name (attribute) = field\r\n\r\nvalue\r\n--lazy--\r\n";
    const auto ex_mp = [](std::string_view field, std::string_view payload) {
        return exchange_raw_request("POST /server-multipart-reader HTTP/1.1\r\nHost: localhost\r\nContent-Type: multipart/form-data; boundary=lazy\r\n" + std::string(field) + "Content-Length: " + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n", payload);
    };
    body_lane_observed->multipart_reader_parts_ = 0;
    const auto id_mp = ex_mp("Content-Encoding: identity\r\n", mp_body);
    EXPECT_TRUE(id_mp.starts_with("HTTP/1.1 200 ") && id_mp.ends_with("\r\n\r\nvalue") && body_lane_observed->multipart_reader_parts_.load() == 1U);
    for (const auto& [hdr, pay] : {std::pair<std::string_view, std::string>{"Content-Encoding: gzip\r\n", gzip_compress(std::string(mp_body))}, std::pair<std::string_view, std::string>{"Content-Encoding: x-unknown\r\n", std::string(mp_body)}}) {
        const auto r = ex_mp(hdr, pay);
        EXPECT_TRUE(r.starts_with("HTTP/1.1 415 ") && r.find("\r\nAccept-Encoding: identity\r\n") != std::string::npos);
    }
    EXPECT_TRUE(ex_mp("Content-Encoding: gzip;level=9\r\n", mp_body).starts_with("HTTP/1.1 400 ") && body_lane_observed->multipart_reader_parts_.load() == 1U);
}

}  // namespace request_body_limits_test

TEST(Ruvia, request_stream_services_run_blocking_binds_request_operation_scope) {
    ruvia::blocking_pool blocking({.thread_count_ = 1, .queue_capacity_ = 4});
    ruvia::worker_pool loops({.worker_count_ = 1, .queue_capacity_ = 16, .blocking_pool_ = &blocking});
    loops.start();
    const auto loop = loops.worker(0);
    const auto run = [&](auto t) {
        return loop.submit(std::move(t)).take_value().take_value();
    };
    asio::io_context io;
    ruvia::test::tcp_port_reservation port(io);
    std::unique_ptr<ruvia::task<ruvia::blocking_result<int>>> escaped;
    int ran_val = 0;
    std::unique_ptr<ruvia::http_server> srv;
    run([](ruvia::worker_ref l, std::unique_ptr<ruvia::http_server>& s, std::uint16_t p, int* rv, std::unique_ptr<ruvia::task<ruvia::blocking_result<int>>>* out) -> ruvia::task<void> {
        s = std::make_unique<ruvia::http_server>(l, ruvia::http_server_callbacks{.request_stream_ = [rv, out](ruvia::request_stream& st) -> ruvia::task<void> {
            const auto executed = co_await st.run_blocking([] {
                return 7;
            });
            *rv = executed.value();
            *out = std::make_unique<ruvia::task<ruvia::blocking_result<int>>>(st.run_blocking([] {
                return 9;
            }));
            if (auto w = co_await st.response().stream_text().commit()) {
                co_await w->write("ok");
                co_await std::move(*w).finish();
            }
        }});
        s->append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = p, .dispatch_ = ruvia::http_dispatch::request_stream}});
        co_await s->start();
    }(loop, srv, port.endpoint().port(), &ran_val, &escaped));
    const auto reply = read_until_close(port.endpoint(), "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    ASSERT_TRUE(reply && reply->starts_with("HTTP/1.1 200") && ran_val == 7 && escaped != nullptr);
    EXPECT_TRUE(run(co_throws<std::logic_error>(std::move(*escaped))));
    run([](std::unique_ptr<ruvia::http_server>& s, std::unique_ptr<ruvia::task<ruvia::blocking_result<int>>>& op) -> ruvia::task<void> {
        co_await s->shutdown();
        op.reset();
        s.reset();
    }(srv, escaped));
    loops.request_stop();
    loops.join();
}
