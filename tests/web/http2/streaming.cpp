#include "ruvia/streaming.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <asio/ip/tcp.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/context.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_client.h"
#include "ruvia/model_json.h"
#include "ruvia/routes.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_ref.h"
#include "support/http2_hpack_fixture.h"
#include "worker_task_fixture.h"

namespace http2_streaming_test {
using namespace std::chrono_literals;
using ruvia::test::append_frame;
using ruvia::test::read_frame;

struct stream_obs final {
    std::atomic<bool> sleep_failed_{}, sleep_elapsed_{}, reset_write_failed_{};
    std::atomic<bool> sse_cancelled_{}, sse_failed_{}, sse_finished_{};
    std::atomic<bool> head_rejected_{}, head_done_{};
    std::atomic<int> late_upload_result_{};
};

const auto obs_ptr = std::make_shared<stream_obs>();
[[maybe_unused]] const bool obs_registered = [] {
    ruvia::app().use_worker_state<std::shared_ptr<stream_obs>>([] {
        return obs_ptr;
    });
    return true;
}();

class sleeping_stream_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/http2-sleeping-stream", &sleeping_stream_routes::sleeping);
        r.post("/http2-count-upload", &sleeping_stream_routes::count_upload);
        r.post("/http2-late-upload", &sleeping_stream_routes::late_upload);
        r.get("/http2-quiet-sse", &sleeping_stream_routes::quiet_sse);
        r.post("/http2-post-sse", &sleeping_stream_routes::post_sse);
        r.get("/http2-paced-sse", &sleeping_stream_routes::paced_sse);
        r.get("/http2-head-sse", &sleeping_stream_routes::head_sse);
        r.post("/http2-bounded-buffered", &sleeping_stream_routes::bounded_buffered, ruvia::body_limit{16});
        r.post("/http2-bounded-stream", &sleeping_stream_routes::count_upload, ruvia::body_limit{16});
        r.post("/http2-bounded-delayed", &sleeping_stream_routes::bounded_delayed, ruvia::body_limit{16});
    }

