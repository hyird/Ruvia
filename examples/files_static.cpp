// Static files: c.response().send_file(...), c.response().static_file(...), static_root_snapshot, a document root,
// response-validator/range-request policies and gzip configuration.
//
// A standalone static_root_snapshot is immutable. application document roots refresh every
// second; see the commented interval configuration below.
// Run ruvia_example_files_static, then GET http://127.0.0.1:8083/index.html
// or /files/assets/hello.txt. /files/download waits for local delivery.
// Try Range: bytes=0-4 (206), If-None-Match with the returned ETag (304), and
// Accept-Encoding: gzip. Compression depends on type, size, and negotiation.
// The document root refreshes; the explicitly constructed static_root_snapshot is a
// snapshot shared by both workers.

#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <utility>

#include "ruvia/app.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/routes.h"
#include "ruvia/static_root.h"

namespace {

using asset_snapshot = std::shared_ptr<const ruvia::static_root_snapshot>;

std::filesystem::path examples_root() {
    return std::filesystem::path(RUVIA_EXAMPLES_SOURCE_DIR);
}

// c.response().send_file() copies its path before returning its task; still build a fixed path
// once, not per request. UTF-8 text such as a std::string or a literal works too.
const std::filesystem::path& download_path() {
    static const std::filesystem::path path = examples_root() / "public" / "hello.txt";
    return path;
}

}  // namespace

class files_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto files = r.group("/files");
        files.get("/download", &files_controller::download);
        files.get("/assets/*", &files_controller::asset);
    }

private:
    // Unlike file(), send_file() returns only after the transport write.
    // The result counts response content, not bytes acknowledged by the peer.
    ruvia::task<void> download(ruvia::stream_context& stream) {
        const auto sent = co_await stream.response().send_file({.path_ = download_path(), .content_type_ = "text/plain; charset=utf-8"});
        const auto progress = stream.response().send_progress();
        std::cout << "download: " << sent.body_bytes_ << " body bytes, file I/O " << progress.file_io_micros_ << " us, backpressure " << progress.backpressure_micros_ << " us\n";
    }

    ruvia::task<ruvia::http_response> asset(ruvia::buffered_context& c) {
        return c.response().static_file(*c.worker_state<asset_snapshot>(), {.relative_path_ = c.request().param("*").value_or("index.html")});
    }
};

int main() {
    try {
        auto assets = std::make_shared<const ruvia::static_root_snapshot>(examples_root() / "public",
            ruvia::static_root_options{
                .cache_control_ = "public, max-age=3600",
                .index_file_ = "index.html",
                .mime_types_ = {{"txt", "text/plain; charset=utf-8"}},
                .file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::only, .extensions_ = {"html", "txt"}},
                .range_requests_ = ruvia::static_range_request_policy::honor,
                .response_validators_ = ruvia::static_response_validator_policy::emit,
                .dotfiles_ = ruvia::static_dotfile_policy::deny,
            });

        auto document_root = ruvia::static_root_publisher_config{
            .root_ = examples_root() / "public",
            .static_options_ =
                {
                    .cache_control_ = "public, max-age=3600",
                    .index_file_ = "index.html",
                },
            .precompress_gzip_ = true,
        };
        // Passing a config lets the application scan at startup and refresh
        // every second. For caller-driven refresh, mount a static_root_publisher
        // instead. To tune the application's interval:
        // .refresh_interval_ = std::chrono::milliseconds(500),
        // .precompress_gzip_ refresh-builds gzip variants for changed text assets.
        // Configure resident files through .static_options_.resident_max_bytes_
        // and .static_options_.resident_budget_bytes_; std::nullopt disables them.
        // The default blocking pool handles opens, snapshot checks and the
        // read fallback when native async file I/O is unavailable.

        ruvia::app().use_worker_state<asset_snapshot>([assets = std::move(assets)] {
            return assets;
        });
        ruvia::app()
            .controller<files_controller>()
            .append_listener({.address_ = "0.0.0.0", .service_ = ruvia::http_service{.port_ = 8083}})
            .set_workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
            .set_server_config({.compression_ = ruvia::compression_config{}})
            .set_static_root(std::move(document_root))
            .run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
