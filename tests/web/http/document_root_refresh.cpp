#include <fstream>
#include <semaphore>
#include <set>

#include "ruvia/asio_bridge.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/static_root.h"
#include "ruvia/stop_token.h"
#include "web/app/request_stream_fixture.h"

namespace document_root_refresh_test {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using std::chrono::steady_clock;

constexpr std::size_t worker_count = 3;
constexpr auto refresh_interval = 20ms;
constexpr auto observation_timeout = 10s;

struct shared_hold_state final {
    std::atomic<std::size_t> next_worker_id_{0};
    std::atomic<bool> held_started_{false}, release_held_{true};
};

struct root_worker_state final {
    explicit root_worker_state(std::shared_ptr<shared_hold_state> shared) :
        label_(std::to_string(shared->next_worker_id_.fetch_add(1, std::memory_order_relaxed))) {}
    std::string label_{};
};

class root_request_observation final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    explicit root_request_observation(std::shared_ptr<shared_hold_state> shared) :
        shared_(std::move(shared)) {}
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        if (c.request().header("X-Hold-Root").has_value()) {
            shared_->held_started_.store(true, std::memory_order_release);
            while (!shared_->release_held_.load(std::memory_order_acquire)) {
                if (co_await ruvia::sleep_for(c.worker(), 1ms, c.stop_token()) == ruvia::sleep_status::cancelled) {
                    co_return;
                }
            }
        }
        co_await next();
        c.response().edit().header("X-Document-Root-Worker", c.worker_state<root_worker_state>().label_);
    }

private:
    std::shared_ptr<shared_hold_state> shared_;
};

[[nodiscard]] bool write_file_atomic(const fs::path& dir, const fs::path& target, std::string_view body) {
    ruvia::test::wait_until([&] {
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec) {
            return false;
        }
        const auto staged = dir / ".staged.next";
        std::ofstream out(staged, std::ios::binary | std::ios::trunc);
        out << body;
        out.close();
        if (out.fail()) {
            return false;
        }
        fs::rename(staged, target, ec);
        return !ec;
    }, observation_timeout);
    return true;
}

[[nodiscard]] std::string get_path(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view target) {
    return ruvia::test::exchange(io, ep, "GET " + std::string(target) + " HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
}

[[nodiscard]] bool eventually_serves(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view body, std::size_t required_workers = worker_count) {
    std::set<std::string> seen;
    ruvia::test::wait_until([&] {
        const auto resp = get_path(io, ep, "/version.txt");
        constexpr std::string_view hdr = "\r\nX-Document-Root-Worker: ";
        const auto pos = resp.find(hdr);
        const auto end = pos == std::string::npos ? std::string::npos : resp.find("\r\n", pos + hdr.size());
        if (!resp.starts_with("HTTP/1.1 200") || !resp.ends_with(body) || end == std::string::npos) {
            return false;
        }
        seen.emplace(std::string_view(resp).substr(pos + hdr.size(), end - (pos + hdr.size())));
        return seen.size() >= required_workers;
    }, observation_timeout);
    return true;
}

class multi_worker_root_server final {
public:
    multi_worker_root_server(ruvia::static_root_publisher publisher, std::shared_ptr<shared_hold_state> hold) :
        reservation_(port_io_),
        endpoint_(reservation_.endpoint()),
        publisher_(std::move(publisher)),
        host_(
            worker_count,
            [pub = publisher_, hold = std::move(hold)](const ruvia::worker_ref& worker) {
                auto r = std::make_shared<ruvia::router>(worker);
                r->use_worker_state<root_worker_state>([hold] {
                    return root_worker_state(hold);
                }).use<root_request_observation>(hold)
                    .set_static_root(pub);
                r->freeze();
                return ruvia::http_server_callbacks{.request_stream_ = [r = std::move(r)](ruvia::request_stream& s) {
                    return r->dispatch(s);
                }};
            },
            {{.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = endpoint_.port(), .dispatch_ = ruvia::http_dispatch::request_stream}}},
            {.connection_scan_interval_ = 5ms}),
        refresher_(host_.rt().submit0(publisher_.run_periodic_refresh(host_.rt().w0(), refresh_stop_.token()))) {}
    ~multi_worker_root_server() {
        try {
            refresh_stop_.request_stop();
            std::move(refresher_).take_value();
        } catch (...) {
        }
        host_.shutdown();
    }
    [[nodiscard]] const asio::ip::tcp::endpoint& endpoint() const noexcept {
        return endpoint_;
    }

private:
    asio::io_context port_io_;
    ruvia::test::tcp_port_reservation reservation_;
    asio::ip::tcp::endpoint endpoint_;
    ruvia::static_root_publisher publisher_;
    ruvia::stop_source refresh_stop_;
    request_stream_test::group_host host_;
    ruvia::root_task<void> refresher_;
};