private:
    ruvia::task<void> head_sse(ruvia::stream_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<stream_obs>>();
        const ruvia::http_header_view th[] = {{"Trailer", "X-Complete"}};
        const auto status = c.request().query("not-modified").has_value() ? std::optional(ruvia::http_status::not_modified) : std::nullopt;
        auto w = co_await c.response().stream_sse({.status_ = status, .headers_ = th}).commit();
        obs.head_rejected_ = !w && c.response().committed() && !c.stop_token().stop_requested();
        if (w) {
            co_await std::move(*w).finish();
        }
        obs.head_done_ = true;
    }
    ruvia::task<ruvia::http_response> bounded_buffered(ruvia::buffered_context& c) {
        co_return ruvia::response::text(co_await c.body().read_text());
    }
    ruvia::task<ruvia::http_response> bounded_delayed(ruvia::buffered_context& c) {
        (void)co_await ruvia::sleep_for(c.worker(), 40ms);
        if (c.request().query("read").has_value()) {
            (void)co_await c.body().stream().read();
        }
        co_return ruvia::response::text("accepted");
    }
    ruvia::task<void> late_upload(ruvia::stream_context& c) {
        auto& reader = c.body().stream();
        co_await c.response().stream_text().finish();
        std::string body;
        while (auto chunk = co_await reader.read()) {
            body.append(ruvia::as_chars(*chunk));
        }
        c.worker_state<std::shared_ptr<stream_obs>>()->late_upload_result_ = body == "late upload" ? 1 : -1;
    }
    ruvia::task<void> post_sse(ruvia::stream_context& c) {
        const auto received = co_await c.body().read_text();
        if (auto w = co_await c.response().stream_sse().commit()) {
            co_await w->write({.data_ = received});
        }
    }
    ruvia::task<void> paced_sse(ruvia::stream_context& c) {
        auto w = co_await c.response().stream_sse().commit();
        if (!w) {
            co_return;
        }
        for (int i = 0; i < 4; ++i) {
            co_await w->write({.data_ = "tick"});
            (void)co_await ruvia::sleep_for(c.worker(), 35ms);
        }
    }
    ruvia::task<ruvia::http_response> count_upload(ruvia::buffered_context& c) {
        std::size_t n = 0;
        while (auto chunk = co_await c.body().stream().read()) {
            n += chunk->size();
        }
        co_return ruvia::response::text(std::to_string(n));
    }
    ruvia::task<void> quiet_sse(ruvia::stream_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<stream_obs>>();
        auto w = co_await c.response().stream_sse().commit();
        if (!w) {
            co_return;
        }
        const auto stop = c.stop_token();
        co_await w->write({.data_ = "ready"});
        if (c.request().query("writer").has_value()) {
            try {
                obs.sleep_elapsed_ = co_await w->sleep(30s) == ruvia::sleep_status::elapsed;
            } catch (const std::system_error&) {
                obs.sleep_failed_ = true;
                throw;
            }
            co_return;
        }
        try {
            obs.sse_cancelled_ = co_await ruvia::sleep_for(c.worker(), 30s, stop) == ruvia::sleep_status::cancelled;
        } catch (...) {
            obs.sse_failed_ = true;
            throw;
        }
        obs.sse_finished_ = true;
    }
    ruvia::task<void> sleeping(ruvia::stream_context& c) {
        auto& obs = *c.worker_state<std::shared_ptr<stream_obs>>();
        auto w = co_await c.response().stream_text().commit();
        if (!w) {
            co_return;
        }
        co_await w->write("first\n");
        if (c.request().query("batch").has_value()) {
            auto batch = w->writev({});
            if (co_await ruvia::sleep_for(c.worker(), 30s, c.stop_token()) == ruvia::sleep_status::cancelled) {
                try {
                    co_await std::move(batch);
                } catch (const std::system_error& error) {
                    obs.reset_write_failed_ = error.code() == std::errc::connection_reset;
                    throw;
                }
            }
            co_return;
        }
        try {
            obs.sleep_elapsed_ = co_await w->sleep(30s) == ruvia::sleep_status::elapsed;
        } catch (const std::system_error&) {
            obs.sleep_failed_ = true;
            throw;
        }
        co_await w->write("second\n");
    }
};

[[maybe_unused]] const bool stream_routes_reg = [] {
    ruvia::app().controller<sleeping_stream_routes>();
    return true;
}();

std::string header_block(std::string_view method, std::string_view path, std::optional<std::size_t> cl = std::nullopt, bool expect_continue = false) {
    std::string b;
    ruvia::test::hpack_encoder::encode_header(b, ":method", method);
    ruvia::test::hpack_encoder::encode_header(b, ":scheme", "http");
    ruvia::test::hpack_encoder::encode_header(b, ":authority", "localhost");
    ruvia::test::hpack_encoder::encode_header(b, ":path", path);
    if (cl) {
        ruvia::test::hpack_encoder::encode_header(b, "content-length", std::to_string(*cl));
    }
    if (expect_continue) {
        ruvia::test::hpack_encoder::encode_header(b, "expect", "100-continue");
    }
    return b;
}

std::string request_wire(std::string_view method, std::string_view path, std::string_view body = {}, bool expect_continue = false, bool end_no_body = true) {
    std::string w(ruvia::http2_client_preface);
    append_frame(w, ruvia::http2_frame_type::settings, 0, 0, {});
    const auto cl = body.empty() ? std::nullopt : std::optional(body.size());
    append_frame(w, ruvia::http2_frame_type::headers, static_cast<std::uint8_t>((body.empty() && end_no_body) ? 0x5 : 0x4), 1, header_block(method, path, cl, expect_continue));
    if (!body.empty() && !expect_continue) {
        append_frame(w, ruvia::http2_frame_type::data, 0x1, 1, body);
    }
    return w;
}

