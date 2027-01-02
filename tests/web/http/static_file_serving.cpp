#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <condition_variable>
#include <mutex>
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "file/response_file.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/static_root.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace static_file_test {

namespace fs = std::filesystem;

template <typename root_type>
concept static_file_accepts_root = requires(ruvia::context& c, root_type&& root) { c.response().static_file(std::forward<root_type>(root), ruvia::static_file_response_options{}); };
static_assert(static_file_accepts_root<const ruvia::static_root_snapshot&>);
static_assert(!static_file_accepts_root<ruvia::static_root_snapshot>);
static_assert(!static_file_accepts_root<const ruvia::static_root_snapshot>);

[[nodiscard]] std::string read_file_slice(const ruvia::http_response_file_view& file) {
    std::ifstream in(fs::path(file.native_path()), std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open file response path");
    }
    in.seekg(static_cast<std::streamoff>(file.offset()));
    std::string body(static_cast<std::size_t>(file.length()), '\0');
    in.read(body.data(), static_cast<std::streamsize>(body.size()));
    if (static_cast<std::size_t>(in.gcount()) != body.size()) {
        throw std::runtime_error("short file slice");
    }
    return body;
}

[[nodiscard]] std::string response_bytes(const ruvia::http_response& r) {
    const auto f = ruvia::detail::response_file_view_from(r);
    return f ? read_file_slice(*f) : std::string(r.body());
}

void write_file(const fs::path& p, std::string_view bytes) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        throw std::runtime_error("write_file failed");
    }
}

[[nodiscard]] ruvia::test_request make_req(std::string_view method, std::string_view target, std::span<const ruvia::http_header_view> headers) {
    auto req = ruvia::test_request::method(method, target);
    for (const auto& h : headers) {
        req.append_header(h.name(), h.value());
    }
    return req;
}
[[nodiscard]] ruvia::test_request make_req(std::string_view method = "GET", std::string_view target = "/", std::initializer_list<ruvia::http_header_view> headers = {}) {
    return make_req(method, target, std::span<const ruvia::http_header_view>(headers.begin(), headers.size()));
}

template <typename fn_t>
decltype(auto) with_static(const ruvia::test_request& req, fn_t&& fn) {
    using res_t = typename std::invoke_result_t<fn_t, ruvia::context&>::value_type;
    std::optional<std::conditional_t<std::is_void_v<res_t>, bool, res_t>> out;
    std::exception_ptr err;
    (void)ruvia::test::with_context(req, [&](ruvia::context& c) -> ruvia::task<void> {
        try {
            if constexpr (std::is_void_v<res_t>) {
                co_await fn(c);
                out.emplace(true);
            } else {
                out.emplace(co_await fn(c));
            }
        } catch (...) {
            err = std::current_exception();
        }
        c.response().set(ruvia::response::text(""));
    });
    if (err) {
        std::rethrow_exception(err);
    }
    if constexpr (!std::is_void_v<res_t>) {
        return res_t(std::move(*out));
    }
}

[[nodiscard]] ruvia::http_response serve_static(const ruvia::static_root_snapshot& root, ruvia::static_file_response_options opts, const ruvia::test_request& req = make_req(), ruvia::response_options head = {}) {
    return with_static(req, [&](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        co_return co_await c.response().static_file(root, opts, head);
    });
}

[[nodiscard]] ruvia::http_response serve_direct(const ruvia::file_response_options& opts, const ruvia::test_request& req = make_req(), ruvia::response_options head = {}) {
    return with_static(req, [&](ruvia::context& c) -> ruvia::task<ruvia::http_response> {
        co_return co_await c.response().file(opts, head);
    });
}

