#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/socket_base.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "route_test_state.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/http_client.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_response_body.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "worker_task_fixture.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_frame.h"
#include "support/http2_hpack_fixture.h"
#endif

namespace response_compression_tests {
using namespace std::chrono_literals;

[[nodiscard]] ruvia::server_config compressing_server() {
    return {.connection_scan_interval_ = 5ms, .compression_ = ruvia::compression_config{.min_bytes_ = 16, .sync_bytes_ = 64 * 1024}};
}

[[nodiscard]] std::string make_body(std::size_t size, unsigned seed) {
    std::string body(size, '\0');
    unsigned s = seed * 2654435761U + 3U;
    for (std::size_t i = 0; i < size; ++i) {
        s = s * 1103515245U + 12345U;
        body[i] = static_cast<char>('a' + ((s >> 16U) % 6U) + ((i / 48U) % 5U));
    }
    return body;
}

const std::string small_body(make_body(3'000, 1));
const std::string large_body(make_body(60'000, 2));

[[nodiscard]] const std::filesystem::path& file_dir() {
    static const ruvia::test::scoped_temp_directory dir("ruvia-response-compression");
    return dir.path();
}

std::unique_ptr<ruvia::static_root_snapshot> resident_root, coded_root;

class response_compression_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/comp-body", &response_compression_routes::body);
        r.get("/comp-policy", &response_compression_routes::policy);
        r.get("/comp-file", &response_compression_routes::file);
        r.get("/comp-static", &response_compression_routes::static_file);
        r.get("/comp-coded-static", &response_compression_routes::coded_static);
        r.get("/comp-head", &response_compression_routes::body);
        r.head("/comp-head", &response_compression_routes::head_declared);
        r.get("/comp-empty", &response_compression_routes::empty_get);
        r.get("/comp-custom", &response_compression_routes::custom_coding);
        r.post("/comp-echo-decoded", &response_compression_routes::echo_decoded);
#if defined(RUVIA_ENABLE_HTTP2)
        r.post("/comp-overlap", &response_compression_routes::read_overlapping);
#endif
        r.get("/comp-stream", &response_compression_routes::stream);
        r.websocket("/comp-ws", &response_compression_routes::refused_ws);
    }

private:
    ruvia::task<void> refused_ws(ruvia::upgraded_context&, ruvia::websocket&) {
        co_return;
    }
    ruvia::task<ruvia::http_response> body(ruvia::buffered_context& c) {
        const auto sz = c.request().query("sz").value_or("small");
        co_return ruvia::response::text(sz == "large" ? std::string_view(large_body) : (sz == "tiny" ? std::string_view("hello") : std::string_view(small_body)));
    }
    ruvia::task<ruvia::http_response> policy(ruvia::buffered_context& c) {
        auto r = ruvia::response::text(std::string_view(small_body));
        const auto kind = c.request().query("k").value_or("");
        if (kind == "conditional") {
            r.header("Vary", "Accept-Language");
            r.header("ETag", "W/\"v1\"");
            if (c.request().header("If-None-Match") == "W/\"v1\"") {
                r.status(ruvia::http_status::not_modified);
                r.body("");
            } else if (c.request().header("Range") == "bytes=0-2") {
                r.status(ruvia::http_status::partial_content);
                r.header("Content-Range", "bytes 0-2/" + std::to_string(small_body.size()));
                r.body(small_body.substr(0, 3));
            }
        } else if (kind == "digest") {
            r.header("Content-Digest", "custom=:AAAA:");
        } else if (kind == "legacy") {
            r.header("dIGEST", "SHA-256=AAAA");
        } else if (kind == "nt") {
            r.header("Cache-Control", "public, no-transform");
        } else if (kind == "etag") {
            r.header("ETag", "\"v1\"");
            r.header("Accept-Ranges", "bytes");
        } else if (kind == "font") {
            r.header("Content-Type", "font/woff2");
        } else if (kind == "json") {
            r.header("Content-Type", "application/json");
        }
        co_return r;
    }
    ruvia::task<ruvia::http_response> head_declared(ruvia::buffered_context&) {
        const auto len = std::to_string(small_body.size());
        const std::array h{ruvia::http_header_view{"Content-Length", len}};
        co_return ruvia::response::text("", {.headers_ = h});
    }
    ruvia::task<ruvia::http_response> empty_get(ruvia::buffered_context&) {
        const std::array h{ruvia::http_header_view{"ETag", "\"empty-v1\""}};
        co_return ruvia::response::text("", {.headers_ = h});
    }
    ruvia::task<ruvia::http_response> custom_coding(ruvia::buffered_context& c) {
        auto r = ruvia::response::text("custom-encoded-payload");
        const auto storage = c.request().query("storage");
        if (storage == "fixed") {
            r.fixed_representation_body(std::string("custom-encoded-payload"));
        } else if (storage == "sequence") {
            ruvia::response_body_sequence sequence;
            sequence.append("custom-");
            sequence.append("encoded-payload");
            r.body(std::move(sequence));
        }
        r.header("Content-Encoding", "x-custom");
        co_return r;
    }
    ruvia::task<ruvia::http_response> echo_decoded(ruvia::buffered_context& c) {
        const ruvia::operation_options exp{.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now())};
        const auto expect_to = [](auto op) -> ruvia::task<void> {
            try {
                (void)(co_await std::move(op));
                ADD_FAILURE();
            } catch (const std::system_error& e) {
                EXPECT_EQ(e.code(), std::errc::timed_out);
            }
        };
        co_await expect_to(c.body().read_text(exp));
        const auto bytes = co_await c.body().read_bytes();
        const auto text = co_await c.body().read_text();
        co_await expect_to(c.body().read_string(exp));
        const auto owned = co_await c.body().read_string();
        EXPECT_TRUE(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()) == text && owned == text);
        co_return ruvia::response::text(text);
    }
#if defined(RUVIA_ENABLE_HTTP2)
    ruvia::task<ruvia::http_response> read_overlapping(ruvia::buffered_context& ctx) {
        auto* const pool = ctx.worker().blocking_pool();
        std::promise<void> unblock;
        const auto gate = unblock.get_future().share();
        for (std::size_t i = 0; i < pool->thread_count(); ++i) {
            (void)pool->post([gate] {
                gate.wait();
            });
        }
        ruvia::stop_source stop;
        ruvia::task_group reads(ctx.worker());
        reads.spawn([](ruvia::buffered_context& c, ruvia::stop_token tok) -> ruvia::task<void> {
            try {
                (void)co_await c.body().read_bytes({.stop_token_ = std::move(tok)});
                ADD_FAILURE();
            } catch (const std::system_error& e) {
                EXPECT_EQ(e.code(), std::errc::operation_canceled);
            }
        }(ctx, stop.token()));
        bool rejected = false;
        try {
            (void)co_await ctx.body().read_string({.timeout_ = 100ms});
        } catch (const std::logic_error&) {
            rejected = true;
        }
        stop.request_stop();
        co_await reads.join();
        unblock.set_value();
        EXPECT_TRUE(rejected);
        const auto text = co_await ctx.body().read_text();
        const auto bytes = co_await ctx.body().read_bytes();
        EXPECT_EQ(bytes.data(), reinterpret_cast<const std::byte*>(text.data()));
        co_return ruvia::response::text(text);
    }
#endif
    ruvia::task<void> stream(ruvia::stream_context& c) {
        const auto mode = c.request().query("m").value_or("plain");
        if (mode == "digest" || mode == "late" || mode == "empty") {
            constexpr std::array headers{ruvia::http_header_view{"Trailer", "X-End, rEpR-Digest"}};
            constexpr std::array trailers{ruvia::http_header_view{"Repr-Digest", "custom=:AAAA:"}, ruvia::http_header_view{"X-End", "done"}, ruvia::http_header_view{"ETag", "\"identity\""}};
            if (mode == "empty") {
                co_await c.response().stream_text().finish(trailers);
            } else if (auto writer = co_await (mode == "digest" ? c.response().stream_text({.headers_ = headers}) : c.response().stream_text()).commit()) {
                co_await writer->write(std::string_view(small_body));
                co_await std::move(*writer).finish(trailers);
            }
            co_return;
        }
        const auto len = std::to_string(small_body.size());
        const std::array cl_h{ruvia::http_header_view{"Content-Length", len}};
        const std::array ce_h{ruvia::http_header_view{"Content-Encoding", "x-custom"}};
        auto w = co_await (mode == "cl" ? c.response().stream_text({.headers_ = cl_h}) : (mode == "custom" ? c.response().stream_text({.headers_ = ce_h}) : c.response().stream_text())).commit();
        if (!w) {
            co_return;
        }
        if (mode == "hold") {
            co_await w->write(std::string_view(small_body));
            (void)co_await w->sleep(1h);
            co_return;
        }
        if (mode == "custom") {
            co_await w->write("custom-stream-payload");
        } else {
            const std::string_view b(small_body);
            co_await w->write(b.substr(0, b.size() / 2));
            co_await w->write(b.substr(b.size() / 2));
        }
        co_await std::move(*w).finish();
    }
    ruvia::task<ruvia::http_response> file(ruvia::buffered_context& c) {
        const auto p = file_dir() / "file.txt";
        co_return co_await c.response().file({.path_ = p});
    }
    ruvia::task<ruvia::http_response> static_file(ruvia::buffered_context& c) {
        co_return co_await c.response().static_file(*resident_root, {.relative_path_ = "resident.txt"});
    }
    ruvia::task<ruvia::http_response> coded_static(ruvia::buffered_context& c) {
        co_return co_await c.response().static_file(*coded_root, {.relative_path_ = "asset.txt"});
    }
};

[[nodiscard]] ruvia::test::standalone_server_runner make_compression_server() {
    return ruvia::test::standalone_server_runner([](ruvia::router& router) {
        router.controller<response_compression_routes>();
    }, {.server_ = compressing_server()});
}

[[nodiscard]] std::string fetch(const asio::ip::tcp::endpoint& ep, std::string_view req) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    return ruvia::test::exchange(io, ep, req);
}

