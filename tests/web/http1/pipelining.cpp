#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/context.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "worker_task_fixture.h"

namespace http1_pipelining_test {
using namespace std::chrono_literals;
namespace fs = std::filesystem;

const fs::path& pipelined_file() {
    static const ruvia::test::scoped_temp_directory dir("ruvia_http1_pipelining");
    static const fs::path p = dir.path() / "file.txt";
    return p;
}

class pipelining_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/pipelining/item/:id", &pipelining_routes::item);
        r.get("/pipelining/large", &pipelining_routes::large);
        r.get("/pipelining/hint", &pipelining_routes::hint);
        r.get("/pipelining/too-many", &pipelining_routes::too_many);
        r.get("/pipelining/file", &pipelining_routes::file);
        r.post("/pipelining/echo", &pipelining_routes::echo);
        r.get("/pipelining/stream", &pipelining_routes::stream);
    }

private:
    ruvia::task<ruvia::http_response> item(ruvia::buffered_context& c) {
        co_return ruvia::response::text("item-" + std::string(c.request().param("id").value_or("")));
    }
    ruvia::task<ruvia::http_response> large(ruvia::buffered_context&) {
        co_return ruvia::response::text(std::string(64 * 1024, 'L') + "large-end");
    }
    ruvia::task<ruvia::http_response> hint(ruvia::buffered_context& c) {
        const std::string val(2000, 'h');
        const ruvia::http_header_view h[] = {{"X-Hint", val}};
        const bool big = c.request().query("long").has_value();
        co_await c.transport().inform(big ? ruvia::http_interim_response_head(ruvia::http_status::early_hints, h) : ruvia::http_interim_response_head(ruvia::http_status::early_hints));
        co_return ruvia::response::text(big ? "long-hinted" : "hinted");
    }
    ruvia::task<ruvia::http_response> too_many(ruvia::buffered_context&) {
        auto r = ruvia::response::text("unsendable");
        const std::string val(1024, 'v');
        for (int i = 0; i < 70; ++i) {
            r.header("X-Field-" + std::to_string(i), val);
        }
        co_return r;
    }
    ruvia::task<ruvia::http_response> file(ruvia::buffered_context& c) {
        co_return co_await c.response().file({.path_ = pipelined_file()});
    }
    ruvia::task<ruvia::http_response> echo(ruvia::buffered_context& c) {
        const auto a = co_await c.body().read_text(), b = co_await c.body().read_text();
        co_return ruvia::response::text(a == b ? "echo-" + std::string(b) : std::string("mismatch"));
    }
    ruvia::task<void> stream(ruvia::stream_context& c) {
        const std::string body = c.request().query("echo") ? "stream-echo-" + std::string(co_await c.body().read_text()) : std::string("streamed-chunk");
        if (auto writer = co_await c.response().stream().commit()) {
            co_await writer->write(body);
        }
    }
};

[[maybe_unused]] const bool pipelining_routes_reg = [] {
    ruvia::app().controller<pipelining_routes>();
    return true;
}();

std::string get(std::string_view target, std::string_view extra = {}) {
    return "GET " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\n" + std::string(extra) + "\r\n";
}

bool in_order(std::string_view out, std::initializer_list<std::string_view> markers) {
    std::size_t pos = 0;
    for (const auto m : markers) {
        const auto f = out.find(m, pos);
        if (f == std::string_view::npos) {
            return false;
        }
        pos = f + m.size();
    }
    return true;
}

std::size_t count_str(std::string_view out, std::string_view m) {
    std::size_t n = 0;
    for (auto p = out.find(m); p != std::string_view::npos; p = out.find(m, p + m.size())) {
        ++n;
    }
    return n;
}