TEST(Ruvia, static_root_mime_utf8_default_types_policies_lookup_and_option_validation) {
    // 1. Owned custom MIME, UTF-8 filenames/directories, and all 28 default media types.
    {
        const ruvia::test::scoped_temp_directory tmp("ruvia_static_types");
        const auto& dir = tmp.path();
        write_file(dir / "payload.custom-resource", "content");
        const auto ufile = fs::path(u8"\u6587\u6863-\U0001F4C4.txt");
        const auto udir = fs::path(u8"\u76EE\u5F55-\U0001F4C1");
        fs::create_directory(dir / udir);
        write_file(dir / ufile, "unicode-file-body");
        write_file(dir / udir / "index.html", "unicode-index-body");
        constexpr std::pair<std::string_view, std::string_view> types[]{
            {"apng", "image/apng"}, {"avif", "image/avif"}, {"bmp", "image/bmp"}, {"css", "text/css; charset=utf-8"}, {"cur", "image/vnd.microsoft.icon"}, {"eot", "application/vnd.ms-fontobject"}, {"gif", "image/gif"}, {"htm", "text/html; charset=utf-8"}, {"html", "text/html; charset=utf-8"}, {"ico", "image/vnd.microsoft.icon"}, {"jpeg", "image/jpeg"}, {"jpg", "image/jpeg"}, {"js", "text/javascript; charset=utf-8"}, {"json", "application/json; charset=utf-8"}, {"map", "application/json; charset=utf-8"}, {"mjs", "text/javascript; charset=utf-8"}, {"otf", "font/otf"}, {"png", "image/png"}, {"svg", "image/svg+xml"}, {"ttf", "font/ttf"}, {"txt", "text/plain; charset=utf-8"}, {"wasm", "application/wasm"}, {"webmanifest", "application/manifest+json; charset=utf-8"}, {"webp", "image/webp"}, {"woff", "font/woff"}, {"woff2", "font/woff2"}, {"xml", "text/xml; charset=utf-8"}, {"xsl", "text/xml; charset=utf-8"}
        };
        for (const auto& [ext, _] : types) {
            write_file(dir / ("file." + std::string(ext)), "body");
        }

        ruvia::static_root_options custom_opts{.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt};
        custom_opts.mime_types_.push_back({.extension_ = ".custom-resource", .content_type_ = "application/x-custom-resource-type"});
        ruvia::static_root_snapshot custom_root(dir, custom_opts);
        custom_opts.mime_types_.front().content_type_ = "application/x-changed";
        const auto custom_resp = serve_static(custom_root, {.relative_path_ = "payload.custom-resource"});
        EXPECT_EQ(custom_resp.header("Content-Type"), "application/x-custom-resource-type");

        ruvia::static_root_snapshot def_root(dir, {.index_file_ = "index.html", .resident_max_bytes_ = std::nullopt});
        for (const auto& [ext, ct] : types) {
            const std::string rel = "file." + std::string(ext);
            const auto r = serve_static(def_root, {.relative_path_ = rel});
            EXPECT_TRUE(r.status() == ruvia::http_status::ok && r.header("Content-Type") == ct) << ext;
        }
        for (const auto& [url, rel, body, ct] : {std::tuple{"/%E6%96%87%E6%A1%A3-%F0%9F%93%84.txt", "\xE6\x96\x87\xE6\xA1\xA3-\xF0\x9F\x93\x84.txt", "unicode-file-body", "text/plain; charset=utf-8"}, std::tuple{"/%E7%9B%AE%E5%BD%95-%F0%9F%93%81/", "\xE7\x9B\xAE\xE5\xBD\x95-\xF0\x9F\x93\x81/", "unicode-index-body", "text/html; charset=utf-8"}}) {
            const auto r = serve_static(def_root, {.relative_path_ = rel}, make_req("GET", url));
            EXPECT_TRUE(r.status() == ruvia::http_status::ok && r.header("Content-Type") == ct && r.has_external_body() && response_bytes(r) == body);
        }
    }

    // 2. File-type policies, lookup/resolve, hidden/escaping rejection, directory index (mixed separators & long names), and invalid option rejection.
    {
        const ruvia::test::scoped_temp_directory tmp("ruvia_static_policy");
        const auto& dir = tmp.path();
        constexpr std::string_view long_dir = "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz/nested-directory";
        fs::create_directories(dir / "docs");
        fs::create_directories(dir / "nested" / "dir");
        fs::create_directories(dir / long_dir);
        write_file(dir / "docs" / "index.html", "<h1>Hello</h1>");
        write_file(dir / "app.js", "console.log(1);");
        write_file(dir / "asset.custom", "custom");
        write_file(dir / ".env", "SECRET=1");
        write_file(dir / "nested" / "dir" / "directory-index-document.html", "short-index");
        write_file(dir / long_dir / "directory-index-document.html", "long-index");

        ruvia::static_root_snapshot def(dir, {.cache_control_ = "public, max-age=60"});
        EXPECT_EQ(def.entry_count(), 4U);
        EXPECT_TRUE(serve_static(def, {.relative_path_ = "app.js"}).status() == ruvia::http_status::ok && serve_static(def, {.relative_path_ = "asset.custom"}).status() != ruvia::http_status::ok);
        const auto js = def.find("app.js"), idx = def.resolve("docs/"), norm = def.resolve("docs\\index.html");
        ASSERT_TRUE(js && idx && norm);
        EXPECT_TRUE(js->size_ == 15U && js->cache_control_ == "public, max-age=60" && !js->etag_.empty() && idx->size_ == 14U && norm->etag_ == idx->etag_);
        for (const auto bad : {"app.js/", "app.js\\", "/docs/", "../app.js", ".env"}) {
            EXPECT_FALSE(def.resolve(bad).has_value()) << bad;
        }
        EXPECT_TRUE(!def.find("docs") && !def.find("docs\\index.html"));

        ruvia::static_root_snapshot all_r(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
        ruvia::static_root_snapshot only_r(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::only, .extensions_ = {".CUSTOM"}}});
        EXPECT_TRUE(serve_static(all_r, {.relative_path_ = "asset.custom"}).status() == ruvia::http_status::ok);
        EXPECT_TRUE(serve_static(only_r, {.relative_path_ = "asset.custom"}).status() == ruvia::http_status::ok && serve_static(only_r, {.relative_path_ = "app.js"}).status() != ruvia::http_status::ok);

        // No index -> 403; configured index resolves root, mixed separators & long directory names.
        ruvia::static_root_snapshot no_idx(dir, {.index_file_ = "", .file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
        EXPECT_EQ(serve_static(no_idx, {.relative_path_ = ""}).status(), ruvia::http_status::forbidden);
        write_file(dir / "index.html", "<h1>i</h1>");
        ruvia::static_root_snapshot with_idx(dir, {.index_file_ = "index.html", .file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
        EXPECT_EQ(serve_static(with_idx, {.relative_path_ = ""}).status(), ruvia::http_status::ok);

        ruvia::static_root_snapshot long_idx(dir, {.index_file_ = "directory-index-document.html", .resident_max_bytes_ = 64, .resident_budget_bytes_ = 128});
        for (const auto& [p, exp] : {std::pair{"nested/dir", "short-index"}, std::pair{"nested\\dir", "short-index"}, std::pair{"abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz\\nested-directory\\", "long-index"}}) {
            const auto r = serve_static(long_idx, {.relative_path_ = p});
            EXPECT_TRUE(r.status() == ruvia::http_status::ok && r.body() == exp) << p;
        }

        // Invalid options rejected at construction.
        using namespace std::string_view_literals;
        const auto rejects = [&](ruvia::static_root_options o) {
            EXPECT_THROW((void)ruvia::static_root_snapshot(dir, std::move(o)), std::invalid_argument);
        };
        rejects({.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::only}});
        for (const std::string_view ext : {"", ".", "..", "a/b", "a\\b"}) {
            rejects({.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::only, .extensions_ = {std::string(ext)}}});
            rejects({.mime_types_ = {{.extension_ = ext, .content_type_ = "text/plain"}}});
        }
        rejects({.cache_control_ = " private"});
        rejects({.cache_control_ = R"(public, max-age="60")"});
        rejects({.cache_control_ = "only-if-cached"});
        rejects({.default_content_type_ = "text plain"});
        rejects({.default_content_type_ = "text/plain "});
        rejects({.mime_types_ = {{.extension_ = ".custom", .content_type_ = "\ttext/plain"}}});
        rejects({.mime_types_ = {{.extension_ = ".custom", .content_type_ = "text plain"}}});
        rejects({.mime_types_ = {{.extension_ = "CUSTOM", .content_type_ = "application/x-1"}, {.extension_ = ".custom", .content_type_ = "application/x-2"}}});
        rejects({.index_file_ = "data.custom\0suffix"sv});
        rejects({.dotfiles_ = std::bit_cast<ruvia::static_dotfile_policy>(std::uint8_t{42})});
        rejects({.range_requests_ = std::bit_cast<ruvia::static_range_request_policy>(std::uint8_t{42})});
        rejects({.response_validators_ = std::bit_cast<ruvia::static_response_validator_policy>(std::uint8_t{42})});
        rejects({.resident_max_bytes_ = 0});
        rejects({.resident_budget_bytes_ = 0});
        rejects({.resident_max_bytes_ = 64, .resident_budget_bytes_ = 32});
        for (const auto* prefix : {"api", "/a%2fb", "/a%5Cb", "/a%00b", "/bad%", "/%2e%2e/private", "/api//v1"}) {
            rejects({.spa_fallback_file_ = "index.html", .spa_fallback_exclude_prefixes_ = {prefix}});
        }
    }
}

TEST(Ruvia, static_root_spa_exclusions_match_decoded_path_segments_once) {
    const ruvia::test::scoped_temp_directory tmp("ruvia-spa-paths");
    write_file(tmp.path() / "index.html", "homepage");
    const ruvia::static_root_publisher publisher({
        .root_ = tmp.path(),
        .static_options_ = {.spa_fallback_file_ = "index.html", .spa_fallback_exclude_prefixes_ = {"/%61pi/", "/one%20two", "/plus+sign", "/%2566oo"}},
        .refresh_interval_ = std::nullopt,
    });
    ruvia::test::standalone_server_runner server([&publisher](ruvia::router& routes) {
        routes.set_static_root(publisher);
    });
    decltype(auto) io = ruvia::test::new_test_io_context();
    const auto get = [&server, &io](std::string path) {
        return ruvia::test::exchange(io, server.endpoint(), "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nAccept: text/html\r\nConnection: close\r\n\r\n");
    };
    for (const auto* path : {"/api", "/%61pi/users", "/api/users?tab=result", "/one%20two/users", "/plus%2Bsign", "/%2566oo/set"}) {
        EXPECT_TRUE(get(path).starts_with("HTTP/1.1 404 ")) << path;
    }
    for (const auto* path : {"/apix", "/%2561pi/users", "/plus%20sign", "/foo/set"}) {
        EXPECT_TRUE(get(path).ends_with("\r\n\r\nhomepage")) << path;
    }
    server.finish();
}

TEST(Ruvia, static_root_async_open_cold_task_lifetimes_and_resident_storage) {
    const ruvia::test::scoped_temp_directory tmp1("ruvia_static_life1"), tmp2("ruvia_static_life2");
    const auto &dir = tmp1.path(), &other = tmp2.path();
    constexpr std::string_view payload = "cold-task-survives-local-root-move-and-destruction";
    write_file(dir / "payload.txt", payload);
    write_file(other / "payload.txt", "different-root-payload");
    write_file(dir / "asset.custom", "custom-payload");
    write_file(dir / "home.html", "<h1>home</h1>");
    write_file(dir / "plain.unknown", "raw-bytes");
    const std::string resident_body(4096, 'r');
    const auto rdir = dir / "resident-only";
    fs::create_directory(rdir);
    write_file(rdir / "resident.txt", resident_body);

    // 1. Cold static_file tasks survive root move, overwrite, and destruction (resident & file-backed); resident bytes shared beyond root lifetime.
    for (const bool resident : {true, false}) {
        with_static(make_req(), [&, resident](ruvia::context& c) -> ruvia::task<void> {
            const auto make_opts = [resident] {
                ruvia::static_root_options o{.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}};
                if (!resident) {
                    o.resident_max_bytes_ = std::nullopt;
                    o.resident_budget_bytes_ = std::nullopt;
                }
                return o;
            };
            auto r1 = co_await ruvia::static_root_snapshot::open_async(dir, make_opts());
            auto t1 = c.response().static_file(r1, {.relative_path_ = "payload.txt", .content_type_ = "text/plain"});
            auto moved = std::move(r1);
            EXPECT_FALSE(r1.valid());
            moved = co_await ruvia::static_root_snapshot::open_async(other, make_opts());
            const auto resp1 = co_await std::move(t1);
            EXPECT_TRUE(resp1.status() == ruvia::http_status::ok && resp1.has_external_body() == !resident && response_bytes(resp1) == payload);

            std::optional<ruvia::task<ruvia::http_response>> t2;
            {
                auto eph = co_await ruvia::static_root_snapshot::open_async(dir, make_opts());
                t2.emplace(c.response().static_file(eph, {.relative_path_ = "payload.txt", .content_type_ = "text/plain"}));
            }
            const auto resp2 = co_await std::move(*t2);
            EXPECT_TRUE(resp2.status() == ruvia::http_status::ok && resp2.has_external_body() == !resident && response_bytes(resp2) == payload);
        });
    }

    // 2. open_async owns borrowed options before await, validates synchronously, and resident responses share bytes beyond root lifetime.
    with_static(make_req(), [&](ruvia::context& c) -> ruvia::task<void> {
        std::optional<ruvia::task<ruvia::static_root_snapshot>> pending;
        {
            std::string cc = "public, max-age=3600", idx = "home.html", dt = "application/x-fallback", ext = ".custom", mime = "application/x-custom-asset";
            ruvia::static_root_options o{.cache_control_ = cc, .index_file_ = idx, .default_content_type_ = dt, .file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}};
            o.mime_types_.push_back({.extension_ = ext, .content_type_ = mime});
            pending.emplace(ruvia::static_root_snapshot::open_async(dir, std::move(o)));
            cc.assign(64, 'x');
            idx.assign(64, 'y');
            dt.assign(64, 'z');
            ext.assign(64, 'w');
            mime.assign(64, 'v');
        }
        const auto root = co_await std::move(*pending);
        const auto m1 = root.find("asset.custom"), m2 = root.find("plain.unknown"), m3 = root.resolve("");
        EXPECT_TRUE(m1 && m2 && m3);
        if (m1 && m2 && m3) {
            EXPECT_TRUE(m1->content_type_ == "application/x-custom-asset" && m1->cache_control_ == "public, max-age=3600" && m2->content_type_ == "application/x-fallback" && m3->size_ == 13U);
        }

        EXPECT_THROW((void)ruvia::static_root_snapshot::open_async(dir, {.cache_control_ = "public\r\nX-Injected: 1"}), std::invalid_argument);
        auto bad_p = dir.native();
        bad_p.push_back(fs::path::value_type{});
        bad_p.push_back('x');
        EXPECT_THROW((void)ruvia::static_root_snapshot::open_async(bad_p), std::invalid_argument);

        // Resident sharing + take_body after root destruction; file() & static_file() own borrowed options before returning.
        std::optional<ruvia::http_response> retained;
        {
            const auto rr = co_await ruvia::static_root_snapshot::open_async(rdir, {.resident_max_bytes_ = resident_body.size(), .resident_budget_bytes_ = resident_body.size()});
            retained.emplace(co_await c.response().static_file(rr, {.relative_path_ = "resident.txt"}));
            const auto r2 = co_await c.response().static_file(rr, {.relative_path_ = "resident.txt"});
            EXPECT_TRUE(retained->has_fixed_representation() && !retained->has_external_body() && r2.body().data() == retained->body().data());
        }
        EXPECT_EQ(retained->body(), resident_body);
        EXPECT_TRUE(std::move(*retained).take_body() == resident_body && retained->body().empty());

        std::optional<ruvia::task<ruvia::http_response>> fp, ft, fr;
        {
            auto p = dir / "payload.txt";
            const auto u8 = p.u8string();
            std::string txt(reinterpret_cast<const char*>(u8.data()), u8.size()), pt("text/x-p"), tt("text/x-t"), rel("payload.txt"), rt("text/x-r");
            fp.emplace(c.response().file({.path_ = p, .content_type_ = pt}));
            ft.emplace(c.response().file({.path_ = txt, .content_type_ = tt}));
            fr.emplace(c.response().static_file(root, {.relative_path_ = rel, .content_type_ = rt}));
            p = dir / "missing.txt";
            txt.assign(txt.size(), 'x');
            pt.assign(pt.size(), 'x');
            tt.assign(tt.size(), 'x');
            rel.assign(rel.size(), 'x');
            rt.assign(rt.size(), 'x');
        }
        const auto rp = co_await std::move(*fp), rt2 = co_await std::move(*ft), rr2 = co_await std::move(*fr);
        EXPECT_TRUE(rp.header("Content-Type") == "text/x-p" && response_bytes(rp) == payload);
        EXPECT_TRUE(rt2.header("Content-Type") == "text/x-t" && response_bytes(rt2) == payload);
        EXPECT_TRUE(rr2.header("Content-Type") == "text/x-r" && response_bytes(rr2) == payload);
    });

    // 3. Retired explicit blocking pool rejected with pool_stopped at await.
    ruvia::worker_pool loops({.worker_count_ = 1});
    loops.start();
    const auto loop = loops.worker(0);
    const ruvia::blocking_pool_options bopts{.thread_count_ = 1, .queue_capacity_ = 1};
    std::optional<ruvia::blocking_pool> pool(std::in_place, bopts);
    auto pend = loop.submit([](ruvia::blocking_pool& p, fs::path dir_p) -> ruvia::task<ruvia::task<ruvia::static_root_snapshot>> {
        co_return ruvia::static_root_snapshot::open_async(p, std::move(dir_p));
    }(*pool, dir))
                    .take_value()
                    .take_value();
    pool.emplace(bopts);
    try {
        (void)loop.submit(std::move(pend)).take_value().take_value();
        FAIL();
    } catch (const ruvia::blocking_operation_rejected& e) {
        EXPECT_EQ(e.status(), ruvia::blocking_status::pool_stopped);
    }
    loops.join();
}

