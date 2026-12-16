#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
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
#include "ruvia/static_root.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"
namespace static_file_test {

[[nodiscard]] std::string read_file_response_body(const ruvia::http_response_file_view& file) {
    std::ifstream input(std::filesystem::path(file.native_path()), std::ios::binary);
    if (!input) {
        throw std::runtime_error("file response path could not be opened");
    }
    input.seekg(static_cast<std::streamoff>(file.offset()));
    std::string body{};
    body.resize(static_cast<std::size_t>(file.length()));
    input.read(body.data(), static_cast<std::streamsize>(body.size()));
    if (static_cast<std::size_t>(input.gcount()) != body.size()) {
        throw std::runtime_error("file response path did not contain the selected slice");
    }
    return body;
}

class static_file_test_request final {
public:
    void set_method(std::string_view method) {
        method_ = method;
    }

    void set_target(std::string_view target) {
        target_.assign(target);
    }

    void add_header(ruvia::http_header_view header) {
        headers_.emplace_back(header.name(), header.value());
    }

    [[nodiscard]] ruvia::test_request request() const {
        auto request_value = ruvia::test_request::method(method_, target_);
        for (const auto& [name, value] : headers_) {
            request_value.append_header(name, value);
        }
        return request_value;
    }

private:
    std::string method_{"GET"};
    std::string target_{"/"};
    std::vector<std::pair<std::string, std::string>> headers_{};
};

template <typename callback_type>
decltype(auto) with_static_context(const static_file_test_request& request, callback_type&& callback) {
    using result_type = typename std::invoke_result_t<callback_type, ruvia::context&>::value_type;
    std::optional<std::conditional_t<std::is_void_v<result_type>, bool, result_type>> result;
    std::exception_ptr error;
    static_cast<void>(ruvia::test::with_context(request.request(), [&](ruvia::context& context_value) -> ruvia::task<void> {
        try {
            if constexpr (std::is_void_v<result_type>) {
                co_await callback(context_value);
                result.emplace(true);
            } else {
                result.emplace(co_await callback(context_value));
            }
        } catch (...) {
            error = std::current_exception();
        }
        context_value.respond(context_value.text(""));
        co_return;
    }));
    if (error) {
        std::rethrow_exception(error);
    }
    if (!result) {
        throw std::runtime_error("static file request callback was not invoked");
    }
    if constexpr (!std::is_void_v<result_type>) {
        return result_type(std::move(*result));
    }
}

[[nodiscard]] ruvia::http_status_code static_file_status(const ruvia::static_root_snapshot& root, std::string_view path) {
    static_file_test_request request;
    return with_static_context(request, [&](ruvia::context& ctx) -> ruvia::task<ruvia::http_status_code> {
        co_return (co_await ctx.static_file(root, {.relative_path_ = path})).status();
    });
}

}  // namespace static_file_test

using static_file_test::read_file_response_body;
using static_file_test::static_file_status;
using static_file_test::static_file_test_request;
using static_file_test::with_static_context;

TEST(Ruvia, static_root_copies_public_mime_configuration_into_owned_storage) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory directory("ruvia_static_mime_resource_dir");
    const auto& dir = directory.path();
    std::ofstream(dir / "payload.custom-resource") << "content";

    {
        ruvia::static_root_options options;
        options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
        options.mime_types_.push_back(ruvia::static_mime_type{
            .extension_ = ".custom-resource",
            .content_type_ = "application/x-custom-resource-type",
        });
        ruvia::static_root_snapshot root(dir, options);
        options.mime_types_.front().content_type_ = "application/x-changed";
        static_file_test_request request;
        with_static_context(request, [&](ruvia::context& ctx) -> ruvia::task<void> {
            const auto response = co_await ctx.static_file(root, {.relative_path_ = "payload.custom-resource"});
            EXPECT_EQ(response.header("Content-Type"), std::string_view("application/x-custom-resource-type"));
        });
    }
}

TEST(Ruvia, static_root_serves_utf8_file_and_directory_urls) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory temporary("ruvia_static_utf8");
    const auto& dir = temporary.path();

    const auto filename = fs::path(u8"\u6587\u6863-\U0001F4C4.txt");
    const auto directory = fs::path(u8"\u76EE\u5F55-\U0001F4C1");
    fs::create_directory(dir / directory);
    for (const auto& [path, body] : std::array{std::pair{dir / filename, std::string_view("unicode-file-body")}, std::pair{dir / directory / "index.html", std::string_view("unicode-index-body")}}) {
        std::ofstream output(path, std::ios::binary);
        output << body;
        if (!output) {
            throw std::runtime_error("failed to write Unicode static file");
        }
    }

    ruvia::static_root_snapshot root(dir, {.index_file_ = "index.html", .resident_max_bytes_ = std::nullopt});
    struct case_value final {
        std::string_view relative_url_;
        std::string_view relative_path_;
        std::string_view body_;
        std::string_view content_type_;
    };
    // static_file takes the decoded path the encoded URL names.
    const case_value cases[]{
        {"%E6%96%87%E6%A1%A3-%F0%9F%93%84.txt", "\xE6\x96\x87\xE6\xA1\xA3-\xF0\x9F\x93\x84.txt", "unicode-file-body", "text/plain; charset=utf-8"},
        {"%E7%9B%AE%E5%BD%95-%F0%9F%93%81/", "\xE7\x9B\xAE\xE5\xBD\x95-\xF0\x9F\x93\x81/", "unicode-index-body", "text/html; charset=utf-8"},
    };
    for (const auto& item : cases) {
        static_file_test_request request;
        const std::string target = "/" + std::string(item.relative_url_);
        request.set_target(target);
        with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
            const auto response = co_await context_value.static_file(root, {.relative_path_ = item.relative_path_});
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_EQ(response.header("Content-Type"), std::optional<std::string_view>{item.content_type_});
            const auto file = response.file_body();
            EXPECT_TRUE(file.has_value());
            if (file) {
                EXPECT_EQ(file->length(), static_cast<std::uint64_t>(item.body_.size()));
                EXPECT_EQ(read_file_response_body(*file), item.body_);
            }
        });
    }
}

TEST(Ruvia, static_root_serves_every_default_file_type_with_its_media_type) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory directory("ruvia_static_default_types");
    const auto& dir = directory.path();

    const std::pair<std::string_view, std::string_view> cases[]{
        {"apng", "image/apng"},
        {"avif", "image/avif"},
        {"bmp", "image/bmp"},
        {"css", "text/css; charset=utf-8"},
        {"cur", "image/vnd.microsoft.icon"},
        {"eot", "application/vnd.ms-fontobject"},
        {"gif", "image/gif"},
        {"htm", "text/html; charset=utf-8"},
        {"html", "text/html; charset=utf-8"},
        {"ico", "image/vnd.microsoft.icon"},
        {"jpeg", "image/jpeg"},
        {"jpg", "image/jpeg"},
        {"js", "text/javascript; charset=utf-8"},
        {"json", "application/json; charset=utf-8"},
        {"map", "application/json; charset=utf-8"},
        {"mjs", "text/javascript; charset=utf-8"},
        {"otf", "font/otf"},
        {"png", "image/png"},
        {"svg", "image/svg+xml"},
        {"ttf", "font/ttf"},
        {"txt", "text/plain; charset=utf-8"},
        {"wasm", "application/wasm"},
        {"webmanifest", "application/manifest+json; charset=utf-8"},
        {"webp", "image/webp"},
        {"woff", "font/woff"},
        {"woff2", "font/woff2"},
        {"xml", "text/xml; charset=utf-8"},
        {"xsl", "text/xml; charset=utf-8"},
    };
    for (const auto& [extension, content_type] : cases) {
        std::ofstream(dir / ("file." + std::string(extension)), std::ios::binary) << "body";
    }

    ruvia::static_root_snapshot root(dir, {});
    for (const auto& [extension, content_type] : cases) {
        const auto relative_path = "file." + std::string(extension);
        static_file_test_request request;
        request.set_target(std::string("/") + relative_path);
        with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
            const auto response = co_await context_value.static_file(root, {.relative_path_ = relative_path});
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_EQ(response.header("Content-Type"), std::optional<std::string_view>{content_type});
        });
    }
}

TEST(Ruvia, file_response_preserves_normal_status_before_evaluating_request_conditions) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory directory("ruvia_file_normal_status");
    const auto& dir = directory.path();
    const auto path = dir / "payload.txt";
    {
        std::ofstream output(path, std::ios::binary);
        output << "0123456789";
    }
    struct case_value final {
        ruvia::http_status_code status_;
        ruvia::http_header_view condition_;
    };
    const case_value cases[]{
        {ruvia::http_status::not_found, {"If-None-Match", "*"}},
        {ruvia::http_status::temporary_redirect, {"If-Match", "\"different\""}},
        {ruvia::http_status::created, {"Range", "bytes=0-1"}},
    };
    ruvia::static_root_snapshot root(dir, {.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt});
    for (const auto& [indexed, item] : std::array{std::pair{false, cases[0]}, std::pair{true, cases[0]}, std::pair{false, cases[1]}, std::pair{true, cases[1]}, std::pair{false, cases[2]}, std::pair{true, cases[2]}}) {
        static_file_test_request request;
        request.add_header(item.condition_);
        with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
            const std::array headers{ruvia::http_header_view{"X-Context", "preserved"}};
            const ruvia::response_options head{.status_ = item.status_, .headers_ = headers};
            std::optional<ruvia::http_response> response;
            if (indexed) {
                response.emplace(co_await context_value.static_file(root, {.relative_path_ = "payload.txt"}, head));
            } else {
                response.emplace(co_await context_value.file({.path_ = path}, head));
            }
            EXPECT_TRUE(response.has_value());
            if (response) {
                EXPECT_EQ(response->status(), item.status_);
                EXPECT_EQ(response->header("X-Context"), std::optional<std::string_view>{"preserved"});
                EXPECT_TRUE(!response->header("Content-Range").has_value());
                // Every platform keeps the body file-backed for the pooled
                // reader.
                const auto file = response->file_body();
                EXPECT_TRUE(file.has_value());
                if (file) {
                    EXPECT_EQ(file->offset(), std::uint64_t{0});
                    EXPECT_EQ(file->length(), std::uint64_t{10});
                } else {
                    EXPECT_EQ(response->body_bytes().size(), std::size_t{10});
                }
            }
        });
    }
}

TEST(Ruvia, static_file_response_owns_path_after_handler_local_root_is_destroyed) {
    namespace fs = std::filesystem;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_local_root");
    const auto& dir = directory.path();
    {
        std::ofstream output(dir / "payload.txt", std::ios::binary | std::ios::trunc);
        output << "owned-static-path";
    }

    static_file_test_request request;
    request.set_method("GET");
    with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        // The root is borrowed until the task completes; it is destroyed only
        // after the awaited response exists.
        std::optional<ruvia::http_response> response;
        {
            ruvia::static_root_options options;
            options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
            options.resident_max_bytes_ = std::nullopt;
            auto handler_local_root = co_await ruvia::static_root_snapshot::open_async(dir, std::move(options));
            response.emplace(co_await context_value.static_file(handler_local_root, {.relative_path_ = "payload.txt", .content_type_ = "text/plain"}));
        }

        const auto file = response->file_body();
        EXPECT_TRUE(file.has_value());
        if (file.has_value()) {
            EXPECT_EQ(read_file_response_body(*file), std::string("owned-static-path"));
        }
    });
}

