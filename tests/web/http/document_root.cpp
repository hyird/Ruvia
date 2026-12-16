#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_server.h"
#include "ruvia/router.h"
#include "ruvia/static_root.h"
#include "worker_task_fixture.h"
// A document root shares paths with a guarded wildcard route. Each case runs
// an isolated standalone http_server + router.

namespace document_root_test {

namespace fs = std::filesystem;

class document_root_guard final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        if (!c.request().header("X-Test-Credential").has_value()) {
            co_await c.respond_error({.status_ = ruvia::http_status::unauthorized});
            co_return;
        }
        co_await next_value();
    }
};

class document_root_response_stamp final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next_value) {
        c.response_overrides().header("X-Static-Middleware", "entered");
        co_await next_value();
        if (const auto* selected = c.response(); selected != nullptr && selected->status() == ruvia::http_status::precondition_failed) {
            c.edit_response().header("X-Static-Status", "precondition-failed");
        }
    }
};

struct document_root_files final {
    document_root_files();

    ruvia::test::scoped_temp_directory directory_{"ruvia-document-root"};
    fs::path public_path_{directory_.path() / "public.txt"};
    fs::path gzip_path_{directory_.path() / "public.txt.gz"};
    std::string gzip_;
    ruvia::static_root_snapshot index_;
    ruvia::static_root_publisher publisher_;
};

[[nodiscard]] const document_root_files& root_files() {
    static const document_root_files files;
    return files;
}

inline constexpr std::string_view strong_etag = "\"published-file\"";
inline constexpr std::string_view weak_etag = "W/\"published-file\"";
inline constexpr std::string_view published_date = "Wed, 01 Jan 2020 00:00:00 GMT";

class document_root_routes final {
    RUVIA_ROUTES_BEGIN(document_root_routes)
    RUVIA_GET("/private/*", private_file, document_root_guard);
    RUVIA_GET("/admin/panel/*", private_file, document_root_guard);
    // Makes PROPFIND a method this server knows, for the 405-vs-501 split.
    RUVIA_METHOD("PROPFIND", "/dav", private_file);
    RUVIA_POST("/encoded/:slug", post_slug);
    RUVIA_GET("/a%20b.txt", get_space_route);
    RUVIA_GET("/validator-file", validator_file);
    RUVIA_HEAD("/validator-file", validator_file);
    RUVIA_GET("/validator-static-file", validator_static_file);
    RUVIA_HEAD("/validator-static-file", validator_static_file);
    RUVIA_GET("/gzip-file", gzip_file);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> private_file(ruvia::context& c) {
        co_return c.text("guarded");
    }

    ruvia::task<ruvia::http_response> post_slug(ruvia::context& c) {
        co_return c.text("posted:" + std::string(c.request().param("slug").value_or("")));
    }

    ruvia::task<ruvia::http_response> get_space_route(ruvia::context& c) {
        co_return c.text("from-route");
    }

    ruvia::task<ruvia::http_response> validator_file(ruvia::context& c) {
        constexpr std::array fields{ruvia::http_header_view{"ETag", strong_etag}, ruvia::http_header_view{"Last-Modified", published_date}, ruvia::http_header_view{"Cache-Control", "max-age=120"}};
        return c.file({.path_ = root_files().public_path_}, {.headers_ = fields});
    }

    ruvia::task<ruvia::http_response> validator_static_file(ruvia::context& c) {
        constexpr std::array fields{ruvia::http_header_view{"ETag", weak_etag}, ruvia::http_header_view{"Last-Modified", published_date}, ruvia::http_header_view{"Cache-Control", "max-age=120"}};
        return c.static_file(root_files().index_, {.relative_path_ = "public.txt"}, {.headers_ = fields});
    }

    ruvia::task<ruvia::http_response> gzip_file(ruvia::context& c) {
        constexpr std::array fields{ruvia::http_header_view{"Content-Encoding", "gzip"}};
        return c.file({.path_ = root_files().gzip_path_, .content_type_ = "text/plain"}, {.headers_ = fields});
    }
};

void populate_document_root(const fs::path& dir) {
    fs::create_directories(dir / "private");
    fs::create_directories(dir / "admin" / "panel");
    fs::create_directories(dir / "encoded");
    std::ofstream(dir / "private" / "file.txt") << "secret";
    std::ofstream(dir / "admin" / "panel" / "secret.txt") << "secret";
    std::ofstream(dir / "public.txt") << "public";
    std::ofstream(dir / "my report.txt") << "spaced";
    std::ofstream(dir / "encoded" / "readme.txt") << "readme-from-disk";
    std::ofstream(dir / "encoded" / "hello world.txt") << "hello-world-from-disk";
    std::ofstream(dir / "a%20b.txt") << "literal-percent";
}