TEST(Ruvia, file_digests_follow_the_selected_representation_and_actual_content) {
    const ruvia::test::scoped_temp_directory dir("ruvia_file_digests");
    const auto path = dir.path() / "item.txt";
    write_file(path, "0123456789");
    const auto coded_bytes = ruvia::encode_http_content(ruvia::http_content_coding::gzip, "0123456789", {.max_encoded_bytes_ = 128});
    ASSERT_TRUE(coded_bytes);
    const auto sidecar = dir.path() / "item.txt.gz";
    write_file(sidecar, *coded_bytes);
    fs::last_write_time(sidecar, fs::last_write_time(path) + std::chrono::hours(1));
    const ruvia::static_root_snapshot root(dir.path(), {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    constexpr std::array fields{ruvia::http_header_view{"Content-Digest", "custom=:YWJj:"}, ruvia::http_header_view{"cONTENT-md5", "YWJj"}, ruvia::http_header_view{"Repr-Digest", "custom=:YWJj:"}, ruvia::http_header_view{"Digest", "SHA-256=YWJj"}, ruvia::http_header_view{"X-Trace", "kept"}, ruvia::http_header_view{"content-length", "10"}};
    const ruvia::response_options head{.headers_ = fields};
    const auto check = [](const ruvia::http_response& response, ruvia::http_status_code status, bool content, bool representation) {
        EXPECT_EQ(response.status(), status);
        EXPECT_EQ(response.header("X-Trace"), "kept");
        if (!content && status != ruvia::http_status::ok) {
            EXPECT_FALSE(response.header("Content-Length"));
        }
        EXPECT_EQ(response.header("Content-Digest").has_value(), content);
        EXPECT_EQ(response.header("Content-MD5").has_value(), content);
        EXPECT_EQ(response.header("Repr-Digest").has_value(), representation);
        EXPECT_EQ(response.header("Digest").has_value(), representation);
    };
    for (const bool indexed : {false, true}) {
        const auto serve = [&](const ruvia::test_request& request) {
            return indexed ? serve_static(root, {.relative_path_ = "item.txt", .negotiate_precompressed_ = false}, request, head) : serve_direct({.path_ = path}, request, head);
        };
        check(serve(make_req()), ruvia::http_status::ok, true, true);
        check(serve(make_req("GET", "/", {{"Range", "items=1-2"}})), ruvia::http_status::ok, true, true);
        check(serve(make_req("GET", "/", {{"Range", "bytes=0-9"}})), ruvia::http_status::partial_content, true, true);
        check(serve(make_req("HEAD")), ruvia::http_status::ok, false, true);
        check(serve(make_req("GET", "/", {{"If-None-Match", "*"}})), ruvia::http_status::not_modified, false, false);
        check(serve(make_req("GET", "/", {{"Range", "bytes=10-"}})), ruvia::http_status::range_not_satisfiable, false, false);
        for (const auto range : {"bytes=1-2", "bytes=1-2,7-8"}) {
            check(serve(make_req("GET", "/", {{"Range", range}})), ruvia::http_status::partial_content, false, true);
        }
    }
    const auto coded = serve_static(root, {.relative_path_ = "item.txt", .negotiate_precompressed_ = true}, make_req("GET", "/", {{"Accept-Encoding", "gzip, identity;q=0"}}), head);
    ASSERT_EQ(coded.header("Content-Encoding"), "gzip");
    EXPECT_FALSE(coded.header("Content-Length"));
    check(coded, ruvia::http_status::ok, false, false);

    // The 416 error body is empty, not a gzip stream of the selected file.
    constexpr std::array file_fields{ruvia::http_header_view{"Content-Encoding", "gzip"}, ruvia::http_header_view{"Content-Type", "text/plain"}, ruvia::http_header_view{"Content-Language", "en"}, ruvia::http_header_view{"Content-Location", "/item.txt.gz"}, ruvia::http_header_view{"Content-Disposition", "attachment"}};
    const auto unsatisfied = serve_direct({.path_ = sidecar}, make_req("GET", "/", {{"Accept-Encoding", "gzip"}, {"Range", "bytes=999-"}}), {.headers_ = file_fields});
    ASSERT_EQ(unsatisfied.status(), ruvia::http_status::range_not_satisfiable);
    EXPECT_EQ(unsatisfied.header("Content-Range"), "bytes */" + std::to_string(coded_bytes->size()));
    EXPECT_FALSE(unsatisfied.header("Content-Encoding") || unsatisfied.header("Content-Type") || unsatisfied.header("Content-Language"));
    EXPECT_FALSE(unsatisfied.header("Content-Location") || unsatisfied.header("Content-Disposition"));
}

TEST(Ruvia, static_file_preconditions_use_the_selected_coded_bytes) {
    const ruvia::test::scoped_temp_directory dir("ruvia_static_etags");
    const std::string plain(2048, 'a');
    write_file(dir.path() / "asset.txt", plain);
    const ruvia::static_root_publisher publisher({.root_ = dir.path(), .refresh_interval_ = std::nullopt, .precompress_gzip_ = true});
    const auto root = publisher.snapshot();
    const ruvia::static_file_response_options opts{.relative_path_ = "asset.txt", .negotiate_precompressed_ = true};
    constexpr std::string_view original = "\"published\"";
    constexpr std::array fields{ruvia::http_header_view{"ETag", original}};
    const auto serve = [&](std::initializer_list<ruvia::http_header_view> headers) {
        return serve_static(*root, opts, make_req("GET", "/", headers), {.headers_ = fields});
    };
    const auto identity = serve({{"Accept-Encoding", "identity"}});
    ASSERT_EQ(identity.header("ETag"), original);
    EXPECT_EQ(response_bytes(identity), plain);

    constexpr ruvia::http_header_view gzip{"Accept-Encoding", "gzip, identity;q=0"};
    const auto coded = serve({gzip, {"If-None-Match", original}});
    ASSERT_EQ(coded.status(), ruvia::http_status::ok);
    ASSERT_EQ(coded.header("Content-Encoding"), "gzip");
    const auto tag = coded.header("ETag").value_or("");
    ASSERT_TRUE(tag.starts_with('"') && tag != original);
    EXPECT_EQ(serve({gzip, {"If-Match", original}}).status(), ruvia::http_status::precondition_failed);
    const auto revalidated = serve({gzip, {"If-None-Match", tag}});
    EXPECT_EQ(revalidated.status(), ruvia::http_status::not_modified);
    EXPECT_EQ(revalidated.header("ETag"), tag);

    constexpr ruvia::http_header_view range{"Range", "bytes=0-1"};
    const auto full = serve({gzip, range, {"If-Range", original}});
    EXPECT_EQ(full.status(), ruvia::http_status::ok);
    EXPECT_EQ(full.body(), coded.body());
    const auto resumed = serve({gzip, range, {"If-Range", tag}});
    EXPECT_EQ(resumed.status(), ruvia::http_status::partial_content);
    EXPECT_EQ(resumed.header("ETag"), tag);
    EXPECT_EQ(resumed.header("Content-Range"), "bytes 0-1/" + std::to_string(coded.body().size()));
    EXPECT_EQ(resumed.body(), coded.body().substr(0, 2));

    constexpr std::array weak{ruvia::http_header_view{"ETag", "W/\"published\""}};
    const auto shared = serve_static(*root, opts, make_req("GET", "/", {gzip, {"If-None-Match", original}}), {.headers_ = weak});
    EXPECT_EQ(shared.status(), ruvia::http_status::not_modified);
    EXPECT_EQ(shared.header("ETag"), "W/\"published\"");

    const auto sidecar = dir.path() / "asset.txt.gz";
    write_file(sidecar, coded.body());
    fs::last_write_time(sidecar, fs::last_write_time(dir.path() / "asset.txt") + std::chrono::hours(1));
    const ruvia::static_root_snapshot disk(dir.path(), {.response_validators_ = ruvia::static_response_validator_policy::omit, .resident_max_bytes_ = std::nullopt});
    const auto untagged = serve_static(disk, opts, make_req("GET", "/", {gzip, range, {"If-Range", original}}), {.headers_ = fields});
    EXPECT_EQ(untagged.status(), ruvia::http_status::ok);
    EXPECT_FALSE(untagged.header("ETag"));
    EXPECT_EQ(response_bytes(untagged), coded.body());
}

TEST(Ruvia, static_file_declared_coding_selects_only_the_original_file) {
    const ruvia::test::scoped_temp_directory dir("ruvia_static_encoded");
    const auto gzip = ruvia::encode_http_content(ruvia::http_content_coding::gzip, "published bytes", {.max_encoded_bytes_ = 128});
    ASSERT_TRUE(gzip);
    const auto nested = ruvia::encode_http_content(ruvia::http_content_coding::brotli, *gzip, {.max_encoded_bytes_ = 128});
    ASSERT_TRUE(nested);
    const auto file = dir.path() / "packed.txt", sidecar = dir.path() / "packed.txt.br";
    write_file(file, *gzip);
    write_file(sidecar, *nested);
    fs::last_write_time(file, fs::last_write_time(sidecar) - std::chrono::hours(1));
    const ruvia::static_root_snapshot root(dir.path());
    constexpr std::array fields{ruvia::http_header_view{"Content-Encoding", "gzip"}, ruvia::http_header_view{"ETag", "\"packed\""}};
    const auto serve = [&](std::string_view accepted) {
        return serve_static(root, {.relative_path_ = "packed.txt", .negotiate_precompressed_ = true}, make_req("GET", "/", {{"Accept-Encoding", accepted}}), {.headers_ = fields});
    };
    const auto fixed = serve("br, gzip;q=0.5, identity;q=0");
    EXPECT_EQ(fixed.status(), ruvia::http_status::ok);
    EXPECT_EQ(fixed.header("Content-Encoding"), "gzip");
    EXPECT_EQ(fixed.header("ETag"), "\"packed\"");
    EXPECT_EQ(response_bytes(fixed), *gzip);
    EXPECT_EQ(serve("gzip, identity;q=0").status(), ruvia::http_status::ok);
    EXPECT_EQ(serve("br, gzip;q=0").status(), ruvia::http_status::not_acceptable);
}

TEST(Ruvia, static_file_ranges_status_precedence_error_heads_and_vary) {
    const ruvia::test::scoped_temp_directory tmp("ruvia_static_ranges");
    const auto& dir = tmp.path();
    write_file(dir / "data.txt", std::string(100, 'a'));
    write_file(dir / "digits.txt", "0123456789");
    write_file(dir / "empty.txt", "");
    write_file(dir / "app.js", "console.log('ok');");

    const ruvia::static_root_snapshot root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt});
    const ruvia::static_root_snapshot res_root(dir, {.resident_max_bytes_ = 10, .resident_budget_bytes_ = 10});

    // 1. Range status & Content-Range matrix (including caller Content-Range override, HEAD, empty file).
    const std::array caller_cr{ruvia::http_header_view{"Content-Range", "bytes 0-0/9"}};
    struct range_case final {
        std::string_view method_, file_, range_;
        bool caller_hdr_;
        ruvia::http_status_code status_;
        std::string_view cr_;
    };
    constexpr range_case cases[]{
        {"GET", "data.txt", "bytes=0-4", false, ruvia::http_status::partial_content, "bytes 0-4/100"},
        {"GET", "data.txt", "bytes=0-9,20-29", false, ruvia::http_status::partial_content, ""},
        {"GET", "data.txt", "bytes=1000-2000", false, ruvia::http_status::range_not_satisfiable, "bytes */100"},
        {"GET", "data.txt", "bytes=5-9", true, ruvia::http_status::partial_content, "bytes 5-9/100"},
        {"GET", "data.txt", "bytes=1000-2000", true, ruvia::http_status::range_not_satisfiable, "bytes */100"},
        {"GET", "data.txt", "bytes=0-9,20-29", true, ruvia::http_status::partial_content, ""},
        {"GET", "data.txt", "items=0-9", false, ruvia::http_status::ok, ""},
        {"GET", "data.txt", "bytes=abc", false, ruvia::http_status::ok, ""},
        {"GET", "data.txt", "Bytes=5-9", false, ruvia::http_status::partial_content, "bytes 5-9/100"},
        {"HEAD", "data.txt", "bytes=0-4", false, ruvia::http_status::ok, ""},
        {"GET", "empty.txt", "bytes=0-0", false, ruvia::http_status::range_not_satisfiable, "bytes */0"},
        {"GET", "empty.txt", "bytes=-1", false, ruvia::http_status::ok, ""},
    };
    for (const auto& tc : cases) {
        const auto r = serve_static(root, {.relative_path_ = tc.file_, .content_type_ = "text/plain"}, make_req(tc.method_, "/", {{"Range", tc.range_}}), tc.caller_hdr_ ? ruvia::response_options{.headers_ = caller_cr} : ruvia::response_options{});
        EXPECT_TRUE(r.status() == tc.status_ && r.header("Content-Range").value_or("") == tc.cr_) << tc.range_;
    }

    // 2. Resident disjoint multipart ranges.
    const std::array ct_hdr{ruvia::http_header_view{"Content-Type", "text/plain; charset=utf-8"}};
    const auto mr = serve_static(res_root, {.relative_path_ = "digits.txt", .content_type_ = "text/plain"}, make_req("GET", "/", {{"Range", "bytes=6-8,1-2"}}), {.headers_ = ct_hdr});
    const auto mtype = mr.header("Content-Type");
    ASSERT_TRUE(mr.status() == ruvia::http_status::partial_content && mr.has_fixed_representation() && !mr.has_segmented_body() && !mr.header("Content-Range").has_value() && mtype && mtype->starts_with("multipart/byteranges; boundary="));
    const auto bnd = "--" + std::string(mtype->substr(31));
    EXPECT_EQ(mr.body(), bnd + "\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Range: bytes 6-8/10\r\n\r\n678\r\n" + bnd + "\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Range: bytes 1-2/10\r\n\r\n12\r\n" + bnd + "--\r\n");

    // If-Range omits redundant metadata, including explicit file fields,
    // but keeps Content-Location and the selected type in multipart parts.
    constexpr std::array metadata{ruvia::http_header_view{"ETag", R"("digits")"}, ruvia::http_header_view{"Last-Modified", "Sun, 06 Nov 1994 08:49:37 GMT"}, ruvia::http_header_view{"Content-Language", "en"}, ruvia::http_header_view{"Content-Location", "/digits.txt"}, ruvia::http_header_view{"Content-Type", "text/x-digits"}};
    for (const std::string_view range : {"bytes=1-2", "bytes=1-2,6-8"}) {
        const auto partial = serve_static(res_root, {.relative_path_ = "digits.txt"}, make_req("GET", "/", {{"Range", range}, {"If-Range", R"("digits")"}}), {.headers_ = metadata});
        ASSERT_EQ(partial.status(), ruvia::http_status::partial_content);
        EXPECT_FALSE(partial.header("Last-Modified") || partial.header("Content-Language"));
        EXPECT_EQ(partial.header("Content-Location"), "/digits.txt");
        EXPECT_EQ(partial.header("ETag"), R"("digits")");
        if (range == "bytes=1-2") {
            EXPECT_EQ(partial.header("Content-Range"), "bytes 1-2/10");
            EXPECT_FALSE(partial.header("Content-Type"));
            EXPECT_EQ(partial.body(), "12");
        } else {
            EXPECT_FALSE(partial.header("Content-Range"));
            EXPECT_TRUE(partial.header("Content-Type").value_or("").starts_with("multipart/byteranges; boundary="));
            EXPECT_NE(partial.body().find("\r\nContent-Type: text/x-digits\r\n"), std::string_view::npos);
        }
    }

    // 3. Explicit non-200 normal status bypasses conditions/ranges; error responses drop success head; invalid head throws.
    const auto digits_p = dir / "digits.txt", missing_p = dir / "missing.txt", app_p = dir / "app.js";
    const std::array ctx_h{ruvia::http_header_view{"X-Context", "preserved"}};
    for (const auto& [st, cond] : {std::pair{ruvia::http_status::not_found, ruvia::http_header_view{"If-None-Match", "*"}}, std::pair{ruvia::http_status::temporary_redirect, ruvia::http_header_view{"If-Match", "\"diff\""}}, std::pair{ruvia::http_status::created, ruvia::http_header_view{"Range", "bytes=0-1"}}}) {
        for (const bool indexed : {false, true}) {
            const auto r = indexed ? serve_static(root, {.relative_path_ = "digits.txt"}, make_req("GET", "/", {cond}), {.status_ = st, .headers_ = ctx_h}) : serve_direct({.path_ = digits_p}, make_req("GET", "/", {cond}), {.status_ = st, .headers_ = ctx_h});
            EXPECT_TRUE(r.status() == st && r.header("X-Context") == "preserved" && !r.header("Content-Range").has_value() && r.external_body() && r.external_body()->length_ == 10U);
        }
    }
    const std::array oct_h{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    const ruvia::response_options created_h{.status_ = ruvia::http_status::created, .headers_ = oct_h};
    EXPECT_EQ(serve_direct({.path_ = digits_p}, make_req(), created_h).status(), ruvia::http_status::created);
    const auto err_f = serve_direct({.path_ = ""}, make_req(), created_h);
    const auto err_s = serve_static(root, {.relative_path_ = "./digits.txt"}, make_req(), created_h);
    EXPECT_TRUE(err_f.status() == ruvia::http_status::not_found && err_f.header("Content-Type") != "application/octet-stream");
    EXPECT_TRUE(err_s.status() == ruvia::http_status::forbidden && err_s.header("Content-Type") != "application/octet-stream");
    EXPECT_EQ(serve_direct({.path_ = missing_p}, make_req(), created_h).status(), ruvia::http_status::not_found);
    EXPECT_EQ(serve_static(root, {.relative_path_ = "missing.txt"}, make_req(), created_h).status(), ruvia::http_status::not_found);
    with_static(make_req(), [&](ruvia::context& c) -> ruvia::task<void> {
        EXPECT_THROW((void)c.response().file({.path_ = ""}, {.status_ = ruvia::http_status::continue_}), std::invalid_argument);
        EXPECT_THROW((void)c.response().static_file(root, {.relative_path_ = "missing.txt"}, {.status_ = ruvia::http_status::continue_}), std::invalid_argument);
        co_return;
    });

    // 4. Vary: Accept-Encoding on static_file (and merge with Vary: Origin), absent on context::file.
    const auto sf = serve_static(root, {.relative_path_ = "app.js", .content_type_ = "text/javascript"});
    EXPECT_TRUE(sf.status() == ruvia::http_status::ok && sf.header("Vary").value_or("").find("Accept-Encoding") != std::string_view::npos && !sf.header("Content-Encoding").has_value());
    const std::array vary_origin{ruvia::http_header_view{"Vary", "Origin"}};
    const auto merged = serve_static(root, {.relative_path_ = "app.js", .content_type_ = "text/javascript"}, make_req(), {.headers_ = vary_origin});
    EXPECT_TRUE(merged.header("Vary").value_or("").find("Origin") != std::string_view::npos && merged.header("Vary").value_or("").find("Accept-Encoding") != std::string_view::npos);
    const auto df = serve_direct({.path_ = app_p});
    EXPECT_TRUE(df.status() == ruvia::http_status::ok && !df.header("Vary").has_value() && df.header("Content-Type") == "text/javascript; charset=utf-8" && df.external_body() && df.external_body()->length_ == 18U);
}

TEST(Ruvia, static_file_traversal_utf8_borrowed_paths_and_os_guards) {
    const ruvia::test::scoped_temp_directory tmp("ruvia_static_security");
    const auto& dir = tmp.path();
    write_file(dir / "my report.txt", std::string(20, 'z'));
    fs::create_directories(dir / "sub");
    write_file(dir / "sub" / "inner.txt", "inner");
    const ruvia::static_root_snapshot root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});

    // 1. Decoded path semantics & traversal/dot/NUL rejection.
    for (const auto& [p, st] : {
             std::pair{"my report.txt", ruvia::http_status::ok}, std::pair{"my%20report.txt", ruvia::http_status::not_found}, std::pair{"sub%2Finner.txt", ruvia::http_status::not_found}, std::pair{"sub/inner.txt", ruvia::http_status::ok}, std::pair{"sub\\inner.txt", ruvia::http_status::ok}, std::pair{"../etc/passwd", ruvia::http_status::forbidden}, std::pair{"sub/../../etc", ruvia::http_status::forbidden}, std::pair{"sub\\..\\..\\etc", ruvia::http_status::forbidden}, std::pair{"sub/../my report.txt", ruvia::http_status::forbidden}, std::pair{"sub\\..\\my report.txt", ruvia::http_status::forbidden}, std::pair{"./my report.txt", ruvia::http_status::forbidden}, std::pair{"sub/./inner.txt", ruvia::http_status::forbidden}, std::pair{"sub/inner.txt/..", ruvia::http_status::forbidden}, std::pair{".", ruvia::http_status::forbidden}, std::pair{"sub//inner.txt", ruvia::http_status::forbidden}
         }) {
        EXPECT_EQ(serve_static(root, {.relative_path_ = p, .content_type_ = "text/plain"}).status(), st) << p;
    }
    EXPECT_EQ(serve_static(root, {.relative_path_ = std::string_view("my\0report.txt", 13)}).status(), ruvia::http_status::forbidden);

    // 2. context::file borrowed UTF-8 / NUL / invalid UTF-8 paths.
    const auto cafe = dir / fs::path(u8"caf\u00e9.txt");
    write_file(cafe, "borrowed");
    const auto u8 = cafe.u8string();
    const std::string text(reinterpret_cast<const char*>(u8.data()), u8.size());
    const std::string padded = text + "-extra";
    const std::string with_nul = text + std::string(1, '\0') + "x";
    auto native_nul = cafe.native();
    native_nul.push_back(fs::path::value_type{});
    native_nul.push_back(static_cast<fs::path::value_type>('x'));
    const fs::path path_nul(std::move(native_nul));
    const std::string bad_utf8 = text + "\xff";
    with_static(make_req(), [&](ruvia::context& c) -> ruvia::task<void> {
        for (const ruvia::borrowed_file_path bp : {ruvia::borrowed_file_path(text), ruvia::borrowed_file_path(std::string_view(padded).substr(0, text.size())), ruvia::borrowed_file_path(text.c_str()), ruvia::borrowed_file_path(ruvia::borrowed_text(text)), ruvia::borrowed_file_path(cafe)}) {
            const auto r = co_await c.response().file({.path_ = bp});
            EXPECT_TRUE(r.status() == ruvia::http_status::ok && r.external_body() && r.external_body()->length_ == 8U);
        }
        for (const ruvia::borrowed_file_path bp : {ruvia::borrowed_file_path(with_nul), ruvia::borrowed_file_path(path_nul), ruvia::borrowed_file_path(""), ruvia::borrowed_file_path(nullptr), ruvia::borrowed_file_path{}, ruvia::borrowed_file_path(bad_utf8)}) {
            EXPECT_EQ((co_await c.response().file({.path_ = bp})).status(), ruvia::http_status::not_found);
        }
#if defined(__linux__)
        const fs::path native_bad(bad_utf8);
        write_file(native_bad, "native");
        EXPECT_EQ((co_await c.response().file({.path_ = native_bad})).status(), ruvia::http_status::ok);
#endif
    });

