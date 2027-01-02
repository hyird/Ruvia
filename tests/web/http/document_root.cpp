#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_server.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/static_root.h"
#include "worker_task_fixture.h"

namespace document_root_test {

namespace fs = std::filesystem;

struct document_root_guard final {
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        if (!c.request().header("X-Test-Credential").has_value()) {
            c.response().overrides().header("WWW-Authenticate", "Test");
            co_await c.response().respond_error({.status_ = ruvia::http_status::unauthorized});
            co_return;
        }
        co_await next();
    }
};

struct document_root_stamp final {
    static constexpr bool ruvia_runs_on_unmatched_requests = true;
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        c.response().overrides().header("X-Static-Middleware", "entered");
        co_await next();
        if (const auto* s = c.response().current(); s && s->status() == ruvia::http_status::precondition_failed) {
            c.response().edit().header("X-Static-Status", "precondition-failed");
        }
    }
};

struct document_root_files final {
    document_root_files();
    ruvia::test::scoped_temp_directory dir_{"ruvia-document-root"};
    fs::path public_path_{dir_.path() / "public.txt"};
    fs::path gzip_path_{dir_.path() / "public.txt.gz"};
    std::string gzip_;
    ruvia::static_root_snapshot index_;
    ruvia::static_root_publisher publisher_;
};

const document_root_files& root_files() {
    static const document_root_files f;
    return f;
}

constexpr std::string_view strong_etag = "\"published-file\"";
constexpr std::string_view weak_etag = "W/\"published-file\"";
constexpr std::string_view pub_date = "Wed, 01 Jan 2020 00:00:00 GMT";