[[nodiscard]] std::vector<std::string> head_fields(std::string_view resp) {
    std::string h(resp.substr(0, resp.find("\r\n\r\n")));
    std::ranges::transform(h, h.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    std::vector<std::string> fields;
    for (auto b = h.find("\r\n"); b != std::string::npos;) {
        b += 2;
        const auto e = h.find("\r\n", b);
        const auto line = std::string_view(h).substr(b, e == std::string::npos ? std::string::npos : e - b);
        if (!line.starts_with("date:")) {
            fields.emplace_back(line);
        }
        b = e;
    }
    std::ranges::sort(fields);
    return fields;
}

[[nodiscard]] bool has_field(const std::vector<std::string>& fields, std::string_view prefix) {
    return std::ranges::any_of(fields, [prefix](const std::string& l) {
        return l.starts_with(prefix);
    });
}

[[nodiscard]] std::string_view response_body(std::string_view resp) {
    const auto sep = resp.find("\r\n\r\n");
    return sep == std::string_view::npos ? std::string_view{} : resp.substr(sep + 4);
}

[[nodiscard]] std::string req_str(std::string_view method, std::string_view target, std::string_view fields = {}) {
    return std::string(method) + " " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\n" + std::string(fields) + "Connection: close\r\n\r\n";
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_compression_ws_failure_and_overlapping_decode) {
    auto server = make_compression_server();
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        asio::ip::tcp::socket sock(io);
        sock.connect(server.endpoint());
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        std::string wire(ruvia::http2_client_preface);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
        asio::write(sock, asio::buffer(wire));
        while (true) {
            const auto f = ruvia::test::read_frame(sock, deadline);
            if (f.header_.type_ == static_cast<unsigned>(ruvia::http2_frame_type::settings) && (f.header_.flags_ & 1U) == 0) {
                break;
            }
        }
        wire.clear();
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 1, 0, {});
        std::string blk;
        for (const auto& [k, v] : std::array<std::pair<std::string_view, std::string_view>, 7>{{{":method", "CONNECT"}, {":protocol", "websocket"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/comp-ws"}, {"sec-websocket-version", "12"}, {"accept-encoding", "gzip, identity;q=0"}}}) {
            ruvia::test::hpack_encoder::encode_header(blk, k, v);
        }
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 4, 1, blk);
        asio::write(sock, asio::buffer(wire));
        blk.clear();
        for (bool done = false; !done;) {
            const auto f = ruvia::test::read_frame(sock, deadline);
            if (f.header_.stream_id_ == 1) {
                blk.append(f.payload_);
                done = (f.header_.flags_ & 4U) != 0;
            }
        }
        std::string status;
        bool version = false, encoded = false;
        ruvia::test::hpack_decoder dec;
        (void)dec.decode(blk, [&](std::string_view n, std::string_view v) {
            status = n == ":status" ? std::string(v) : status;
            version = version || (n == "sec-websocket-version" && v == "13");
            encoded = encoded || n == "content-encoding";
            return true;
        });
        EXPECT_TRUE(status == "400" && version && !encoded);
    }
    {
        const std::string plain(96 * 1024, 'x');
        auto enc = ruvia::encode_http_content(ruvia::http_content_coding::gzip, plain, {.max_encoded_bytes_ = plain.size()});
        ASSERT_TRUE(enc);
        ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop) -> ruvia::task<void> {
            const std::string url = "http://127.0.0.1:" + std::to_string(server.endpoint().port());
            ruvia::http_client client(loop, {.base_url_ = url, .versions_ = {.http1_ = false}});
            auto resp = ruvia::http_client_test::unwrap_client(co_await client.executor().post("/comp-overlap").set_header("Content-Encoding", "gzip").body(std::move(*enc)).send());
            const auto rx = ruvia::http_client_test::unwrap_client(co_await resp.bytes());
            EXPECT_TRUE(resp.status() == ruvia::http_status::ok && rx.text() == plain);
            co_await client.shutdown();
        });
    }
    server.finish();
}
#endif