#if defined(__linux__)
    // 3. Linux FIFO is rejected without blocking the worker.
    const auto fifo = dir / "pipe.txt";
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    std::mutex mtx;
    std::condition_variable cv;
    bool served = false, rescued = false;
    std::thread rescuer([&] {
        std::unique_lock lk(mtx);
        if (cv.wait_for(lk, std::chrono::seconds(5), [&served] {
            return served;
        })) {
            return;
        }
        rescued = true;
        lk.unlock();
        if (const int fd = ::open(fifo.c_str(), O_WRONLY | O_CLOEXEC); fd >= 0) {
            ::close(fd);
        }
    });
    const auto fifo_st = serve_direct({.path_ = fifo}).status();
    {
        std::lock_guard lk(mtx);
        served = true;
    }
    cv.notify_one();
    rescuer.join();
    EXPECT_TRUE(!rescued && fifo_st == ruvia::http_status::not_found);
#endif

#if !defined(_WIN32)
    // 4. POSIX symlink swap after indexing is refused even for a hard-linked identical file.
    const auto rdir = dir / "sym_root", outdir = dir / "outside";
    fs::create_directories(rdir / "assets");
    fs::create_directories(outdir);
    write_file(rdir / "assets" / "a.txt", "indexed");
    fs::create_hard_link(rdir / "assets" / "a.txt", outdir / "a.txt");
    const ruvia::static_root_snapshot sroot(rdir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt});
    EXPECT_EQ(serve_static(sroot, {.relative_path_ = "assets/a.txt"}).status(), ruvia::http_status::ok);
    fs::rename(rdir / "assets", dir / "moved_assets");
    fs::create_directory_symlink(outdir, rdir / "assets");
    EXPECT_EQ(serve_static(sroot, {.relative_path_ = "assets/a.txt"}).status(), ruvia::http_status::internal_server_error);