struct stream_reply final {
    std::string status_, content_type_, body_;
    unsigned header_frames_{};
    bool saw_trailer_{};
};

stream_reply read_stream_reply(asio::ip::tcp::socket& client, ruvia::test::hpack_decoder& decoder, std::uint32_t sid = 1) {
    client.non_blocking(true);
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    stream_reply r;
    for (bool ended = false; !ended;) {
        const auto f = read_frame(client, deadline);
        if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::settings) && (f.header_.flags_ & 0x1) == 0) {
            std::string ack;
            append_frame(ack, ruvia::http2_frame_type::settings, 0x1, 0, {});
            asio::write(client, asio::buffer(ack));
            continue;
        }
        if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway) || (f.header_.stream_id_ == sid && f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream))) {
            throw std::runtime_error("unexpected GOAWAY/RST");
        }
        if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers)) {
            EXPECT_EQ(decoder.decode(f.payload_, [&](std::string_view n, std::string_view v) {
                if (f.header_.stream_id_ == sid) {
                    if (n == ":status") {
                        r.status_ = v;
                    } else if (n == "content-type") {
                        r.content_type_ = v;
                    } else if (n == "trailer" || n == "x-complete") {
                        r.saw_trailer_ = true;
                    }
                }
                return true;
            }),
                ruvia::test::hpack_decode_status::accepted);
            if (f.header_.stream_id_ == sid) {
                ++r.header_frames_;
                ended = (f.header_.flags_ & 0x1) != 0;
            }
        } else if (f.header_.stream_id_ == sid && f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) {
            r.body_.append(f.payload_);
            ended = (f.header_.flags_ & 0x1) != 0;
        }
    }
    return r;
}

std::string read_first_status(asio::ip::tcp::socket& client, ruvia::test::hpack_decoder& dec) {
    for (;;) {
        const auto f = read_frame(client);
        if (f.header_.type_ != static_cast<std::uint8_t>(ruvia::http2_frame_type::headers) || f.header_.stream_id_ != 1) {
            continue;
        }
        std::string status;
        (void)dec.decode(f.payload_, [&](std::string_view n, std::string_view v) {
            if (n == ":status") {
                status = v;
            }
            return true;
        });
        return status;
    }
}

std::string read_first_data(asio::ip::tcp::socket& client, ruvia::test::hpack_decoder* dec = nullptr) {
    for (;;) {
        const auto f = read_frame(client);
        if (dec != nullptr && f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers)) {
            (void)dec->decode(f.payload_, [](std::string_view, std::string_view) {
                return true;
            });
            continue;
        }
        if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data) && f.header_.stream_id_ == 1) {
            return f.payload_;
        }
        if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway) || f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream)) {
            return {};
        }
    }
}

asio::ip::tcp::socket connect_and_send(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view wire) {
    asio::ip::tcp::socket s(io);
    s.connect(ep);
    asio::write(s, asio::buffer(wire));
    return s;
}

template <typename pred_type>
void wait_until(pred_type&& pred) {
    for (const auto deadline = std::chrono::steady_clock::now() + 3s; !pred() && std::chrono::steady_clock::now() < deadline;) {
        std::this_thread::sleep_for(1ms);
    }
}