TEST(Ruvia, static_file_cold_task_completes_safely_after_local_root_is_moved_or_destroyed) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_cold_task_root_lifetime");
    const ruvia::test::scoped_temp_directory replacement_directory("ruvia_static_cold_task_replacement");
    const auto& dir = directory.path();
    const auto& other_dir = replacement_directory.path();
    constexpr std::string_view expected_body = "cold-task-survives-local-root-move-and-destruction";
    {
        std::ofstream output(dir / "payload.txt", std::ios::binary | std::ios::trunc);
        output << expected_body;
    }
    {
        std::ofstream output(other_dir / "payload.txt", std::ios::binary | std::ios::trunc);
        output << "different-root-payload";
    }

    for (const bool resident : {true, false}) {
        SCOPED_TRACE(resident);
        static_file_test_request request;
        request.set_method("GET");
        with_static_context(request, [dir, other_dir, resident, expected_body](ruvia::context& context_value) -> ruvia::task<void> {
            const auto make_options = [resident] {
                ruvia::static_root_options options;
                options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
                if (!resident) {
                    options.resident_max_bytes_ = std::nullopt;
                    options.resident_budget_bytes_ = std::nullopt;
                }
                return options;
            };

            // 1. Move-construct and move-assign over local_root before co_awaiting the cold task.
            auto local_root = co_await ruvia::static_root_snapshot::open_async(dir, make_options());
            auto moved_task = context_value.static_file(local_root, {.relative_path_ = "payload.txt", .content_type_ = "text/plain"});
            auto moved_target = std::move(local_root);
            EXPECT_FALSE(local_root.valid());
            moved_target = co_await ruvia::static_root_snapshot::open_async(other_dir, make_options());

            const auto moved_response = co_await std::move(moved_task);
            EXPECT_EQ(moved_response.status(), ruvia::http_status::ok);
            if (resident) {
                EXPECT_FALSE(moved_response.file_body().has_value());
                EXPECT_EQ(moved_response.body(), expected_body);
            } else {
                EXPECT_TRUE(moved_response.file_body().has_value());
                if (moved_response.file_body().has_value()) {
                    EXPECT_EQ(read_file_response_body(*moved_response.file_body()), expected_body);
                }
            }

            // 2. Destroy local_root completely before co_awaiting the cold task.
            std::optional<ruvia::task<ruvia::http_response>> destroyed_root_task;
            {
                auto ephemeral_root = co_await ruvia::static_root_snapshot::open_async(dir, make_options());
                destroyed_root_task.emplace(context_value.static_file(ephemeral_root, {.relative_path_ = "payload.txt", .content_type_ = "text/plain"}));
            }
            const auto destroyed_response = co_await std::move(*destroyed_root_task);
            EXPECT_EQ(destroyed_response.status(), ruvia::http_status::ok);
            if (resident) {
                EXPECT_FALSE(destroyed_response.file_body().has_value());
                EXPECT_EQ(destroyed_response.body(), expected_body);
            } else {
                EXPECT_TRUE(destroyed_response.file_body().has_value());
                if (destroyed_response.file_body().has_value()) {
                    EXPECT_EQ(read_file_response_body(*destroyed_response.file_body()), expected_body);
                }
            }
        });
    }
}

TEST(Ruvia, static_root_open_async_reports_retired_explicit_pool_at_await) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_retired_pool");
    ruvia::worker_pool loops({.loop_count_ = 1});
    loops.start();
    const auto loop = loops.loop(0);
    const auto prepare = [](ruvia::blocking_pool& pool, std::filesystem::path path) -> ruvia::task<ruvia::task<ruvia::static_root_snapshot>> {
        co_return ruvia::static_root_snapshot::open_async(pool, std::move(path));
    };
    const ruvia::blocking_pool_options options{.thread_count_ = 1, .queue_capacity_ = 1};
    std::optional<ruvia::blocking_pool> pool(std::in_place, options);
    auto pending = loop.submit(prepare(*pool, directory.path())).take_value().take_value();
    pool.emplace(options);
    auto opening = loop.submit(std::move(pending)).take_value();
    try {
        (void)std::move(opening).take_value();
        FAIL() << "the replacement pool must not index the directory";
    } catch (const ruvia::blocking_operation_rejected& error) {
        EXPECT_EQ(error.status(), ruvia::blocking_status::pool_stopped);
    }
    loops.join();
}

TEST(Ruvia, static_root_open_async_owns_borrowed_options_before_await) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_open_async_borrowed_options");
    const auto& dir = directory.path();
    {
        std::ofstream output(dir / "asset.custom", std::ios::binary | std::ios::trunc);
        output << "custom-payload";
    }
    {
        std::ofstream output(dir / "home.html", std::ios::binary | std::ios::trunc);
        output << "<h1>home</h1>";
    }
    {
        std::ofstream output(dir / "plain.unknown", std::ios::binary | std::ios::trunc);
        output << "raw-bytes";
    }

    static_file_test_request request;
    request.set_method("GET");
    with_static_context(request, [&](ruvia::context&) -> ruvia::task<void> {
        std::optional<ruvia::task<ruvia::static_root_snapshot>> pending;
        {
            std::string cache_control = "public, max-age=3600";
            std::string index_file = "home.html";
            std::string default_type = "application/x-fallback";
            std::string custom_ext = ".custom";
            std::string custom_mime = "application/x-custom-asset";

            ruvia::static_root_options options;
            options.cache_control_ = cache_control;
            options.index_file_ = index_file;
            options.default_content_type_ = default_type;
            options.mime_types_.push_back({.extension_ = custom_ext, .content_type_ = custom_mime});
            options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
            pending.emplace(ruvia::static_root_snapshot::open_async(dir, std::move(options)));

            // Overwrite and destroy every source string before awaiting the cold task.
            cache_control.assign(64, 'x');
            index_file.assign(64, 'y');
            default_type.assign(64, 'z');
            custom_ext.assign(64, 'w');
            custom_mime.assign(64, 'v');
        }

        const auto root = co_await std::move(*pending);
        const auto metadata = root.find("asset.custom");
        EXPECT_TRUE(metadata.has_value());
        if (metadata.has_value()) {
            EXPECT_EQ(metadata->content_type_, "application/x-custom-asset");
            EXPECT_EQ(metadata->cache_control_, "public, max-age=3600");
        }
        const auto fallback = root.find("plain.unknown");
        EXPECT_TRUE(fallback.has_value());
        if (fallback.has_value()) {
            EXPECT_EQ(fallback->content_type_, "application/x-fallback");
            EXPECT_EQ(fallback->cache_control_, "public, max-age=3600");
        }
        const auto index_meta = root.resolve("");
        EXPECT_TRUE(index_meta.has_value());
        if (index_meta.has_value()) {
            EXPECT_EQ(index_meta->size_, std::uint64_t{13});
            EXPECT_EQ(index_meta->cache_control_, "public, max-age=3600");
        }

        // Invalid options must also fail synchronously before returning a cold task.
        ruvia::static_root_options invalid_options;
        invalid_options.cache_control_ = "public\r\nX-Injected: 1";
        EXPECT_THROW((void)ruvia::static_root_snapshot::open_async(dir, std::move(invalid_options)), std::invalid_argument);

        auto path_with_null = dir.native();
        path_with_null.push_back(std::filesystem::path::value_type{});
        path_with_null.push_back('x');
        EXPECT_THROW((void)ruvia::static_root_snapshot::open_async(path_with_null), std::invalid_argument);
    });
}

TEST(Ruvia, static_file_responses_share_resident_bytes_beyond_root_lifetime) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_resident_lifetime");
    const auto& dir = directory.path();
    const std::string expected(4096, 'r');
    std::ofstream(dir / "resident.txt", std::ios::binary) << expected;

    static_file_test_request request;
    request.set_method("GET");
    with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        std::optional<ruvia::http_response> retained;
        {
            const auto root = co_await ruvia::static_root_snapshot::open_async(dir, {.resident_max_bytes_ = expected.size(), .resident_budget_bytes_ = expected.size()});
            retained.emplace(co_await context_value.static_file(root, {.relative_path_ = "resident.txt"}));
            const auto second = co_await context_value.static_file(root, {.relative_path_ = "resident.txt"});
            EXPECT_TRUE(retained->has_file_representation());
            EXPECT_FALSE(retained->file_body().has_value());
            EXPECT_EQ(second.body().data(), retained->body().data());
            EXPECT_EQ(second.body(), expected);
        }
        EXPECT_EQ(retained->body(), expected);
        auto extracted = std::move(*retained).take_body();
        EXPECT_EQ(extracted, expected);
        EXPECT_TRUE(retained->body().empty());
    });
}

TEST(Ruvia, resident_static_file_serializes_disjoint_ranges) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_resident_ranges");
    constexpr std::string_view contents = "0123456789";
    std::ofstream(directory.path() / "digits.txt", std::ios::binary) << contents;
    const ruvia::static_root_snapshot root(directory.path(), {.resident_max_bytes_ = contents.size(), .resident_budget_bytes_ = contents.size()});

    static_file_test_request request;
    request.add_header({"Range", "bytes=6-8,1-2"});
    const auto response = with_static_context(request, [&root](ruvia::context& context_value) {
        const ruvia::http_header_view fields[]{{"Content-Type", "text/plain; charset=utf-8"}};
        return context_value.static_file(root, {.relative_path_ = "digits.txt", .content_type_ = "text/plain"}, {.headers_ = fields});
    });
    EXPECT_EQ(response.status(), ruvia::http_status::partial_content);
    EXPECT_TRUE(response.has_file_representation());
    EXPECT_FALSE(response.has_multipart_file_body());
    EXPECT_FALSE(response.header("Content-Range").has_value());
    constexpr std::string_view type_prefix = "multipart/byteranges; boundary=";
    const auto type = response.header("Content-Type");
    ASSERT_TRUE(type && type->starts_with(type_prefix));
    const auto boundary = "--" + std::string(type->substr(type_prefix.size()));
    std::string expected;
    expected.append(boundary).append("\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Range: bytes 6-8/10\r\n\r\n678\r\n");
    expected.append(boundary).append("\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Range: bytes 1-2/10\r\n\r\n12\r\n");
    expected.append(boundary).append("--\r\n");
    EXPECT_EQ(response.body(), expected);
}