#endif
}

TEST(Ruvia, static_precompressed_sidecars_revalidation_and_refresh_tracking) {
    // 1. E2E sidecar negotiation, distinct strong ETags per representation, Vary merge, and 304 revalidation.
    {
        const ruvia::test::scoped_temp_directory tmp("ruvia_sidecars");
        const auto p = tmp.path() / "asset.txt", gz_p = tmp.path() / "asset.txt.gz";
        const std::string plain(256, 'a');
        const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, plain, {.max_encoded_bytes_ = 256});
        ASSERT_TRUE(encoded.has_value());
        write_file(p, plain);
        write_file(gz_p, *encoded);
        fs::last_write_time(p, fs::last_write_time(gz_p) - std::chrono::hours(1));
        for (const char* decoy : {"a.txt", "asset-.txt", "asset.txt.b.txt", "asset.txt.br.txt", "asset.txt.g.txt", "asset.txt.gz.txt", "z.txt"}) {
            write_file(tmp.path() / decoy, "not a sidecar");
        }
        const ruvia::static_root_snapshot files(tmp.path(), {.cache_control_ = "max-age=60"});

        ruvia::test::run_on_loop([&](ruvia::worker_ref loop) -> ruvia::task<void> {
            asio::io_context pio;
            ruvia::test::tcp_port_reservation port(pio);
            ruvia::http_server server(loop, {.request_stream_ = [&files](ruvia::request_stream& s) -> ruvia::task<void> {
                constexpr std::array f{ruvia::http_header_view{"Vary", "Origin"}};
                s.response().set(co_await s.response().static_file(files, {.relative_path_ = "asset.txt", .negotiate_precompressed_ = true}, {.headers_ = f}));
            }});
            server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
            const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
            ruvia::http_client client(loop, {.base_url_ = origin, .decode_content_ = false, .versions_ = {.http2_ = false}});
            const auto fetch = [&](std::string_view enc, std::string_view etag = {}) {
                auto r = client.executor().get("/asset.txt");
                r.set_header("Accept-Encoding", enc);
                if (!etag.empty()) {
                    r.set_header("If-None-Match", etag);
                }
                return std::move(r).send();
            };
            const auto check_cache = [](const ruvia::http_client_response& r) {
                bool enc = false, orig = false;
                for (const auto& h : r.headers()) {
                    if (ruvia::http_ascii_equals_ignore_case(h.name(), "Vary")) {
                        auto names = ruvia::http_field_name_list(h.value());
                        while (const auto n = names.next()) {
                            enc |= ruvia::http_ascii_equals_ignore_case(*n, "Accept-Encoding");
                            orig |= ruvia::http_ascii_equals_ignore_case(*n, "Origin");
                        }
                        EXPECT_TRUE(names.valid());
                    }
                }
                EXPECT_TRUE(enc && orig && r.header("Cache-Control") == "max-age=60");
            };
            const auto check_body = [&](ruvia::http_client_response& r, bool gz) -> ruvia::task<void> {
                EXPECT_TRUE(r.status() == ruvia::http_status::ok && r.header("Content-Type") == "text/plain; charset=utf-8" && r.header("Content-Encoding") == (gz ? std::optional<std::string_view>{"gzip"} : std::nullopt));
                check_cache(r);
                const auto b = co_await r.bytes();
                EXPECT_TRUE(b && b->text() == (gz ? *encoded : plain));
            };
            std::exception_ptr err;
            try {
                co_await server.start();
                constexpr std::array<std::string_view, 2> prefs{"gzip;q=0.4, identity;q=0.8", "br, gzip;q=0.8, identity;q=0"};
                std::array<std::string, 2> tags;
                for (std::size_t i = 0; i < 2; ++i) {
                    auto r = ruvia::http_client_test::unwrap_client(co_await fetch(prefs[i]));
                    co_await check_body(r, i == 1);
                    tags[i] = std::string(r.header("ETag").value_or(""));
                    EXPECT_TRUE(tags[i].size() >= 2 && tags[i].front() == '"' && tags[i].back() == '"');
                }
                EXPECT_NE(tags[0], tags[1]);
                auto tied = ruvia::http_client_test::unwrap_client(co_await fetch("identity;q=0.5, gzip;q=0.5"));
                const bool gz = tied.header("Content-Encoding").has_value();
                co_await check_body(tied, gz);
                EXPECT_EQ(tied.header("ETag"), tags[gz ? 1 : 0]);
                for (std::size_t i = 0; i < 2; ++i) {
                    for (const auto& tag : {tags[i], "W/" + tags[i]}) {
                        auto cur = ruvia::http_client_test::unwrap_client(co_await fetch(prefs[i], tag));
                        check_cache(cur);
                        const auto b = co_await cur.bytes();
                        EXPECT_TRUE(cur.status() == ruvia::http_status::not_modified && cur.header("ETag") == tags[i] && b && b->text().empty());
                    }
                    auto other = ruvia::http_client_test::unwrap_client(co_await fetch(prefs[i], "W/" + tags[1 - i]));
                    co_await check_body(other, i == 1);
                    EXPECT_EQ(other.header("ETag"), tags[i]);
                }
            } catch (...) {
                err = std::current_exception();
            }
            co_await client.shutdown();
            co_await server.shutdown();
            if (err) {
                std::rethrow_exception(err);
            }
        });
    }

    // 2. Publisher tracks sidecar-only refreshes while old snapshots stay immutable.
    {
        const ruvia::test::scoped_temp_directory tmp("ruvia_dir_sidecar");
        const auto docs = tmp.path() / "docs";
        fs::create_directory(docs);
        const auto idx = docs / "index.html", sidecar = docs / "index.html.gz";
        const std::string content(512, 'a');
        write_file(idx, content);
        const auto enc = ruvia::encode_http_content(ruvia::http_content_coding::gzip, content, {.max_encoded_bytes_ = content.size()});
        ASSERT_TRUE(enc.has_value());
        ruvia::static_root_publisher pub({.root_ = tmp.path(), .refresh_interval_ = std::nullopt});
        const auto req = make_req("GET", "/", {{"Accept-Encoding", "gzip, identity;q=0"}});
        EXPECT_EQ(serve_static(*pub.snapshot(), {.relative_path_ = "docs/", .negotiate_precompressed_ = true}, req).status(), ruvia::http_status::not_acceptable);
        write_file(sidecar, *enc);
        fs::last_write_time(sidecar, fs::last_write_time(idx) + std::chrono::hours(1));
        ASSERT_TRUE(pub.refresh_now());
        const auto snap = pub.snapshot();
        EXPECT_FALSE(snap->find("docs/index.html.gz"));
        const auto ok = serve_static(*snap, {.relative_path_ = "docs/", .negotiate_precompressed_ = true}, req);
        EXPECT_TRUE(ok.status() == ruvia::http_status::ok && ok.header("Content-Encoding") == "gzip" && ok.body() == *enc);
        fs::remove(sidecar);
        ASSERT_TRUE(pub.refresh_now());
        EXPECT_EQ(serve_static(*pub.snapshot(), {.relative_path_ = "docs/", .negotiate_precompressed_ = true}, req).status(), ruvia::http_status::not_acceptable);
        const auto retained = serve_static(*snap, {.relative_path_ = "docs/", .negotiate_precompressed_ = true}, req);
        EXPECT_EQ(retained.body(), *enc);
    }
}