TEST(Ruvia, http2_stream_disconnect_reset_and_sibling_preservation) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    const auto stats_before = ruvia::app().stats();
    for (int mode = 0; mode != 3; ++mode) {
        obs_ptr->sleep_failed_ = obs_ptr->sleep_elapsed_ = false;
        const bool reset_mode = mode == 2;
        auto client = connect_and_send(io, server.endpoint(), request_wire("GET", reset_mode ? "/http2-quiet-sse?writer=1" : "/http2-sleeping-stream"));
        EXPECT_EQ(read_first_data(client), reset_mode ? "data: ready\n\n" : "first\n");
        if (mode == 1) {
            std::string goaway;
            append_frame(goaway, ruvia::http2_frame_type::goaway, 0, 0, std::string_view("\0\0\0\0\0\0\0\0", 8));
            asio::write(client, asio::buffer(goaway));
        } else if (reset_mode) {
            std::string rst;
            append_frame(rst, ruvia::http2_frame_type::rst_stream, 0, 1, std::string_view("\0\0\0\x08", 4));
            asio::write(client, asio::buffer(rst));
        }
        if (!reset_mode) {
            client.close();
        }
        wait_until([] {
            return obs_ptr->sleep_failed_.load();
        });
        EXPECT_TRUE(obs_ptr->sleep_failed_ && !obs_ptr->sleep_elapsed_);
    }

    {
        obs_ptr->reset_write_failed_ = false;
        auto client = connect_and_send(io, server.endpoint(), request_wire("GET", "/http2-sleeping-stream?batch=1"));
        EXPECT_EQ(read_first_data(client), "first\n");
        std::string rst;
        append_frame(rst, ruvia::http2_frame_type::rst_stream, 0, 1, std::string_view("\0\0\0\x08", 4));
        asio::write(client, asio::buffer(rst));
        wait_until([] {
            return obs_ptr->reset_write_failed_.load();
        });
        EXPECT_TRUE(obs_ptr->reset_write_failed_);
    }
    obs_ptr->sse_cancelled_ = obs_ptr->sse_failed_ = obs_ptr->sse_finished_ = false;
    ruvia::test::hpack_decoder dec;
    auto client = connect_and_send(io, server.endpoint(), request_wire("GET", "/http2-quiet-sse"));
    EXPECT_EQ(read_first_data(client, &dec), "data: ready\n\n");
    std::string wire;
    append_frame(wire, ruvia::http2_frame_type::headers, 0x4, 3, header_block("POST", "/http2-count-upload", 1));
    append_frame(wire, ruvia::http2_frame_type::rst_stream, 0, 1, std::string_view("\0\0\0\x08", 4));
    asio::write(client, asio::buffer(wire));
    wait_until([] {
        return obs_ptr->sse_finished_.load();
    });
    EXPECT_TRUE(obs_ptr->sse_finished_ && obs_ptr->sse_cancelled_ && !obs_ptr->sse_failed_);
    std::string sib;
    append_frame(sib, ruvia::http2_frame_type::data, 0x1, 3, "x");
    asio::write(client, asio::buffer(sib));
    const auto reply = read_stream_reply(client, dec, 3);
    EXPECT_TRUE(reply.status_ == "200" && reply.body_ == "1");
    client.close();
    server.finish();
    EXPECT_TRUE(ruvia::app().stats().connection_failures_ == stats_before.connection_failures_ && ruvia::app().stats().worker_failures_ == stats_before.worker_failures_);
}