TEST(Ruvia, http1_awaited_shared_response_counts_the_encoded_body) {
    ruvia::blocking_pool blocking({.thread_count_ = 1});
    std::optional<ruvia::response_send_result> sent;
    ruvia::test::standalone_server_runner server(
        [&sent](ruvia::router& router) {
        class cached_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/cached", &cached_controller::cached);
            }

        private:
            ruvia::task<void> cached(ruvia::stream_context& c) {
                auto cache = std::make_shared<const std::string>(large_body + large_body);
                *c.state().get<std::optional<ruvia::response_send_result>*>() = co_await c.response().send(ruvia::response::text(std::move(cache)));
            }
        };
        router.use(ruvia::test::provide_state{&sent});
        router.controller<cached_controller>();
    },
        {.server_ = compressing_server(), .workers_ = {.worker_count_ = 1, .blocking_pool_ = &blocking}});
    const auto wire = fetch(server.endpoint(), req_str("GET", "/cached", "Accept-Encoding: gzip\r\n"));
    server.finish();
    const auto body = response_body(wire);
    const auto decoded = ruvia::decode_http_content(std::array{ruvia::http_content_coding::gzip}, body, {.max_decoded_bytes_ = large_body.size() * 2});
    ASSERT_TRUE(decoded && *decoded == large_body + large_body);
    EXPECT_TRUE(sent && sent->status_ == ruvia::http_status::ok && sent->body_bytes_ == body.size());
}