TEST(Ruvia, static_file_if_range_last_modified_clamping_and_date_caps) {
    using namespace std::chrono;
    const ruvia::test::scoped_temp_directory tmp("ruvia_static_dates");
    const auto& dir = tmp.path();
    const auto path = dir / "data.txt";
    const auto base_t = floor<seconds>(fs::file_time_type::clock::now()) - hours(24);
    const auto write_ver = [&](std::string_view s, milliseconds frac) {
        write_file(path, s);
        fs::last_write_time(path, base_t + frac);
    };

    // 1. Same-second update requires ETag for If-Range; matched If-Range omits repeated representation headers; empty/date If-Range falls back to 200.
    for (const bool use_static : {false, true}) {
        std::optional<ruvia::static_root_snapshot> root;
        const auto serve = [&](const ruvia::test_request& req) {
            return use_static ? serve_static(*root, {.relative_path_ = "data.txt"}, req) : serve_direct({.path_ = path, .content_type_ = "text/plain"}, req);
        };
        write_ver("abcdefghij", milliseconds(100));
        if (use_static) {
            root.emplace(dir);
        }
        const auto b = serve(make_req());
        const std::string b_lm(b.header("Last-Modified").value_or("")), b_etag(b.header("ETag").value_or(""));
        root.reset();
        write_ver("0123456789", milliseconds(500));
        if (use_static) {
            root.emplace(dir);
        }
        const auto a = serve(make_req());
        const std::string a_lm(a.header("Last-Modified").value_or("")), a_etag(a.header("ETag").value_or(""));
        EXPECT_TRUE(b_lm == a_lm && !b_lm.empty() && b_etag != a_etag);
        EXPECT_TRUE(serve(make_req("GET", "/", {{"Range", "bytes=4-8"}, {"If-Range", b_lm}})).status() == ruvia::http_status::ok);
        EXPECT_TRUE(serve(make_req("GET", "/", {{"Range", "bytes=4-8"}, {"If-Range", ""}})).status() == ruvia::http_status::ok);
        EXPECT_TRUE(serve(make_req("GET", "/", {{"Range", "bytes=4-8"}, {"If-Range", b_etag}})).status() == ruvia::http_status::ok);
        const auto hit = serve(make_req("GET", "/", {{"Range", "bytes=4-8"}, {"If-Range", a_etag}}));
        EXPECT_TRUE(hit.status() == ruvia::http_status::partial_content && response_bytes(hit) == "45678" && !hit.header("Content-Type").has_value() && !hit.header("Last-Modified").has_value() && hit.header("ETag") == a_etag && hit.header("Content-Range") == "bytes 4-8/10");
        const auto mp = serve(make_req("GET", "/", {{"Range", "bytes=0-1,4-5"}, {"If-Range", a_etag}}));
        EXPECT_TRUE(mp.status() == ruvia::http_status::partial_content && mp.header("Content-Type").value_or("").starts_with("multipart/byteranges; boundary=") && !mp.header("Last-Modified").has_value() && mp.header("ETag") == a_etag);
        const auto plain_r = serve(make_req("GET", "/", {{"Range", "bytes=4-8"}}));
        EXPECT_TRUE(plain_r.status() == ruvia::http_status::partial_content && plain_r.header("Content-Type").has_value() && plain_r.header("Last-Modified").has_value());
    }

    // 2. Historical pre-1970 mtime supports If-Modified-Since.
    std::error_code ec;
    write_file(path, "historical");
    fs::last_write_time(path, fs::file_time_type::clock::now() + (seconds{-315619200} - duration_cast<seconds>(system_clock::now().time_since_epoch())), ec);
    ASSERT_FALSE(ec);
    const ruvia::static_root_snapshot hist_root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    for (const bool snap : {false, true}) {
        const auto base = snap ? serve_static(hist_root, {.relative_path_ = "data.txt"}) : serve_direct({.path_ = path});
        const auto lm = base.header("Last-Modified").value_or("");
        const auto dt = ruvia::parse_http_date(lm);
        ASSERT_TRUE(base.status() == ruvia::http_status::ok && dt && *dt >= -315619260 && *dt <= -315619140);
        const auto s304 = snap ? serve_static(hist_root, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"If-Modified-Since", lm}})) : serve_direct({.path_ = path}, make_req("GET", "/", {{"If-Modified-Since", lm}}));
        const auto s200 = snap ? serve_static(hist_root, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"If-Modified-Since", "Thu, 01 Jan 1959 00:00:00 GMT"}})) : serve_direct({.path_ = path}, make_req("GET", "/", {{"If-Modified-Since", "Thu, 01 Jan 1959 00:00:00 GMT"}}));
        EXPECT_TRUE(s304.status() == ruvia::http_status::not_modified && s200.status() == ruvia::http_status::ok);
    }

    // 3. Future mtime clamped to now (and rejected for If-Range); explicit response Date caps Last-Modified (including leap second).
    write_file(path, "future");
    fs::last_write_time(path, fs::file_time_type::clock::now() + hours(24), ec);
    ASSERT_FALSE(ec);
    const ruvia::static_root_snapshot fut_root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    const auto t0 = std::time(nullptr);
    const auto fut_r = serve_static(fut_root, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"Range", "bytes=0-1"}}));
    const auto t1 = std::time(nullptr);
    const auto fut_lm = fut_r.header("Last-Modified").value_or("");
    const auto fut_dt = ruvia::parse_http_date(fut_lm);
    ASSERT_TRUE(fut_r.status() == ruvia::http_status::partial_content && fut_dt && *fut_dt >= t0 && *fut_dt <= t1);
    EXPECT_EQ(serve_static(fut_root, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"Range", "bytes=0-1"}, {"If-Range", fut_lm}})).status(), ruvia::http_status::ok);

    const auto cond_dt = ruvia::format_http_date(t1 + 3600);
    ASSERT_TRUE(cond_dt.has_value());
    const std::string_view cond_sv(cond_dt->data(), cond_dt->size());
    for (const bool snap : {false, true}) {
        const std::array fut_ov{ruvia::http_header_view{"Last-Modified", "Fri, 31 Dec 9999 23:59:59 GMT"}};
        const std::array past_ov{ruvia::http_header_view{"Last-Modified", "Sun, 06 Nov 1994 08:49:37 GMT"}};
        const auto c0 = std::time(nullptr);
        const auto full = snap ? serve_static(fut_root, {.relative_path_ = "data.txt"}, make_req(), {.headers_ = fut_ov}) : serve_direct({.path_ = path}, make_req(), {.headers_ = fut_ov});
        const auto nm = snap ? serve_static(fut_root, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"If-Modified-Since", cond_sv}}), {.headers_ = fut_ov}) : serve_direct({.path_ = path}, make_req("GET", "/", {{"If-Modified-Since", cond_sv}}), {.headers_ = fut_ov});
        const auto c1 = std::time(nullptr);
        const auto d1 = ruvia::parse_http_date(full.header("Last-Modified").value_or("")), d2 = ruvia::parse_http_date(nm.header("Last-Modified").value_or(""));
        EXPECT_TRUE(full.status() == ruvia::http_status::ok && nm.status() == ruvia::http_status::not_modified && d1 && d2 && *d1 >= c0 && *d1 <= c1 && *d2 >= c0 && *d2 <= c1);
        const auto past = snap ? serve_static(fut_root, {.relative_path_ = "data.txt"}, make_req(), {.headers_ = past_ov}) : serve_direct({.path_ = path}, make_req(), {.headers_ = past_ov});
        EXPECT_EQ(past.header("Last-Modified"), "Sun, 06 Nov 1994 08:49:37 GMT");
    }

    constexpr std::array<std::array<std::string_view, 3>, 2> date_caps{{
        {"Sun, 06 Nov 1994 08:49:37 GMT", "Mon, 07 Nov 1994 08:49:37 GMT", "Sat, 05 Nov 1994 08:49:37 GMT"},
        {"Sat, 31 Dec 2016 23:59:60 GMT", "Sun, 01 Jan 2017 00:00:00 GMT", "Sat, 31 Dec 2016 23:59:59 GMT"},
    }};
    for (const auto& [date, later, earlier] : date_caps) {
        for (const bool snap : {false, true}) {
            for (const auto supplied : {std::string_view{}, later, earlier, date}) {
                const std::array h{ruvia::http_header_view{"Date", date}, ruvia::http_header_view{"Last-Modified", supplied}};
                const ruvia::response_options head{.headers_ = std::span(h).first(supplied.empty() ? 1 : 2)};
                const auto eff = supplied == earlier ? earlier : date;
                const auto r200 = snap ? serve_static(fut_root, {.relative_path_ = "data.txt"}, make_req(), head) : serve_direct({.path_ = path}, make_req(), head);
                const auto r304 = snap ? serve_static(fut_root, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"If-Modified-Since", eff}}), head) : serve_direct({.path_ = path}, make_req("GET", "/", {{"If-Modified-Since", eff}}), head);
                EXPECT_TRUE(r200.status() == ruvia::http_status::ok && r200.header("Date") == date && r200.header("Last-Modified") == eff && r304.status() == ruvia::http_status::not_modified);
            }
        }
    }
}