TEST(Ruvia, http2_streaming_uploads_expect_continue_head_304_and_413) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server;
    {
        auto c = connect_and_send(io, server.endpoint(), request_wire("POST", "/http2-post-sse", "{\"id\":\"1\"}"));
        EXPECT_EQ(read_first_data(c), "data: {\"id\":\"1\"}\n\n");
    }
    {
        auto c = connect_and_send(io, server.endpoint(), request_wire("POST", "/http2-count-upload", std::string(5000, 'x')));
        EXPECT_EQ(read_first_data(c), "5000");
    }
    {
        obs_ptr->late_upload_result_ = 0;
        ruvia::test::hpack_decoder dec;
        auto c = connect_and_send(io, server.endpoint(), request_wire("POST", "/http2-late-upload", {}, false, false));
        (void)read_stream_reply(c, dec);
        std::string tail;
        append_frame(tail, ruvia::http2_frame_type::data, 0, 1, "late ");
        append_frame(tail, ruvia::http2_frame_type::data, 0x1, 1, "upload");
        c.non_blocking(false);
        asio::write(c, asio::buffer(tail));
        wait_until([] {
            return obs_ptr->late_upload_result_.load() != 0;
        });
        EXPECT_EQ(obs_ptr->late_upload_result_.load(), 1);
    }
    {
        ruvia::test::hpack_decoder dec;
        const std::string body(40, 'x');
        auto c = connect_and_send(io, server.endpoint(), request_wire("POST", "/http2-count-upload", body, true));
        EXPECT_EQ(read_first_status(c, dec), "100");
        std::string data;
        append_frame(data, ruvia::http2_frame_type::data, 0x1, 1, body);
        asio::write(c, asio::buffer(data));
        EXPECT_TRUE(read_first_status(c, dec) == "200" && read_first_data(c) == "40");
    }
    {
        ruvia::test::hpack_decoder dec;
        auto c = connect_and_send(io, server.endpoint(), request_wire("POST", "/http2-missing-upload", std::string(40, 'x'), true));
        EXPECT_EQ(read_first_status(c, dec), "404");
    }
    for (const bool not_mod : {false, true}) {
        obs_ptr->head_done_ = obs_ptr->head_rejected_ = false;
        ruvia::test::hpack_decoder dec;
        auto c = connect_and_send(io, server.endpoint(), request_wire(not_mod ? "GET" : "HEAD", not_mod ? "/http2-head-sse?not-modified" : "/http2-head-sse"));
        const auto r = read_stream_reply(c, dec);
        wait_until([] {
            return obs_ptr->head_done_.load();
        });
        EXPECT_TRUE(r.header_frames_ == 1U && !r.saw_trailer_ && r.body_.empty() && obs_ptr->head_done_ && obs_ptr->head_rejected_);
    }
    const std::string oversized(64, 'x');
    const auto check_413 = [&](std::string_view wire) {
        ruvia::test::hpack_decoder dec;
        auto c = connect_and_send(io, server.endpoint(), wire);
        const auto r = read_stream_reply(c, dec);
        const auto err = ruvia::json_object::parse(r.body_).value();
        const auto code = err.get<std::string>("code").take_value();
        EXPECT_TRUE(r.status_ == "413" && r.header_frames_ == 1U && code && *code == "request_body_too_large");
    };
    for (const std::string_view p : {"/http2-bounded-buffered", "/http2-bounded-stream"}) {
        check_413(request_wire("POST", p, oversized, true));
        std::string unannounced = request_wire("POST", p, {}, false, false);
        append_frame(unannounced, ruvia::http2_frame_type::data, 0, 1, "0123456789abcdef");
        append_frame(unannounced, ruvia::http2_frame_type::data, 0x1, 1, "x");
        check_413(unannounced);
    }
    for (const bool read_after : {false, true}) {
        std::string delayed = request_wire("POST", read_after ? "/http2-bounded-delayed?read=1" : "/http2-bounded-delayed", {}, read_after, false);
        append_frame(delayed, ruvia::http2_frame_type::data, 0x1, 1, oversized);
        check_413(delayed);
    }
    server.finish();
}

TEST(Ruvia, http2_sse_response_is_not_killed_by_request_body_completion_timeout) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::test::http_server_fixture server(ruvia::server_config{.idle_timeout_ = 2000ms, .connection_scan_interval_ = 10ms, .request_header_timeout_ = 500ms, .request_body_timeout_ = 60ms, .body_completion_timeout_ = 80ms});
    ruvia::test::hpack_decoder dec;
    auto c = connect_and_send(io, server.endpoint(), request_wire("GET", "/http2-paced-sse"));
    const auto r = read_stream_reply(c, dec);
    EXPECT_TRUE(r.status_ == "200" && r.body_ == "data: tick\n\ndata: tick\n\ndata: tick\n\ndata: tick\n\n");
    c.close();
    server.finish();
}

}  // namespace http2_streaming_test