TEST(Ruvia, static_file_type_policy_has_closed_exact_alternatives) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory directory("ruvia_static_file_type_policy");
    const auto& dir = directory.path();
    std::ofstream(dir / "index.html") << "html";
    std::ofstream(dir / "asset.custom") << "custom";

    bool empty_only_threw = false;
    try {
        ruvia::static_root_snapshot rejected_root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::only}});
    } catch (const std::invalid_argument&) {
        empty_only_threw = true;
    }
    EXPECT_TRUE(empty_only_threw);

    for (const std::string_view invalid : {"", ".", "..", "a/b", "a\\b"}) {
        bool invalid_type_threw = false;
        try {
            ruvia::static_root_snapshot rejected_root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::only, .extensions_ = {std::string(invalid)}}});
        } catch (const std::invalid_argument&) {
            invalid_type_threw = true;
        }
        EXPECT_TRUE(invalid_type_threw);
    }

    ruvia::static_root_snapshot default_root(dir);
    EXPECT_TRUE(static_file_status(default_root, "index.html") == ruvia::http_status::ok);
    EXPECT_TRUE(static_file_status(default_root, "asset.custom") != ruvia::http_status::ok);

    ruvia::static_root_options all_options;
    all_options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    ruvia::static_root_snapshot all_root(dir, std::move(all_options));
    EXPECT_TRUE(static_file_status(all_root, "index.html") == ruvia::http_status::ok);
    EXPECT_TRUE(static_file_status(all_root, "asset.custom") == ruvia::http_status::ok);

    ruvia::static_root_options only_options;
    only_options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::only, .extensions_ = {".CUSTOM"}};
    ruvia::static_root_snapshot only_root(dir, std::move(only_options));
    EXPECT_TRUE(static_file_status(only_root, "index.html") != ruvia::http_status::ok);
    EXPECT_TRUE(static_file_status(only_root, "asset.custom") == ruvia::http_status::ok);
}

TEST(Ruvia, static_file_range_serving_status_and_content_range) {
    namespace fs = std::filesystem;
    using ruvia::http_header_view;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_range_dir");
    const auto& dir = directory.path();
    {
        std::ofstream out(dir / "data.txt", std::ios::binary | std::ios::trunc);
        const std::string content(100, 'a');
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    {
        std::ofstream out(dir / "empty.txt", std::ios::binary | std::ios::trunc);
    }
    static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    static_root_snapshot root(dir, std::move(options));

    const auto serve_method = [&root](std::string_view method, std::string_view path, std::string_view range, std::span<const http_header_view> response_fields = {}) {
        static_file_test_request request;
        request.set_method(method);
        if (!range.empty()) {
            request.add_header(http_header_view{"Range", range});
        }
        return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<std::pair<ruvia::http_status_code, std::string>> {
            const auto response = co_await context_value.static_file(root, {.relative_path_ = path, .content_type_ = "text/plain"}, {.headers_ = response_fields});
            co_return std::pair<ruvia::http_status_code, std::string>(response.status(), std::string(response.header("Content-Range").value_or("")));
        });
    };
    const auto serve_file = [&serve_method](std::string_view path, std::string_view range) {
        return serve_method("GET", path, range);
    };
    const auto serve = [&serve_file](std::string_view range) {
        return serve_file("data.txt", range);
    };

    // A valid single range -> 206 with the byte range echoed.
    const auto ok = serve("bytes=0-4");
    EXPECT_EQ(ok.first, ruvia::http_status::partial_content);
    EXPECT_EQ(ok.second, std::string("bytes 0-4/100"));

    // Multiple ranges produce a multipart representation without a top-level Content-Range.
    const auto multi = serve("bytes=0-9,20-29");
    EXPECT_EQ(multi.first, ruvia::http_status::partial_content);
    EXPECT_TRUE(multi.second.empty());

    // A wholly unsatisfiable range -> 416 with "bytes */size".
    const auto bad = serve("bytes=1000-2000");
    EXPECT_EQ(bad.first, ruvia::http_status::range_not_satisfiable);
    EXPECT_EQ(bad.second, std::string("bytes */100"));

    // Content-Range is owned by range selection, not caller response metadata.
    const std::array caller_fields{http_header_view{"Content-Range", "bytes 0-0/9"}};
    const auto overridden_single = serve_method("GET", "data.txt", "bytes=5-9", caller_fields);
    EXPECT_EQ(overridden_single.first, ruvia::http_status::partial_content);
    EXPECT_EQ(overridden_single.second, "bytes 5-9/100");
    const auto overridden_unsatisfied = serve_method("GET", "data.txt", "bytes=1000-2000", caller_fields);
    EXPECT_EQ(overridden_unsatisfied.first, ruvia::http_status::range_not_satisfiable);
    EXPECT_EQ(overridden_unsatisfied.second, "bytes */100");
    const auto overridden_multi = serve_method("GET", "data.txt", "bytes=0-9,20-29", caller_fields);
    EXPECT_EQ(overridden_multi.first, ruvia::http_status::partial_content);
    EXPECT_TRUE(overridden_multi.second.empty());

    // An unknown range unit MUST be ignored (RFC 9110 §14.2) -> full 200, not 416.
    const auto unknown_unit = serve("items=0-9");
    EXPECT_EQ(unknown_unit.first, ruvia::http_status::ok);

    // A syntactically malformed byte range is likewise ignored -> full 200.
    const auto malformed = serve("bytes=abc");
    EXPECT_EQ(malformed.first, ruvia::http_status::ok);

    // Range units are case-insensitive (RFC 9110 §14.1); this is still a 206.
    const auto case_insensitive_unit = serve("Bytes=5-9");
    EXPECT_EQ(case_insensitive_unit.first, ruvia::http_status::partial_content);
    EXPECT_EQ(case_insensitive_unit.second, std::string("bytes 5-9/100"));

    // RFC 9110 §14.2 defines Range handling only for GET. A HEAD request
    // carrying the same field must describe the full representation with 200,
    // not invent a partial 206 response with Content-Range metadata.
    const auto head = serve_method("HEAD", "data.txt", "bytes=0-4");
    EXPECT_EQ(head.first, ruvia::http_status::ok);
    EXPECT_TRUE(head.second.empty());

    // RFC 9110 §14.1.2: 0-byte representation cannot satisfy `bytes=0-0` (first-pos >= complete-length).
    const auto empty = serve_file("empty.txt", "bytes=0-0");
    EXPECT_EQ(empty.first, ruvia::http_status::range_not_satisfiable);
    EXPECT_EQ(empty.second, std::string("bytes */0"));

    const auto empty_suffix = serve_file("empty.txt", "bytes=-1");
    EXPECT_EQ(empty_suffix.first, ruvia::http_status::ok);
    EXPECT_TRUE(empty_suffix.second.empty());
}

TEST(Ruvia, static_file_takes_decoded_path_and_stays_traversal_safe) {
    namespace fs = std::filesystem;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_pct_dir");
    const auto& dir = directory.path();
    {
        std::ofstream out(dir / "my report.txt", std::ios::binary | std::ios::trunc);
        const std::string content(20, 'z');
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    fs::create_directories(dir / "sub");
    {
        std::ofstream out(dir / "sub" / "inner.txt", std::ios::binary | std::ios::trunc);
        out << "inner";
    }
    static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    static_root_snapshot root(dir, std::move(options));

    const auto serve = [&root](std::string_view path) {
        static_file_test_request request;
        request.set_method("GET");
        return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<ruvia::http_status_code> {
            co_return (co_await context_value.static_file(root, {.relative_path_ = path, .content_type_ = "text/plain"})).status();
        });
    };

    // relative_path_ is already a decoded file path: the real name resolves,
    // and an escape is the literal bytes of a name, never decoded a second time.
    EXPECT_EQ(serve("my report.txt"), ruvia::http_status::ok);
    EXPECT_EQ(serve("my%20report.txt"), ruvia::http_status::not_found);
    EXPECT_EQ(serve("sub%2Finner.txt"), ruvia::http_status::not_found);
    EXPECT_EQ(serve("sub/inner.txt"), ruvia::http_status::ok);
    EXPECT_EQ(serve("sub\\inner.txt"), ruvia::http_status::ok);

    // A "." or ".." segment is rejected (403), never resolved: a decoded
    // parameter can carry one behind an encoded separator that no route or
    // path scope saw, so even a path that would stay inside the root fails.
    EXPECT_EQ(serve("../etc/passwd"), ruvia::http_status::forbidden);
    EXPECT_EQ(serve("sub/../../etc"), ruvia::http_status::forbidden);
    EXPECT_EQ(serve("sub\\..\\..\\etc"), ruvia::http_status::forbidden);
    EXPECT_EQ(serve("sub/../my report.txt"), ruvia::http_status::forbidden);
    EXPECT_EQ(serve("sub\\..\\my report.txt"), ruvia::http_status::forbidden);
    EXPECT_EQ(serve("./my report.txt"), ruvia::http_status::forbidden);
    EXPECT_EQ(serve("sub/./inner.txt"), ruvia::http_status::forbidden);
    EXPECT_EQ(serve("sub/inner.txt/.."), ruvia::http_status::forbidden);
    EXPECT_EQ(serve("."), ruvia::http_status::forbidden);
    EXPECT_EQ(serve("sub//inner.txt"), ruvia::http_status::forbidden);

    // A NUL cannot occur in a filename and is rejected outright.
    EXPECT_EQ(serve(std::string_view("my\0report.txt", 13)), ruvia::http_status::forbidden);
}

TEST(Ruvia, static_file_declares_vary_accept_encoding_but_context_file_does_not) {
    namespace fs = std::filesystem;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_vary_dir");
    const auto& dir = directory.path();
    const auto file_path = dir / "app.js";
    {
        std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
        const std::string content(50, 'x');
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    static_root_snapshot root(dir, std::move(options));

    static_file_test_request request;
    request.set_method("GET");
    with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        // No sidecar and no Accept-Encoding -> the identity file is served, but it must
        // STILL declare Vary: Accept-Encoding: the same URL would serve a compressed
        // variant to a capable client, so a shared cache keyed only on the URL must not
        // reuse this identity body for everyone (RFC 9110 12.5.5 / RFC 9111 4.1). The
        // identity body carries no Content-Encoding.
        const auto served = co_await context_value.static_file(root, {.relative_path_ = "app.js", .content_type_ = "text/javascript"});
        EXPECT_EQ(served.status(), ruvia::http_status::ok);
        EXPECT_TRUE((served.header("Vary").value_or("").find("Accept-Encoding") != std::string_view::npos));
        EXPECT_TRUE(!served.header("Content-Encoding").has_value());

        // context::file serves a single path with no encoding negotiation, so it must
        // NOT declare Vary: Accept-Encoding (which would needlessly fragment caches).
        const auto direct = co_await context_value.file({.path_ = file_path});
        EXPECT_EQ(direct.status(), ruvia::http_status::ok);
        EXPECT_TRUE(!direct.header("Vary").has_value());
        EXPECT_EQ(direct.header("Content-Type").value_or(""), std::string_view("text/javascript; charset=utf-8"));
        // Every platform keeps the body file-backed for the pooled reader.
        EXPECT_TRUE(direct.file_body().has_value());
        if (direct.file_body()) {
            EXPECT_EQ(direct.file_body()->length(), static_cast<std::uint64_t>(fs::file_size(file_path)));
        }
    });
}

