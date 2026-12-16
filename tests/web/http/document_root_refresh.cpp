#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <semaphore>
#include <set>
#include <stdexcept>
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
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/router.h"
#include "ruvia/static_root.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"
// A multi-worker application serves a document root that changes while it
// runs. This executable owns that application, so the root cannot leak into
// other suites.

namespace document_root_refresh_test {

namespace fs = std::filesystem;
using std::chrono::steady_clock;

constexpr std::size_t worker_count = 3;
constexpr std::chrono::milliseconds refresh_interval{20};
constexpr std::chrono::seconds observation_timeout{10};

std::atomic<std::size_t> next_worker_id{0};
std::atomic<bool> held_request_started{false};
std::atomic<bool> release_held_request{true};

struct root_worker_state final {
    root_worker_state() {
        label_.append(std::to_string(next_worker_id.fetch_add(1, std::memory_order_relaxed)));
    }
    std::string label_{};
};

class root_request_observation final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    ruvia::task<void> invoke(ruvia::context& context_value, ruvia::next& next_value) {
        if (context_value.request().header("X-Hold-Root").has_value()) {
            held_request_started.store(true, std::memory_order_release);
            while (!release_held_request.load(std::memory_order_acquire)) {
                if (co_await ruvia::sleep_for(context_value.worker(), std::chrono::milliseconds(1), context_value.stop_token()) == ruvia::sleep_status::cancelled) {
                    co_return;
                }
            }
        }
        co_await next_value();
        context_value.edit_response().header("X-Document-Root-Worker", context_value.worker_state<root_worker_state>().label_);
    }
};

[[nodiscard]] const fs::path& test_directory() {
    static const ruvia::test::scoped_temp_directory directory("ruvia-document-root-refresh");
    return directory.path();
}

[[nodiscard]] fs::path document_root_dir() {
    return test_directory() / "root";
}

[[nodiscard]] fs::path retired_root_dir() {
    return test_directory() / "retired";
}

// The application is configured through this symlink where the platform
// creates one unprivileged, as an atomic-deploy layout would.
[[nodiscard]] fs::path configured_root() {
#ifdef _WIN32
    return document_root_dir();
#else
    return test_directory() / "link";
#endif
}

[[nodiscard]] fs::path version_file() {
    return document_root_dir() / "version.txt";
}

[[nodiscard]] ruvia::server_config multi_worker_config() {
    return {.connection_scan_interval_ = std::chrono::milliseconds(5)};
}

template <typename fn_type>
[[nodiscard]] bool retry_until_deadline(fn_type&& attempt) {
    ruvia::test::wait_until(std::forward<fn_type>(attempt), observation_timeout);
    return true;
}

// Publish each filesystem mutation atomically. A truncate or remove_all could
// otherwise expose a valid intermediate tree that a refresh may publish.
// Windows can briefly refuse a rename while a refresh pass inspects the tree.
[[nodiscard]] bool write_version(std::string_view body) {
    return retry_until_deadline([body] {
        std::error_code ec;
        fs::create_directories(document_root_dir(), ec);
        if (ec) {
            return false;
        }
        const auto staged = document_root_dir() / ".version.txt.next";
        std::ofstream output(staged, std::ios::binary | std::ios::trunc);
        output << body;
        output.close();
        if (output.fail()) {
            return false;
        }
        fs::rename(staged, version_file(), ec);
        return !ec;
    });
}

[[nodiscard]] bool remove_document_root() {
    return retry_until_deadline([] {
        std::error_code ec;
        fs::rename(document_root_dir(), retired_root_dir(), ec);
        return !ec;
    });
}

