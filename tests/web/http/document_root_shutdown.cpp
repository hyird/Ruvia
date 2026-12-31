#include <fstream>
#include <semaphore>

#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/task_group.h"

namespace document_root_shutdown_test {

using namespace std::chrono_literals;

std::atomic<bool> held_request_started{false};
std::atomic<bool> held_request_cancelled{false};

class hold_root_request final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        if (c.request().header("X-Hold-Root").has_value()) {
            held_request_started.store(true, std::memory_order_release);
            if (co_await ruvia::sleep_for(c.worker(), 1h, c.stop_token()) == ruvia::sleep_status::cancelled) {
                held_request_cancelled.store(true, std::memory_order_release);
                c.response().set(ruvia::response::text("cancelled"));
                co_return;
            }
        }
        co_await next();
    }
};

void replace_version(const std::filesystem::path& root, std::string_view bytes) {
    ruvia::test::wait_until([&] {
        const auto staged = root / ".version.next";
        std::ofstream out(staged, std::ios::binary | std::ios::trunc);
        out << bytes;
        out.close();
        if (out.fail()) {
            return false;
        }
        std::error_code ec;
        std::filesystem::rename(staged, root / "version.txt", ec);
        return !ec;
    }, 5s);
}

TEST(Ruvia, document_root_shutdown_cancels_old_snapshot_lease_and_restarts_refresh) {
    const ruvia::test::scoped_temp_directory dir("ruvia-document-root-shutdown");
    replace_version(dir.path(), "old leased snapshot");
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    const auto endpoint = res.endpoint();
    static std::binary_semaphore started{0};
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 3})
        .set_server_config({.connection_scan_interval_ = 5ms})
        .set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = endpoint.port()}}})
        .use<hold_root_request>()
        .set_static_root({.root_ = dir.path(), .refresh_interval_ = 20ms})
        .add_start_hook([] {
        started.release();
    });

    const auto wait_body = [&](std::string_view expected) {
        ruvia::test::wait_until([&] {
            const auto resp = ruvia::test::exchange(io, endpoint, "GET /version.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
            return resp.starts_with("HTTP/1.1 200") && resp.ends_with(expected);
        }, 5s);
    };

    {
        ruvia::test::app_run runner(app);
        ASSERT_TRUE(started.try_acquire_for(5s));
        asio::ip::tcp::socket held(io);
        held.connect(endpoint);
        asio::write(held, asio::buffer(std::string_view("GET /version.txt HTTP/1.1\r\nHost: localhost\r\nX-Hold-Root: yes\r\nConnection: close\r\n\r\n")));
        ruvia::test::wait_until([] {
            return held_request_started.load(std::memory_order_acquire);
        }, 5s);
        replace_version(dir.path(), "published while the old request remains held");
        wait_body("published while the old request remains held");
        app.request_stop();
        runner.join();
        EXPECT_TRUE(held_request_cancelled.load(std::memory_order_acquire));
        std::error_code ec;
        EXPECT_TRUE(ruvia::test::read_to_end(held, ec).empty());
        EXPECT_TRUE(ec == asio::error::eof || ec == asio::error::connection_reset);
    }
    {
        ruvia::test::app_run restarted(app);
        ASSERT_TRUE(started.try_acquire_for(5s));
        wait_body("published while the old request remains held");
        replace_version(dir.path(), "refreshed after cancellation");
        wait_body("refreshed after cancellation");
        app.request_stop();
        restarted.join();
    }
}

}  // namespace document_root_shutdown_test