namespace http2_push_tests {
using namespace std::chrono_literals;

ruvia::task<std::string> collect_text(ruvia::http_client_response& resp) {
    const auto b = ruvia::http_client_test::unwrap_client(co_await resp.bytes());
    co_return std::string(b.text());
}

struct push_obs final {
    std::atomic<unsigned> promised_{}, refused_{}, streamed_{};
};

const auto obs = std::make_shared<push_obs>();
[[maybe_unused]] const bool obs_reg = [] {
    ruvia::app().use_worker_state<std::shared_ptr<push_obs>>([] {
        return obs;
    });
    return true;
}();

class push_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/parent", &push_routes::parent);
        r.get("/asset", &push_routes::asset);
        r.get("/large-asset", &push_routes::large);
        r.get("/delayed-asset", &push_routes::delayed);
    }

private:
    ruvia::task<ruvia::http_response> parent(ruvia::buffered_context& c) {
        auto& o = *c.worker_state<std::shared_ptr<push_obs>>();
        const auto kind = c.request().query("k").value_or("asset");
        const unsigned count = kind == "two" ? 2U : 1U;
        const std::string_view target = kind == "large" ? "/large-asset" : (kind == "delayed" ? "/delayed-asset" : "/asset");
        const std::array headers{ruvia::http_header_view{"x-promise", "owned-request"}};
        for (unsigned i = 0; i != count; ++i) {
            ++(c.transport().push({.scheme_ = "http", .authority_ = c.request().authority(), .target_ = target, .headers_ = headers}) ? o.promised_ : o.refused_);
        }
        co_return ruvia::response::text("parent");
    }
    ruvia::task<ruvia::http_response> asset(ruvia::buffered_context& c) {
        if (c.request().header("x-promise") != "owned-request") {
            throw std::runtime_error("lost push header");
        }
        const ruvia::http_header_view headers[] = {{"x-asset", "metadata"}};
        co_return ruvia::response::text("pushed-body", {.headers_ = headers});
    }
    ruvia::task<ruvia::http_response> delayed(ruvia::buffered_context& c) {
        (void)co_await ruvia::sleep_for(c.worker(), 150ms, c.stop_token());
        co_return ruvia::response::text("late-asset");
    }
    ruvia::task<void> large(ruvia::stream_context& c) {
        auto& o = *c.worker_state<std::shared_ptr<push_obs>>();
        const std::string chunk(16384, 'p');
        auto writer = co_await c.response().stream().commit();
        if (!writer) {
            co_return;
        }
        for (unsigned i = 0; i != 40; ++i) {
            co_await writer->write(chunk);
        }
        ++o.streamed_;
        co_await std::move(*writer).finish();
    }
};

[[maybe_unused]] const bool push_routes_reg = [] {
    ruvia::app().controller<push_routes>();
    return true;
}();