class document_root_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/private/*", &document_root_controller::guarded, document_root_guard{});
        r.get("/admin/panel/*", &document_root_controller::guarded, document_root_guard{});
        r.add("PROPFIND", "/dav", &document_root_controller::guarded);
        r.post("/encoded/:slug", &document_root_controller::post_slug);
        r.get("/a%20b.txt", &document_root_controller::get_space);
        r.get("/validator-file", &document_root_controller::val_file);
        r.head("/validator-file", &document_root_controller::val_file);
        r.get("/validator-static-file", &document_root_controller::val_static);
        r.head("/validator-static-file", &document_root_controller::val_static);
        r.get("/gzip-file", &document_root_controller::gz_file);
    }

private:
    ruvia::task<ruvia::http_response> guarded(ruvia::buffered_context&) {
        co_return ruvia::response::text("guarded");
    }
    ruvia::task<ruvia::http_response> post_slug(ruvia::buffered_context& c) {
        co_return ruvia::response::text("posted:" + std::string(c.request().param("slug").value_or("")));
    }
    ruvia::task<ruvia::http_response> get_space(ruvia::buffered_context&) {
        co_return ruvia::response::text("from-route");
    }
    ruvia::task<ruvia::http_response> val_file(ruvia::buffered_context& c) {
        constexpr std::array h{ruvia::http_header_view{"ETag", strong_etag}, ruvia::http_header_view{"Last-Modified", pub_date}, ruvia::http_header_view{"Cache-Control", "max-age=120"}};
        return c.response().file({.path_ = root_files().public_path_}, {.headers_ = h});
    }
    ruvia::task<ruvia::http_response> val_static(ruvia::buffered_context& c) {
        constexpr std::array h{ruvia::http_header_view{"ETag", weak_etag}, ruvia::http_header_view{"Last-Modified", pub_date}, ruvia::http_header_view{"Cache-Control", "max-age=120"}};
        return c.response().static_file(root_files().index_, {.relative_path_ = "public.txt"}, {.headers_ = h});
    }
    ruvia::task<ruvia::http_response> gz_file(ruvia::buffered_context& c) {
        constexpr std::array h{ruvia::http_header_view{"Content-Encoding", "gzip"}};
        return c.response().file({.path_ = root_files().gzip_path_, .content_type_ = "text/plain"}, {.headers_ = h});
    }
};

document_root_files::document_root_files() :
    index_([this] {
        const auto& d = dir_.path();
        fs::create_directories(d / "private");
        fs::create_directories(d / "admin" / "panel");
        fs::create_directories(d / "encoded");
        std::ofstream(d / "private" / "file.txt") << "secret";
        std::ofstream(d / "admin" / "panel" / "secret.txt") << "secret";
        std::ofstream(d / "public.txt") << "public";
        std::ofstream(d / "my report.txt") << "spaced";
        std::ofstream(d / "encoded" / "readme.txt") << "readme-from-disk";
        std::ofstream(d / "encoded" / "hello world.txt") << "hello-world-from-disk";
        std::ofstream(d / "a%20b.txt") << "literal-percent";
        using namespace std::chrono;
        fs::last_write_time(public_path_, fs::file_time_type::clock::now() + (sys_days{year{2022} / 1 / 1} - floor<seconds>(system_clock::now())));
        auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, "public", {.max_encoded_bytes_ = 64});
        if (!encoded) {
            throw std::runtime_error("document root gzip fixture exceeded its encoding limit");
        }
        gzip_ = std::move(*encoded);
        std::ofstream(gzip_path_, std::ios::binary) << gzip_;
        return d;
    }()),
    publisher_([this] {
        ruvia::static_root_publisher_config cfg;
        cfg.root_ = dir_.path();
        cfg.refresh_interval_ = std::nullopt;
        cfg.static_options_.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all};
        return cfg;
    }()) {}

ruvia::test::standalone_server_runner doc_server() {
    return ruvia::test::standalone_server_runner([pub = root_files().publisher_](ruvia::router& r) mutable {
        r.set_static_root(std::move(pub)).use<document_root_stamp>().controller<document_root_controller>();
    });
}

std::string ex(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view target, std::string_view method = "GET", std::string_view fields = {}) {
    return ruvia::test::exchange(io, ep, std::string(method) + " " + std::string(target) + " HTTP/1.1\r\nHost: a\r\nConnection: close\r\nContent-Length: 0\r\n" + std::string(fields) + "\r\n");
}

bool status_is(std::string_view r, std::string_view code) {
    return r.starts_with("HTTP/1.1 ") && r.substr(9).starts_with(code);
}

TEST(Ruvia, document_root_routing_precedence_guards_methods_and_encoding) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto srv = doc_server();
    const auto& ep = srv.endpoint();

    const auto pub = ex(io, ep, "/public.txt");
    EXPECT_TRUE(status_is(pub, "200") && pub.ends_with("public") && pub.find("\r\nX-Static-Middleware: entered\r\n") != std::string::npos);
    const auto cond = ex(io, ep, "/public.txt", "GET", "If-Match: \"stale\"\r\n");
    EXPECT_TRUE(status_is(cond, "412") && cond.find("\r\nX-Static-Middleware: entered\r\n") != std::string::npos && cond.find("\r\nX-Static-Status: precondition-failed\r\n") != std::string::npos);

    for (const auto* t : {"/private/file.txt", "/private/file.txt/", "/admin/panel/secret.txt", "/%70rivate/file.txt", "/admin/%70anel/secret.txt"}) {
        const auto denied = ex(io, ep, t);
        EXPECT_TRUE(status_is(denied, "401") && denied.find("\r\nWWW-Authenticate: Test\r\n") != std::string::npos) << t;
    }
    for (const auto* t : {"/private/./file.txt", "/private/%2E/file.txt", "/private/%2e/file.txt", "/private/x/../file.txt", "//private/file.txt", "/admin//panel/secret.txt", "//public.txt", "/public.txt/", "/my%2520report.txt", "/private%2Ffile.txt", "/private%5Cfile.txt"}) {
        const auto r = ex(io, ep, t);
        EXPECT_TRUE(status_is(r, "404") && r.find("secret") == std::string::npos && r.find("public") == std::string::npos) << t;
    }
    EXPECT_TRUE(status_is(ex(io, ep, "/%70rivate/file.txt", "POST"), "405") && status_is(ex(io, ep, "/%70rivate/file.txt", "OPTIONS"), "204"));

    // Single-decode file serving, OPTIONS/405/404/501/PROPFIND, and sibling POST route Allow headers.
    for (const auto& [target, suffix] : {std::pair{"/my%20report.txt", "spaced"}, std::pair{"/encoded/%72eadme.txt", "readme-from-disk"}, std::pair{"/encoded/hello%20world.txt", "hello-world-from-disk"}, std::pair{"/a%2520b.txt", "literal-percent"}}) {
        const auto r = ex(io, ep, target);
        EXPECT_TRUE(status_is(r, "200") && r.ends_with(suffix)) << target;
    }
    for (const auto& [target, method, code, allow] : {
             std::tuple{"/public.txt", "OPTIONS", "204", "\r\nAllow: GET, HEAD, OPTIONS\r\n"},
             std::tuple{"/my%20report.txt", "POST", "405", "\r\nAllow: GET, HEAD, OPTIONS\r\n"},
             std::tuple{"/public.txt", "PROPFIND", "405", "\r\nAllow: GET, HEAD, OPTIONS\r\n"},
             std::tuple{"/encoded/%72eadme.txt", "OPTIONS", "204", "\r\nAllow: GET, POST, HEAD, OPTIONS\r\n"},
             std::tuple{"/encoded/%72eadme.txt", "DELETE", "405", "\r\nAllow: GET, POST, HEAD, OPTIONS\r\n"},
             std::tuple{"/missing.txt", "POST", "404", ""},
             std::tuple{"/missing.txt", "OPTIONS", "404", ""},
             std::tuple{"/public.txt", "BREW", "501", ""},
         }) {
        const auto r = ex(io, ep, target, method);
        EXPECT_TRUE(status_is(r, code) && (std::string_view(allow).empty() || r.find(allow) != std::string::npos)) << target << " " << method;
    }
    srv.finish();
}

TEST(Ruvia, file_conditions_use_published_validators_and_preserve_declared_content_coding) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto srv = doc_server();
    const auto& ep = srv.endpoint();
    constexpr std::string_view range = "Range: bytes=1-2\r\n";

    for (const bool weak : {false, true}) {
        const std::string_view target = weak ? "/validator-static-file" : "/validator-file";
        const auto etag_line = "\r\nETag: " + std::string(weak ? weak_etag : strong_etag) + "\r\n";
        const auto head = ex(io, ep, target, "HEAD", range);
        EXPECT_TRUE(status_is(head, "200") && head.find(etag_line) != std::string::npos && head.find("\r\nContent-Type: text/plain; charset=utf-8\r\n") != std::string::npos && head.find("\r\nContent-Length: 6\r\n") != std::string::npos && head.find("\r\nContent-Range:") == std::string::npos && head.ends_with("\r\n\r\n"));

        const auto reval = "If-None-Match: " + std::string(strong_etag) + "\r\n" + std::string(range);
        for (const auto* m : {"GET", "HEAD"}) {
            const auto r = ex(io, ep, target, m, reval);
            EXPECT_TRUE(status_is(r, "304") && r.find(etag_line) != std::string::npos && r.find("\r\nCache-Control: max-age=120\r\n") != std::string::npos && r.find("\r\nContent-Range:") == std::string::npos && r.ends_with("\r\n\r\n"));
        }
        EXPECT_TRUE(status_is(ex(io, ep, target, "GET", "If-Modified-Since: " + std::string(pub_date) + "\r\n"), "304"));
        const auto unmod = ex(io, ep, target, "GET", "If-Unmodified-Since: " + std::string(pub_date) + "\r\n");
        EXPECT_TRUE(status_is(unmod, "200") && unmod.ends_with("\r\n\r\npublic"));
        EXPECT_TRUE(status_is(ex(io, ep, target, "HEAD", "If-Match: " + std::string(strong_etag) + "\r\n"), weak ? "412" : "200"));
        const auto resumed = ex(io, ep, target, "GET", "If-Range: " + std::string(strong_etag) + "\r\n" + std::string(range));
        if (weak) {
            EXPECT_TRUE(status_is(resumed, "200") && resumed.find("\r\nContent-Range:") == std::string::npos && resumed.ends_with("\r\n\r\npublic"));
        } else {
            EXPECT_TRUE(status_is(resumed, "206") && resumed.find("\r\nContent-Range: bytes 1-2/6\r\n") != std::string::npos && resumed.ends_with("\r\n\r\nub"));
        }
    }

    const auto& gz = root_files().gzip_;
    const auto single = ex(io, ep, "/gzip-file", "GET", "Accept-Encoding: gzip\r\nRange: bytes=0-1\r\n");
    EXPECT_TRUE(status_is(single, "206") && single.find("\r\nContent-Encoding: gzip\r\n") != std::string::npos && single.find("\r\nContent-Range: bytes 0-1/" + std::to_string(gz.size()) + "\r\n") != std::string::npos && single.ends_with("\r\n\r\n" + gz.substr(0, 2)));
    const auto multi = ex(io, ep, "/gzip-file", "GET", "Accept-Encoding: gzip\r\nRange: bytes=0-1,10-11\r\n");
    EXPECT_TRUE(status_is(multi, "200") && multi.find("\r\nContent-Encoding: gzip\r\n") != std::string::npos && multi.find("\r\nContent-Type: text/plain\r\n") != std::string::npos && multi.find("\r\nContent-Range:") == std::string::npos && multi.ends_with("\r\n\r\n" + gz));
    srv.finish();
}

}  // namespace document_root_test