// The application is shared by every case in this executable. It is configured
// once, with the root populated: startup builds the first index synchronously.
[[nodiscard]] steady_clock::time_point configure_application() {
    static const auto configured_at = [] {
        std::error_code ignored;
        fs::remove_all(document_root_dir(), ignored);
        fs::remove_all(retired_root_dir(), ignored);
        fs::create_directories(document_root_dir());
        std::ofstream(version_file(), std::ios::binary) << "initial";
#ifndef _WIN32
        fs::remove(configured_root(), ignored);
        fs::create_directory_symlink(document_root_dir(), configured_root());
#endif

        ruvia::static_root_publisher_config config;
        config.root_ = configured_root();
        config.static_options_ = {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}};
        config.refresh_interval_ = refresh_interval;
        ruvia::app().use_worker_state<root_worker_state>().use<root_request_observation>();
        ruvia::app().set_static_root(std::move(config));
        return steady_clock::now();
    }();
    return configured_at;
}

// Sends one request on a fresh connection and returns the complete response.
[[nodiscard]] std::string exchange(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, std::string_view target) {
    std::string request("GET ");
    request.append(target);
    request.append(" HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
    return ruvia::test::exchange(io, endpoint, request);
}

// Observe distinct workers rather than whichever one accepts first. Windows
// routes fresh connections away from a worker that holds a long-lived request.
[[nodiscard]] bool eventually_serves(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, std::string_view body, std::size_t required_workers = worker_count) {
    std::set<std::string> observed_workers{};
    return retry_until_deadline([&] {
        const auto response = exchange(io, endpoint, "/version.txt");
        if (!response.starts_with("HTTP/1.1 200") || !response.ends_with(body)) {
            return false;
        }
        constexpr std::string_view worker_header = "\r\nX-Document-Root-Worker: ";
        const auto header = response.find(worker_header);
        if (header == std::string::npos) {
            return false;
        }
        const auto label = header + worker_header.size();
        const auto end = response.find("\r\n", label);
        if (end == std::string::npos) {
            return false;
        }
        observed_workers.emplace(std::string_view(response).substr(label, end - label));
        return observed_workers.size() >= required_workers;
    });
}

[[nodiscard]] std::size_t refresh_failures() {
    return ruvia::app().stats().document_root_refresh_failures_;
}

TEST(Ruvia, document_root_refresh_updates_multi_worker_application) {
    static_cast<void>(configure_application());
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(multi_worker_config(), {.worker_count_ = worker_count});
    EXPECT_EQ(ruvia::app().worker_refs().size(), worker_count);

    // Every version has a distinct size, so a change is indexed even where the
    // filesystem's modification time is coarse.
    EXPECT_TRUE(write_version("first version"));
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "first version"));

    EXPECT_TRUE(write_version("second, longer version"));
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "second, longer version"));
    server.finish();
}

TEST(Ruvia, document_root_refresh_keeps_old_requests_across_multiple_publications) {
    static_cast<void>(configure_application());
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(multi_worker_config(), {.worker_count_ = worker_count});

    EXPECT_TRUE(write_version("old leased snapshot"));
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "old leased snapshot"));
    held_request_started.store(false, std::memory_order_relaxed);
    release_held_request.store(false, std::memory_order_release);

    asio::ip::tcp::socket held(io);
    held.connect(server.endpoint());
    constexpr std::string_view request = "GET /version.txt HTTP/1.1\r\nHost: a\r\nX-Hold-Root: yes\r\nConnection: close\r\n\r\n";
    asio::write(held, asio::buffer(request));
    EXPECT_TRUE(retry_until_deadline([] {
        return held_request_started.load(std::memory_order_acquire);
    }));

    EXPECT_TRUE(write_version("new snapshot with a request still held"));
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "new snapshot with a request still held", worker_count - 1));
    EXPECT_TRUE(write_version("another publication before the old request finishes"));
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "another publication before the old request finishes", worker_count - 1));

    release_held_request.store(true, std::memory_order_release);
    std::string response{};
    std::error_code error;
    asio::read(held, asio::dynamic_buffer(response), error);
    EXPECT_TRUE(response.starts_with("HTTP/1.1 200"));
    EXPECT_TRUE(response.ends_with("old leased snapshot"));
    held.close();
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "another publication before the old request finishes"));
    server.finish();
}