TEST(Ruvia, context_file_serves_borrowed_utf8_text_paths) {
    namespace fs = std::filesystem;

    const ruvia::test::scoped_temp_directory directory("ruvia_context_file_text_path_dir");
    const auto& dir = directory.path();
    // A non-ASCII name: Windows must widen the UTF-8 text, not read it in the
    // ANSI code page.
    const auto file_path = dir / fs::path(u8"caf\u00e9.txt");
    {
        std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
        out << "borrowed";
    }
    const auto utf8 = file_path.u8string();
    const std::string text(reinterpret_cast<const char*>(utf8.data()), utf8.size());
    // A view that is not NUL-terminated: the bytes after it must not be read.
    const std::string padded = std::string(text) + "-not-part-of-the-path";

    static_file_test_request request;
    request.set_method("GET");
    with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const auto status_of = [&](ruvia::borrowed_file_path path) -> ruvia::task<ruvia::http_status_code> {
            co_return (co_await context_value.file({.path_ = path})).status();
        };
        const auto matches_borrowed_body = [](const ruvia::http_response& response) {
            return response.file_body().has_value() && response.file_body()->length() == std::string_view("borrowed").size();
        };

        const auto from_text = co_await context_value.file({.path_ = text});
        EXPECT_EQ(from_text.status(), ruvia::http_status::ok);
        EXPECT_TRUE(matches_borrowed_body(from_text));
        EXPECT_EQ(from_text.header("Content-Type").value_or(""), std::string_view("text/plain; charset=utf-8"));

        const auto from_view = co_await context_value.file({.path_ = std::string_view(padded).substr(0, text.size())});
        EXPECT_EQ(from_view.status(), ruvia::http_status::ok);
        EXPECT_TRUE(matches_borrowed_body(from_view));

        const auto from_c_string = co_await context_value.file({.path_ = text.c_str()});
        EXPECT_EQ(from_c_string.status(), ruvia::http_status::ok);
        EXPECT_TRUE(matches_borrowed_body(from_c_string));

        const auto from_borrowed_text = co_await context_value.file({.path_ = ruvia::borrowed_text(text)});
        EXPECT_EQ(from_borrowed_text.status(), ruvia::http_status::ok);
        EXPECT_TRUE(matches_borrowed_body(from_borrowed_text));

        const auto from_path = co_await context_value.file({.path_ = file_path});
        EXPECT_EQ(from_path.status(), ruvia::http_status::ok);
        EXPECT_TRUE(matches_borrowed_body(from_path));

        // Neither path representation may silently open the prefix before a NUL.
        const std::string with_nul = text + std::string(1, '\0') + "x";
        EXPECT_EQ(co_await status_of(with_nul), ruvia::http_status::not_found);
        auto native_with_nul = file_path.native();
        native_with_nul.push_back(fs::path::value_type{});
        native_with_nul.push_back(static_cast<fs::path::value_type>('x'));
        const fs::path path_with_nul(std::move(native_with_nul));
        EXPECT_EQ(co_await status_of(path_with_nul), ruvia::http_status::not_found);
        EXPECT_EQ(co_await status_of(""), ruvia::http_status::not_found);
        EXPECT_EQ(co_await status_of(nullptr), ruvia::http_status::not_found);
        EXPECT_EQ(co_await status_of(ruvia::borrowed_file_path{}), ruvia::http_status::not_found);
        const std::string invalid_utf8 = std::string(text) + "\xff";
#if defined(__linux__)
        // A native Linux path can name these bytes; the UTF-8 text form cannot.
        const fs::path native_invalid_utf8(invalid_utf8);
        {
            std::ofstream out(native_invalid_utf8, std::ios::binary | std::ios::trunc);
            out << "native";
        }
        EXPECT_EQ(co_await status_of(native_invalid_utf8), ruvia::http_status::ok);
#endif
        EXPECT_EQ(co_await status_of(invalid_utf8), ruvia::http_status::not_found);
    });
}

TEST(Ruvia, file_errors_do_not_use_the_success_head) {
    const ruvia::test::scoped_temp_directory directory("ruvia_file_error_head");
    const auto& dir = directory.path();
    const auto present = dir / "present.txt";
    const auto missing = dir / "missing.txt";
    std::ofstream(present) << "present";
    const ruvia::static_root_snapshot root(dir);
    const std::array headers{ruvia::http_header_view{"Content-Type", "application/octet-stream"}};
    const ruvia::response_options head{.status_ = ruvia::http_status::created, .headers_ = headers};

    with_static_context({}, [&](ruvia::context& ctx) -> ruvia::task<void> {
        EXPECT_EQ((co_await ctx.file({.path_ = present}, head)).status(), ruvia::http_status::created);
        const auto indexed = co_await ctx.static_file(root, {.relative_path_ = "present.txt"}, head);
        EXPECT_EQ(indexed.status(), ruvia::http_status::created);
        EXPECT_EQ(indexed.header("Content-Type"), "application/octet-stream");

        const auto invalid_file = co_await ctx.file({.path_ = ""}, head);
        EXPECT_EQ(invalid_file.status(), ruvia::http_status::not_found);
        EXPECT_NE(invalid_file.header("Content-Type"), "application/octet-stream");
        EXPECT_EQ((co_await ctx.file({.path_ = missing}, head)).status(), ruvia::http_status::not_found);
        const auto invalid_static = co_await ctx.static_file(root, {.relative_path_ = "./present.txt"}, head);
        EXPECT_EQ(invalid_static.status(), ruvia::http_status::forbidden);
        EXPECT_NE(invalid_static.header("Content-Type"), "application/octet-stream");
        EXPECT_EQ((co_await ctx.static_file(root, {.relative_path_ = "missing.txt"}, head)).status(), ruvia::http_status::not_found);

        const ruvia::response_options invalid_head{.status_ = ruvia::http_status::continue_};
        EXPECT_THROW((void)ctx.file({.path_ = ""}, invalid_head), std::invalid_argument);
        EXPECT_THROW((void)ctx.static_file(root, {.relative_path_ = "missing.txt"}, invalid_head), std::invalid_argument);
    });
}

namespace {

// The public static_file() overload requires an lvalue root and pins its index.
template <typename root_type>
concept static_file_accepts_root = requires(ruvia::context& context_value, root_type&& root) { context_value.static_file(std::forward<root_type>(root), ruvia::static_file_response_options{}); };
static_assert(static_file_accepts_root<const ruvia::static_root_snapshot&>);
static_assert(!static_file_accepts_root<ruvia::static_root_snapshot>);
static_assert(!static_file_accepts_root<const ruvia::static_root_snapshot>);

}  // namespace

// file() and static_file() own their options before returning: a stored task
// awaited after its path, relative path and content type sources were
// overwritten and destroyed still serves what the call named.
TEST(Ruvia, file_and_static_file_own_their_options_before_returning) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory directory("ruvia_file_owned_options");
    const auto& dir = directory.path();
    {
        std::ofstream out(dir / "data.txt", std::ios::binary | std::ios::trunc);
        out << "owned-options";
    }
    ruvia::static_root_snapshot root(dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt});

    static_file_test_request request;
    request.set_method("GET");
    with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        std::optional<ruvia::task<ruvia::http_response>> from_path;
        std::optional<ruvia::task<ruvia::http_response>> from_text;
        std::optional<ruvia::task<ruvia::http_response>> from_root;
        {
            auto path = dir / "data.txt";
            const auto utf8 = path.u8string();
            std::string text(reinterpret_cast<const char*>(utf8.data()), utf8.size());
            std::string path_type("text/x-owned-path");
            std::string text_type("text/x-owned-text");
            std::string relative("data.txt");
            std::string root_type("text/x-owned-root");
            from_path.emplace(context_value.file({.path_ = path, .content_type_ = path_type}));
            from_text.emplace(context_value.file({.path_ = text, .content_type_ = text_type}));
            from_root.emplace(context_value.static_file(root, {.relative_path_ = relative, .content_type_ = root_type}));
            // Overwrite every source before it is destroyed, so a task still
            // reading one would name a different file or type.
            path = dir / "missing.txt";
            text.assign(text.size(), 'x');
            path_type.assign(path_type.size(), 'x');
            text_type.assign(text_type.size(), 'x');
            relative.assign(relative.size(), 'x');
            root_type.assign(root_type.size(), 'x');
        }
        const auto path_response = co_await std::move(*from_path);
        const auto text_response = co_await std::move(*from_text);
        const auto root_response = co_await std::move(*from_root);
        const auto serves = [](const ruvia::http_response& response, std::string_view content_type) {
            const auto file = response.file_body();
            return response.status() == ruvia::http_status::ok && response.header("Content-Type").value_or("") == content_type && file.has_value() && read_file_response_body(*file) == "owned-options";
        };
        EXPECT_TRUE(serves(path_response, "text/x-owned-path"));
        EXPECT_TRUE(serves(text_response, "text/x-owned-text"));
        EXPECT_TRUE(serves(root_response, "text/x-owned-root"));
    });
}

TEST(Ruvia, static_file_preserves_context_vary_when_adding_accept_encoding) {
    namespace fs = std::filesystem;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_vary_merge_dir");
    const auto& dir = directory.path();
    {
        std::ofstream out(dir / "app.js", std::ios::binary | std::ios::trunc);
        out << "console.log('ok');";
    }
    static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    static_root_snapshot root(dir, std::move(options));

    static_file_test_request request;
    request.set_method("GET");
    with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
        const std::array headers{ruvia::http_header_view{"Vary", "Origin"}};
        const auto response = co_await context_value.static_file(root, {.relative_path_ = "app.js", .content_type_ = "text/javascript"}, {.headers_ = headers});
        const auto vary = response.header("Vary").value_or("");
        // head metadata is applied after the file's base headers. It
        // must not erase the negotiation dimension, or a shared cache can reuse an
        // identity/encoded representation for the wrong Accept-Encoding request.
        EXPECT_TRUE(vary.find("Origin") != std::string_view::npos);
        EXPECT_TRUE(vary.find("Accept-Encoding") != std::string_view::npos);
    });
}

