#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/blocking_pool_options.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/router.h"
#include "worker_task_fixture.h"

namespace file_response_failure_test {

using namespace std::chrono_literals;
constexpr auto write_timeout = 300ms;
constexpr std::size_t slice_size = 143179;
constexpr std::size_t slice_offset = 83;
constexpr std::size_t slice_length = slice_size - slice_offset - 37;

const std::filesystem::path& failure_dir() {
    static const ruvia::test::scoped_temp_directory dir("ruvia-file-response-failure");
    return dir.path();
}

void write_file(const std::filesystem::path& p, std::string_view bytes) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::atomic<bool> pool_held{false}, release_pool{false};
std::atomic<std::size_t> reported_failures{0}, reported_timeouts{0}, reported_missing_pools{0};
std::unique_ptr<ruvia::static_root_snapshot> static_files;

class file_failure_routes final {
    RUVIA_ROUTES_BEGIN(file_failure_routes)
    RUVIA_GET("/file-failure/hold-pool", hold_pool);
    RUVIA_GET("/file-failure/file", file);
    RUVIA_GET("/file-failure/static", static_file);
    RUVIA_GET("/file-failure/changed", changed);
    RUVIA_GET("/file-failure/slice", slice);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> hold_pool(ruvia::buffered_context& c) {
        auto held = co_await c.run_blocking([] {
            pool_held.store(true);
            for (int w = 0; w < 10000 && !release_pool.load(); ++w) {
                std::this_thread::sleep_for(1ms);
            }
            return 0;
        });
        (void)std::move(held).take_value();
        co_return c.text("released");
    }
    ruvia::task<ruvia::http_response> file(ruvia::buffered_context& c) {
        const auto p = failure_dir() / "body.bin";
        co_return co_await c.file({.path_ = p});
    }
    ruvia::task<ruvia::http_response> static_file(ruvia::buffered_context& c) {
        co_return co_await c.static_file(*static_files, {.relative_path_ = "asset.txt"});
    }
    ruvia::http_response slice(ruvia::buffered_context&) {
        ruvia::http_response response;
        response.file_body((failure_dir() / "slice.bin").native(), {.size_ = slice_size, .offset_ = slice_offset, .length_ = slice_length}, ruvia::http_response_file_identity::unchecked());
        return response;
    }
    ruvia::task<ruvia::http_response> changed(ruvia::buffered_context& c) {
        const auto p = failure_dir() / "changed.bin";
        write_file(p, std::string(4096, 'c'));
        auto resp = co_await c.file({.path_ = p});
        write_file(p, "x");
        co_return resp;
    }
};

void record_failure(const ruvia::connection_failure_record& rec) noexcept {
    reported_failures.fetch_add(1);
    try {
        std::rethrow_exception(rec.exception());
    } catch (const std::system_error& e) {
        if (e.code() == std::errc::timed_out) {
            reported_timeouts.fetch_add(1);
        } else if (e.code() == std::errc::operation_not_supported) {
            reported_missing_pools.fetch_add(1);
        }
    } catch (...) {
    }
}

std::optional<std::string> get_to_close(const asio::ip::tcp::endpoint& ep, std::string_view target) {
    asio::io_context io;
    asio::ip::tcp::socket s(io);
    s.connect(ep);
    asio::write(s, asio::buffer("GET " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
    std::string out;
    bool closed = false;
    asio::async_read(s, asio::dynamic_buffer(out), [&closed](const std::error_code&, std::size_t) {
        closed = true;
    });
    io.run_for(5s);
    return closed ? std::optional{std::move(out)} : std::nullopt;
}

TEST(Ruvia, file_failures_before_the_head_get_an_error_response_and_stalled_opens_time_out) {
    std::filesystem::create_directories(failure_dir() / "static");
    write_file(failure_dir() / "body.bin", std::string(4096, 'b'));
    write_file(failure_dir() / "static" / "asset.txt", std::string(4096, 's'));
    static_files = std::make_unique<ruvia::static_root_snapshot>(failure_dir() / "static", ruvia::static_root_options{.resident_max_bytes_ = std::nullopt});

    // 1. Pooled server: post-framing truncation -> 500 unreported; held pool -> 503 + timeout fault; freed pool -> 200.
    {
        ruvia::test::standalone_server_runner srv(
            [](ruvia::router& r) {
            r.controllers<file_failure_routes>();
        },
            {.server_ = {.connection_scan_interval_ = 5ms, .write_timeout_ = write_timeout}, .workers_ = {.loop_count_ = 1, .blocking_pool_ = ruvia::blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 4}}, .callbacks_ = {.connection_failure_ = &record_failure}});
        const auto ep = srv.endpoint();

        const auto ch = get_to_close(ep, "/file-failure/changed");
        EXPECT_TRUE(ch && ch->starts_with("HTTP/1.1 500 ") && ch->find(std::string(64, 'c')) == std::string::npos && reported_failures.load() == 0U);

        // A path-only slice has no framing handle. A premature EOF after a
        // positive short read must not release a partial first chunk. A later
        // unaligned multi-chunk read must advance by the actual byte counts.
        const auto path = failure_dir() / "slice.bin";
        write_file(path, std::string(slice_offset + 37, 'p'));
        const auto short_read = get_to_close(ep, "/file-failure/slice");
        EXPECT_TRUE(short_read && short_read->starts_with("HTTP/1.1 500 ") && short_read->find("file_read_failed") != std::string::npos && short_read->find(std::string(37, 'p')) == std::string::npos && reported_failures.load() == 0U);
        std::string payload(slice_size, '\0');
        for (std::size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>(i % 127);
        }
        write_file(path, payload);
        const auto slice = get_to_close(ep, "/file-failure/slice");
        ASSERT_TRUE(slice && slice->starts_with("HTTP/1.1 200 "));
        const auto split = slice->find("\r\n\r\n");
        ASSERT_NE(split, std::string::npos);
        EXPECT_TRUE(std::string_view(*slice).substr(split + 4) == std::string_view(payload).substr(slice_offset, slice_length));

        asio::io_context holder_io;
        asio::ip::tcp::socket holder(holder_io);
        holder.connect(ep);
        asio::write(holder, asio::buffer(std::string_view("GET /file-failure/hold-pool HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
        ruvia::test::wait_until([] {
            return pool_held.load();
        }, 5s);
        for (const auto* target : {"/file-failure/file", "/file-failure/static"}) {
            const auto t0 = reported_timeouts.load();
            const auto w = get_to_close(ep, target);
            EXPECT_TRUE(w && w->starts_with("HTTP/1.1 503 ") && w->find("file_read_unavailable") != std::string::npos);
            ruvia::test::wait_until([t0] {
                return reported_timeouts.load() > t0;
            }, 5s);
        }
        release_pool.store(true);
        EXPECT_TRUE(ruvia::test::read_to_end(holder).starts_with("HTTP/1.1 200 "));

        const auto f_ok = get_to_close(ep, "/file-failure/file"), s_ok = get_to_close(ep, "/file-failure/static");
        EXPECT_TRUE(f_ok && f_ok->starts_with("HTTP/1.1 200 ") && f_ok->ends_with(std::string(4096, 'b')));
        EXPECT_TRUE(s_ok && s_ok->starts_with("HTTP/1.1 200 ") && s_ok->ends_with(std::string(4096, 's')));
        srv.finish();
        srv.shutdown();
    }

    // 2. Pool-less server: both context::file and static_file answer 503 and report missing pool.
    {
        ruvia::test::standalone_server_runner srv(
            [](ruvia::router& r) {
            r.controllers<file_failure_routes>();
        },
            {.server_ = {.connection_scan_interval_ = 5ms, .write_timeout_ = write_timeout}, .workers_ = {.loop_count_ = 1, .blocking_pool_ = nullptr}, .callbacks_ = {.connection_failure_ = &record_failure}});
        for (const auto* target : {"/file-failure/file", "/file-failure/static"}) {
            const auto m0 = reported_missing_pools.load();
            const auto w = get_to_close(srv.endpoint(), target);
            EXPECT_TRUE(w && w->starts_with("HTTP/1.1 503 ") && w->find("file_read_unavailable") != std::string::npos);
            ruvia::test::wait_until([m0] {
                return reported_missing_pools.load() > m0;
            }, 5s);
        }
        srv.shutdown();
    }
    static_files.reset();
}

}  // namespace file_response_failure_test
