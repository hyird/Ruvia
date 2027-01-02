#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#if defined(__linux__)
#include <cstdio>
#include <semaphore>
#include <unistd.h>
#endif

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "file/response_file.h"
#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/blocking_pool_options.h"
#include "ruvia/context.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/response_send.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/static_root.h"
#include "ruvia/streaming.h"
#include "ruvia/test_app.h"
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

class file_failure_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/file-failure/hold-pool", &file_failure_controller::hold_pool);
        r.get("/file-failure/file", &file_failure_controller::file);
        r.get("/file-failure/static", &file_failure_controller::static_file);
        r.get("/file-failure/changed", &file_failure_controller::changed);
        r.get("/file-failure/slice", &file_failure_controller::slice);
    }

private:
    ruvia::task<ruvia::http_response> hold_pool(ruvia::buffered_context& c) {
        auto held = co_await c.run_blocking([] {
            pool_held.store(true);
            for (int w = 0; w < 10000 && !release_pool.load(); ++w) {
                std::this_thread::sleep_for(1ms);
            }
            return 0;
        });
        (void)std::move(held).take_value();
        co_return ruvia::response::text("released");
    }
    ruvia::task<ruvia::http_response> file(ruvia::buffered_context& c) {
        const auto p = failure_dir() / "body.bin";
        co_return co_await c.response().file({.path_ = p});
    }
    ruvia::task<ruvia::http_response> static_file(ruvia::buffered_context& c) {
        co_return co_await c.response().static_file(*static_files, {.relative_path_ = "asset.txt"});
    }
    ruvia::http_response slice(ruvia::buffered_context&) {
        ruvia::http_response response;
        response.external_body(ruvia::detail::make_response_file_external_body((failure_dir() / "slice.bin").native(), {.size_ = slice_size, .offset_ = slice_offset, .length_ = slice_length}, ruvia::http_response_file_identity::unchecked()));
        return response;
    }
    ruvia::task<ruvia::http_response> changed(ruvia::buffered_context& c) {
        const auto p = failure_dir() / "changed.bin";
        write_file(p, std::string(4096, 'c'));
        auto resp = co_await c.response().file({.path_ = p});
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

TEST(Ruvia, testing_facade_preserves_file_read_failure_after_framing) {
    ruvia::test_app app;
    app.controller<file_failure_controller>();
    try {
        (void)app.dispatch(ruvia::test_request::get("/file-failure/changed"));
        FAIL() << "file changed after framing";
    } catch (const ruvia::http_protocol_error& error) {
        EXPECT_EQ(error.status(), ruvia::http_status::internal_server_error);
        EXPECT_EQ(error.code(), "file_read_failed");
    }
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
            r.controller<file_failure_controller>();
        },
            {.server_ = {.connection_scan_interval_ = 5ms, .write_timeout_ = write_timeout}, .workers_ = {.worker_count_ = 1, .blocking_pool_ = ruvia::blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 4}}, .callbacks_ = {.connection_failure_ = &record_failure}});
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
            r.controller<file_failure_controller>();
        },
            {.server_ = {.connection_scan_interval_ = 5ms, .write_timeout_ = write_timeout}, .workers_ = {.worker_count_ = 1, .blocking_pool_ = nullptr}, .callbacks_ = {.connection_failure_ = &record_failure}});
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

TEST(Ruvia, http1_static_and_streamed_file_ranges_keep_the_framed_offset_and_length) {
    const ruvia::test::scoped_temp_directory dir("ruvia-framed-file-ranges");
    const auto path = dir.path() / "asset.txt";
    std::string payload(slice_size, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>((i + i / 256) % 127);
    }
    write_file(path, payload);
    const ruvia::static_root_snapshot root(dir.path(), {.resident_max_bytes_ = std::nullopt});
    ruvia::response_send_progress progress;
    struct range_state final {
        const ruvia::static_root_snapshot& root;
        const std::filesystem::path& path;
        ruvia::response_send_progress& progress;
    } state{root, path, progress};
    struct range_controller final {
        static void routes(ruvia::routes& r) {
            r.get("/static", &range_controller::asset);
            r.get("/stream", &range_controller::stream);
        }

    private:
        ruvia::task<ruvia::http_response> asset(ruvia::buffered_context& c) {
            return c.response().static_file(c.worker_state<range_state>().root, {.relative_path_ = "asset.txt"});
        }
        ruvia::task<void> stream(ruvia::stream_context& c) {
            auto& range = c.worker_state<range_state>();
            (void)co_await c.response().send_file({.path_ = range.path});
            range.progress = c.response().send_progress();
        }
    };
    ruvia::test::standalone_server_runner server([&state](ruvia::router& router) {
        router.bind_worker_state(state).controller<range_controller>();
    });
    asio::io_context io;
    const auto range = "bytes=" + std::to_string(slice_offset) + "-" + std::to_string(slice_offset + slice_length - 1);
    for (const auto* target : {"/static", "/stream"}) {
        const auto wire = ruvia::test::exchange(io, server.endpoint(), std::string("GET ") + target + " HTTP/1.1\r\nHost: localhost\r\nRange: " + range + "\r\nConnection: close\r\n\r\n");
        ASSERT_TRUE(wire.starts_with("HTTP/1.1 206 ")) << target;
        const auto split = wire.find("\r\n\r\n");
        ASSERT_NE(split, std::string::npos);
        EXPECT_TRUE(std::string_view(wire).substr(split + 4) == std::string_view(payload).substr(slice_offset, slice_length)) << target;
    }
    server.shutdown();
    EXPECT_EQ(progress.state_, ruvia::response_send_state::completed);
    EXPECT_EQ(progress.body_bytes_, slice_length);
    EXPECT_EQ(progress.expected_body_bytes_, slice_length);
}