TEST(Ruvia, static_selected_encodings_revalidate_only_their_own_representation) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory directory("ruvia-static-selected-encodings");
    const auto path = directory.path() / "asset.txt";
    const auto sidecar = directory.path() / "asset.txt.gz";
    const std::string plain(256, 'a');
    const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, plain, {.max_encoded_bytes_ = 256});
    ASSERT_TRUE(encoded.has_value());
    ASSERT_TRUE((std::ofstream(path, std::ios::binary) << plain).good());
    ASSERT_TRUE((std::ofstream(sidecar, std::ios::binary) << *encoded).good());
    fs::last_write_time(path, fs::last_write_time(sidecar) - std::chrono::hours(1));
    // Surround the real gzip variant and the absent brotli variant with
    // similarly named entries that must not be mistaken for sidecars.
    for (const char* decoy : {"a.txt", "asset-.txt", "asset.txt.b.txt", "asset.txt.br.txt", "asset.txt.g.txt", "asset.txt.gz.txt", "z.txt"}) {
        ASSERT_TRUE((std::ofstream(directory.path() / decoy, std::ios::binary) << "not a sidecar").good());
    }
    const ruvia::static_root_snapshot files(directory.path(), {.cache_control_ = "max-age=60"});

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto loop = attachment.loop();
        // Enable only indexed sidecars, not on-the-fly response compression.
        ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            constexpr std::array fields{ruvia::http_header_view{"Vary", "Origin"}};
            stream.respond(co_await stream.static_file(files, {.relative_path_ = "asset.txt", .negotiate_precompressed_ = true}, {.headers_ = fields}));
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port()});
        const std::string origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client client(loop, {.base_url_ = origin, .decode_content_ = false, .versions_ = {.http2_ = false}});
        const auto fetch = [&](std::string_view encoding, std::string_view etag = {}) {
            auto request = client.executor().get("/asset.txt");
            request.set_header("Accept-Encoding", encoding);
            if (!etag.empty()) {
                request.set_header("If-None-Match", etag);
            }
            return std::move(request).send();
        };
        const auto expect_cache_fields = [](const ruvia::http_client_response& response) {
            bool varies_on_encoding = false;
            bool varies_on_origin = false;
            for (const auto& header : response.headers()) {
                if (ruvia::http_ascii_equals_ignore_case(header.name(), "Vary")) {
                    auto names = ruvia::http_field_name_list(header.value());
                    while (const auto name = names.next()) {
                        varies_on_encoding |= ruvia::http_ascii_equals_ignore_case(*name, "Accept-Encoding");
                        varies_on_origin |= ruvia::http_ascii_equals_ignore_case(*name, "Origin");
                    }
                    EXPECT_TRUE(names.valid());
                }
            }
            EXPECT_TRUE(varies_on_encoding);
            EXPECT_TRUE(varies_on_origin);
            EXPECT_EQ(response.header("Cache-Control"), "max-age=60");
        };
        const auto expect_content = [&](ruvia::http_client_response& response, bool gzip) -> ruvia::task<void> {
            EXPECT_EQ(response.status(), ruvia::http_status::ok);
            EXPECT_EQ(response.header("Content-Type"), "text/plain; charset=utf-8");
            EXPECT_EQ(response.header("Content-Encoding"), gzip ? std::optional<std::string_view>{"gzip"} : std::nullopt);
            expect_cache_fields(response);
            const auto body = co_await response.bytes();
            EXPECT_TRUE(body.has_value());
            if (body.has_value()) {
                EXPECT_EQ(body->text(), gzip ? *encoded : plain);
            }
        };

        std::exception_ptr failure;
        try {
            co_await server.start();
            constexpr std::array<std::string_view, 2> preferences{
                "gzip;q=0.4, identity;q=0.8",
                "br, gzip;q=0.8, identity;q=0",
            };
            std::array<std::string, 2> tags;
            for (std::size_t i = 0; i < preferences.size(); ++i) {
                SCOPED_TRACE(preferences[i]);
                auto response = (co_await fetch(preferences[i])).value();
                co_await expect_content(response, i == 1);
                const auto tag = response.header("ETag").value_or("");
                if (tag.size() < 2 || !tag.starts_with('"') || !tag.ends_with('"')) {
                    throw std::runtime_error("static representation did not publish a strong ETag");
                }
                tags[i] = tag;
            }
            EXPECT_NE(tags[0], tags[1]);

            // Either representation is legal at equal quality; its bytes,
            // content coding and strong validator must agree.
            auto tied = (co_await fetch("identity;q=0.5, gzip;q=0.5")).value();
            const bool gzip = tied.header("Content-Encoding").has_value();
            co_await expect_content(tied, gzip);
            EXPECT_EQ(tied.header("ETag"), tags[gzip ? 1 : 0]);

            for (std::size_t i = 0; i < preferences.size(); ++i) {
                SCOPED_TRACE(preferences[i]);
                for (const auto& tag : {tags[i], "W/" + tags[i]}) {
                    auto current = (co_await fetch(preferences[i], tag)).value();
                    EXPECT_EQ(current.status(), ruvia::http_status::not_modified);
                    EXPECT_EQ(current.header("ETag"), tags[i]);
                    expect_cache_fields(current);
                    const auto body = co_await current.bytes();
                    EXPECT_TRUE(body.has_value());
                    if (body.has_value()) {
                        EXPECT_TRUE(body->text().empty());
                    }
                }
                auto other = (co_await fetch(preferences[i], "W/" + tags[1 - i])).value();
                co_await expect_content(other, i == 1);
                EXPECT_EQ(other.header("ETag"), tags[i]);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    ruvia::test::run_worker_tasks(attachment, run());
}

TEST(Ruvia, static_directory_negotiation_tracks_sidecar_only_refreshes) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory directory("ruvia_directory_sidecar");
    const auto docs = directory.path() / "docs";
    fs::create_directory(docs);
    const auto index = docs / "index.html";
    const auto sidecar = docs / "index.html.gz";
    const std::string content(512, 'a');
    ASSERT_TRUE((std::ofstream(index, std::ios::binary) << content).good());
    const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, content, {.max_encoded_bytes_ = content.size()});
    ASSERT_TRUE(encoded);
    ruvia::static_root_publisher publisher({.root_ = directory.path(), .refresh_interval_ = std::nullopt});
    static_file_test_request request;
    request.add_header({"Accept-Encoding", "gzip, identity;q=0"});
    const auto serve = [&](const ruvia::static_root_snapshot& root) {
        return with_static_context(request, [&](ruvia::context& ctx) -> ruvia::task<ruvia::http_response> {
            return ctx.static_file(root, {.relative_path_ = "docs/", .negotiate_precompressed_ = true});
        });
    };
    const auto initial = publisher.snapshot();
    EXPECT_EQ(serve(*initial).status(), ruvia::http_status::not_acceptable);
    ASSERT_TRUE((std::ofstream(sidecar, std::ios::binary) << *encoded).good());
    fs::last_write_time(sidecar, fs::last_write_time(index) + std::chrono::hours(1));
    ASSERT_TRUE(publisher.refresh_now());
    const auto compressed = publisher.snapshot();
    EXPECT_FALSE(compressed->find("docs/index.html.gz"));
    const auto response = serve(*compressed);
    ASSERT_EQ(response.status(), ruvia::http_status::ok);
    EXPECT_EQ(response.header("Content-Encoding"), "gzip");
    EXPECT_EQ(response.body(), *encoded);

    fs::remove(sidecar);
    ASSERT_TRUE(publisher.refresh_now());
    EXPECT_EQ(serve(*publisher.snapshot()).status(), ruvia::http_status::not_acceptable);
    const auto retained = serve(*compressed);
    EXPECT_EQ(retained.body(), *encoded);
}

TEST(Ruvia, static_file_if_range_dates_do_not_authorize_partial_responses) {
    namespace fs = std::filesystem;
    using ruvia::http_header_view;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_if_range_dir");
    const auto& dir = directory.path();
    {
        std::ofstream out(dir / "data.txt", std::ios::binary | std::ios::trunc);
        const std::string content(100, 'a');
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    static_root_snapshot root(dir, std::move(options));

    // Serve with a Range plus an optional If-Range; returns (status, Last-Modified).
    const auto serve = [&root](std::optional<std::string_view> if_range) {
        static_file_test_request request;
        request.set_method("GET");
        request.add_header(http_header_view{"Range", "bytes=0-4"});
        if (if_range.has_value()) {
            request.add_header(http_header_view{"If-Range", *if_range});
        }
        return with_static_context(request, [&](ruvia::context& ctx) -> ruvia::task<std::pair<ruvia::http_status_code, std::string>> {
            const auto response = co_await ctx.static_file(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"});
            co_return std::pair<ruvia::http_status_code, std::string>(response.status(), std::string(response.header("Last-Modified").value_or("")));
        });
    };

    // Discover the representation's current Last-Modified via a bare range request.
    const auto base = serve(std::nullopt);
    EXPECT_EQ(base.first, ruvia::http_status::partial_content);
    EXPECT_TRUE(!base.second.empty());
    const auto last_modified = ruvia::parse_http_date(base.second);
    EXPECT_TRUE(last_modified.has_value());
    // Matching whole seconds do not establish a strong file validator.
    EXPECT_EQ(serve(base.second).first, ruvia::http_status::ok);

    // A present empty If-Range is not an entity-tag or HTTP-date. Its condition
    // is therefore false, so it must suppress the Range rather than being
    // confused with an absent field and producing a partial response.
    EXPECT_EQ(serve(std::string_view{}).first, ruvia::http_status::ok);
}

TEST(Ruvia, file_if_range_same_second_updates_require_an_etag) {
    namespace fs = std::filesystem;
    using namespace std::chrono;
    const ruvia::test::scoped_temp_directory directory("ruvia_if_range_same_second");
    const auto& dir = directory.path();
    const auto path = dir / "data.txt";
    const auto base_time = floor<seconds>(fs::file_time_type::clock::now()) - hours(24);
    const auto write_version = [&](std::string_view content, milliseconds fraction) {
        {
            std::ofstream output(path, std::ios::binary | std::ios::trunc);
            output.write(content.data(), static_cast<std::streamsize>(content.size()));
        }
        fs::last_write_time(path, base_time + fraction);
    };
    // The bytes a response carries: in memory, or the file range it names.
    const auto served_bytes = [](const ruvia::http_response& response) {
        const auto file = response.file_body();
        return file ? static_file_test::read_file_response_body(*file) : std::string(response.body());
    };
    struct observation final {
        ruvia::http_status_code status_{ruvia::http_status::internal_server_error};
        std::string last_modified_{};
        std::string etag_{};
        std::string bytes_{};
    };
    for (const bool use_static : {false, true}) {
        std::optional<ruvia::static_root_snapshot> root;
        const auto serve = [&](bool range, std::optional<std::string_view> if_range) {
            auto request = ruvia::test_request::get("/data.txt");
            if (range) {
                request.set_header("Range", "bytes=4-8");
            }
            if (if_range) {
                request.set_header("If-Range", *if_range);
            }
            observation result{};
            (void)ruvia::test::with_context(request, [&](ruvia::context& context) -> ruvia::task<void> {
                const auto response = use_static ? co_await context.static_file(*root, {.relative_path_ = "data.txt"}) : co_await context.file({.path_ = path});
                result = observation{
                    response.status(),
                    std::string(response.header("Last-Modified").value_or("")),
                    std::string(response.header("ETag").value_or("")),
                    served_bytes(response),
                };
                co_return;
            });
            return result;
        };
        write_version("abcdefghij", milliseconds(100));
        if (use_static) {
            root.emplace(dir);
        }
        const auto before = serve(false, std::nullopt);
        root.reset();
        write_version("0123456789", milliseconds(500));
        if (use_static) {
            root.emplace(dir);
        }
        const auto after = serve(false, std::nullopt);
        EXPECT_EQ(before.status_, ruvia::http_status::ok);
        EXPECT_EQ(after.status_, ruvia::http_status::ok);
        EXPECT_EQ(before.last_modified_, after.last_modified_);
        EXPECT_TRUE(before.etag_ != after.etag_);
        const auto date_range = serve(true, before.last_modified_);
        EXPECT_EQ(date_range.status_, ruvia::http_status::ok);
        EXPECT_EQ(date_range.bytes_, std::string("0123456789"));
        EXPECT_EQ(serve(true, before.etag_).status_, ruvia::http_status::ok);
        const auto etag_range = serve(true, after.etag_);
        EXPECT_EQ(etag_range.status_, ruvia::http_status::partial_content);
        EXPECT_EQ(etag_range.bytes_, std::string("45678"));
    }
}

// RFC 9110 §15.3.7: a 206 answering a matched If-Range SHOULD NOT repeat
// representation fields beyond the required ones; without If-Range it MUST
// carry every representation field a 200 would.
TEST(Ruvia, file_partial_responses_to_if_range_omit_repeated_representation_fields) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory directory("ruvia_if_range_partial_fields");
    const auto& dir = directory.path();
    const auto path = dir / "data.txt";
    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output << "0123456789";
    }
    struct observation final {
        ruvia::http_status_code status_{ruvia::http_status::internal_server_error};
        std::optional<std::string> content_type_{};
        std::optional<std::string> last_modified_{};
        std::optional<std::string> etag_{};
        std::optional<std::string> content_range_{};
    };
    const auto copy = [](std::optional<std::string_view> value) {
        return value ? std::optional<std::string>(std::string(*value)) : std::nullopt;
    };
    std::optional<ruvia::static_root_snapshot> root;
    root.emplace(dir);
    for (const bool use_static : {false, true}) {
        const auto serve = [&](std::string_view range, std::optional<std::string_view> if_range) {
            auto request = ruvia::test_request::get("/data.txt");
            request.set_header("Range", range);
            if (if_range) {
                request.set_header("If-Range", *if_range);
            }
            observation result{};
            (void)ruvia::test::with_context(request, [&](ruvia::context& context) -> ruvia::task<void> {
                const auto response = use_static ? co_await context.static_file(*root, {.relative_path_ = "data.txt"}) : co_await context.file({.path_ = path, .content_type_ = "text/plain"});
                result = observation{response.status(), copy(response.header("Content-Type")), copy(response.header("Last-Modified")), copy(response.header("ETag")), copy(response.header("Content-Range"))};
                co_return;
            });
            return result;
        };
        const auto plain = serve("bytes=4-8", std::nullopt);
        EXPECT_EQ(plain.status_, ruvia::http_status::partial_content);
        EXPECT_TRUE(plain.content_type_.has_value());
        EXPECT_TRUE(plain.last_modified_.has_value());
        EXPECT_TRUE(plain.etag_.has_value());
        const auto etag = plain.etag_ ? std::string_view(*plain.etag_) : std::string_view{};

        const auto conditional = serve("bytes=4-8", etag);
        EXPECT_EQ(conditional.status_, ruvia::http_status::partial_content);
        EXPECT_TRUE(!conditional.content_type_.has_value());
        EXPECT_TRUE(!conditional.last_modified_.has_value());
        EXPECT_TRUE(conditional.etag_ == std::optional<std::string_view>(etag));
        EXPECT_TRUE(conditional.content_range_ == std::optional<std::string>(std::string("bytes 4-8/10")));

        const auto multipart = serve("bytes=0-1,4-5", etag);
        EXPECT_EQ(multipart.status_, ruvia::http_status::partial_content);
        EXPECT_TRUE(multipart.content_type_.has_value() && multipart.content_type_->starts_with("multipart/byteranges; boundary="));
        EXPECT_TRUE(!multipart.last_modified_.has_value());
        EXPECT_TRUE(multipart.etag_ == std::optional<std::string_view>(etag));
    }
    root.reset();
}