TEST(Ruvia, document_root_refresh_updates_holds_symlinks_and_recovers_multi_worker) {
    const ruvia::test::scoped_temp_directory dir("ruvia-document-root-refresh");
    const auto root = dir.path() / "root", retired = dir.path() / "retired", version_path = root / "version.txt";
    fs::create_directories(root);
    std::ofstream(version_path, std::ios::binary) << "initial";
#ifdef _WIN32
    const auto configured = root;
#else
    const auto configured = dir.path() / "link";
    fs::create_directory_symlink(root, configured);
#endif

    ruvia::static_root_publisher publisher({.root_ = configured, .static_options_ = {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}}, .refresh_interval_ = refresh_interval});
    auto hold = std::make_shared<shared_hold_state>();
    multi_worker_root_server server(publisher, hold);
    decltype(auto) io = ruvia::test::new_test_io_context();

    for (const auto body : {"first version", "second, longer version", "old leased snapshot"}) {
        EXPECT_TRUE(write_file_atomic(root, version_path, body) && eventually_serves(io, server.endpoint(), body));
    }
    hold->held_started_.store(false, std::memory_order_relaxed);
    hold->release_held_.store(false, std::memory_order_release);

    asio::ip::tcp::socket held(io);
    held.connect(server.endpoint());
    asio::write(held, asio::buffer(std::string_view("GET /version.txt HTTP/1.1\r\nHost: a\r\nX-Hold-Root: yes\r\nConnection: close\r\n\r\n")));
    ruvia::test::wait_until([&] {
        return hold->held_started_.load(std::memory_order_acquire);
    }, observation_timeout);

    EXPECT_TRUE(write_file_atomic(root, version_path, "new snapshot with a request still held") && eventually_serves(io, server.endpoint(), "new snapshot with a request still held", worker_count - 1));
    EXPECT_TRUE(write_file_atomic(root, version_path, "another publication before the old request finishes") && eventually_serves(io, server.endpoint(), "another publication before the old request finishes", worker_count - 1));

    hold->release_held_.store(true, std::memory_order_release);
    std::string held_resp;
    std::error_code ec;
    asio::read(held, asio::dynamic_buffer(held_resp), ec);
    held.close();
    EXPECT_TRUE(held_resp.starts_with("HTTP/1.1 200") && held_resp.ends_with("old leased snapshot") && eventually_serves(io, server.endpoint(), "another publication before the old request finishes"));

#ifndef _WIN32
    const auto release = dir.path() / "release", staged_link = dir.path() / "link.next";
    fs::create_directories(release);
    std::ofstream(release / "version.txt", std::ios::binary) << "retargeted release";
    const auto retarget = [&](const fs::path& target) {
        fs::create_directory_symlink(target, staged_link);
        fs::rename(staged_link, configured);
    };
    retarget(release);
    EXPECT_TRUE(eventually_serves(io, server.endpoint(), "retargeted release"));
    retarget(root);
    EXPECT_TRUE(write_file_atomic(root, version_path, "back on the original root") && eventually_serves(io, server.endpoint(), "back on the original root"));