#ifndef _WIN32
TEST(Ruvia, document_root_refresh_follows_a_retargeted_symlink_root) {
    static_cast<void>(configure_application());
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(multi_worker_config(), {.worker_count_ = worker_count});

    const auto release = test_directory() / "release";
    const auto staged_link = test_directory() / "link.next";
    std::error_code ignored;
    fs::remove_all(release, ignored);
    fs::remove(staged_link, ignored);
    fs::create_directories(release);
    std::ofstream(release / "version.txt", std::ios::binary) << "retargeted release";

    // Swap the link atomically, as `ln -sfn` deploys do.
    const auto retarget = [&](const fs::path& target) {
        fs::create_directory_symlink(target, staged_link);
        fs::rename(staged_link, configured_root());
    };
    retarget(release);
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "retargeted release"));

    retarget(document_root_dir());
    EXPECT_TRUE(write_version("back on the original root"));
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "back on the original root"));
    fs::remove_all(release, ignored);
    server.finish();
}
#endif

TEST(Ruvia, document_root_refresh_failures_count_once_per_application) {
    static_cast<void>(configure_application());
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(multi_worker_config(), {.worker_count_ = worker_count});

    EXPECT_TRUE(write_version("cached before removal"));
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "cached before removal"));
    const auto failures_before = refresh_failures();
    const auto removed_at = steady_clock::now();
    EXPECT_TRUE(remove_document_root());

    // Observe a window of several intervals with the root missing. The
    // application's one refresher sleeps a full interval before every pass, so
    // it can fail at most once per interval in that window plus one pass that
    // was already sleeping, however many workers serve the root.
    std::size_t failures = 0;
    EXPECT_TRUE(retry_until_deadline([&] {
        failures = refresh_failures() - failures_before;
        return failures != 0 && steady_clock::now() - removed_at >= 10 * refresh_interval;
    }));
    const auto window_intervals = static_cast<std::size_t>((steady_clock::now() - removed_at) / refresh_interval);
    EXPECT_TRUE(failures >= 1);
    EXPECT_TRUE(failures <= window_intervals + 1);
    // Configuring static_options_ without resident limits still keeps the
    // application's small-file snapshots. Failed refreshes must not turn
    // the last complete snapshot into an unreadable file-backed response.
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "cached before removal"));

    // The refresher keeps running after failures and recovers once the root
    // is back.
    EXPECT_TRUE(write_version("restored"));
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "restored"));
    EXPECT_TRUE(retry_until_deadline([] {
        std::error_code ec;
        fs::remove_all(retired_root_dir(), ec);
        return !ec;
    }));
    server.finish();
}