TEST(Ruvia, http1_streaming_compression_codec_reuse_and_request_decoding_offload) {
    auto server = make_compression_server();
    // 1. Streaming HEAD/GET (identity & gzip), declared CL -> chunked, peer RST recovery.
    for (const auto coding : {ruvia::http_content_coding::identity, ruvia::http_content_coding::gzip}) {
        const auto tok = ruvia::http_content_coding_token(coding);
        const auto ae = "Accept-Encoding: " + std::string(tok) + "\r\n";
        const auto head = fetch(server.endpoint(), req_str("HEAD", "/comp-stream", ae));
        EXPECT_TRUE(head.starts_with("HTTP/1.1 200 ") && response_body(head).empty() && has_field(head_fields(head), "content-encoding: " + std::string(tok)) == (coding != ruvia::http_content_coding::identity));
        const auto get = fetch(server.endpoint(), "GET /comp-stream HTTP/1.0\r\nHost: localhost\r\n" + ae + "\r\n");
        if (coding == ruvia::http_content_coding::identity) {
            EXPECT_EQ(response_body(get), small_body);
        } else {
            const auto dec = ruvia::decode_http_content(std::array{coding}, response_body(get), {.max_decoded_bytes_ = small_body.size()});
            EXPECT_TRUE(dec && *dec == small_body);
        }
    }
    const auto chunked = fetch(server.endpoint(), req_str("GET", "/comp-stream?m=cl", "Accept-Encoding: gzip\r\n"));
    const auto ch = head_fields(chunked);
    EXPECT_TRUE(chunked.starts_with("HTTP/1.1 200 ") && has_field(ch, "content-encoding: gzip") && has_field(ch, "transfer-encoding: chunked") && !has_field(ch, "content-length:"));

    const auto fails0 = server.stats().connection_failures_;
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        asio::ip::tcp::socket c(io);
        c.connect(server.endpoint());
        asio::write(c, asio::buffer(std::string_view("GET /comp-stream?m=hold HTTP/1.0\r\nHost: localhost\r\nAccept-Encoding: gzip\r\n\r\n")));
        std::string pre;
        asio::read_until(c, asio::dynamic_buffer(pre), "\r\n\r\n");
        EXPECT_TRUE(has_field(head_fields(pre), "content-encoding: gzip"));
        c.set_option(asio::socket_base::linger(true, 0));
        c.close();
    }
    const auto after = fetch(server.endpoint(), "GET /comp-stream HTTP/1.0\r\nHost: localhost\r\nAccept-Encoding: gzip\r\n\r\n");
    const auto adec = ruvia::decode_http_content(std::array{ruvia::http_content_coding::gzip}, response_body(after), {.max_decoded_bytes_ = small_body.size()});
    EXPECT_TRUE(adec && *adec == small_body);

    // 2. Inline encoder reuse across all 4 codecs + inline/offloaded request body decoding.
    for (const auto coding : {ruvia::http_content_coding::gzip, ruvia::http_content_coding::deflate, ruvia::http_content_coding::brotli, ruvia::http_content_coding::zstd}) {
        for (const bool large : {true, false}) {
            const std::string_view b = large ? large_body : small_body;
            const auto tok = ruvia::http_content_coding_token(coding);
            const auto out = fetch(server.endpoint(), req_str("GET", large ? "/comp-body?sz=large" : "/comp-body", "Accept-Encoding: " + std::string(tok) + "\r\n"));
            const auto exp = ruvia::encode_http_content(coding, b, {.max_encoded_bytes_ = b.size() - 1});
            EXPECT_TRUE(out.starts_with("HTTP/1.1 200 ") && has_field(head_fields(out), "content-encoding: " + std::string(tok)) && exp && response_body(out) == *exp);
        }
    }
    for (const bool large_enc : {false, true}) {
        const auto plain = large_enc ? make_body(512 * 1024, 5) : std::string(96 * 1024, 'x');
        const auto enc = ruvia::encode_http_content(ruvia::http_content_coding::gzip, plain, {.max_encoded_bytes_ = plain.size() + 4096});
        ASSERT_TRUE(enc && (enc->size() > 64 * 1024) == large_enc);
        const auto resp = fetch(server.endpoint(), "POST /comp-echo-decoded HTTP/1.1\r\nHost: localhost\r\nContent-Encoding: gzip\r\nContent-Length: " + std::to_string(enc->size()) + "\r\nConnection: close\r\n\r\n" + *enc);
        EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 ") && response_body(resp) == plain);
    }
    server.finish();
    EXPECT_EQ(server.stats().connection_failures_, fails0);
}