#endif

    EXPECT_TRUE(write_file_atomic(root, version_path, "cached before removal") && eventually_serves(io, server.endpoint(), "cached before removal"));
    const auto failures_before = publisher.refresh_failures();
    const auto removed_at = steady_clock::now();
    ruvia::test::wait_until([&] {
        std::error_code rename_ec;
        fs::rename(root, retired, rename_ec);
        return !rename_ec;
    }, observation_timeout);
    std::size_t failures = 0;
    ruvia::test::wait_until([&] {
        failures = publisher.refresh_failures() - failures_before;
        return failures != 0 && steady_clock::now() - removed_at >= 10 * refresh_interval;
    }, observation_timeout);
    const auto intervals = static_cast<std::size_t>((steady_clock::now() - removed_at) / refresh_interval);
    EXPECT_TRUE(failures >= 1U && failures <= intervals + 1 && eventually_serves(io, server.endpoint(), "cached before removal") && write_file_atomic(root, version_path, "restored") && eventually_serves(io, server.endpoint(), "restored"));
}

TEST(Ruvia, document_root_publisher_on_demand_relative_and_concurrent_refresh) {
    const ruvia::test::scoped_temp_directory dir("ruvia-document-root-on-demand");
    const auto root = dir.path() / "root", retired = dir.path() / "retired", file = root / "hello.txt";
    fs::create_directories(root);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << "v1";

    EXPECT_THROW((void)ruvia::static_root_publisher({.root_ = fs::path{}}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::static_root_publisher({.root_ = root, .refresh_interval_ = -1ms}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::static_root_publisher({.root_ = root, .refresh_interval_ = 0ms}), std::invalid_argument);

    ruvia::static_root_publisher publisher({.root_ = root, .static_options_ = {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}}, .refresh_interval_ = std::nullopt});
    EXPECT_TRUE(publisher.valid() && !publisher.refresh_interval().has_value() && publisher.generation() == 1U && publisher.refresh_failures() == 0U && publisher.snapshot()->find("hello.txt")->size_ == 2U);

    {
        request_stream_test::worker_pool_fixture rt(1);
        rt.call0(publisher.run_periodic_refresh(rt.w0()));

        std::ofstream(file, std::ios::binary | std::ios::trunc) << "version-two";
        std::this_thread::sleep_for(30ms);
        EXPECT_TRUE(publisher.generation() == 1U && publisher.refresh_now() && publisher.generation() == 2U && publisher.snapshot()->find("hello.txt")->size_ == 11U && !publisher.refresh_now());

        std::ofstream(file, std::ios::binary | std::ios::trunc) << "version-three-async";
        ruvia::stop_source cancelled;
        cancelled.request_stop();
        EXPECT_THROW((void)ruvia::static_root_publisher::open_async({}, {.root_ = root}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::static_root_publisher::open_async(rt.w0(), {.root_ = root, .refresh_interval_ = 0ms}), std::invalid_argument);
        EXPECT_THROW((void)rt.call0(ruvia::static_root_publisher::open_async(rt.w0(), {.root_ = root}, {.stop_token_ = cancelled.token()})), ruvia::blocking_operation_rejected);
        EXPECT_TRUE(!rt.call0(publisher.refresh_now(rt.w0(), cancelled.token())) && publisher.generation() == 2U);
        EXPECT_TRUE(rt.call0(publisher.refresh_now(rt.w0())) && publisher.generation() == 3U && publisher.snapshot()->find("hello.txt")->size_ == 19U);

        auto last_complete = publisher.snapshot();
        const std::weak_ptr retired_snap(last_complete);
        fs::rename(root, retired);
        EXPECT_TRUE(!publisher.refresh_now() && publisher.refresh_failures() == 1U && publisher.snapshot() == last_complete);
        fs::rename(retired, root);
        EXPECT_FALSE(publisher.refresh_now());
        std::ofstream(file, std::ios::binary | std::ios::trunc) << "restored";
        EXPECT_TRUE(publisher.refresh_now() && publisher.generation() == 4U && publisher.snapshot()->find("hello.txt")->size_ == 8U && last_complete->find("hello.txt")->size_ == 19U);
        last_complete.reset();
        EXPECT_TRUE(retired_snap.expired());
    }

    const auto rel_root = dir.path() / "www", alt_base = dir.path() / "alternate";
    fs::create_directory(rel_root);
    fs::create_directories(alt_base / rel_root.filename());
    std::ofstream(rel_root / "original.txt", std::ios::binary) << "original";
    std::ofstream(alt_base / rel_root.filename() / "unrelated.txt", std::ios::binary) << "unrelated";
    struct restore_cwd final {
        fs::path saved_{fs::current_path()};
        ~restore_cwd() {
            std::error_code ignored;
            fs::current_path(saved_, ignored);
        }
    } cwd_guard;
    fs::current_path(dir.path());
    ruvia::static_root_publisher rel_pub({.root_ = rel_root.filename()});
    const auto orig = rel_pub.snapshot()->find("original.txt");
    ASSERT_TRUE(orig.has_value());
    fs::current_path(alt_base);
    EXPECT_TRUE(!rel_pub.refresh_now() && rel_pub.path() == rel_root);
    fs::rename(rel_root / "original.txt", rel_root / "renamed.html");
    EXPECT_TRUE(rel_pub.refresh_now());
    const auto rel_cur = rel_pub.snapshot();
    const auto renamed = rel_cur->find("renamed.html");
    EXPECT_TRUE(!rel_cur->find("original.txt").has_value() && !rel_cur->find("unrelated.txt").has_value() && renamed && renamed->size_ == orig->size_ && renamed->content_type_ != orig->content_type_ && rel_pub.generation() == 2U);

    const auto race_root = dir.path() / "race", race_file = race_root / "hello.txt", staged = dir.path() / "staged";
    fs::create_directory(race_root);
    std::ofstream(race_file, std::ios::binary) << "old";
    const auto mtime = fs::last_write_time(race_file);
    ruvia::static_root_publisher_config race_cfg{.root_ = race_root};
    race_cfg.static_options_.resident_max_bytes_ = std::nullopt;
    ruvia::static_root_publisher race_pub(std::move(race_cfg));
    const auto race_init = race_pub.snapshot();
    std::ofstream(staged, std::ios::binary) << "intermediate";
    fs::rename(staged, race_file);
    std::ofstream(staged, std::ios::binary) << "new";
    fs::last_write_time(staged, mtime);

    std::binary_semaphore start_scan{0}, scanned{0};
    ruvia::blocking_pool blocking({.thread_count_ = 1});
    ASSERT_TRUE(blocking.post([&start_scan] {
        (void)start_scan.try_acquire_for(observation_timeout);
    }).accepted());
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment attachment(io, {.blocking_pool_ = &blocking});
    const auto worker = attachment.worker();
    const auto refresh = [&attachment, &worker, &race_pub]() -> ruvia::task<bool> {
        const bool changed = co_await race_pub.refresh_now(worker);
        attachment.request_stop();
        co_return changed;
    };
    auto result = worker.submit(refresh()).take_value();
    {
        // Enqueue the asynchronous scan, then pause the owner before it
        // can publish the result. No worker waits for the blocking thread.
        const ruvia::worker_runner_guard guard(attachment);
        io.poll();
    }
    const bool posted = blocking.post([&scanned] {
        scanned.release();
    }).accepted();
    start_scan.release();
    if (posted && scanned.try_acquire_for(observation_timeout)) {
        std::error_code ec;
        fs::rename(staged, race_file, ec);
        EXPECT_TRUE(!ec && race_pub.refresh_now());
    } else {
        ADD_FAILURE() << "async refresh did not scan the intermediate version";
    }
    attachment.run();
    EXPECT_FALSE(std::move(result).take_value());

    const auto before = race_init->find("hello.txt"), after = race_pub.snapshot()->find("hello.txt");
    EXPECT_TRUE(race_pub.generation() == 2U && race_pub.refresh_failures() == 0U && before && after && after->size_ == before->size_ && after->etag_ != before->etag_ && !race_pub.refresh_now());
}

TEST(Ruvia, document_root_publisher_mounts_independently_onto_standalone_router_and_http_server) {
    const ruvia::test::scoped_temp_directory dir("ruvia-router-document-root");
    const auto root = dir.path() / "www", asset = root / "asset.txt", sidecar = root / "asset.txt.gz";
    const std::string initial_body(4096, 'a'), updated_body(initial_body.size(), 'b');
    fs::create_directories(root);
    std::ofstream(asset, std::ios::binary | std::ios::trunc) << initial_body;
    const auto gzip = ruvia::encode_http_content(ruvia::http_content_coding::gzip, initial_body, {.max_encoded_bytes_ = initial_body.size()});
    ASSERT_TRUE(gzip);
    std::ofstream(sidecar, std::ios::binary).write(gzip->data(), static_cast<std::streamsize>(gzip->size()));
    const auto initial_time = fs::last_write_time(asset) - 2h;
    fs::last_write_time(asset, initial_time);
    fs::last_write_time(sidecar, initial_time + 1h);

    ruvia::static_root_publisher publisher({.root_ = root, .static_options_ = {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}}, .refresh_interval_ = std::nullopt, .precompress_gzip_ = true});
    ruvia::test::standalone_server_runner server(
        [&publisher](ruvia::router& r) {
        ruvia::static_root_publisher moved_src(publisher), moved_dst(std::move(moved_src));
        EXPECT_FALSE(moved_src.valid());
        EXPECT_THROW(r.set_static_root(moved_src), std::invalid_argument);
        struct api_controller final {
            static void routes(ruvia::routes& routes) {
                routes.get("/api/ping", &api_controller::ping);
            }

        private:
            ruvia::task<ruvia::http_response> ping(ruvia::buffered_context&) {
                co_return ruvia::response::text("pong");
            }
        };
        r.controller<api_controller>();
        r.set_static_root(std::move(moved_dst));
    },
        {.server_ = {.connection_scan_interval_ = 5ms, .compression_ = ruvia::compression_config{}}});

    decltype(auto) io = ruvia::test::new_test_io_context();
    const auto exchange_asset = [&](std::string_view enc) {
        return ruvia::test::exchange(io, server.endpoint(), "GET /asset.txt HTTP/1.1\r\nHost: a\r\nConnection: close\r\nAccept-Encoding: " + std::string(enc) + "\r\n\r\n");
    };
    const auto expect_gzip = [&](std::string_view expected) {
        const auto resp = exchange_asset("gzip, identity;q=0");
        const auto body_pos = resp.find("\r\n\r\n");
        ASSERT_TRUE(resp.starts_with("HTTP/1.1 200") && resp.find("\r\nContent-Encoding: gzip\r\n") != std::string::npos && body_pos != std::string::npos);
        const auto decoded = ruvia::decode_http_content(ruvia::http_content_coding::gzip, std::string_view(resp).substr(body_pos + 4), {.max_decoded_bytes_ = expected.size()});
        EXPECT_TRUE(decoded && *decoded == expected);
    };

    const auto ping = get_path(io, server.endpoint(), "/api/ping");
    EXPECT_TRUE(ping.starts_with("HTTP/1.1 200") && ping.ends_with("pong") && exchange_asset("identity").ends_with(initial_body) && get_path(io, server.endpoint(), "/missing.txt").starts_with("HTTP/1.1 404"));
    expect_gzip(initial_body);

    const auto staged = root / ".asset.txt.next";
    std::ofstream(staged, std::ios::binary | std::ios::trunc) << updated_body;
    fs::last_write_time(staged, initial_time + 2h);
    fs::rename(staged, asset);

    EXPECT_TRUE(exchange_asset("identity").ends_with(initial_body));
    expect_gzip(initial_body);
    EXPECT_TRUE(publisher.refresh_now() && exchange_asset("identity").ends_with(updated_body));
    expect_gzip(updated_body);
    server.shutdown();
}

}  // namespace document_root_refresh_test