TEST(Ruvia, static_file_preconditions_precedence_and_omitted_validators) {
    const ruvia::test::scoped_temp_directory tmp("ruvia_static_precond");
    write_file(tmp.path() / "data.txt", std::string(100, 'a'));
    const ruvia::static_root_snapshot root(tmp.path(), {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}});
    const ruvia::static_root_snapshot noval(tmp.path(), {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .range_requests_ = ruvia::static_range_request_policy::honor, .response_validators_ = ruvia::static_response_validator_policy::omit});

    // 1. Compact strong ETag format + 304 representation-header omission + malformed tag list.
    const auto base = serve_static(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"});
    const std::string etag(base.header("ETag").value_or(""));
    ASSERT_TRUE(base.status() == ruvia::http_status::ok && etag.size() == 18U && etag.front() == '"' && etag.back() == '"' && etag.find_first_not_of("0123456789abcdef", 1) == 17U);

    const auto r304 = serve_static(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"}, make_req("GET", "/", {{"If-None-Match", etag}}));
    EXPECT_TRUE(r304.status() == ruvia::http_status::not_modified && r304.header("ETag") == etag && !r304.header("Content-Type").has_value() && !r304.header("Accept-Ranges").has_value() && !r304.header("Last-Modified").has_value());

    const std::string bad_list = "\"stale, " + etag;
    constexpr std::string_view old_d = "Thu, 01 Jan 1970 00:00:00 GMT", fut_d = "Fri, 31 Dec 9999 23:59:59 GMT";
    struct cond_case final {
        std::string_view method_;
        std::vector<ruvia::http_header_view> headers_;
        ruvia::http_status_code expected_;
    };
    const cond_case cases[]{
        {"GET", {{"If-None-Match", "\"stale\""}}, ruvia::http_status::ok},
        {"GET", {{"If-None-Match", bad_list}}, ruvia::http_status::ok},
        {"GET", {{"If-Match", "\"stale\""}}, ruvia::http_status::precondition_failed},
        {"GET", {{"If-Match", bad_list}}, ruvia::http_status::precondition_failed},
        {"GET", {{"If-Unmodified-Since", old_d}}, ruvia::http_status::precondition_failed},
        {"GET", {{"If-Match", etag}, {"If-Unmodified-Since", old_d}}, ruvia::http_status::ok},
        {"GET", {{"If-Match", ""}}, ruvia::http_status::precondition_failed},
        {"GET", {{"If-Modified-Since", fut_d}}, ruvia::http_status::not_modified},
        {"GET", {{"If-None-Match", ""}, {"If-Modified-Since", fut_d}}, ruvia::http_status::ok},
        {"GET", {{"If-Match", etag}, {"If-Match", "\"stale\""}}, ruvia::http_status::ok},
        {"GET", {{"If-None-Match", etag}, {"If-None-Match", "\"stale\""}}, ruvia::http_status::not_modified},
        {"POST", {{"If-None-Match", etag}}, ruvia::http_status::precondition_failed},
        {"POST", {{"If-Match", "\"stale\""}}, ruvia::http_status::precondition_failed},
        {"POST", {{"If-Unmodified-Since", old_d}}, ruvia::http_status::precondition_failed},
        {"POST", {{"If-Match", etag}}, ruvia::http_status::ok},
        {"POST", {{"If-None-Match", "\"stale\""}}, ruvia::http_status::ok},
        {"POST", {{"If-Modified-Since", fut_d}}, ruvia::http_status::ok},
        {"OPTIONS", {{"If-Match", "\"stale\""}}, ruvia::http_status::ok},
    };
    for (const auto& tc : cases) {
        EXPECT_EQ(serve_static(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"}, make_req(tc.method_, "/", tc.headers_)).status(), tc.expected_) << tc.method_;
    }

    // 2. Omitting response validators still enforces Range/If-Range and wildcard/date preconditions.
    const auto nv_plain = serve_static(noval, {.relative_path_ = "data.txt", .content_type_ = "text/plain"});
    EXPECT_TRUE(nv_plain.status() == ruvia::http_status::ok && !nv_plain.header("ETag").has_value() && !nv_plain.header("Last-Modified").has_value());
    EXPECT_EQ(serve_static(noval, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"Range", "bytes=0-4"}})).status(), ruvia::http_status::partial_content);
    EXPECT_EQ(serve_static(noval, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"Range", "bytes=0-4"}, {"If-Range", "\"stale\""}})).status(), ruvia::http_status::ok);
    EXPECT_EQ(serve_static(noval, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"Range", "bytes=0-4"}, {"If-Range", "Wed, 21 Oct 2015 07:28:00 GMT"}})).status(), ruvia::http_status::ok);
    const auto nv_304 = serve_static(noval, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"If-None-Match", "*"}}));
    EXPECT_TRUE(nv_304.status() == ruvia::http_status::not_modified && !nv_304.header("ETag").has_value() && !nv_304.header("Last-Modified").has_value());
    EXPECT_EQ(serve_static(noval, {.relative_path_ = "data.txt"}, make_req("POST", "/", {{"If-None-Match", "*"}})).status(), ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve_static(noval, {.relative_path_ = "data.txt"}, make_req("POST", "/", {{"If-Match", "*"}})).status(), ruvia::http_status::ok);
    EXPECT_EQ(serve_static(noval, {.relative_path_ = "data.txt"}, make_req("POST", "/", {{"If-Match", "\"stale\""}})).status(), ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve_static(noval, {.relative_path_ = "data.txt"}, make_req("POST", "/", {{"If-Unmodified-Since", old_d}})).status(), ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve_static(noval, {.relative_path_ = "data.txt"}, make_req("GET", "/", {{"If-Modified-Since", fut_d}})).status(), ruvia::http_status::not_modified);
}

}  // namespace static_file_test