document_root_files::document_root_files() :
    index_([this] {
        populate_document_root(directory_.path());
        using namespace std::chrono;
        const auto offset = sys_days{year{2022} / 1 / 1} - floor<seconds>(system_clock::now());
        fs::last_write_time(public_path_, fs::file_time_type::clock::now() + offset);
        auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, "public", {.max_encoded_bytes_ = 64});
        if (!encoded.has_value()) {
            throw std::runtime_error("could not encode gzip fixture");
        }
        gzip_ = std::move(*encoded);
        std::ofstream(gzip_path_, std::ios::binary) << gzip_;
        return directory_.path();
    }()),
    publisher_([this] {
        ruvia::static_root_publisher_config config;
        config.root_ = directory_.path();
        config.refresh_interval_ = std::nullopt;
        config.static_options_.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
        return config;
    }()) {}

[[nodiscard]] ruvia::test::standalone_server_runner document_root_server() {
    const auto& files = root_files();
    return ruvia::test::standalone_server_runner([publisher = files.publisher_](ruvia::router& routes) mutable {
        routes.set_static_root(std::move(publisher))
            .use<document_root_response_stamp>()
            .controllers<document_root_routes>();
    });
}

// Sends one request on a fresh connection and returns the complete response.
[[nodiscard]] std::string exchange(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, std::string_view target, std::string_view method = "GET", std::string_view fields = {}) {
    std::string request(method);
    request.append(" ");
    request.append(target);
    request.append(" HTTP/1.1\r\nHost: a\r\nConnection: close\r\nContent-Length: 0\r\n");
    request.append(fields);
    request.append("\r\n");
    return ruvia::test::exchange(io, endpoint, request);
}

[[nodiscard]] bool has_status(std::string_view response, std::string_view status) {
    return response.starts_with("HTTP/1.1 ") && response.substr(9).starts_with(status);
}