TEST(Ruvia, http1_pipelining_order_burst_interim_error_partial_head_and_isolation) {
    std::ofstream(pipelined_file(), std::ios::binary | std::ios::trunc) << "file-body";
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    const auto ep = server.endpoint();

    // 1. Mixed response kinds in strict order.
    {
        const auto reqs = get("/pipelining/item/1") + "HEAD /pipelining/item/2 HTTP/1.1\r\nHost: localhost\r\n\r\n" + get("/pipelining/large") + get("/pipelining/stream") + "POST /pipelining/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody" + get("/pipelining/hint?long=1") + get("/pipelining/file") + get("/pipelining/missing") + "GET /pipelining/stream?echo=1 HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nbody" + get("/pipelining/item/end", "Connection: close\r\n");
        const auto r = ruvia::test::exchange(io, ep, reqs);
        EXPECT_TRUE(in_order(r, {"item-1", "HTTP/1.1 200 ", "large-end", "streamed-chunk", "echo-body", "HTTP/1.1 103 ", "X-Hint: " + std::string(2000, 'h') + "\r\n", "long-hinted", "file-body", "HTTP/1.1 404 ", "stream-echo-body", "item-end"}) && r.find("item-2") == std::string::npos && count_str(r, "HTTP/1.1 ") == 11U && r.ends_with("item-end"));
    }
    // 2. Pipelined burst (64 requests).
    {
        constexpr std::size_t n = 64;
        std::string reqs;
        for (std::size_t i = 0; i < n; ++i) {
            reqs += get("/pipelining/item/" + std::to_string(i), i + 1 == n ? std::string_view("Connection: close\r\n") : std::string_view{});
        }
        const auto r = ruvia::test::exchange(io, ep, reqs);
        EXPECT_EQ(count_str(r, "HTTP/1.1 200 "), n);
        std::size_t pos = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const auto b = "item-" + std::to_string(i);
            const auto he = r.find("\r\n\r\n", pos);
            ASSERT_TRUE(he != std::string::npos && std::string_view(r).substr(he + 4, b.size()) == b);
            pos = he + 4 + b.size();
        }
        EXPECT_EQ(pos, r.size());
    }
    // A rejected HEAD still ends at the header terminator after the prior GET.
    {
        const auto r = ruvia::test::exchange(io, ep, get("/pipelining/item/before") + "HEAD /pipelining/item/invalid HTTP/1.1\r\n\r\n");
        const auto error = r.find("HTTP/1.1 400 ");
        ASSERT_NE(error, std::string::npos);
        EXPECT_LT(r.find("item-before"), error);
        EXPECT_EQ(r.find("\r\n\r\n", error), r.size() - 4);
    }
    // 3. Unserializable 500 flushes prior response and aborts subsequent pipelined request cleanly.
    {
        const auto f0 = ruvia::app().stats().connection_failures_;
        const auto r = ruvia::test::exchange(io, ep, get("/pipelining/item/before") + get("/pipelining/too-many") + get("/pipelining/item/after"));
        EXPECT_TRUE(in_order(r, {"HTTP/1.1 200 ", "item-before", "HTTP/1.1 500 "}) && count_str(r, "HTTP/1.1 ") == 2U && r.find("item-after") == std::string::npos);
        server.finish();
        EXPECT_EQ(ruvia::app().stats().connection_failures_, f0);
    }
    // 4. Partial trailing head flushes prior responses immediately; stalled reader does not block sibling.
    {
        asio::ip::tcp::socket s(io);
        s.connect(ep);
        asio::write(s, asio::buffer(get("/pipelining/item/first") + get("/pipelining/item/second") + "GET /pipelining/item/third"));
        std::string out;
        asio::read_until(s, asio::dynamic_buffer(out), "item-second");
        EXPECT_TRUE(in_order(out, {"item-first", "item-second"}) && out.find("item-third") == std::string::npos);
        asio::write(s, asio::buffer(std::string_view(" HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
        asio::error_code ec;
        out += ruvia::test::read_to_end(s, ec);
        EXPECT_TRUE(out.ends_with("item-third"));
    }
    {
        asio::ip::tcp::socket stalled(io);
        stalled.connect(ep);
        stalled.set_option(asio::socket_base::receive_buffer_size(4096));
        std::string burst;
        for (int i = 0; i < 32; ++i) {
            burst += get("/pipelining/large");
        }
        asio::write(stalled, asio::buffer(burst));
        EXPECT_TRUE(ruvia::test::exchange(io, ep, get("/pipelining/item/live", "Connection: close\r\n")).ends_with("item-live"));
    }
    server.finish();
}

}  // namespace http1_pipelining_test