TEST(Ruvia, document_root_publisher_zero_interval_disables_polling_and_refreshes_on_demand) {
    const ruvia::test::scoped_temp_directory directory("ruvia-document-root-on-demand");
    const auto root = directory.path() / "root";
    const auto retired = directory.path() / "retired";
    const auto file = root / "hello.txt";
    fs::create_directories(root);
    {
        std::ofstream output(file, std::ios::binary | std::ios::trunc);
        output << "v1";
    }

    EXPECT_THROW((void)ruvia::static_root_publisher(ruvia::static_root_publisher_config{.root_ = fs::path{}}), std::invalid_argument);
    {
        ruvia::static_root_publisher_config invalid;
        invalid.root_ = root;
        invalid.refresh_interval_ = std::chrono::milliseconds{-1};
        EXPECT_THROW((void)ruvia::static_root_publisher(std::move(invalid)), std::invalid_argument);
    }
    {
        ruvia::static_root_publisher_config zero_interval;
        zero_interval.root_ = root;
        zero_interval.refresh_interval_ = std::chrono::milliseconds{0};
        EXPECT_THROW((void)ruvia::static_root_publisher(std::move(zero_interval)), std::invalid_argument);
    }

    ruvia::static_root_publisher_config options;
    options.root_ = root;
    options.refresh_interval_ = std::nullopt;
    options.static_options_ = {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}};
    ruvia::static_root_publisher publisher(std::move(options));

    EXPECT_TRUE(publisher.valid());
    EXPECT_EQ(publisher.refresh_interval(), std::nullopt);
    EXPECT_EQ(publisher.generation(), 1U);
    EXPECT_EQ(publisher.refresh_failures(), 0U);
    {
        const auto initial = publisher.snapshot();
        ASSERT_NE(initial, nullptr);
        const auto meta = initial->find("hello.txt");
        ASSERT_TRUE(meta.has_value());
        EXPECT_EQ(meta->size_, 2U);
    }

    ruvia::worker_pool pool({.loop_count_ = 1});
    pool.start();
    const auto loop = pool.loop(0);

    // Zero refresh interval disables periodic polling: run_periodic_refresh returns immediately.
    loop.submit(publisher.run_periodic_refresh(loop.worker())).take_value().take_value();

    {
        std::ofstream output(file, std::ios::binary | std::ios::trunc);
        output << "version-two";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    EXPECT_EQ(publisher.generation(), 1U);
    EXPECT_EQ(publisher.snapshot()->find("hello.txt")->size_, 2U);

    // Synchronous on-demand refresh detects the change and atomically swaps snapshots.
    EXPECT_TRUE(publisher.refresh_now());
    EXPECT_EQ(publisher.generation(), 2U);
    EXPECT_EQ(publisher.snapshot()->find("hello.txt")->size_, 11U);
    EXPECT_FALSE(publisher.refresh_now());
    EXPECT_EQ(publisher.generation(), 2U);

    // Async on-demand refresh offloads rebuild to the worker's blocking pool.
    {
        std::ofstream output(file, std::ios::binary | std::ios::trunc);
        output << "version-three-async";
    }
    ruvia::stop_source cancelled;
    cancelled.request_stop();
    EXPECT_FALSE(loop.submit(publisher.refresh_now(loop.worker(), cancelled.token())).take_value().take_value());
    EXPECT_EQ(publisher.generation(), 2U);
    EXPECT_EQ(publisher.refresh_failures(), 0U);

    const bool async_changed = loop.submit(publisher.refresh_now(loop.worker())).take_value().take_value();
    EXPECT_TRUE(async_changed);
    EXPECT_EQ(publisher.generation(), 3U);
    EXPECT_EQ(publisher.snapshot()->find("hello.txt")->size_, 19U);

    // A failed on-demand refresh keeps the previous complete snapshot and counts the failure.
    auto last_complete = publisher.snapshot();
    const std::weak_ptr retired_snapshot(last_complete);
    fs::rename(root, retired);
    EXPECT_FALSE(publisher.refresh_now());
    EXPECT_EQ(publisher.refresh_failures(), 1U);
    EXPECT_EQ(publisher.generation(), 3U);
    EXPECT_EQ(publisher.snapshot(), last_complete);

    // Restoring the same tree is not a change. A subsequent edit is picked up
    // normally, and only a caller still holding the old snapshot can see it.
    fs::rename(retired, root);
    EXPECT_FALSE(publisher.refresh_now());
    EXPECT_EQ(publisher.snapshot(), last_complete);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << "restored";
    EXPECT_TRUE(publisher.refresh_now());
    EXPECT_EQ(publisher.generation(), 4U);
    EXPECT_EQ(publisher.refresh_failures(), 1U);
    const auto recovered = publisher.snapshot();
    ASSERT_TRUE(recovered->find("hello.txt").has_value());
    EXPECT_EQ(recovered->find("hello.txt")->size_, 8U);
    EXPECT_EQ(last_complete->find("hello.txt")->size_, 19U);
    last_complete.reset();
    EXPECT_TRUE(retired_snapshot.expired());

    pool.request_stop();
    pool.join();
}

