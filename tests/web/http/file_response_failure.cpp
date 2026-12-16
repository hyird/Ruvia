#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_server.h"
#include "worker_task_fixture.h"
// A file body that fails before its head is sent is answered with an error
// response, and only real faults reach the connection failure channel. The
// open a file response waits on, and every read after it, is bounded by
// write_timeout_: a pool that cannot run it (here: its single thread held by
// another request) does not pin the request. Without a blocking pool a file
// response -- context::file or a standalone static_root_snapshot -- is a reported 503:
// nothing opens the file on the worker. This executable owns its application
// because the write timeout, the blocking pool and the failure hook are
// application-wide.

namespace file_response_failure_test {

using namespace std::chrono_literals;

constexpr auto write_timeout = 300ms;

[[nodiscard]] const std::filesystem::path& failure_dir() {
    static const ruvia::test::scoped_temp_directory directory("ruvia-file-response-failure");
    return directory.path();
}

void write_file(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::atomic<bool> pool_held{false};
std::atomic<bool> release_pool{false};
std::atomic<std::size_t> reported_failures{0};
std::atomic<std::size_t> reported_timeouts{0};
std::atomic<std::size_t> reported_missing_pools{0};
std::unique_ptr<ruvia::static_root_snapshot> static_files;

class file_failure_routes final {
    RUVIA_ROUTES_BEGIN(file_failure_routes)
    RUVIA_GET("/file-failure/hold-pool", hold_pool);
    RUVIA_GET("/file-failure/file", file);
    RUVIA_GET("/file-failure/static", static_file);
    RUVIA_GET("/file-failure/changed", changed);
    RUVIA_ROUTES_END

    // Occupies the pool's only thread until the test releases it (bounded).
    ruvia::task<ruvia::http_response> hold_pool(ruvia::context& c) {
        auto held = co_await c.run_blocking([] {
            pool_held.store(true);
            for (int wait = 0; wait < 10000 && !release_pool.load(); ++wait) {
                std::this_thread::sleep_for(1ms);
            }
            return 0;
        });
        static_cast<void>(std::move(held).take_value());
        co_return c.text("released");
    }

    ruvia::task<ruvia::http_response> file(ruvia::context& c) {
        const auto path = failure_dir() / "body.bin";
        co_return co_await c.file({.path_ = path});
    }

    ruvia::task<ruvia::http_response> static_file(ruvia::context& c) {
        co_return co_await c.static_file(*static_files, {.relative_path_ = "asset.txt"});
    }

    // Framed from the file's snapshot, then truncated before the transport
    // reads it.
    ruvia::task<ruvia::http_response> changed(ruvia::context& c) {
        const auto path = failure_dir() / "changed.bin";
        write_file(path, std::string(4096, 'c'));
        auto response = co_await c.file({.path_ = path});
        write_file(path, "x");
        co_return response;
    }
};

void record_failure(const ruvia::connection_failure_record& record) noexcept {
    reported_failures.fetch_add(1);
    try {
        std::rethrow_exception(record.exception());
    } catch (const std::system_error& error) {
        if (error.code() == std::errc::timed_out) {
            reported_timeouts.fetch_add(1);
        } else if (error.code() == std::errc::operation_not_supported) {
            reported_missing_pools.fetch_add(1);
        }
    } catch (...) {
    }
}

std::string get(std::string_view target) {
    std::string request("GET ");
    request.append(target);
    request.append(" HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    return request;
}

// Reads until the server closes the connection; nullopt when that takes
// longer than `limit` (the socket is then shut down to end the read).
[[nodiscard]] std::optional<std::string> read_to_close(asio::ip::tcp::socket& socket, std::chrono::milliseconds limit) {
    auto reader = std::async(std::launch::async, [&socket] {
        std::error_code error;
        return ruvia::test::read_to_end(socket, error);
    });
    if (reader.wait_for(limit) != std::future_status::ready) {
        std::error_code ignored;
        socket.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        static_cast<void>(reader.get());
        return std::nullopt;
    }
    return reader.get();
}

TEST(Ruvia, file_failures_before_the_head_get_an_error_response_and_stalled_opens_time_out) {
    std::filesystem::create_directories(failure_dir() / "static");
    write_file(failure_dir() / "body.bin", std::string(4096, 'b'));
    write_file(failure_dir() / "static" / "asset.txt", std::string(4096, 's'));
    static_files = std::make_unique<ruvia::static_root_snapshot>(failure_dir() / "static", ruvia::static_root_options{.resident_max_bytes_ = std::nullopt});

    asio::io_context io;
    ruvia::test::tcp_port_reservation reservation(io);
    const auto endpoint = reservation.endpoint();

    auto& app = ruvia::app();
    static std::binary_semaphore started{0};
    app.set_workers({.worker_count_ = 1}).set_server_config({.connection_scan_interval_ = 5ms, .write_timeout_ = write_timeout}).set_blocking_pool({.thread_count_ = 1, .queue_capacity_ = 4}).set_listeners({{.address_ = "127.0.0.1", .http_ = endpoint.port()}}).set_callbacks({.connection_failure_ = &record_failure}).add_start_hook([] {
        started.release();
    });
    ruvia::test::app_run runner(app);
    const bool ready = started.try_acquire_for(10s);
    EXPECT_TRUE(ready);
    if (ready) {
        // A file changed after framing is an expected deployment race: the
        // client gets a 500 that closes the connection, and nothing is
        // reported.
        {
            asio::ip::tcp::socket socket(io);
            socket.connect(endpoint);
            asio::write(socket, asio::buffer(get("/file-failure/changed")));
            const auto wire = read_to_close(socket, 5s);
            EXPECT_TRUE(wire.has_value());
            if (wire.has_value()) {
                EXPECT_TRUE(wire->starts_with("HTTP/1.1 500 "));
                EXPECT_TRUE(wire->find(std::string(64, 'c')) == std::string::npos);
            }
            EXPECT_EQ(reported_failures.load(), std::size_t{0});
        }

        // The pool's only thread is held, so the file's open queues behind it.
        // The handler's wait still ends within write_timeout_ with a 503
        // before any head, and the stalled open is reported as a fault.
        asio::ip::tcp::socket holder(io);
        holder.connect(endpoint);
        asio::write(holder, asio::buffer(get("/file-failure/hold-pool")));
        ruvia::test::wait_until([] {
            return pool_held.load();
        }, 5s);
        for (const std::string_view target : {"/file-failure/file", "/file-failure/static"}) {
            const auto timeouts_before = reported_timeouts.load();
            asio::ip::tcp::socket socket(io);
            socket.connect(endpoint);
            asio::write(socket, asio::buffer(get(target)));
            const auto wire = read_to_close(socket, 5s);
            EXPECT_TRUE(wire.has_value());
            if (wire.has_value()) {
                EXPECT_TRUE(wire->starts_with("HTTP/1.1 503 "));
                EXPECT_TRUE(wire->find("file_read_unavailable") != std::string::npos);
            }
            ruvia::test::wait_until([timeouts_before] {
                return reported_timeouts.load() > timeouts_before;
            }, 5s);
        }
        release_pool.store(true);
        const auto released = read_to_close(holder, 5s);
        EXPECT_TRUE(released.has_value() && released->starts_with("HTTP/1.1 200 "));

        // With the pool free again the same files are served.
        {
            asio::ip::tcp::socket socket(io);
            socket.connect(endpoint);
            asio::write(socket, asio::buffer(get("/file-failure/file")));
            const auto wire = read_to_close(socket, 5s);
            EXPECT_TRUE(wire.has_value() && wire->starts_with("HTTP/1.1 200 ") && wire->ends_with(std::string(4096, 'b')));
        }
        {
            asio::ip::tcp::socket socket(io);
            socket.connect(endpoint);
            asio::write(socket, asio::buffer(get("/file-failure/static")));
            const auto wire = read_to_close(socket, 5s);
            EXPECT_TRUE(wire.has_value() && wire->starts_with("HTTP/1.1 200 ") && wire->ends_with(std::string(4096, 's')));
        }
        ruvia::test::wait_until([&app] {
            return app.stats().active_connections_ == 0;
        }, 5s);
    }
    release_pool.store(true);
    app.request_stop();
    runner.join();
    EXPECT_TRUE(runner.failure() == nullptr);

    // Without a blocking pool nothing opens a file on the worker, on any
    // platform: context::file and a standalone static_root_snapshot answer 503 before
    // any head, and each missing pool is reported as a fault.
    app.disable_blocking_pool();
    ruvia::test::app_run pool_less_runner(app);
    const bool pool_less_ready = started.try_acquire_for(10s);
    EXPECT_TRUE(pool_less_ready);
    if (pool_less_ready) {
        for (const std::string_view target : {"/file-failure/file", "/file-failure/static"}) {
            const auto missing_before = reported_missing_pools.load();
            asio::ip::tcp::socket socket(io);
            socket.connect(endpoint);
            asio::write(socket, asio::buffer(get(target)));
            const auto wire = read_to_close(socket, 5s);
            EXPECT_TRUE(wire.has_value());
            if (wire.has_value()) {
                EXPECT_TRUE(wire->starts_with("HTTP/1.1 503 "));
                EXPECT_TRUE(wire->find("file_read_unavailable") != std::string::npos);
            }
            ruvia::test::wait_until([missing_before] {
                return reported_missing_pools.load() > missing_before;
            }, 5s);
        }
    }
    app.request_stop();
    pool_less_runner.join();
    EXPECT_TRUE(pool_less_runner.failure() == nullptr);
    app.set_blocking_pool(ruvia::blocking_pool_options{});
    static_files.reset();
}

}  // namespace file_response_failure_test