TEST(Ruvia, document_root_never_serves_targets_rejected_by_routing) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto server = document_root_server();

    // The document root still answers paths no route claims.
    const auto public_file = exchange(io, server.endpoint(), "/public.txt");
    EXPECT_TRUE(has_status(public_file, "200"));
    EXPECT_TRUE(public_file.ends_with("public"));
    EXPECT_NE(public_file.find("\r\nX-Static-Middleware: entered\r\n"), std::string::npos);

    // A served file's failed precondition still goes through the same
    // middleware: it can attach policy and observe the selected error.
    const auto conditional = ruvia::test::exchange(io, server.endpoint(),
        "GET /public.txt HTTP/1.1\r\nHost: a\r\nConnection: close\r\nIf-Match: \"stale\"\r\n\r\n");
    EXPECT_TRUE(has_status(conditional, "412"));
    EXPECT_NE(conditional.find("\r\nX-Static-Middleware: entered\r\n"), std::string::npos);
    EXPECT_NE(conditional.find("\r\nX-Static-Status: precondition-failed\r\n"), std::string::npos);

    // The guarded route owns its prefix, under every equivalent spelling
    // (RFC 3986 6.2.2.2): an encoded unreserved character reaches the same
    // route and its guard.
    for (const std::string_view target : {"/private/file.txt", "/private/file.txt/", "/admin/panel/secret.txt", "/%70rivate/file.txt", "/admin/%70anel/secret.txt"}) {
        EXPECT_TRUE(has_status(exchange(io, server.endpoint(), target), "401"));
    }

    // Dot-segment and empty-segment ("//", trailing '/') spellings of guarded
    // routes must not fall back to the document root.
    for (const std::string_view target : {"/private/./file.txt", "/private/%2E/file.txt", "/private/%2e/file.txt", "/private/x/../file.txt", "//private/file.txt", "/admin//panel/secret.txt", "//public.txt", "/public.txt/"}) {
        const auto response = exchange(io, server.endpoint(), target);
        EXPECT_TRUE(has_status(response, "404"));
        EXPECT_TRUE(response.find("secret") == std::string::npos);
        EXPECT_TRUE(response.find("public") == std::string::npos);
    }
    // Another method on an encoded spelling answers for the route, never the file.
    const auto encoded_post = exchange(io, server.endpoint(), "/%70rivate/file.txt", "POST");
    EXPECT_TRUE(has_status(encoded_post, "405"));
    EXPECT_TRUE(encoded_post.find("secret") == std::string::npos);
    EXPECT_TRUE(has_status(exchange(io, server.endpoint(), "/%70rivate/file.txt", "OPTIONS"), "204"));

    // The request path is decoded exactly once into the file name, and no
    // escape may reveal a separator routing never split on.
    const auto spaced = exchange(io, server.endpoint(), "/my%20report.txt");
    EXPECT_TRUE(has_status(spaced, "200"));
    EXPECT_TRUE(spaced.ends_with("spaced"));
    for (const std::string_view target : {"/my%2520report.txt", "/private%2Ffile.txt", "/private%5Cfile.txt"}) {
        const auto response = exchange(io, server.endpoint(), target);
        EXPECT_TRUE(has_status(response, "404"));
        EXPECT_TRUE(response.find("secret") == std::string::npos);
    }

    // RFC 9110 15.5.6 and 9.3.7: a document-root file exists for every method,
    // so OPTIONS describes it and other methods are 405 with Allow, while a
    // missing file stays 404 and an unregistered token stays 501.
    const auto options = exchange(io, server.endpoint(), "/public.txt", "OPTIONS");
    EXPECT_TRUE(has_status(options, "204"));
    EXPECT_TRUE(options.find("\r\nAllow: GET, HEAD, OPTIONS\r\n") != std::string::npos);
    const auto post = exchange(io, server.endpoint(), "/my%20report.txt", "POST");
    EXPECT_TRUE(has_status(post, "405"));
    EXPECT_TRUE(post.find("\r\nAllow: GET, HEAD, OPTIONS\r\n") != std::string::npos);
    EXPECT_TRUE(has_status(exchange(io, server.endpoint(), "/missing.txt", "POST"), "404"));
    EXPECT_TRUE(has_status(exchange(io, server.endpoint(), "/missing.txt", "OPTIONS"), "404"));
    EXPECT_TRUE(has_status(exchange(io, server.endpoint(), "/public.txt", "BREW"), "501"));
    // A registered extension token is known here, so the file answers 405 too.
    const auto propfind = exchange(io, server.endpoint(), "/public.txt", "PROPFIND");
    EXPECT_TRUE(has_status(propfind, "405"));
    EXPECT_TRUE(propfind.find("\r\nAllow: GET, HEAD, OPTIONS\r\n") != std::string::npos);

    // Percent-encoded document-root paths alongside a sibling method route on the same path pattern.
    const auto encoded_readme = exchange(io, server.endpoint(), "/encoded/%72eadme.txt", "GET");
    EXPECT_TRUE(has_status(encoded_readme, "200"));
    EXPECT_TRUE(encoded_readme.ends_with("readme-from-disk"));
    const auto encoded_space = exchange(io, server.endpoint(), "/encoded/hello%20world.txt", "GET");
    EXPECT_TRUE(has_status(encoded_space, "200"));
    EXPECT_TRUE(encoded_space.ends_with("hello-world-from-disk"));
    const auto encoded_options = exchange(io, server.endpoint(), "/encoded/%72eadme.txt", "OPTIONS");
    EXPECT_TRUE(has_status(encoded_options, "204"));
    EXPECT_TRUE(encoded_options.find("\r\nAllow: GET, POST, HEAD, OPTIONS\r\n") != std::string::npos);
    const auto delete_encoded = exchange(io, server.endpoint(), "/encoded/%72eadme.txt", "DELETE");
    EXPECT_TRUE(has_status(delete_encoded, "405"));
    EXPECT_TRUE(delete_encoded.find("\r\nAllow: GET, POST, HEAD, OPTIONS\r\n") != std::string::npos);
    const auto literal_percent = exchange(io, server.endpoint(), "/a%2520b.txt", "GET");
    EXPECT_TRUE(has_status(literal_percent, "200"));
    EXPECT_TRUE(literal_percent.ends_with("literal-percent"));
    server.finish();
}