TEST(Ruvia, document_root_publisher_refresh_keeps_the_initial_base_of_a_relative_root) {
    const ruvia::test::scoped_temp_directory directory("ruvia-document-root-relative");
    const auto root = directory.path() / "www";
    const auto alternate_base = directory.path() / "alternate";
    fs::create_directory(root);
    fs::create_directories(alternate_base / root.filename());
    std::ofstream(root / "original.txt", std::ios::binary) << "original";
    std::ofstream(alternate_base / root.filename() / "unrelated.txt", std::ios::binary) << "unrelated";

    struct restore_current_path final {
        ~restore_current_path() {
            std::error_code ignored;
            fs::current_path(saved_, ignored);
        }
        fs::path saved_{fs::current_path()};
    } restore;
    fs::current_path(directory.path());
    ruvia::static_root_publisher publisher(ruvia::static_root_publisher_config{.root_ = root.filename()});
    const auto initial = publisher.snapshot();
    const auto original = initial->find("original.txt");
    ASSERT_TRUE(original.has_value());

    fs::current_path(alternate_base);
    EXPECT_FALSE(publisher.refresh_now());
    EXPECT_EQ(publisher.snapshot(), initial);
    EXPECT_EQ(publisher.generation(), 1U);
    EXPECT_EQ(publisher.path(), root);

    fs::rename(root / "original.txt", root / "renamed.html");
    EXPECT_TRUE(publisher.refresh_now());
    const auto current = publisher.snapshot();
    EXPECT_EQ(current->path(), initial->path());
    EXPECT_FALSE(current->find("original.txt").has_value());
    EXPECT_FALSE(current->find("unrelated.txt").has_value());
    const auto renamed = current->find("renamed.html");
    ASSERT_TRUE(renamed.has_value());
    EXPECT_EQ(renamed->size_, original->size_);
    EXPECT_EQ(renamed->last_modified_, original->last_modified_);
    EXPECT_NE(renamed->content_type_, original->content_type_);
    EXPECT_EQ(publisher.generation(), 2U);
}

TEST(Ruvia, document_root_publisher_does_not_restore_a_superseded_refresh) {
    const ruvia::test::scoped_temp_directory directory("ruvia-document-root-concurrent-refresh");
    const auto root = directory.path() / "root";
    const auto file = root / "hello.txt";
    const auto staged = directory.path() / "staged";
    fs::create_directory(root);
    std::ofstream(file, std::ios::binary) << "old";
    const auto mtime = fs::last_write_time(file);
    ruvia::static_root_publisher_config options;
    options.root_ = root;
    options.static_options_.resident_max_bytes_ = std::nullopt;
    ruvia::static_root_publisher publisher(std::move(options));
    const auto initial = publisher.snapshot();
    std::ofstream(staged, std::ios::binary) << "intermediate";
    fs::rename(staged, file);
    std::ofstream(staged, std::ios::binary) << "new";
    fs::last_write_time(staged, mtime);

    std::binary_semaphore start_scan{0};
    std::binary_semaphore scanned{0};
    ruvia::blocking_pool blocking({.thread_count_ = 1});
    ASSERT_TRUE(blocking.post([&] {
        (void)start_scan.try_acquire_for(observation_timeout);
    }).accepted());
    ruvia::worker_pool pool({.loop_count_ = 1, .blocking_pool_ = &blocking});
    pool.start();
    const auto loop = pool.loop(0);
    const auto race_refreshes = [&]() -> ruvia::task<void> {
        const auto worker = loop.worker();
        ruvia::task_group scope(worker);
        bool async_changed = false;
        const auto async_refresh = [&]() -> ruvia::task<void> {
            async_changed = co_await publisher.refresh_now(worker);
        };
        scope.spawn(async_refresh());
        // Run the scan for the intermediate version, but don't yield this
        // worker to its completion until the final version is published.
        const bool posted = blocking.post([&] {
            scanned.release();
        }).accepted();
        start_scan.release();
        if (posted && scanned.try_acquire_for(observation_timeout)) {
            std::error_code ec;
            fs::rename(staged, file, ec);
            EXPECT_FALSE(ec);
            EXPECT_TRUE(publisher.refresh_now());
        } else {
            ADD_FAILURE() << "async refresh did not scan the intermediate version";
        }
        co_await scope.join();
        EXPECT_FALSE(async_changed);
    };
    loop.submit(race_refreshes()).take_value().take_value();
    pool.request_stop();
    pool.join();
    blocking.join();

    EXPECT_EQ(publisher.generation(), 2U);
    EXPECT_EQ(publisher.refresh_failures(), 0U);
    const auto current = publisher.snapshot();
    const auto before = initial->find("hello.txt");
    const auto after = current->find("hello.txt");
    ASSERT_TRUE(before.has_value());
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->size_, before->size_);
    EXPECT_EQ(after->last_modified_, before->last_modified_);
    EXPECT_NE(after->etag_, before->etag_);
    EXPECT_FALSE(publisher.refresh_now());
}