TEST(Ruvia, static_file_historical_last_modified_supports_date_preconditions) {
    namespace fs = std::filesystem;
    using namespace std::chrono;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_historical_mtime_dir");
    const auto& dir = directory.path();
    const auto path = dir / "data.txt";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "historical";
    }
    // Relate the two native clocks without depending on vendor-specific
    // file_clock::from_sys/from_utc APIs. Sub-second sampling is immaterial.
    const auto offset = seconds{-315619200} - duration_cast<seconds>(system_clock::now().time_since_epoch());
    std::error_code ec;
    fs::last_write_time(path, fs::file_time_type::clock::now() + offset, ec);
    EXPECT_TRUE(!ec);
    ruvia::static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    ruvia::static_root_snapshot root(dir, std::move(options));

    const auto serve = [&](bool snapshot, std::optional<std::string_view> since) {
        static_file_test_request request;
        request.set_method("GET");
        if (since) {
            request.add_header(ruvia::http_header_view{"If-Modified-Since", *since});
        }
        return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<std::pair<ruvia::http_status_code, std::string>> {
            const auto response = snapshot ? co_await context_value.static_file(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"}) : co_await context_value.file({.path_ = path, .content_type_ = "text/plain"});
            co_return std::pair(response.status(), std::string(response.header("Last-Modified").value_or("")));
        });
    };
    for (const auto snapshot : {false, true}) {
        const auto base = serve(snapshot, std::nullopt);
        EXPECT_EQ(base.first, ruvia::http_status::ok);
        const auto date = ruvia::parse_http_date(base.second);
        EXPECT_TRUE(date.has_value());
        if (date) {
            EXPECT_TRUE(*date >= -315619260 && *date <= -315619140);
        }
        EXPECT_EQ(serve(snapshot, base.second).first, ruvia::http_status::not_modified);
        EXPECT_EQ(serve(snapshot, "Thu, 01 Jan 1959 00:00:00 GMT").first, ruvia::http_status::ok);
    }
}

TEST(Ruvia, static_file_clamps_future_last_modified_and_rejects_it_for_if_range) {
    namespace fs = std::filesystem;
    using ruvia::http_header_view;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_future_mtime_dir");
    const auto& dir = directory.path();
    const auto path = dir / "data.txt";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "future";
    }
    std::error_code ec;
    fs::last_write_time(path, fs::file_time_type::clock::now() + std::chrono::hours(24), ec);
    EXPECT_TRUE(!ec);

    static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    static_root_snapshot root(dir, std::move(options));

    const auto serve = [&root](std::optional<std::string_view> if_range) {
        static_file_test_request request;
        request.set_method("GET");
        request.add_header(http_header_view{"Range", "bytes=0-1"});
        if (if_range.has_value()) {
            request.add_header(http_header_view{"If-Range", *if_range});
        }
        return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<std::pair<ruvia::http_status_code, std::string>> {
            const auto response = co_await context_value.static_file(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"});
            co_return std::pair<ruvia::http_status_code, std::string>(response.status(), std::string(response.header("Last-Modified").value_or("")));
        });
    };

    const auto before = std::time(nullptr);
    const auto base = serve(std::nullopt);
    const auto after = std::time(nullptr);
    EXPECT_EQ(base.first, ruvia::http_status::partial_content);
    const auto last_modified = ruvia::parse_http_date(base.second);
    EXPECT_TRUE(last_modified.has_value());
    EXPECT_TRUE(last_modified.value_or(after + 1) >= before);
    EXPECT_TRUE(last_modified.value_or(after + 1) <= after);

    // The clamped wire date is the response time, not the file's actual
    // validator. It is therefore weak and cannot authorize stitching a partial
    // response into the client's stored representation.
    EXPECT_EQ(serve(base.second).first, ruvia::http_status::ok);

    constexpr std::string_view supplied_future = "Fri, 31 Dec 9999 23:59:59 GMT";
    constexpr std::string_view supplied_past = "Sun, 06 Nov 1994 08:49:37 GMT";
    const auto conditional_date = ruvia::format_http_date(after + 3600);
    ASSERT_TRUE(conditional_date.has_value());
    const auto serve_with_override = [&](bool snapshot, std::string_view supplied, bool conditional) {
        static_file_test_request request;
        request.set_method("GET");
        if (conditional) {
            request.add_header(http_header_view{"If-Modified-Since", std::string_view(conditional_date->data(), conditional_date->size())});
        }
        const std::array headers{http_header_view{"Last-Modified", supplied}};
        const ruvia::response_options head{.headers_ = headers};
        return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<std::pair<ruvia::http_status_code, std::string>> {
            const auto response = snapshot ? co_await context_value.static_file(root, {.relative_path_ = "data.txt"}, head) : co_await context_value.file({.path_ = path}, head);
            co_return std::pair<ruvia::http_status_code, std::string>(response.status(), std::string(response.header("Last-Modified").value_or("")));
        });
    };
    for (const bool snapshot : {false, true}) {
        SCOPED_TRACE(snapshot);
        const auto check_before = std::time(nullptr);
        const auto full = serve_with_override(snapshot, supplied_future, false);
        const auto not_modified = serve_with_override(snapshot, supplied_future, true);
        const auto check_after = std::time(nullptr);
        EXPECT_EQ(full.first, ruvia::http_status::ok);
        EXPECT_EQ(not_modified.first, ruvia::http_status::not_modified);
        for (const auto* value : {&full, &not_modified}) {
            const auto date = ruvia::parse_http_date(value->second);
            ASSERT_TRUE(date.has_value());
            EXPECT_GE(*date, check_before);
            EXPECT_LE(*date, check_after);
        }
        EXPECT_EQ(serve_with_override(snapshot, supplied_past, false).second, supplied_past);
    }
}

TEST(Ruvia, file_last_modified_does_not_exceed_explicit_response_date) {
    using ruvia::http_header_view;
    const ruvia::test::scoped_temp_directory directory("ruvia_file_explicit_date");
    const auto& root_path = directory.path();
    const auto path = root_path / "data.txt";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "contents";
    }
    ruvia::static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    ruvia::static_root_snapshot root(root_path, std::move(options));

    struct date_case final {
        std::string_view wire_date_;
        std::string_view cap_;
        std::string_view later_;
        std::string_view earlier_;
    };
    constexpr date_case cases[] = {
        {"Sun, 06 Nov 1994 08:49:37 GMT", "Sun, 06 Nov 1994 08:49:37 GMT", "Mon, 07 Nov 1994 08:49:37 GMT", "Sat, 05 Nov 1994 08:49:37 GMT"},
        {"Sat, 31 Dec 2016 23:59:60 GMT", "Sat, 31 Dec 2016 23:59:59 GMT", "Sun, 01 Jan 2017 00:00:00 GMT", "Sat, 31 Dec 2016 23:59:58 GMT"},
    };
    for (const auto& dates : cases) {
        SCOPED_TRACE(dates.wire_date_);
        for (const bool snapshot : {false, true}) {
            SCOPED_TRACE(snapshot);
            for (const auto supplied : {std::string_view{}, dates.later_, dates.earlier_}) {
                SCOPED_TRACE(supplied);
                const std::array headers{http_header_view{"Date", dates.wire_date_}, http_header_view{"Last-Modified", supplied}};
                const auto head = ruvia::response_options{.headers_ = std::span(headers).first(supplied.empty() ? 1 : 2)};
                const auto effective = supplied == dates.earlier_ ? supplied : dates.cap_;
                const auto serve = [&](std::string_view condition) {
                    static_file_test_request request;
                    request.set_method("GET");
                    if (!condition.empty()) {
                        request.add_header(http_header_view{condition, effective});
                    }
                    return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<ruvia::http_status_code> {
                        const auto response = snapshot ? co_await context_value.static_file(root, {.relative_path_ = "data.txt"}, head) : co_await context_value.file({.path_ = path}, head);
                        EXPECT_EQ(response.header("Date"), dates.wire_date_);
                        if (response.status() == ruvia::http_status::ok) {
                            EXPECT_EQ(response.header("Last-Modified"), effective);
                        }
                        co_return response.status();
                    });
                };
                EXPECT_EQ(serve(""), ruvia::http_status::ok);
                EXPECT_EQ(serve("If-Modified-Since"), ruvia::http_status::not_modified);
            }
        }
    }
}