TEST(Ruvia, http1_preencoded_responses_vary_even_without_an_encoder) {
    for (const bool compress : {false, true}) {
        auto config = compressing_server();
        if (!compress) {
            config.compression_.reset();
        }
        ruvia::test::standalone_server_runner server([](ruvia::router& router) {
            router.controller<response_compression_routes>();
        }, {.server_ = config});
        for (const auto path : {"/comp-custom", "/comp-custom?storage=fixed", "/comp-custom?storage=sequence"}) {
            SCOPED_TRACE(path);
            const auto wire = fetch(server.endpoint(), req_str("GET", path, "Accept-Encoding: x-custom, identity;q=0\r\n"));
            const auto fields = head_fields(wire);
            EXPECT_TRUE(wire.starts_with("HTTP/1.1 200 "));
            EXPECT_TRUE(has_field(fields, "content-encoding: x-custom"));
            EXPECT_TRUE(has_field(fields, "vary: accept-encoding"));
            EXPECT_EQ(response_body(wire), "custom-encoded-payload");
            EXPECT_TRUE(fetch(server.endpoint(), req_str("GET", path, "Accept-Encoding: gzip\r\n")).starts_with("HTTP/1.1 406 "));
        }
        server.finish();
    }
}

TEST(Ruvia, http1_conditional_responses_preserve_coding_vary_without_encoding) {
    auto server = make_compression_server();
    const auto get = [&](std::string_view extra) {
        return fetch(server.endpoint(), req_str("GET", "/comp-policy?k=conditional", "Accept-Encoding: gzip\r\n" + std::string(extra)));
    };
    const auto full = get("");
    const auto partial = get("Range: bytes=0-2\r\n");
    const auto unchanged = get("If-None-Match: W/\"v1\"\r\n");
    EXPECT_TRUE(full.starts_with("HTTP/1.1 200 ") && has_field(head_fields(full), "content-encoding: gzip"));
    EXPECT_TRUE(partial.starts_with("HTTP/1.1 206 ") && response_body(partial) == small_body.substr(0, 3));
    EXPECT_TRUE(unchanged.starts_with("HTTP/1.1 304 ") && response_body(unchanged).empty());
    for (const auto* wire : {&full, &partial, &unchanged}) {
        const auto fields = head_fields(*wire);
        EXPECT_TRUE(has_field(fields, "vary: accept-language, accept-encoding"));
        EXPECT_EQ(has_field(fields, "content-encoding:"), wire == &full);
    }
    server.finish();
}