TEST(Ruvia, http2_push_routes_and_client_preserve_owners_flow_control_and_wait_controls) {
    ruvia::test::http_server_fixture server;
    ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop) -> ruvia::task<void> {
        obs->promised_ = obs->refused_ = obs->streamed_ = 0;
        std::optional<ruvia::http_client_push> retained;
        std::optional<ruvia::http_client_response> retained_resp;
        const std::string url = "http://127.0.0.1:" + std::to_string(server.endpoint().port());
        {
            ruvia::http_client client(loop, {.base_url_ = url, .versions_ = {.http1_ = false}, .push_ = {.enabled_ = true}});
            auto origin = client.executor();
            std::exception_ptr err;
            try {
                for (unsigned repeat = 0; repeat != 3; ++repeat) {
                    auto p = ruvia::http_client_test::unwrap_client(co_await origin.get("/parent").send());
                    EXPECT_EQ(co_await collect_text(p), "parent");
                    auto push = origin.next_push();
                    if (!push) {
                        throw std::runtime_error("missing push");
                    }
                    EXPECT_TRUE(push->request().target_ == "/asset" && push->request().headers_.front().value() == "owned-request");
                    {
                        auto cold = push->response();
                        (void)cold;
                    }
                    auto pending = push->response();
                    EXPECT_THROW((void)push->response(), std::logic_error);
                    auto moved = std::move(*push);
                    auto resp = ruvia::http_client_test::unwrap_client(co_await std::move(pending));
                    EXPECT_TRUE(resp.status() == ruvia::http_status::ok && resp.header("x-asset") == "metadata" && co_await collect_text(resp) == "pushed-body" && !origin.next_push());
                    if (repeat == 0) {
                        retained.emplace(std::move(moved));
                        retained_resp.emplace(std::move(resp));
                    }
                }
                auto lp = ruvia::http_client_test::unwrap_client(co_await origin.get("/parent?k=large").send());
                (void)co_await collect_text(lp);
                auto lresp = ruvia::http_client_test::unwrap_client(co_await origin.next_push()->response());
                std::size_t n = 0;
                while (auto chunk = ruvia::http_client_test::unwrap_client(co_await lresp.body().read_text())) {
                    EXPECT_EQ(chunk->find_first_not_of('p'), std::string_view::npos);
                    n += chunk->size();
                }
                EXPECT_TRUE(n == 40U * 16384U && obs->streamed_ == 1U);

                auto cp = ruvia::http_client_test::unwrap_client(co_await origin.get("/parent?k=large").send());
                (void)co_await collect_text(cp);
                origin.next_push().reset();
                auto ap = ruvia::http_client_test::unwrap_client(co_await origin.get("/parent").send());
                (void)co_await collect_text(ap);
                auto ar = ruvia::http_client_test::unwrap_client(co_await origin.next_push()->response());
                EXPECT_EQ(co_await collect_text(ar), "pushed-body");

                auto dp = ruvia::http_client_test::unwrap_client(co_await origin.get("/parent?k=delayed").send());
                (void)co_await collect_text(dp);
                auto dpush = origin.next_push().value();
                EXPECT_THROW((void)dpush.response({.timeout_ = 0ms}), std::invalid_argument);
                const auto timed_out = co_await dpush.response({.timeout_ = 30ms});
                EXPECT_TRUE(!timed_out && timed_out.error().code() == std::make_error_code(std::errc::timed_out));
                ruvia::stop_source stop;
                stop.request_stop();
                const auto cancelled = co_await dpush.response({.stop_token_ = stop.token()});
                EXPECT_TRUE(!cancelled && cancelled.error().code() == std::make_error_code(std::errc::operation_canceled));
                auto dr = ruvia::http_client_test::unwrap_client(co_await dpush.response());
                EXPECT_TRUE(co_await collect_text(dr) == "late-asset" && origin.stats().received_pushes_ == 7U && origin.stats().rejected_pushes_ == 0U);
            } catch (...) {
                err = std::current_exception();
            }
            co_await client.shutdown();
            if (err) {
                std::rethrow_exception(err);
            }
        }
        EXPECT_TRUE(retained->request().target_ == "/asset" && retained_resp->header("x-asset") == "metadata");
        retained_resp.reset();
        retained.reset();

        for (const bool enabled : {false, true}) {
            obs->promised_ = obs->refused_ = 0;
            ruvia::http_client client(loop, {.base_url_ = url, .versions_ = {.http1_ = false}, .push_ = {.enabled_ = enabled, .max_queued_pushes_ = 1}});
            auto origin = client.executor();
            auto p = ruvia::http_client_test::unwrap_client(co_await origin.get("/parent?k=two").send());
            EXPECT_EQ(co_await collect_text(p), "parent");
            auto push = origin.next_push();
            EXPECT_EQ(push.has_value(), enabled);
            if (push) {
                auto r = ruvia::http_client_test::unwrap_client(co_await push->response());
                EXPECT_EQ(co_await collect_text(r), "pushed-body");
            }
            EXPECT_TRUE(origin.stats().received_pushes_ == (enabled ? 1U : 0U) && origin.stats().rejected_pushes_ == (enabled ? 1U : 0U) && obs->refused_.load() == (enabled ? 0U : 2U));
            co_await client.shutdown();
        }
        server.finish();
    });
}

}  // namespace http2_push_tests