TEST(Ruvia, static_file_without_response_validators_still_enforces_preconditions) {
    namespace fs = std::filesystem;
    using ruvia::http_header_view;
    using ruvia::static_range_request_policy;
    using ruvia::static_response_validator_policy;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_ifrange_novalidator_dir");
    const auto& dir = directory.path();
    {
        std::ofstream out(dir / "data.txt", std::ios::binary | std::ios::trunc);
        const std::string content(100, 'a');
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    options.range_requests_ = static_range_request_policy::honor;
    options.response_validators_ = static_response_validator_policy::omit;  // no ETag / Last-Modified on responses
    static_root_snapshot root(dir, std::move(options));

    const auto serve = [&root](std::string_view if_range) {
        static_file_test_request request;
        request.set_method("GET");
        request.add_header(http_header_view{"Range", "bytes=0-4"});
        if (!if_range.empty()) {
            request.add_header(http_header_view{"If-Range", if_range});
        }
        return with_static_context(request, [&](ruvia::context& ctx) -> ruvia::task<ruvia::http_status_code> {
            co_return (co_await ctx.static_file(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"})).status();
        });
    };

    // A plain range with no If-Range is still honored without validators -> 206.
    EXPECT_EQ(serve(""), ruvia::http_status::partial_content);
    // A range WITH If-Range but no server validator cannot be confirmed, so the
    // Range MUST be ignored and the full representation served (RFC 9110 13.1.5) --
    // not a 206 stitched from bytes the client cannot verify it still holds.
    // (Gating the If-Range check on response validator emission skipped it and returned 206.)
    EXPECT_EQ(serve("\"stale-etag\""), ruvia::http_status::ok);
    EXPECT_EQ(serve("Wed, 21 Oct 2015 07:28:00 GMT"), ruvia::http_status::ok);

    struct conditional_result final {
        ruvia::http_status_code status_;
        bool has_etag_;
        bool has_last_modified_;
    };
    const auto serve_conditional = [&root](std::string_view method, std::string_view name, std::string_view value) {
        static_file_test_request request;
        request.set_method(method);
        if (!name.empty()) {
            request.add_header(http_header_view{name, value});
        }
        return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<conditional_result> {
            const auto response = co_await context_value.static_file(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"});
            co_return conditional_result{response.status(), response.header("ETag").has_value(), response.header("Last-Modified").has_value()};
        });
    };

    const auto plain = serve_conditional("GET", {}, {});
    EXPECT_EQ(plain.status_, ruvia::http_status::ok);
    EXPECT_TRUE(!plain.has_etag_);
    EXPECT_TRUE(!plain.has_last_modified_);

    // Disabling response validator fields does not disable request
    // preconditions. Wildcard conditions test whether a current representation
    // exists and therefore require no ETag at all; date conditions use the
    // origin's file metadata even when Last-Modified is not emitted.
    const auto get_existing = serve_conditional("GET", "If-None-Match", "*");
    EXPECT_EQ(get_existing.status_, ruvia::http_status::not_modified);
    EXPECT_TRUE(!get_existing.has_etag_);
    EXPECT_TRUE(!get_existing.has_last_modified_);
    EXPECT_EQ(serve_conditional("POST", "If-None-Match", "*").status_, ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve_conditional("POST", "If-Match", "*").status_, ruvia::http_status::ok);
    EXPECT_EQ(serve_conditional("POST", "If-Match", "\"stale\"").status_, ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve_conditional("POST", "If-Unmodified-Since", "Thu, 01 Jan 1970 00:00:00 GMT").status_, ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve_conditional("GET", "If-Modified-Since", "Fri, 31 Dec 9999 23:59:59 GMT").status_, ruvia::http_status::not_modified);
}

TEST(Ruvia, static_file_if_match_takes_precedence_over_if_unmodified_since) {
    namespace fs = std::filesystem;
    using ruvia::http_header_view;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_precedence_dir");
    const auto& dir = directory.path();
    {
        std::ofstream out(dir / "data.txt", std::ios::binary | std::ios::trunc);
        const std::string content(100, 'a');
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    static_root_snapshot root(dir, std::move(options));

    struct header final {
        std::string_view name_;
        std::string_view value_;
    };
    const auto serve_method = [&root](std::string_view method, std::initializer_list<header> headers) {
        static_file_test_request request;
        request.set_method(method);
        for (const auto& header : headers) {
            request.add_header(http_header_view{header.name_, header.value_});
        }
        return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<std::pair<ruvia::http_status_code, std::string>> {
            const auto response = co_await context_value.static_file(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"});
            co_return std::pair<ruvia::http_status_code, std::string>(response.status(), std::string(response.header("ETag").value_or("")));
        });
    };
    const auto serve = [&serve_method](std::initializer_list<header> headers) {
        return serve_method("GET", headers);
    };

    // Discover the current strong ETag with a bare request.
    const auto base = serve({});
    EXPECT_EQ(base.first, ruvia::http_status::ok);
    const std::string etag(base.second);
    EXPECT_TRUE(!etag.empty());
    // A compact strong validator: a quoted 64-bit digest, not the raw size,
    // timestamp and volume/file index it is derived from.
    EXPECT_EQ(etag.size(), std::size_t{18});
    EXPECT_TRUE(etag.front() == '"' && etag.back() == '"');
    EXPECT_TRUE(etag.find_first_not_of("0123456789abcdef", 1) == etag.size() - 1);
    // A date well before the file's mtime -> If-Unmodified-Since fails on its own.
    constexpr std::string_view old_date = "Thu, 01 Jan 1970 00:00:00 GMT";

    // If-Unmodified-Since alone (stale date) is a 412 precondition failure.
    EXPECT_EQ(serve({{"If-Unmodified-Since", old_date}}).first, ruvia::http_status::precondition_failed);

    // With a matching If-Match present, RFC 9110 §13.2.2 requires If-Unmodified-Since
    // to be ignored -- the strong validator matched, so serve 200 rather than 412.
    EXPECT_EQ(serve({{"If-Match", etag}, {"If-Unmodified-Since", old_date}}).first, ruvia::http_status::ok);

    // Presence is distinct from a non-empty field value. The empty #entity-tag
    // list matches no current representation, so an empty If-Match fails rather
    // than being treated as if the field were absent.
    EXPECT_EQ(serve({{"If-Match", ""}}).first, ruvia::http_status::precondition_failed);

    constexpr std::string_view future_date = "Fri, 31 Dec 9999 23:59:59 GMT";
    EXPECT_EQ(serve({{"If-Modified-Since", future_date}}).first, ruvia::http_status::not_modified);
    // Even an empty If-None-Match is present and therefore takes precedence over
    // If-Modified-Since. Its empty list does not match, so the response is 200.
    EXPECT_EQ(serve({{"If-None-Match", ""}, {"If-Modified-Since", future_date}}).first, ruvia::http_status::ok);

    // If-Match and If-None-Match are list fields. Repeated field lines are
    // equivalent to one comma-joined value, so a match on the first line must
    // not be lost when the known-header cache records the second line.
    EXPECT_EQ(serve({{"If-Match", etag}, {"If-Match", "\"stale\""}}).first, ruvia::http_status::ok);
    EXPECT_EQ(serve({{"If-None-Match", etag}, {"If-None-Match", "\"stale\""}}).first, ruvia::http_status::not_modified);

    // Preconditions protect unsafe methods too. A matching If-None-Match or a
    // stale If-Match / If-Unmodified-Since on POST must fail with 412 instead of
    // serving the file as an unconditional 200.
    EXPECT_EQ(serve_method("POST", {{"If-None-Match", etag}}).first, ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve_method("POST", {{"If-Match", "\"stale\""}}).first, ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve_method("POST", {{"If-Unmodified-Since", old_date}}).first, ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve_method("POST", {{"If-Match", etag}}).first, ruvia::http_status::ok);
    EXPECT_EQ(serve_method("POST", {{"If-None-Match", "\"stale\""}}).first, ruvia::http_status::ok);
    EXPECT_EQ(serve_method("POST", {{"If-Modified-Since", future_date}}).first, ruvia::http_status::ok);

    // OPTIONS does not select or modify a representation, so RFC 9110 §13.2.1
    // requires these conditional fields to be ignored for that method.
    EXPECT_EQ(serve_method("OPTIONS", {{"If-Match", "\"stale\""}}).first, ruvia::http_status::ok);
}

TEST(Ruvia, static_file_conditional_request_serving) {
    namespace fs = std::filesystem;
    using ruvia::http_header_view;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_conditional_dir");
    const auto& dir = directory.path();
    {
        std::ofstream out(dir / "data.txt", std::ios::binary | std::ios::trunc);
        const std::string content(100, 'a');
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }
    static_root_options options;
    options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
    static_root_snapshot root(dir, std::move(options));

    const auto serve = [&root](std::string_view header_name, std::string_view header_value) {
        static_file_test_request request;
        request.set_method("GET");
        if (!header_name.empty()) {
            request.add_header(http_header_view{header_name, header_value});
        }
        return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<std::pair<ruvia::http_status_code, std::string>> {
            const auto response = co_await context_value.static_file(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"});
            co_return std::pair<ruvia::http_status_code, std::string>(response.status(), std::string(response.header("ETag").value_or("")));
        });
    };

    // An unconditional GET yields 200 and a strong ETag validator.
    const auto plain = serve("", "");
    EXPECT_EQ(plain.first, ruvia::http_status::ok);
    EXPECT_TRUE(!plain.second.empty());
    const std::string etag(plain.second);

    // If-None-Match with the current ETag -> 304; a stale one falls through to 200.
    EXPECT_EQ(serve("If-None-Match", etag).first, ruvia::http_status::not_modified);
    EXPECT_EQ(serve("If-None-Match", "\"stale\"").first, ruvia::http_status::ok);
    // RFC 9110 15.4.5: the 304 keeps its validator but no representation-only
    // metadata such as Content-Type or Accept-Ranges.
    {
        static_file_test_request request;
        request.set_method("GET");
        request.add_header(http_header_view{"If-None-Match", etag});
        with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<void> {
            const auto response = co_await context_value.static_file(root, {.relative_path_ = "data.txt", .content_type_ = "text/plain"});
            EXPECT_EQ(response.status(), ruvia::http_status::not_modified);
            EXPECT_EQ(response.header("ETag").value_or(""), std::string_view(etag));
            EXPECT_TRUE(!response.header("Content-Type").has_value());
            EXPECT_TRUE(!response.header("Accept-Ranges").has_value());
            EXPECT_TRUE(!response.header("Last-Modified").has_value());
        });
    }

    // A comma inside an opaque tag is data, not a list separator. This malformed
    // value closes that tag immediately before the current ETag and must not let
    // the apparent suffix satisfy the condition.
    const std::string malformed_list = std::string("\"stale, ") + etag;
    EXPECT_EQ(serve("If-None-Match", malformed_list).first, ruvia::http_status::ok);

    // If-Match against a non-matching ETag returns 412 precondition failure.
    EXPECT_EQ(serve("If-Match", "\"stale\"").first, ruvia::http_status::precondition_failed);
    EXPECT_EQ(serve("If-Match", malformed_list).first, ruvia::http_status::precondition_failed);
}

TEST(Ruvia, static_root_lookup_resolves_indexes_and_rejects_hidden_or_escaping_paths) {
    const ruvia::test::scoped_temp_directory directory("ruvia_static_root_lookup");
    const auto& dir = directory.path();
    std::filesystem::create_directories(dir / "docs");
    std::ofstream(dir / "docs" / "index.html", std::ios::binary) << "<h1>Hello</h1>";
    std::ofstream(dir / "app.js", std::ios::binary) << "console.log(1);";
    std::ofstream(dir / ".env", std::ios::binary) << "SECRET=1";

    ruvia::static_root_snapshot root(dir, {.cache_control_ = "public, max-age=60"});
    EXPECT_EQ(root.entry_count(), std::size_t{2});

    const auto js = root.find("app.js");
    ASSERT_TRUE(js.has_value());
    EXPECT_EQ(js->size_, std::uint64_t{15});
    EXPECT_EQ(js->cache_control_, "public, max-age=60");
    EXPECT_FALSE(js->etag_.empty());

    const auto resolved_index = root.resolve("docs/");
    ASSERT_TRUE(resolved_index.has_value());
    EXPECT_EQ(resolved_index->size_, std::uint64_t{14});

    EXPECT_FALSE(root.find("docs"));
    EXPECT_FALSE(root.find("docs\\index.html"));
    const auto normalized = root.resolve("docs\\index.html");
    ASSERT_TRUE(normalized);
    EXPECT_EQ(normalized->etag_, resolved_index->etag_);
    EXPECT_FALSE(root.resolve("app.js/"));
    EXPECT_FALSE(root.resolve("app.js\\"));
    EXPECT_FALSE(root.resolve("/docs/").has_value());
    EXPECT_FALSE(root.resolve("../app.js").has_value());
    EXPECT_FALSE(root.resolve(".env").has_value());
}

TEST(Ruvia, static_root_rejects_invalid_static_options_at_construction) {
    namespace fs = std::filesystem;
    using ruvia::static_mime_type;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_invalid_header_options_dir");
    const auto& dir = directory.path();
    std::ofstream(dir / "data.custom") << "content";

    const auto rejects = [&dir](static_root_options options) {
        bool rejected = false;
        try {
            static_root_snapshot root(dir, std::move(options));
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    };

    {
        static_root_options options;
        options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
        options.cache_control_ = " private";
        rejects(std::move(options));
    }
    {
        static_root_options options;
        options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
        options.default_content_type_ = "text plain";
        rejects(std::move(options));
    }
    {
        static_root_options options;
        options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
        static_mime_type mime;
        mime.extension_ = ".custom";
        mime.content_type_ = "text plain";
        options.mime_types_.push_back(std::move(mime));
        rejects(std::move(options));
    }
    {
        using namespace std::string_view_literals;
        static_root_options options;
        options.index_file_ = "data.custom\0suffix"sv;
        rejects(std::move(options));
    }
    for (const std::string_view invalid_extension : {"", ".", "..", "nested/custom", "nested\\custom"}) {
        static_root_options options;
        options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
        static_mime_type mime;
        mime.extension_ = invalid_extension;
        mime.content_type_ = "text/plain";
        options.mime_types_.push_back(std::move(mime));
        rejects(std::move(options));
    }
    {
        static_root_options options;
        options.mime_types_ = {
            {.extension_ = "CUSTOM", .content_type_ = "application/x-first"},
            {.extension_ = ".custom", .content_type_ = "application/x-second"},
        };
        rejects(std::move(options));
    }
    {
        static_root_options options;
        options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
        options.dotfiles_ = std::bit_cast<ruvia::static_dotfile_policy>(std::uint8_t{42});
        rejects(std::move(options));
    }
    {
        static_root_options options;
        options.range_requests_ = std::bit_cast<ruvia::static_range_request_policy>(std::uint8_t{42});
        rejects(std::move(options));
    }
    {
        static_root_options options;
        options.response_validators_ = std::bit_cast<ruvia::static_response_validator_policy>(std::uint8_t{42});
        rejects(std::move(options));
    }
    {
        static_root_options options;
        options.resident_max_bytes_ = 0;
        rejects(std::move(options));
    }
    {
        static_root_options options;
        options.resident_budget_bytes_ = 0;
        rejects(std::move(options));
    }
    {
        static_root_options options;
        options.resident_max_bytes_ = 64;
        options.resident_budget_bytes_ = 32;
        rejects(std::move(options));
    }
}

TEST(Ruvia, static_file_directory_root_index_and_403) {
    namespace fs = std::filesystem;
    using ruvia::static_root_options;
    using ruvia::static_root_snapshot;

    const ruvia::test::scoped_temp_directory directory("ruvia_static_dir_index");
    const auto& dir = directory.path();
    {
        std::ofstream out(dir / "other.txt", std::ios::binary | std::ios::trunc);
        out << "x";
    }

    const auto serve_root = [](static_root_snapshot& root) -> ruvia::http_status_code {
        static_file_test_request request;
        request.set_method("GET");
        return with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<ruvia::http_status_code> {
            co_return (co_await context_value.static_file(root, {.relative_path_ = "", .content_type_ = "text/html"})).status();
        });
    };

    // A directory root with no configured index is forbidden (never a listing).
    {
        static_root_options options;
        options.index_file_ = "";
        options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
        static_root_snapshot root(dir, std::move(options));
        EXPECT_EQ(serve_root(root), ruvia::http_status::forbidden);
    }

    // With an index file configured (and present), the directory root serves it.
    {
        std::ofstream out(dir / "index.html", std::ios::binary | std::ios::trunc);
        out << "<h1>i</h1>";
        out.close();
        static_root_options options;
        options.file_types_ = ruvia::static_file_type_policy{.kind_ = ruvia::static_file_type_policy::kind::all};
        options.index_file_ = "index.html";
        static_root_snapshot root(dir, std::move(options));
        EXPECT_EQ(serve_root(root), ruvia::http_status::ok);
    }
}

TEST(Ruvia, static_file_directory_indexes_resolve_mixed_separators_and_long_names) {
    namespace fs = std::filesystem;
    constexpr std::string_view index = "directory-index-document.html";
    constexpr std::string_view long_directory = "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz/nested-directory";
    const ruvia::test::scoped_temp_directory directory("ruvia_static_normalized_directory_indexes");
    const auto& dir = directory.path();
    fs::create_directories(dir / "nested" / "dir");
    fs::create_directories(dir / long_directory);
    std::ofstream(dir / "nested" / "dir" / index) << "short-index";
    std::ofstream(dir / long_directory / index) << "long-index";

    {
        ruvia::static_root_options options;
        options.index_file_ = index;
        options.resident_max_bytes_ = 64;
        options.resident_budget_bytes_ = 128;
        const ruvia::static_root_snapshot root(dir, options);
        const std::array<std::pair<std::string_view, std::string_view>, 3> cases{{
            {"nested/dir", "short-index"},
            {"nested\\dir", "short-index"},
            {"abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz\\nested-directory\\", "long-index"},
        }};
        for (const auto& [path, expected] : cases) {
            SCOPED_TRACE(path);
            static_file_test_request request;
            const auto response = with_static_context(request, [&](ruvia::context& ctx) -> ruvia::task<std::pair<ruvia::http_status_code, std::string>> {
                const auto result = co_await ctx.static_file(root, {.relative_path_ = path});
                co_return std::pair(result.status(), std::string(result.body()));
            });
            EXPECT_EQ(response.first, ruvia::http_status::ok);
            EXPECT_EQ(response.second, expected);
        }
    }
}

#if defined(__linux__)
TEST(Ruvia, file_response_rejects_a_fifo_without_blocking_the_worker) {
    namespace fs = std::filesystem;
    const ruvia::test::scoped_temp_directory directory("ruvia_file_fifo");
    const auto& dir = directory.path();
    const auto fifo = dir / "payload.txt";
    EXPECT_EQ(::mkfifo(fifo.c_str(), 0600), 0);

    // Opening a writerless FIFO for reading blocks until a writer appears. The
    // rescuer becomes that writer after a generous delay, so a blocking open
    // fails this case instead of hanging the suite.
    std::mutex mutex;
    std::condition_variable served_signal;
    bool served = false;
    bool rescued = false;
    std::thread rescuer([&] {
        std::unique_lock lock(mutex);
        if (served_signal.wait_for(lock, std::chrono::seconds(5), [&served] {
            return served;
        })) {
            return;
        }
        rescued = true;
        lock.unlock();
        const int writer = ::open(fifo.c_str(), O_WRONLY | O_CLOEXEC);
        if (writer >= 0) {
            ::close(writer);
        }
    });

    static_file_test_request request;
    const auto status = with_static_context(request, [&](ruvia::context& context_value) -> ruvia::task<ruvia::http_status_code> {
        co_return (co_await context_value.file({.path_ = fifo})).status();
    });
    {
        std::lock_guard lock(mutex);
        served = true;
    }
    served_signal.notify_one();
    rescuer.join();

    EXPECT_TRUE(!rescued);
    EXPECT_EQ(status, ruvia::http_status::not_found);
}
#endif

#if !defined(_WIN32)
// A request opens its indexed entry beneath the root without following any
// symlink. A directory replaced by a symlink after indexing is refused even
// when it leads to the very file that was indexed (a hard link made before
// the index, so the identity still matches).
TEST(Ruvia, static_file_refuses_a_directory_swapped_for_a_symlink_after_indexing) {
    namespace fs = std::filesystem;
    using static_file_test::static_file_status;
    const ruvia::test::scoped_temp_directory directory("ruvia_static_symlink_swap");
    const auto& base = directory.path();
    const auto root_dir = base / "root";
    const auto outside = base / "outside";
    fs::create_directories(root_dir / "assets");
    fs::create_directories(outside);
    {
        std::ofstream output(root_dir / "assets" / "a.txt", std::ios::binary);
        output << "indexed";
    }
    fs::create_hard_link(root_dir / "assets" / "a.txt", outside / "a.txt");
    ruvia::static_root_snapshot root(root_dir, {.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = std::nullopt});
    EXPECT_TRUE(static_file_status(root, "assets/a.txt") == ruvia::http_status::ok);

    fs::rename(root_dir / "assets", base / "moved_assets");
    fs::create_directory_symlink(outside, root_dir / "assets");
    EXPECT_TRUE(static_file_status(root, "assets/a.txt") == ruvia::http_status::internal_server_error);
}
#endif