namespace {

void configure_standalone_router(const ruvia::worker_ref& worker, std::unique_ptr<ruvia::router>& standalone_router, ruvia::static_root_publisher& publisher) {
    standalone_router = std::make_unique<ruvia::router>(worker);
    ruvia::static_root_publisher moved_source(publisher);
    ruvia::static_root_publisher moved_target(std::move(moved_source));
    EXPECT_FALSE(moved_source.valid());
    EXPECT_THROW(standalone_router->set_static_root(moved_source), std::invalid_argument);
    standalone_router->get("/api/ping", [](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        co_return c.text("pong");
    });
    standalone_router->set_static_root(std::move(moved_target));
    standalone_router->freeze();
    EXPECT_THROW(standalone_router->set_static_root(publisher), std::logic_error);
}

}  // namespace

namespace document_root_refresh_test {

ruvia::task<void> setup_router_on_worker(const ruvia::worker_ref& worker, std::unique_ptr<ruvia::router>& standalone_router, ruvia::static_root_publisher& publisher) {
    configure_standalone_router(worker, standalone_router, publisher);
    co_return;
}

ruvia::task<void> start_router_server(ruvia::event_loop_ref loop, std::unique_ptr<ruvia::http_server>& server, std::unique_ptr<ruvia::router>& standalone_router, std::uint16_t port) {
    ruvia::http_server_callbacks callbacks;
    callbacks.request_stream_ = [&standalone_router](ruvia::request_stream& stream) {
        return standalone_router->dispatch(stream);
    };
    server = std::make_unique<ruvia::http_server>(loop, std::move(callbacks), ruvia::server_config{.compression_ = ruvia::compression_config{}});
    server->append_listener({.address_ = "127.0.0.1", .http_ = port});
    co_await server->start();
}

ruvia::task<void> shutdown_router_server(std::unique_ptr<ruvia::http_server>& server, std::unique_ptr<ruvia::router>& standalone_router) {
    co_await server->shutdown();
    server.reset();
    standalone_router.reset();
}

}  // namespace document_root_refresh_test