TEST(Ruvia, http1_compression_policy_files_precompressed_ranges_and_head) {
    namespace fs = std::filesystem;
    std::error_code ignored;
    fs::remove_all(file_dir(), ignored);
    fs::create_directories(file_dir());
    for (const auto* name : {"file.txt", "resident.txt"}) {
        std::ofstream(file_dir() / name, std::ios::binary) << small_body;
    }
    resident_root = std::make_unique<ruvia::static_root_snapshot>(file_dir(), ruvia::static_root_options{.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .resident_max_bytes_ = 16 * 1024, .resident_budget_bytes_ = 16 * 1024});
    const ruvia::test::scoped_temp_directory coded_dir("ruvia-response-compression-coded");
    const std::string sidecar("gz-sidecar-bytes");
    std::ofstream(coded_dir.path() / "asset.txt", std::ios::binary) << "plain-asset-body";
    std::ofstream(coded_dir.path() / "asset.txt.gz", std::ios::binary) << sidecar;
    coded_root = std::make_unique<ruvia::static_root_snapshot>(coded_dir.path(), ruvia::static_root_options{.file_types_ = {.kind_ = ruvia::static_file_type_policy::kind::all}, .range_requests_ = ruvia::static_range_request_policy::honor});

    auto server = make_compression_server();
    // 1. Policy: digest, no-transform (+406), tiny vs identity;q=0, ETag weaken + Accept-Ranges strip, media types, custom coding.
    EXPECT_FALSE(has_field(head_fields(fetch(server.endpoint(), req_str("GET", "/comp-policy?k=digest", "Accept-Encoding: gzip\r\n"))), "content-encoding:"));
    const auto legacy = fetch(server.endpoint(), req_str("GET", "/comp-policy?k=legacy", "Accept-Encoding: gzip\r\n"));
    EXPECT_TRUE(has_field(head_fields(legacy), "digest: sha-256=aaaa") && response_body(legacy) == small_body);
    for (const auto mode : {"digest", "empty", "late"}) {
        SCOPED_TRACE(mode);
        const auto streamed = fetch(server.endpoint(), req_str("GET", std::string("/comp-stream?m=") + mode, "Accept-Encoding: gzip\r\nConnection: TE\r\nTE: trailers\r\n"));
        const bool encoded = std::string_view(mode) == "late";
        EXPECT_EQ(has_field(head_fields(streamed), "content-encoding: gzip"), encoded);
        EXPECT_NE(streamed.find("\r\nX-End: done\r\n"), std::string::npos);
        EXPECT_EQ(streamed.find("\r\nRepr-Digest: custom=:AAAA:\r\n") == std::string::npos, encoded);
        EXPECT_EQ(streamed.find("\r\nETag: \"identity\"\r\n") == std::string::npos, encoded);
    }
    EXPECT_FALSE(has_field(head_fields(fetch(server.endpoint(), req_str("GET", "/comp-policy?k=nt", "Accept-Encoding: gzip\r\n"))), "content-encoding:"));
    EXPECT_TRUE(fetch(server.endpoint(), req_str("GET", "/comp-policy?k=nt", "Accept-Encoding: gzip, identity;q=0\r\n")).starts_with("HTTP/1.1 406 "));
    EXPECT_FALSE(has_field(head_fields(fetch(server.endpoint(), req_str("GET", "/comp-body?sz=tiny", "Accept-Encoding: gzip\r\n"))), "content-encoding:"));
    EXPECT_TRUE(has_field(head_fields(fetch(server.endpoint(), req_str("GET", "/comp-body?sz=tiny", "Accept-Encoding: gzip, identity;q=0\r\n"))), "content-encoding: gzip"));
    const auto vh = head_fields(fetch(server.endpoint(), req_str("GET", "/comp-policy?k=etag", "Accept-Encoding: gzip\r\n")));
    EXPECT_TRUE(has_field(vh, "content-encoding: gzip") && has_field(vh, "etag: w/\"v1\"") && !has_field(vh, "accept-ranges:"));
    EXPECT_TRUE(has_field(head_fields(fetch(server.endpoint(), req_str("GET", "/comp-policy?k=json", "Accept-Encoding: gzip\r\n"))), "content-encoding: gzip"));
    EXPECT_FALSE(has_field(head_fields(fetch(server.endpoint(), req_str("GET", "/comp-policy?k=font", "Accept-Encoding: gzip\r\n"))), "content-encoding:"));
    const auto custom = head_fields(fetch(server.endpoint(), req_str("GET", "/comp-stream?m=custom", "Accept-Encoding: x-custom, identity;q=0\r\n")));
    EXPECT_TRUE(has_field(custom, "content-encoding: x-custom") && has_field(custom, "vary: accept-encoding"));
    EXPECT_TRUE(fetch(server.endpoint(), req_str("GET", "/comp-stream?m=custom", "Accept-Encoding: gzip\r\n")).starts_with("HTTP/1.1 406 "));

    // 2. Files, static_file, precompressed sidecar ranges (200/206/416/identity multipart), and explicit HEAD.
    for (const std::string_view p : {"/comp-file", "/comp-static"}) {
        const auto g = fetch(server.endpoint(), req_str("GET", p, "Accept-Encoding: gzip\r\n"));
        const auto h = fetch(server.endpoint(), req_str("HEAD", p, "Accept-Encoding: gzip\r\n"));
        const auto gf = head_fields(g);
        EXPECT_TRUE(g.starts_with("HTTP/1.1 200 ") && gf == head_fields(h) && !has_field(gf, "content-encoding:") && has_field(gf, "vary: accept-encoding") == (p == "/comp-static") && response_body(g) == small_body);
    }
    const auto multi = fetch(server.endpoint(), req_str("GET", "/comp-coded-static", "Accept-Encoding: gzip\r\nRange: bytes=0-1,4-5\r\n"));
    EXPECT_TRUE(multi.starts_with("HTTP/1.1 200 ") && has_field(head_fields(multi), "content-encoding: gzip") && response_body(multi) == sidecar);
    const auto single = fetch(server.endpoint(), req_str("GET", "/comp-coded-static", "Accept-Encoding: gzip\r\nRange: bytes=0-1\r\n"));
    EXPECT_TRUE(single.starts_with("HTTP/1.1 206 ") && has_field(head_fields(single), "content-range: bytes 0-1/" + std::to_string(sidecar.size())) && response_body(single) == "gz");
    const auto unsat = fetch(server.endpoint(), req_str("GET", "/comp-coded-static", "Accept-Encoding: gzip, identity;q=0\r\nRange: bytes=100-200\r\n"));
    const auto uf = head_fields(unsat);
    EXPECT_TRUE(unsat.starts_with("HTTP/1.1 416 ") && !has_field(uf, "content-encoding:") && has_field(uf, "content-range: bytes */" + std::to_string(sidecar.size())) && has_field(uf, "vary: accept-encoding"));
    const auto id_multi = fetch(server.endpoint(), req_str("GET", "/comp-coded-static", "Accept-Encoding: identity\r\nRange: bytes=0-1,4-5\r\n"));
    EXPECT_TRUE(id_multi.starts_with("HTTP/1.1 206 ") && has_field(head_fields(id_multi), "content-type: multipart/byteranges"));

    const auto hd = fetch(server.endpoint(), req_str("HEAD", "/comp-head", "Accept-Encoding: gzip\r\n"));
    EXPECT_TRUE(hd.starts_with("HTTP/1.1 200 ") && has_field(head_fields(hd), "content-encoding: gzip") && !has_field(head_fields(hd), "content-length:") && response_body(hd).empty());
    const auto eg = fetch(server.endpoint(), req_str("GET", "/comp-empty", "Accept-Encoding: gzip, identity;q=0\r\n"));
    const auto eh = fetch(server.endpoint(), req_str("HEAD", "/comp-empty", "Accept-Encoding: gzip, identity;q=0\r\n"));
    EXPECT_TRUE(head_fields(eg) == head_fields(eh) && response_body(eh).empty());

    server.finish();
    coded_root.reset();
    resident_root.reset();
    fs::remove_all(file_dir(), ignored);
}

}  // namespace response_compression_tests