#if defined(__linux__)
TEST(Ruvia, http1_send_file_timeout_includes_socket_backpressure) {
    const ruvia::test::scoped_temp_directory dir("ruvia-file-backpressure");
    const auto path = dir.path() / "sparse.bin";
    constexpr std::size_t size = 64 * 1024 * 1024;
    write_file(path, "first");
    std::filesystem::resize_file(path, size);
    struct timeout_probe final {
        const std::filesystem::path& path;
        ruvia::response_send_progress failed{};
        std::error_code reason{};
        std::binary_semaphore returned{0};
    } probe{path};
    struct timeout_controller final {
        static void routes(ruvia::routes& r) {
            r.get("/large", &timeout_controller::large);
        }

    private:
        ruvia::task<void> large(ruvia::stream_context& c) {
            auto& result = c.worker_state<timeout_probe>();
            try {
                (void)co_await c.response().send_file({.path_ = result.path});
            } catch (const std::system_error& error) {
                result.reason = error.code();
                result.failed = c.response().send_progress();
            }
            result.returned.release();
        }
    };
    ruvia::response_send_progress logged;
    // A scan round alone would arrive too late to wake this wait.
    ruvia::test::standalone_server_runner server(
        [&probe](ruvia::router& router) {
        router.bind_worker_state(probe).controller<timeout_controller>();
    },
        {.server_ = {.connection_scan_interval_ = 5s, .write_timeout_ = write_timeout},
            .callbacks_ = {.access_ = [&logged](const ruvia::access_log_record& record) noexcept {
        logged = record.send_progress();
    }}});
    asio::io_context io;
    asio::ip::tcp::socket client(io);
    client.open(asio::ip::tcp::v4());
    client.set_option(asio::socket_base::receive_buffer_size(8192));
    client.connect(server.endpoint());
    asio::write(client, asio::buffer(std::string_view("GET /large HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
    const bool timed_out_while_blocked = probe.returned.try_acquire_for(3s);
    client.close();
    server.shutdown();
    ASSERT_TRUE(timed_out_while_blocked);
    EXPECT_EQ(probe.reason, std::errc::timed_out);
    const auto& failed = probe.failed;
    EXPECT_EQ(failed.state_, ruvia::response_send_state::failed);
    EXPECT_EQ(failed.expected_body_bytes_, size);
    EXPECT_GT(failed.body_bytes_, 0U);
    EXPECT_LT(failed.body_bytes_, size);
    EXPECT_GT(failed.backpressure_micros_, 0U);
    EXPECT_EQ(logged.state_, failed.state_);
    EXPECT_EQ(logged.body_bytes_, failed.body_bytes_);
}

enum class native_write_case { stall,
    completion,
    cancel_after_send,
    fallback };

struct native_write_probe final {
    native_write_case scenario_;
    int fd_;
    std::binary_semaphore start_{0};
    std::binary_semaphore returned_{0};
    std::binary_semaphore finished_{0};
    ruvia::stream_context* pending_{};
    ruvia::response_send_progress handler_{};
    ruvia::response_send_progress logged_{};
    std::error_code error_{};
    ruvia::blocking_pool pool_{{.thread_count_ = 1, .queue_capacity_ = 4}};
};

class native_write_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.post("/pending", &native_write_controller::run);
    }

private:
    ruvia::task<void> run(ruvia::stream_context& c) {
        auto& probe = c.worker_state<native_write_probe>();
        constexpr std::array headers{ruvia::http_header_view{"Content-Length", "3"}};
        auto writer = co_await c.response().stream({.headers_ = headers}).commit();
        if (!writer) {
            ADD_FAILURE() << "native write probe did not commit a body writer";
            probe.finished_.release();
            co_return;
        }
        co_await writer->write("p");
        const bool fallback = probe.scenario_ == native_write_case::fallback;
        if (fallback) {
            // Remove the fast path only after the first byte was accepted.
            const auto accepted = co_await writer->write_file_some(probe.fd_, 1, 1);
            EXPECT_EQ(accepted, 1U);
            probe.pool_.request_stop();
        } else if (!probe.pool_.post([&probe] {
            (void)probe.start_.try_acquire_for(5s);
        }).accepted()) {
            throw std::runtime_error("failed to hold the file pool");
        }
        if (probe.scenario_ == native_write_case::cancel_after_send) {
            // Force this one worker turn between the syscall and delivery:
            // a FIFO marker on the single pool thread proves the borrowed
            // descriptor has been used, without a scheduling sleep.
            if (!c.worker().defer_completion([&probe] {
                const auto marker = probe.pool_.post([&probe] {
                    probe.returned_.release();
                });
                probe.start_.release();
                if (marker.accepted() && probe.returned_.try_acquire_for(2s) && probe.pending_) {
                    probe.pending_->transport().abort();
                }
            })) {
                throw std::runtime_error("failed to schedule the connection abort");
            }
        }
        struct active_request final {
            ruvia::stream_context*& pending_;
            ~active_request() {
                pending_ = nullptr;
            }
        } guard{probe.pending_};
        probe.pending_ = &c;
        try {
            const auto bytes = co_await writer->write_file_some(probe.fd_, fallback ? 2 : 1, fallback ? 1 : 2);
            if (fallback && bytes == 0) {
                co_await writer->write("y");
                co_await std::move(*writer).finish();
            }
        } catch (const std::system_error& error) {
            probe.error_ = error.code();
        }
        probe.handler_ = c.response().send_progress();
        probe.finished_.release();
    }
};

TEST(Ruvia, http1_native_file_write_bounds_the_queue_and_preserves_accepted_bytes_on_abort) {
    const ruvia::test::scoped_temp_directory dir("ruvia-joined-file-write");
    const auto path = dir.path() / "input";
    write_file(path, "AxyB");
    const auto close_file = [](std::FILE* file) noexcept {
        std::fclose(file);
    };
    const std::unique_ptr<std::FILE, decltype(close_file)> input(std::fopen(path.c_str(), "rb"));
    ASSERT_NE(input, nullptr);
    for (const auto scenario : {native_write_case::stall, native_write_case::completion, native_write_case::cancel_after_send, native_write_case::fallback}) {
        SCOPED_TRACE(static_cast<int>(scenario));
        native_write_probe probe{.scenario_ = scenario, .fd_ = ::fileno(input.get())};
        ruvia::test::standalone_server_runner server(
            [&probe](ruvia::router& router) {
            router.bind_worker_state(probe).controller<native_write_controller>();
        },
            {.server_ = {
                 .connection_scan_interval_ = 5ms,
                 .write_timeout_ = scenario == native_write_case::stall ? write_timeout : 5s,
                 .write_completion_timeout_ = scenario == native_write_case::completion ? write_timeout : 5s,
             },
                .workers_ = {.worker_count_ = 1, .blocking_pool_ = &probe.pool_},
                .callbacks_ = {.access_ = [&probe](const ruvia::access_log_record& record) noexcept {
            probe.logged_ = record.send_progress();
        }}});
        // No request-body byte is sent, hence no EOF monitor is available
        // to interrupt a pool wait when the write timeout closes the socket.
        asio::io_context io;
        asio::ip::tcp::socket client(io);
        client.connect(server.endpoint());
        asio::write(client, asio::buffer(std::string_view("POST /pending HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\n\r\n")));
        const bool finished_before_release = probe.finished_.try_acquire_for(3s);
        if (scenario == native_write_case::stall || scenario == native_write_case::completion) {
            probe.start_.release();
        }
        EXPECT_TRUE(finished_before_release);
        asio::error_code end;
        const auto wire = ruvia::test::read_to_end(client, end);
        server.shutdown();
        ASSERT_TRUE(wire.starts_with("HTTP/1.1 200 ")) << wire;
        const auto split = wire.find("\r\n\r\n");
        ASSERT_NE(split, std::string::npos);
        const bool timeout = scenario == native_write_case::stall || scenario == native_write_case::completion;
        const auto expected = std::string_view(timeout ? "p" : "pxy");
        EXPECT_EQ(std::string_view(wire).substr(split + 4), expected);
        if (timeout) {
            EXPECT_EQ(probe.error_, std::errc::timed_out);
        } else {
            EXPECT_EQ(static_cast<bool>(probe.error_), scenario == native_write_case::cancel_after_send);
        }
        for (const auto& snapshot : {probe.handler_, probe.logged_}) {
            EXPECT_EQ(snapshot.state_, scenario == native_write_case::fallback ? ruvia::response_send_state::completed : ruvia::response_send_state::failed);
            EXPECT_EQ(snapshot.body_bytes_, expected.size());
            EXPECT_EQ(snapshot.expected_body_bytes_, 3U);
        }
        EXPECT_EQ(::lseek(probe.fd_, 0, SEEK_CUR), 0);
    }
}
#endif

}  // namespace file_response_failure_test