TEST(Ruvia, document_root_publisher_mounts_independently_onto_standalone_router_and_http_server) {
    const ruvia::test::scoped_temp_directory directory("ruvia-router-document-root");
    const auto root = directory.path() / "www";
    const auto asset = root / "asset.txt";
    const std::string initial_body(4096, 'a');
    const std::string updated_body(initial_body.size(), 'b');
    fs::create_directories(root);
    {
        std::ofstream output(asset, std::ios::binary | std::ios::trunc);
        output << initial_body;
    }
    const auto sidecar = root / "asset.txt.gz";
    const auto gzip = ruvia::encode_http_content(ruvia::http_content_coding::gzip, initial_body, {.max_encoded_bytes_ = initial_body.size()});
    ASSERT_TRUE(gzip);
    std::ofstream(sidecar, std::ios::binary).write(gzip->data(), static_cast<std::streamsize>(gzip->size()));
    const auto initial_time = fs::last_write_time(asset) - std::chrono::hours(2);
    fs::last_write_time(asset, initial_time);
    fs::last_write_time(sidecar, initial_time + std::chrono::hours(1));

    ruvia::static_root_publisher_config options;
    options.root_ = root;
    options.refresh_interval_ = std::nullopt;
    options.static_options_ = {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}};
    options.precompress_gzip_ = true;
    ruvia::static_root_publisher publisher(std::move(options));

    ruvia::worker_pool pool({.loop_count_ = 1});
    pool.start();
    const auto loop = pool.loop(0);

    std::unique_ptr<ruvia::router> standalone_router;
    loop.submit(document_root_refresh_test::setup_router_on_worker(loop.worker(), standalone_router, publisher)).take_value().take_value();

    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::tcp_port_reservation port(io);
    const auto endpoint = port.endpoint();

    std::unique_ptr<ruvia::http_server> server;
    loop.submit(document_root_refresh_test::start_router_server(loop, server, standalone_router, endpoint.port())).take_value().take_value();

    const auto exchange_asset = [&](std::string_view encoding) {
        std::string request = "GET /asset.txt HTTP/1.1\r\nHost: a\r\nConnection: close\r\nAccept-Encoding: ";
        request.append(encoding).append("\r\n\r\n");
        return ruvia::test::exchange(io, endpoint, request);
    };
    const auto expect_gzip = [&](std::string_view expected) {
        const auto response = exchange_asset("gzip, identity;q=0");
        ASSERT_TRUE(response.starts_with("HTTP/1.1 200")) << response.substr(0, response.find("\r\n"));
        ASSERT_NE(response.find("\r\nContent-Encoding: gzip\r\n"), std::string::npos);
        const auto header_end = response.find("\r\n\r\n");
        ASSERT_NE(header_end, std::string::npos);
        const auto decoded = ruvia::decode_http_content(ruvia::http_content_coding::gzip, std::string_view(response).substr(header_end + 4), {.max_decoded_bytes_ = expected.size()});
        ASSERT_TRUE(decoded);
        EXPECT_EQ(*decoded, expected);
    };

    const auto ping = exchange(io, endpoint, "/api/ping");
    EXPECT_TRUE(ping.starts_with("HTTP/1.1 200"));
    EXPECT_TRUE(ping.ends_with("pong"));

    const auto initial_resp = exchange_asset("identity");
    EXPECT_TRUE(initial_resp.starts_with("HTTP/1.1 200"));
    EXPECT_TRUE(initial_resp.ends_with(initial_body));
    expect_gzip(initial_body);

    const auto missing = exchange(io, endpoint, "/missing.txt");
    EXPECT_TRUE(missing.starts_with("HTTP/1.1 404"));

    // Updating the file on disk does not take effect until refresh_now() runs.
    {
        const auto staged = root / ".asset.txt.next";
        std::ofstream output(staged, std::ios::binary | std::ios::trunc);
        output << updated_body;
        output.close();
        // The published sidecar remains, but is older than the next identity.
        fs::last_write_time(staged, initial_time + std::chrono::hours(2));
        fs::rename(staged, asset);
    }
    const auto before_refresh = exchange_asset("identity");
    EXPECT_TRUE(before_refresh.starts_with("HTTP/1.1 200"));
    EXPECT_TRUE(before_refresh.ends_with(initial_body));
    expect_gzip(initial_body);

    EXPECT_TRUE(publisher.refresh_now());
    const auto after_refresh = exchange_asset("identity");
    EXPECT_TRUE(after_refresh.starts_with("HTTP/1.1 200"));
    EXPECT_TRUE(after_refresh.ends_with(updated_body));
    expect_gzip(updated_body);

    loop.submit(document_root_refresh_test::shutdown_router_server(server, standalone_router)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

}  // namespace document_root_refresh_test