TEST(Ruvia, file_conditions_use_published_validators) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto server = document_root_server();
    const auto& endpoint = server.endpoint();
    constexpr std::string_view range = "Range: bytes=1-2\r\n";
    for (const bool weak : {false, true}) {
        const std::string_view target = weak ? "/validator-static-file" : "/validator-file";
        SCOPED_TRACE(target);
        const auto etag_line = "\r\nETag: " + std::string(weak ? weak_etag : strong_etag) + "\r\n";
        const auto head = exchange(io, endpoint, target, "HEAD", range);
        EXPECT_TRUE(has_status(head, "200"));
        EXPECT_NE(head.find(etag_line), std::string::npos);
        EXPECT_NE(head.find("\r\nContent-Type: text/plain; charset=utf-8\r\n"), std::string::npos);
        EXPECT_NE(head.find("\r\nContent-Length: 6\r\n"), std::string::npos);
        EXPECT_EQ(head.find("\r\nContent-Range:"), std::string::npos);
        EXPECT_TRUE(head.ends_with("\r\n\r\n"));

        // A revalidation takes precedence over Range. A strong request tag
        // also revalidates the weak response tag with the same opaque value.
        const auto revalidate = "If-None-Match: " + std::string(strong_etag) + "\r\n" + std::string(range);
        for (const auto method : {"GET", "HEAD"}) {
            const auto current = exchange(io, endpoint, target, method, revalidate);
            EXPECT_TRUE(has_status(current, "304"));
            EXPECT_NE(current.find(etag_line), std::string::npos);
            EXPECT_NE(current.find("\r\nCache-Control: max-age=120\r\n"), std::string::npos);
            EXPECT_EQ(current.find("\r\nContent-Range:"), std::string::npos);
            EXPECT_TRUE(current.ends_with("\r\n\r\n"));
        }

        const auto modified = exchange(io, endpoint, target, "GET", "If-Modified-Since: " + std::string(published_date) + "\r\n");
        EXPECT_TRUE(has_status(modified, "304"));
        const auto unmodified = exchange(io, endpoint, target, "GET", "If-Unmodified-Since: " + std::string(published_date) + "\r\n");
        EXPECT_TRUE(has_status(unmodified, "200"));
        EXPECT_TRUE(unmodified.ends_with("\r\n\r\npublic"));

        const auto matched = exchange(io, endpoint, target, "HEAD", "If-Match: " + std::string(strong_etag) + "\r\n");
        EXPECT_TRUE(has_status(matched, weak ? "412" : "200"));
        EXPECT_TRUE(matched.ends_with("\r\n\r\n"));

        // The request tag is strong in both cases; a weak current validator
        // cannot authorize the client to reuse its previously stored bytes.
        const auto resumed = exchange(io, endpoint, target, "GET", "If-Range: " + std::string(strong_etag) + "\r\n" + std::string(range));
        if (weak) {
            EXPECT_TRUE(has_status(resumed, "200"));
            EXPECT_EQ(resumed.find("\r\nContent-Range:"), std::string::npos);
            EXPECT_TRUE(resumed.ends_with("\r\n\r\npublic"));
        } else {
            EXPECT_TRUE(has_status(resumed, "206"));
            EXPECT_NE(resumed.find("\r\nContent-Range: bytes 1-2/6\r\n"), std::string::npos);
            EXPECT_TRUE(resumed.ends_with("\r\n\r\nub"));
        }
    }
    server.finish();
}

TEST(Ruvia, file_ranges_preserve_declared_content_coding) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto server = document_root_server();
    const auto& endpoint = server.endpoint();
    const auto& gzip = root_files().gzip_;
    const auto single = exchange(io, endpoint, "/gzip-file", "GET", "Accept-Encoding: gzip\r\nRange: bytes=0-1\r\n");
    EXPECT_TRUE(has_status(single, "206"));
    EXPECT_NE(single.find("\r\nContent-Encoding: gzip\r\n"), std::string::npos);
    EXPECT_NE(single.find("\r\nContent-Range: bytes 0-1/" + std::to_string(gzip.size()) + "\r\n"), std::string::npos);
    EXPECT_TRUE(single.ends_with("\r\n\r\n" + gzip.substr(0, 2)));

    const auto multiple = exchange(io, endpoint, "/gzip-file", "GET", "Accept-Encoding: gzip\r\nRange: bytes=0-1,10-11\r\n");
    EXPECT_TRUE(has_status(multiple, "200"));
    EXPECT_NE(multiple.find("\r\nContent-Encoding: gzip\r\n"), std::string::npos);
    EXPECT_NE(multiple.find("\r\nContent-Type: text/plain\r\n"), std::string::npos);
    EXPECT_EQ(multiple.find("\r\nContent-Range:"), std::string::npos);
    EXPECT_TRUE(multiple.ends_with("\r\n\r\n" + gzip));
    server.finish();
}

}  // namespace document_root_test
