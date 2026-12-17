#include "ruvia/request_stream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_client.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_server.h"
#include "ruvia/http_server_sent_events.h"
#include "ruvia/middleware.h"
#include "ruvia/model_json.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"
#include "worker_task_fixture.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_test_client.h"
#include "ruvia/http3_connection.h"
#endif
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "ruvia/http2_hpack.h"
#endif

RUVIA_MODEL(request_stream_builder_reply, RUVIA_REQUIRED_FIELD(path, ruvia::model_string), RUVIA_REQUIRED_FIELD(tenant, ruvia::model_string));

namespace request_stream_test {

using namespace std::chrono_literals;

using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

template <typename exchange_type>
concept can_borrow_request_trailers = requires(exchange_type&& exchange) {
    std::forward<exchange_type>(exchange).trailers();
};

template <typename exchange_type>
concept can_borrow_request_trailer = requires(exchange_type&& exchange) {
    std::forward<exchange_type>(exchange).trailer("x-upload-checksum");
};

static_assert(can_borrow_request_trailers<const ruvia::context&>);
static_assert(can_borrow_request_trailer<const ruvia::context&>);
static_assert(can_borrow_request_trailers<const ruvia::request_stream&>);
static_assert(can_borrow_request_trailer<const ruvia::request_stream&>);
static_assert(!can_borrow_request_trailers<ruvia::context>);
static_assert(!can_borrow_request_trailer<ruvia::context>);
static_assert(!can_borrow_request_trailers<ruvia::request_stream>);
static_assert(!can_borrow_request_trailer<ruvia::request_stream>);

std::atomic<int>& middleware_runs() {
    static std::atomic<int> value{0};
    return value;
}

std::atomic<int>& error_handler_runs() {
    static std::atomic<int> value{0};
    return value;
}

// App-wide error handler: no request stream failure may reach it.
ruvia::task<ruvia::http_response> answer_error(ruvia::context& context, ruvia::http_error_view) {
    ++error_handler_runs();
    auto response = context.text("handled");
    response.status(ruvia::http_status::service_unavailable);
    co_return response;
}

// App-wide middleware: it must run for routed requests only.
class marking_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next_value) {
        ++middleware_runs();
        context.response_overrides().header("x-middleware", "ran");
        co_await next_value();
    }
};

std::atomic<bool> refusal_read{false};
std::atomic<bool> refusal_returned{false};
std::atomic<unsigned> proxy_chunks_written{0};
std::atomic<unsigned> reset_chunks_written{0};
std::atomic<unsigned> reset_finished{0};
constexpr unsigned proxy_chunk_count = 512;
constexpr std::string_view reset_failure = "streamed refusal cancelled by peer";

ruvia::task<void> await_refusal_reader(const ruvia::worker_ref& worker, ruvia::stop_token stop) {
    for (int attempt = 0; attempt != 5000 && !refusal_read.load() && !stop.stop_requested(); ++attempt) {
        (void)co_await ruvia::sleep_for(worker, 1ms, stop);
    }
    EXPECT_TRUE(refusal_read.load());
}

// A refusal handler sets refusal_returned only after its response ended on
// the wire, which the client can observe first. Each exchange waits for its
// own handler to return, so a late store cannot leak into the next exchange.
ruvia::task<void> await_refusal_return(const ruvia::worker_ref& worker, const std::string& label) {
    for (int attempt = 0; attempt != 5000 && !refusal_returned.load(); ++attempt) {
        (void)co_await ruvia::sleep_for(worker, 1ms);
    }
    EXPECT_TRUE(refusal_returned.load()) << label;
}

class ping_controller final {
public:
    RUVIA_ROUTES_BEGIN(ping_controller)
    RUVIA_GET("/ping", ping);
    RUVIA_GET("/refusal-source", refusal_source);
    RUVIA_POST("/relay-target", relay_target);
    RUVIA_POST("/relay-stalled", relay_stalled);
    RUVIA_ROUTES_END

    // Large enough for the application's compression policy.
    ruvia::task<ruvia::http_response> ping(ruvia::context& context) {
        std::string body;
        for (int index = 0; index < 512; ++index) {
            body.append("pong");
        }
        co_return context.text(body);
    }

    ruvia::task<void> refusal_source(ruvia::context& context) {
        (void)co_await context.stream({.status_ = ruvia::http_status::forbidden}).commit();
        co_await context.stream().write("denied");
        co_await await_refusal_reader(context.worker(), context.stop_token());
        const std::string chunk(64 * 1024, 'r');
        for (unsigned index = 0; index != proxy_chunk_count; ++index) {
            co_await context.stream().write(std::string_view(chunk));
            ++proxy_chunks_written;
        }
        co_await context.stream().finish();
    }

    ruvia::task<ruvia::http_response> relay_target(ruvia::context& context) {
        std::string body;
        while (auto chunk = co_await context.body_stream().read_text()) {
            body.append(*chunk);
        }
        co_return context.response_body(std::move(body));
    }

    ruvia::task<ruvia::http_response> relay_stalled(ruvia::context& context) {
        (void)co_await ruvia::sleep_for(context.worker(), 2s, context.stop_token());
        co_return context.response_body();
    }
};

std::binary_semaphore& started() {
    static std::binary_semaphore value{0};
    return value;
}

std::mutex& failures_mutex() {
    static std::mutex value;
    return value;
}

std::vector<std::string>& failures() {
    static std::vector<std::string> value;
    return value;
}

void record_failure(const ruvia::connection_failure_record& record) noexcept {
    std::string message;
    try {
        std::rethrow_exception(record.exception());
    } catch (const std::exception& error) {
        message = error.what();
    } catch (...) {
    }
    std::lock_guard lock(failures_mutex());
    failures().push_back(std::move(message));
}

[[nodiscard]] std::size_t failures_with(std::string_view message) {
    std::lock_guard lock(failures_mutex());
    return static_cast<std::size_t>(std::count(failures().begin(), failures().end(), message));
}

[[nodiscard]] std::span<const std::byte> bytes_of(std::string_view text) {
    return std::as_bytes(std::span(text.data(), text.size()));
}

constexpr std::string_view refused_authority = "deny.test:443";
constexpr std::string_view failure_message = "request stream failed before commit";
constexpr std::string_view silent_message = "request stream callback completed without a response";
constexpr std::string_view abort_message = "request stream failed after commit";

struct runtime_state final {
    unsigned requests_{};
};

std::binary_semaphore blocking_entered{0};
std::binary_semaphore blocking_release{0};
std::binary_semaphore blocking_cancelled{0};

// Echoes the tunnel until the peer ends its direction, then ends its own.
ruvia::task<void> echo_tunnel(ruvia::http_tunnel& tunnel) {
    while (auto chunk = co_await tunnel.read()) {
        co_await tunnel.write(*chunk);
    }
    co_await tunnel.finish();
}

// One callback serves every protocol: it reads the whole request body, then
// streams it back with the byte count as a trailer; CONNECT and HTTP/1.1
// Upgrade become echo tunnels, except a CONNECT to refused_authority. A few
// paths fail before or after the response is committed.
ruvia::task<void> serve(ruvia::request_stream& stream) {
    const auto& request = stream.request();
    const auto initial_body = stream.body_state();
    if (request.path() == "/relay" || request.path() == "/relay-timeout") {
        const bool stalled = request.path() == "/relay-timeout";
        auto exchange = unwrap_client(co_await stream.http_client().post(stalled ? "/relay-stalled" : "/relay-target").upload({
            .expectation_ = stalled ? ruvia::http_client_request_expectation::continue_ : ruvia::http_client_request_expectation::none,
            .max_chunk_bytes_ = 1024,
            .continue_timeout_ = 1s,
        }));
        try {
            co_await stream.body_stream().pipe_to(exchange.body(), {.timeout_ = stalled ? 100ms : 5s});
        } catch (const std::system_error& error) {
            if (!stalled || error.code() != std::errc::timed_out) {
                throw;
            }
            stream.respond(stream.text("relay timed out"));
            co_return;
        }
        check_client(co_await exchange.body().finish());
        auto response = unwrap_client(co_await exchange.response());
        check_client(co_await response.pipe_to(stream));
        co_return;
    }
    if (request.path().starts_with("/state-")) {
        const auto path = request.path();
        if (request.protocol_version() == ruvia::http_protocol_version::http11) {
            EXPECT_FALSE(initial_body.initial_end_stream_.has_value());
            EXPECT_EQ(initial_body.framing_, path == "/state-zero" ? ruvia::request_body_framing::known_length : (path == "/state-chunked" ? ruvia::request_body_framing::chunked : ruvia::request_body_framing::none));
        } else {
            EXPECT_EQ(initial_body.initial_end_stream_, path == "/state-none");
            EXPECT_EQ(initial_body.framing_, path == "/state-none" ? ruvia::request_body_framing::none : ruvia::request_body_framing::multiplexed);
        }
        EXPECT_EQ(initial_body.content_length_, path == "/state-zero" ? std::optional<std::uint64_t>(0) : std::nullopt);
    }
    EXPECT_FALSE(stream.connection().local().address() == ruvia::ip_address{});
    EXPECT_NE(stream.connection().local().port(), 0);
    if (request.path() == "/runtime-cancel") {
        while (co_await stream.body_stream().read()) {
        }
        (void)co_await stream.stream().commit();
        const auto result = co_await stream.run_blocking([] {
            blocking_entered.release();
            blocking_release.acquire();
        }, {.stop_token_ = stream.stop_token()});
        if (result.status() == ruvia::blocking_status::cancelled) {
            blocking_cancelled.release();
        }
        co_return;
    }
    if (request.path() == "/runtime") {
        EXPECT_TRUE(stream.worker().is_current());
        EXPECT_EQ(co_await ruvia::sleep_for(stream.worker(), 1ms, stream.stop_token()), ruvia::sleep_status::elapsed);
        auto result = co_await stream.run_blocking([] {
            return 42;
        });
        EXPECT_EQ(std::move(result).take_value(), 42);
        auto joined = co_await stream.run_blocking_joined([] {
            return 84;
        });
        EXPECT_EQ(std::move(joined).take_value(), 84);
        const auto count = ++stream.worker_state<runtime_state>().requests_;
        const std::string runtime_count = std::to_string(count);
        const std::string worker_id = std::to_string(stream.worker().id());
        const std::array runtime_headers{ruvia::http_header_view{"x-runtime-count", runtime_count}, ruvia::http_header_view{"x-worker", worker_id}};
        auto upstream = unwrap_client(co_await stream.http_client().get("/ping").send());
        auto body = unwrap_client(co_await upstream.bytes());
        EXPECT_EQ(body.size(), 2048);
        EXPECT_THROW(static_cast<void>(stream.run_blocking(
                         [] {
            return 1;
        }, {.timeout_ = 0ms})),
            std::invalid_argument);
        (void)co_await stream.stream({.headers_ = runtime_headers}).commit();
        co_await stream.stream().write(std::string_view("runtime-ready"));
        co_await stream.stream().finish();
        co_return;
    }
    if (stream.tunnel_requested()) {
        if (request.target() == "reset-deny.test:443") {
            (void)co_await stream.stream({.status_ = ruvia::http_status::forbidden}).commit();
            const std::string chunk(64 * 1024, 'c');
            try {
                while (!stream.stop_token().stop_requested()) {
                    co_await stream.stream().write(std::string_view(chunk));
                    ++reset_chunks_written;
                }
            } catch (...) {
                EXPECT_TRUE(stream.stop_token().stop_requested());
            }
            ++reset_finished;
            throw std::runtime_error(std::string(reset_failure));
        }
        if (request.target() == refused_authority || request.path() == "/deny-stream" || request.target() == "pipe-deny.test:443") {
            stream.response_overrides().header("x-denied", "yes");
            EXPECT_THROW((void)stream.body_stream(), std::logic_error);
            if (request.target() == "pipe-deny.test:443") {
                auto upstream = unwrap_client(co_await stream.http_client().get("/refusal-source").set_header("accept-encoding", "identity").send());
                EXPECT_EQ(upstream.status(), ruvia::http_status::forbidden);
                check_client(co_await upstream.pipe_to(stream));
                refusal_returned = true;
                co_return;
            }
            (void)co_await stream.stream({.status_ = ruvia::http_status::forbidden}).commit();
            bool exclusive = false;
            try {
                (void)co_await stream.accept_tunnel();
            } catch (const std::logic_error&) {
                exclusive = true;
            }
            EXPECT_TRUE(exclusive);
            co_await stream.stream().write(std::string_view("denied"));
            co_await await_refusal_reader(stream.worker(), stream.stop_token());
            if (request.protocol_version() == ruvia::http_protocol_version::http11) {
                co_await stream.stream().finish();
            } else {
                const std::array fields{ruvia::http_header_view{"x-denial-finished", "yes"}};
                co_await stream.stream().finish(fields);
            }
            refusal_returned = true;
            co_return;
        }
        const bool capsules = request.path() == "/capsules";
        const bool udp = request.protocol() == "connect-udp" || request.path().starts_with("/.well-known/masque/udp/");
        if (capsules || udp) {
            auto* tunnel = co_await stream.accept_tunnel(request.known_method() == ruvia::http_known_method::connect ? ruvia::http_status::ok : ruvia::http_status::switching_protocols, {.datagrams_ = capsules});
            if (capsules) {
                auto channel = tunnel->capsules();
                while (auto capsule = co_await channel.read()) {
                    co_await channel.write(capsule->type(), capsule->text());
                }
                co_await channel.finish();
            } else {
                auto channel = tunnel->udp();
                while (auto datagram = co_await channel.read()) {
                    co_await channel.write(datagram->bytes());
                }
                co_await channel.finish();
            }
            co_return;
        }
        bool invalid_datagrams = false;
        if (request.known_method() == ruvia::http_known_method::connect && request.protocol().empty()) {
            try {
                (void)co_await stream.accept_tunnel(ruvia::http_status::ok, {.datagrams_ = true});
            } catch (const std::invalid_argument&) {
                invalid_datagrams = true;
            }
            EXPECT_TRUE(invalid_datagrams);
        }
        auto* tunnel = co_await stream.accept_tunnel(request.known_method() == ruvia::http_known_method::connect ? ruvia::http_status::ok : ruvia::http_status::switching_protocols);
        co_await echo_tunnel(*tunnel);
        co_return;
    }
    if (request.path() == "/fail") {
        throw std::runtime_error(std::string(failure_message));
    }
    if (request.path() == "/silent") {
        co_return;
    }
    if (request.path() == "/conflict") {
        throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "conflict");
    }
    if (request.path() == "/abort") {
        (void)co_await stream.stream().commit();
        co_await stream.stream().write(std::string_view("partial"));
        throw std::runtime_error(std::string(abort_message));
    }
    std::vector<ruvia::http_header_view> head_fields;
    std::string advertised_origin;
    if (request.path() == "/push") {
        const bool accepted = stream.push({.scheme_ = request.scheme(), .authority_ = request.authority(), .target_ = "/pushed"});
        head_fields.emplace_back("x-push", accepted ? "yes" : "no");
    }
    if (request.path() == "/pushed") {
        (void)co_await stream.stream().commit();
        co_await stream.stream().write(std::string_view("pushed-body"));
        co_await stream.stream().finish();
        co_return;
    }
    if (request.path() == "/advertise") {
        const std::string origin = "https://" + std::string(request.authority());
        const std::array<std::string_view, 1> origins{origin};
        (void)stream.advertise_origins(origins);
        if (request.protocol_version() == ruvia::http_protocol_version::http2) {
            (void)stream.advertise_alternative_service("h2=\":8443\"; ma=60");
        }
        advertised_origin = origin;
        head_fields.emplace_back("x-advertised-origin", advertised_origin);
    }
    if (request.path() == "/upload-trailer") {
        EXPECT_TRUE(stream.trailers().empty());
        const std::array fields{ruvia::http_header_view{"link", "</style.css>; rel=preload"}};
        co_await stream.inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints, fields));
    }
    bool not_a_tunnel = false;
    try {
        (void)co_await stream.accept_tunnel();
    } catch (const std::logic_error&) {
        not_a_tunnel = true;
    }
    std::string body;
    while (auto chunk = co_await stream.body_stream().read()) {
        if (request.path() == "/upload-trailer") {
            EXPECT_TRUE(stream.trailers().empty());
        }
        body.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
    }
    EXPECT_EQ(stream.body_state().framing_, initial_body.framing_);
    EXPECT_EQ(stream.body_state().content_length_, initial_body.content_length_);
    EXPECT_EQ(stream.body_state().initial_end_stream_, initial_body.initial_end_stream_);
    std::string upload_trailers;
    if (request.path() == "/upload-trailer") {
        upload_trailers = std::to_string(stream.trailers().size());
        head_fields.emplace_back("x-upload-checksum", stream.trailer("x-upload-checksum").value_or("missing"));
        head_fields.emplace_back("x-upload-trailers", upload_trailers);
    }
    const std::string connection_id = std::to_string(stream.connection().connection_id());
    head_fields.emplace_back("x-early-data", stream.early_data() ? "yes" : "no");
    head_fields.emplace_back("x-connection-id", connection_id);
    head_fields.emplace_back("x-not-a-tunnel", not_a_tunnel ? "yes" : "no");
    head_fields.emplace_back("content-type", "text/plain");
    if (co_await stream.stream({.headers_ = head_fields}).commit() != ruvia::stream_commit_result::body) {
        co_return;
    }
    constexpr std::size_t chunk_bytes = 64 * 1024;
    for (std::size_t offset = 0; offset < body.size(); offset += chunk_bytes) {
        co_await stream.stream().write(bytes_of(std::string_view(body).substr(offset, chunk_bytes)));
    }
    const auto length = std::to_string(body.size());
    const std::array trailers{ruvia::http_header_view{"x-body-bytes", length}};
    co_await stream.stream().finish(trailers);
}

[[nodiscard]] std::string large_payload() {
    // Larger than every HTTP/2 and HTTP/3 flow-control window.
    std::string payload(1536 * 1024, '\0');
    for (std::size_t index = 0; index < payload.size(); ++index) {
        payload[index] = static_cast<char>('a' + index % 26);
    }
    return payload;
}

ruvia::task<void> exercise(ruvia::http_executor client, ruvia::http_protocol_version version, std::string label, ruvia::worker_ref worker) {
    const auto payload = large_payload();
    {
        const std::string_view relayed(payload.data(), 32 * 1024);
        auto response = unwrap_client(co_await client.post("/relay").body(relayed).send());
        const auto owned = unwrap_client(co_await response.bytes());
        EXPECT_EQ(owned.text(), relayed) << label;
        auto timed = unwrap_client(co_await client.post("/relay-timeout").body(relayed).send());
        const auto timeout_body = unwrap_client(co_await timed.bytes());
        EXPECT_EQ(timeout_body.text(), "relay timed out") << label;
    }
    {
        auto response = unwrap_client(co_await client.post("/echo").set_header("origin", "https://site.test").set_header("accept-encoding", "identity").body(payload).send());
        EXPECT_EQ(response.status().value(), 200) << label;
        EXPECT_TRUE(response.protocol_version() == version) << label;
        EXPECT_FALSE(response.header("x-middleware").has_value()) << label;
        EXPECT_EQ(response.header("access-control-allow-origin").value_or(""), "*") << label;
        EXPECT_FALSE(response.header("content-encoding").has_value()) << label;
        EXPECT_EQ(response.header("x-not-a-tunnel").value_or(""), "yes") << label;
        const auto id = response.header("x-connection-id");
        EXPECT_TRUE(id.has_value() && !id->empty() && *id != "0") << label;
        std::string echoed;
        while (auto chunk = unwrap_client(co_await response.body().read_text())) {
            echoed.append(*chunk);
        }
        EXPECT_EQ(echoed.size(), payload.size()) << label;
        EXPECT_TRUE(echoed == payload) << label;
        EXPECT_EQ(response.trailer("x-body-bytes").value_or(""), std::to_string(payload.size())) << label;
        EXPECT_EQ(response.header("x-early-data").value_or(""), "no") << label;
    }
    {
        auto exchange = unwrap_client(co_await client.post("/upload-trailer").set_header("trailer", "x-upload-checksum, x-upload-extra").upload({}));
        check_client(co_await exchange.body().write("uploaded:"));
        check_client(co_await exchange.body().write("content"));
        std::array<ruvia::http_header_view, 12> fields;
        fields.fill({"x-upload-extra", "retained"});
        fields.front() = {"x-upload-checksum", "verified"};
        check_client(co_await exchange.body().finish(fields));
        auto response = unwrap_client(co_await exchange.response());
        EXPECT_EQ(response.status(), ruvia::http_status::ok) << label;
        const auto interim = response.informational_responses();
        EXPECT_EQ(interim.size(), 1) << label;
        if (!interim.empty()) {
            EXPECT_EQ(interim.front().status(), ruvia::http_status::early_hints) << label;
            EXPECT_FALSE(interim.front().headers().empty()) << label;
            if (!interim.front().headers().empty()) {
                EXPECT_EQ(interim.front().headers().front().value(), "</style.css>; rel=preload") << label;
            }
        }
        EXPECT_EQ(response.header("x-upload-checksum").value_or(""), "verified") << label;
        EXPECT_EQ(response.header("x-upload-trailers").value_or(""), std::to_string(fields.size())) << label;
        const auto content = unwrap_client(co_await response.bytes());
        EXPECT_EQ(content.text(), "uploaded:content") << label;
    }
    {
        unsigned previous = 0;
        std::string previous_worker;
        for (int repeat = 0; repeat != 2; ++repeat) {
            auto response = unwrap_client(co_await client.get("/runtime").send());
            const auto count = static_cast<unsigned>(std::stoul(std::string(response.header("x-runtime-count").value_or("0"))));
            const std::string current_worker(response.header("x-worker").value_or(""));
            if (repeat != 0) {
                EXPECT_EQ(count, previous + 1) << label;
                EXPECT_EQ(current_worker, previous_worker) << label;
            }
            previous = count;
            previous_worker = current_worker;
            const auto content = unwrap_client(co_await response.bytes());
            EXPECT_EQ(content.text(), "runtime-ready") << label;
        }
    }
#ifdef RUVIA_ENABLE_HTTP2
    if (version == ruvia::http_protocol_version::http2) {
        auto response = unwrap_client(co_await client.get("/push").send());
        EXPECT_EQ(response.header("x-push").value_or(""), "yes") << label;
        (void)unwrap_client(co_await response.bytes());
        auto pushed = client.next_push();
        for (int attempt = 0; !pushed && attempt != 5000; ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
            pushed = client.next_push();
        }
        EXPECT_TRUE(pushed.has_value()) << label;
        if (pushed) {
            EXPECT_EQ(pushed->request().target_, "/pushed") << label;
            auto pushed_response = unwrap_client(co_await pushed->response());
            const auto body = unwrap_client(co_await pushed_response.bytes());
            EXPECT_EQ(body.text(), "pushed-body") << label;
        }
    }
#endif
    if (version != ruvia::http_protocol_version::http11 && client.scheme() == ruvia::http_scheme::https) {
        auto response = unwrap_client(co_await client.get("/advertise").send());
        const std::string origin(response.header("x-advertised-origin").value_or(""));
        (void)unwrap_client(co_await response.bytes());
        bool origins_seen = false;
        bool alternative_seen = false;
        for (int attempt = 0; attempt != 5000 && (!origins_seen || (version == ruvia::http_protocol_version::http2 && !alternative_seen)); ++attempt) {
            while (auto advertisement = client.next_advertisement()) {
                if (const auto* origins = advertisement->origins()) {
                    EXPECT_EQ(origins->origins_.size(), 1) << label;
                    if (!origins->origins_.empty()) {
                        EXPECT_EQ(std::string_view(origins->origins_.front()), std::string_view(origin)) << label;
                    }
                    origins_seen = true;
                }
                if (const auto* alternative = advertisement->alternative_service()) {
                    EXPECT_EQ(alternative->field_value_, "h2=\":8443\"; ma=60") << label;
                    alternative_seen = true;
                }
            }
            if (!origins_seen || (version == ruvia::http_protocol_version::http2 && !alternative_seen)) {
                (void)co_await ruvia::sleep_for(worker, 1ms);
            }
        }
        EXPECT_TRUE(origins_seen) << label;
        if (version == ruvia::http_protocol_version::http2) {
            EXPECT_TRUE(alternative_seen) << label;
        }
    }
    {
        auto opened = unwrap_client(co_await client.connect_udp("/.well-known/masque/udp/echo.test/53/").open());
        auto* tunnel = opened.tunnel();
        EXPECT_TRUE(tunnel != nullptr) << label;
        if (tunnel != nullptr) {
            auto channel = tunnel->stream().udp();
            for (const auto message : {std::string_view{}, std::string_view("reliable-udp")}) {
                co_await channel.write(message);
                auto packet = co_await channel.read();
                EXPECT_TRUE(packet.has_value()) << label;
                if (packet.has_value()) {
                    EXPECT_EQ(packet->text(), message) << label;
                }
            }
            co_await channel.finish();
            EXPECT_FALSE((co_await channel.read()).has_value()) << label;
        }
    }
    if (version != ruvia::http_protocol_version::http11) {
        auto opened = unwrap_client(co_await client.connect("localhost").protocol("echo-capsules").target("/capsules").open());
        auto* tunnel = opened.tunnel();
        EXPECT_TRUE(tunnel != nullptr) << label;
        if (tunnel != nullptr) {
            auto channel = tunnel->stream().capsules();
            co_await channel.write(17, "capsule-payload");
            auto capsule = co_await channel.read();
            EXPECT_TRUE(capsule.has_value()) << label;
            if (capsule) {
                EXPECT_EQ(capsule->type(), 17) << label;
                EXPECT_EQ(capsule->text(), "capsule-payload") << label;
            }
            co_await channel.finish();
            EXPECT_FALSE((co_await channel.read()).has_value()) << label;
        }
    }
    for (const auto& [path, status] : {std::pair<std::string_view, unsigned>{"/fail", 500}, std::pair<std::string_view, unsigned>{"/silent", 500}, std::pair<std::string_view, unsigned>{"/conflict", 409}}) {
        auto response = unwrap_client(co_await client.get(path).send());
        EXPECT_EQ(response.status().value(), status) << label << ' ' << path;
        (void)unwrap_client(co_await response.bytes());
    }
    {
        // A failure after commit aborts the response the client is reading.
        bool aborted = false;
        try {
            auto response = unwrap_client(co_await client.get("/abort").send());
            while (unwrap_client(co_await response.body().read_text())) {
            }
        } catch (const ruvia::http_client_error&) {
            aborted = true;
        }
        EXPECT_TRUE(aborted) << label;
    }
    {
        auto opened = unwrap_client(co_await client.connect("echo.test:443").open());
        auto* tunnel = opened.tunnel();
        EXPECT_TRUE(tunnel != nullptr) << label;
        if (tunnel != nullptr) {
            EXPECT_EQ(tunnel->status().value(), 200) << label;
            const std::string message = "tunnel bytes over " + label;
            co_await tunnel->stream().write(message);
            co_await tunnel->stream().finish();
            std::string echoed;
            while (auto chunk = co_await tunnel->stream().read_text()) {
                echoed.append(*chunk);
            }
            EXPECT_EQ(echoed, message) << label;
        }
    }
    for (const bool proxy : {false, true}) {
        refusal_read = false;
        refusal_returned = false;
        proxy_chunks_written = 0;
        auto refused = unwrap_client(co_await client.connect(proxy ? "pipe-deny.test:443" : refused_authority).open());
        auto* response = refused.response();
        EXPECT_TRUE(response != nullptr) << label;
        if (response != nullptr) {
            EXPECT_EQ(response->status().value(), 403) << label;
            EXPECT_EQ(response->header("x-denied").value_or(""), "yes") << label;
            auto first = unwrap_client(co_await response->body().read_text());
            EXPECT_TRUE(first.has_value()) << label;
            EXPECT_EQ(first.value_or(""), "denied") << label;
            std::size_t body_bytes = first ? first->size() : 0;
            EXPECT_FALSE(refusal_returned.load()) << label;
            refusal_read = true;
            if (proxy) {
                (void)co_await ruvia::sleep_for(worker, 50ms);
                EXPECT_LT(proxy_chunks_written.load(), proxy_chunk_count) << label;
            }
            while (auto chunk = unwrap_client(co_await response->body().read_text())) {
                body_bytes += chunk->size();
            }
            EXPECT_EQ(body_bytes, proxy ? 6 + proxy_chunk_count * 64 * 1024 : 6) << label;
            if (!proxy && version != ruvia::http_protocol_version::http11) {
                EXPECT_EQ(response->trailer("x-denial-finished").value_or(""), "yes") << label;
            }
            co_await await_refusal_return(worker, label);
        }
    }
    if (version != ruvia::http_protocol_version::http11) {
        refusal_read = false;
        refusal_returned = false;
        auto refused = unwrap_client(co_await client.connect("localhost").protocol("echo").target("/deny-stream").open());
        auto* response = refused.response();
        EXPECT_TRUE(response != nullptr) << label;
        if (response != nullptr) {
            EXPECT_EQ(response->status(), ruvia::http_status::forbidden) << label;
            const auto first = unwrap_client(co_await response->body().read_text());
            EXPECT_EQ(first.value_or(""), "denied") << label;
            EXPECT_FALSE(refusal_returned.load()) << label;
            refusal_read = true;
            EXPECT_FALSE(unwrap_client(co_await response->body().read_text()).has_value()) << label;
            EXPECT_EQ(response->trailer("x-denial-finished").value_or(""), "yes") << label;
            co_await await_refusal_return(worker, label);
        }
    }
    const auto previous_reset = reset_finished.load();
    reset_chunks_written = 0;
    {
        auto refused = unwrap_client(co_await client.connect("reset-deny.test:443").open());
        auto* response = refused.response();
        EXPECT_TRUE(response != nullptr) << label;
        if (response != nullptr) {
            EXPECT_TRUE(unwrap_client(co_await response->body().read_text()).has_value()) << label;
            (void)co_await ruvia::sleep_for(worker, 50ms);
            EXPECT_LT(reset_chunks_written.load(), 512) << label;
        }
        // Destruction abandons a live response: HTTP/1 closes its connection,
        // while HTTP/2 and HTTP/3 reset only this request stream.
    }
    for (int attempt = 0; attempt != 5000 && reset_finished.load() == previous_reset; ++attempt) {
        (void)co_await ruvia::sleep_for(worker, 1ms);
    }
    EXPECT_EQ(reset_finished.load(), previous_reset + 1) << label;
}

struct client_target final {
    std::string base_url_;
    ruvia::http_client_versions versions_;
    ruvia::http_protocol_version version_;
    std::string label_;
};

// Each target gets its own client; a failure ends the run, but the client
// that met it still shuts down on its loop.
ruvia::task<void> exercise_all(ruvia::event_loop_ref loop, std::vector<client_target> targets, std::filesystem::path ca_file, std::exception_ptr& failure) {
    for (const auto& target : targets) {
        std::optional<ruvia::http_client> owner;
        try {
            ruvia::http_client_config config{.base_url_ = target.base_url_};
            config.versions_ = target.versions_;
            config.connect_timeout_ = 5s;
            config.request_timeout_ = 20s;
            config.max_response_bytes_ = 64 * 1024;
            config.push_.enabled_ = true;
            config.advertisements_.receive_origins_ = target.base_url_.starts_with("https://");
            config.advertisements_.receive_alternative_services_ = true;
            config.tls_.ca_file_ = ca_file;
            owner.emplace(loop, config);
            co_await exercise(owner->executor(), target.version_, target.label_, loop.worker());
        } catch (...) {
            failure = std::current_exception();
        }
        if (owner.has_value()) {
            co_await owner->shutdown();
        }
        if (failure != nullptr) {
            co_return;
        }
    }
}

// Reads one HTTP/1 head and whatever followed it.
[[nodiscard]] std::string read_head(asio::ip::tcp::socket& socket, std::string& rest) {
    std::string buffer;
    const auto head_end = asio::read_until(socket, asio::dynamic_buffer(buffer), "\r\n\r\n");
    rest = buffer.substr(head_end);
    return buffer.substr(0, head_end);
}

[[nodiscard]] std::string lowercase(std::string_view source) {
    std::string text(source);
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char value) {
        return static_cast<char>(value >= 'A' && value <= 'Z' ? value - 'A' + 'a' : value);
    });
    return text;
}

// A request stream listener needs http_server_callbacks::request_stream_ at run(); ALPN lists stay
// reserved for connection listeners.
TEST(Ruvia, request_stream_configuration_is_validated) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation reservation(io);
    const auto port = reservation.endpoint().port();
    auto& app = ruvia::app();
    app.clear_listeners();
    EXPECT_THROW(app.append_listener(ruvia::listen_config{.address_ = "127.0.0.1", .http_ = port, .tls_ = {.alpn_ = {"h2"}}, .dispatch_ = ruvia::listener_dispatch::request_stream}), std::invalid_argument);
    app.set_workers({.worker_count_ = 1}).set_listeners({ruvia::listen_config{.address_ = "127.0.0.1", .http_ = port, .dispatch_ = ruvia::listener_dispatch::request_stream}}).clear_start_hooks().set_callbacks({});
    EXPECT_THROW(app.run(), std::invalid_argument);
    app.clear_listeners();
}

// One callback serves HTTP/1.1, cleartext prior-knowledge HTTP/2, HTTP/1.1
// and HTTP/2 over TLS, and HTTP/3: a streamed body larger than every
// flow-control window echoed back with a trailer, CONNECT tunnels, a refused
// CONNECT, failures before commit, which answer 500 and reach
// connection_failure_, an http_error, which answers its own status
// unreported, and a failure after commit, which aborts the response and is
// reported. An HTTP/1.1 Upgrade becomes a tunnel after 101. The host's
// server_config CORS and compression policies cover both listeners; the routes
// listener's middleware and on_error never touch a request stream.
TEST(Ruvia, request_stream_listeners_serve_every_protocol_beside_routes) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation plain_reservation(io);
    ruvia::test::tcp_port_reservation tls_reservation(io);
    ruvia::test::tcp_port_reservation routes_reservation(io);
    const auto plain_endpoint = plain_reservation.endpoint();
    const auto tls_port = tls_reservation.endpoint().port();
    const auto routes_endpoint = routes_reservation.endpoint();
    ruvia::listen_config stream_listener{.address_ = "127.0.0.1", .http_ = plain_endpoint.port(), .https_ = tls_port, .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation http3_reservation(io);
    const auto http3_port = http3_reservation.endpoint().port();
    stream_listener.http3_ = http3_port;
    stream_listener.http3_early_data_ = true;
#endif
    const ruvia::listen_config routes_listener{.address_ = "127.0.0.1", .http_ = routes_endpoint.port()};
    const auto registered_client_url = "http://127.0.0.1:" + std::to_string(routes_endpoint.port());

    {
        std::lock_guard lock(failures_mutex());
        failures().clear();
    }
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 2}).set_server_config({.compression_ = ruvia::compression_config{}, .cors_ = ruvia::http_cors_policy_options{.allow_any_origin_ = true, .reflect_request_headers_ = true}}).set_listeners({stream_listener, routes_listener}).set_blocking_pool({.thread_count_ = 2}).use_worker_state<runtime_state>().register_http_client({.base_url_ = registered_client_url}).use<marking_middleware>().on_error(&answer_error).clear_start_hooks().add_start_hook([] {
        started().release();
    }).set_callbacks({.request_stream_ = &serve, .connection_failure_ = &record_failure});

    ruvia::test::app_run runner(app);
    ASSERT_TRUE(started().try_acquire_for(10s));
    EXPECT_THROW(app.set_callbacks({}), std::logic_error);

    const auto plain_url = "http://127.0.0.1:" + std::to_string(plain_endpoint.port());
    const auto tls_url = "https://localhost:" + std::to_string(tls_port);
    std::vector<client_target> targets{
        {plain_url, ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1.1"},
        {tls_url, ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1.1 over TLS"},
    };
#if defined(RUVIA_ENABLE_HTTP2)
    targets.push_back({plain_url, ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "h2c"});
    targets.push_back({tls_url, ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "h2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    targets.push_back({"https://localhost:" + std::to_string(http3_port), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
    {
        decltype(auto) client_io = ruvia::test::new_test_io_context();
        auto attachment = ruvia::event_loop_attachment(client_io);
        std::exception_ptr failure;
        auto run = [&]() -> ruvia::task<void> {
            co_await exercise_all(attachment.loop(), targets, identity.ca_file_, failure);
            attachment.request_stop();
        };
        auto root = attachment.loop().submit(run()).take_value();
        attachment.run();
        std::move(root).take_value();
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
    }

#if defined(RUVIA_ENABLE_HTTP3)
    {
        const asio::ip::udp::endpoint endpoint(asio::ip::address_v4::loopback(), http3_port);
        ruvia::test::http3_test_client initial(endpoint, identity.ca_file_, "localhost", 10s);
        EXPECT_EQ(initial.request("GET", "/early").header("x-early-data").value_or(std::string{}), "no");
        for (const auto path : {"/state-none", "/state-zero", "/state-unknown"}) {
            const bool ended = std::string_view(path) == "/state-none";
            const auto stream = ended ? initial.start_request("POST", path) : initial.start_streaming_request("POST", path, std::string_view(path) == "/state-zero" ? std::optional<ruvia::http_content_length>(0) : std::nullopt);
            if (!ended) {
                initial.send_stream_data(stream, bytes_of(std::string_view(path) == "/state-zero" ? "" : "x"), true);
            }
            EXPECT_EQ(initial.finish_response(stream).status_, 200);
        }
        const auto ticket = initial.capture_resumption();
        ASSERT_TRUE(ticket.permits_early_data());
        ruvia::test::http3_test_client resumed(endpoint, identity.ca_file_, "localhost", 10s, &ticket, true);
        const auto early = resumed.start_early_request("GET", "/early");
        const auto response = resumed.finish_response(early);
        EXPECT_EQ(response.status_, 200);
        EXPECT_EQ(response.header("x-early-data").value_or(std::string{}), "yes");
        EXPECT_TRUE(resumed.early_data_accepted());

        constexpr std::array fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
        const ruvia::http_request_head_view udp{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "localhost", .target_ = "/.well-known/masque/udp/echo.test/53/", .headers_ = fields};
        const auto stream = initial.start_tunnel(udp);
        EXPECT_EQ(initial.wait_for_response_head(stream).status_, 200);
        const std::string native("\0native", 7);
        initial.send_datagram(stream, bytes_of(native));
        EXPECT_EQ(std::string_view(initial.receive_datagram(stream)), std::string_view(native));
        initial.send_stream_data(stream, {}, true);
        EXPECT_FALSE(initial.finish_response(stream).reset_error_.has_value());

        // Disabling H3 DATAGRAM forces reliable DATAGRAM capsules.
        ruvia::test::http3_test_client reliable(endpoint, identity.ca_file_, "localhost", 10s, nullptr, false, false);
        const auto fallback = reliable.start_tunnel(udp);
        EXPECT_EQ(reliable.wait_for_response_head(fallback).status_, 200);
        const std::string capsule("\0\x09\0reliable", 11);
        reliable.send_stream_data(fallback, bytes_of(capsule), true);
        const auto echoed = reliable.finish_response(fallback);
        EXPECT_EQ(std::string_view(echoed.body_), std::string_view(capsule));
        EXPECT_FALSE(echoed.reset_error_.has_value());
    }
#endif
    for (const auto path : {"/state-none", "/state-zero", "/state-chunked"}) {
        asio::ip::tcp::socket socket(io);
        socket.connect(plain_endpoint);
        std::string wire = std::string("POST ") + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n";
        if (std::string_view(path) == "/state-zero") {
            wire += "Content-Length: 0\r\n";
        }
        if (std::string_view(path) == "/state-chunked") {
            wire += "Transfer-Encoding: chunked\r\n";
        }
        wire += "\r\n";
        if (std::string_view(path) == "/state-chunked") {
            wire += "0\r\n\r\n";
        }
        asio::write(socket, asio::buffer(wire));
        EXPECT_TRUE(ruvia::test::read_to_end(socket).starts_with("HTTP/1.1 200 "));
    }
    {
        asio::ip::tcp::socket socket(io);
        socket.connect(plain_endpoint);
        constexpr std::string_view wire = "\nPOST /state-none HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        asio::write(socket, asio::buffer(wire));
        asio::error_code terminal_error;
        const auto response = ruvia::test::read_to_end(socket, terminal_error);
        EXPECT_TRUE(response.empty() || response.starts_with("HTTP/1.1 400 "));
        EXPECT_TRUE(terminal_error == asio::error::eof || terminal_error == asio::error::connection_reset);
    }
#if defined(RUVIA_ENABLE_HTTP2)
    {
        asio::ip::tcp::socket socket(io);
        socket.connect(plain_endpoint);
        std::string wire(ruvia::http2_client_preface);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
        std::uint32_t id = 1;
        for (const auto path : {"/state-none", "/state-zero", "/state-unknown"}) {
            std::string block;
            ruvia::hpack_encoder::encode_header(block, ":method", "POST");
            ruvia::hpack_encoder::encode_header(block, ":scheme", "http");
            ruvia::hpack_encoder::encode_header(block, ":authority", "localhost");
            ruvia::hpack_encoder::encode_header(block, ":path", path);
            if (std::string_view(path) == "/state-zero") {
                ruvia::hpack_encoder::encode_header(block, "content-length", "0");
            }
            const bool ended = std::string_view(path) == "/state-none";
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, ended ? 5 : 4, id, block);
            if (!ended) {
                ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 1, id, std::string_view(path) == "/state-zero" ? "" : "x");
            }
            id += 2;
        }
        // 首部与终结DATA同一次socket写入；初始HEADERS状态不能被后者覆盖。
        asio::write(socket, asio::buffer(wire));
        unsigned ended = 0;
        while (ended != 3) {
            const auto frame = ruvia::test::read_frame(socket, std::chrono::steady_clock::now() + 5s);
            EXPECT_NE(frame.header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream));
            EXPECT_NE(frame.header_.type_, static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway));
            if (frame.header_.stream_id_ != 0 && (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers) || frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) && (frame.header_.flags_ & 1) != 0) {
                ++ended;
            }
        }
    }
#endif

    // A rejected HTTP/1 Upgrade must flush before the callback can finish,
    // while retaining chunked framing and the close-after-response policy.
    {
        refusal_read = false;
        refusal_returned = false;
        asio::ip::tcp::socket socket(io);
        socket.connect(plain_endpoint);
        asio::write(socket,
            asio::buffer(std::string_view("GET /deny-stream HTTP/1.1\r\nHost: localhost\r\n"
                                          "Connection: Upgrade\r\nUpgrade: echo/1\r\n\r\npending")));
        std::string rest;
        const auto head = lowercase(read_head(socket, rest));
        EXPECT_TRUE(head.starts_with("http/1.1 403 ")) << head;
        while (rest.find("denied") == std::string::npos) {
            std::array<char, 128> bytes;
            rest.append(bytes.data(), socket.read_some(asio::buffer(bytes)));
        }
        EXPECT_FALSE(refusal_returned.load());
        refusal_read = true;
        rest += ruvia::test::read_to_end(socket);
        EXPECT_NE(rest.find("6\r\ndenied\r\n"), std::string::npos);
        EXPECT_TRUE(rest.ends_with("0\r\n\r\n"));
    }

    // HTTP/1 Upgrade negotiates a custom Capsule Protocol independently of UDP.
    {
        asio::ip::tcp::socket socket(io);
        socket.connect(plain_endpoint);
        asio::write(socket,
            asio::buffer(std::string_view("GET /capsules HTTP/1.1\r\nHost: localhost\r\n"
                                          "Connection: Upgrade\r\nUpgrade: echo-capsules\r\n\r\n")));
        std::string rest;
        const auto head = lowercase(read_head(socket, rest));
        EXPECT_TRUE(head.starts_with("http/1.1 101 ")) << head;
        EXPECT_NE(head.find("\r\ncapsule-protocol: ?1\r\n"), std::string::npos);
        const std::string capsule("\x11\x07payload", 9);
        asio::write(socket, asio::buffer(capsule));
        socket.shutdown(asio::ip::tcp::socket::shutdown_send);
        rest += ruvia::test::read_to_end(socket);
        EXPECT_EQ(rest, capsule);
    }

    // Cancellation ends the request's blocking wait before its callable ends.
    {
        asio::ip::tcp::socket socket(io);
        socket.connect(plain_endpoint);
        asio::write(socket, asio::buffer(std::string_view("GET /runtime-cancel HTTP/1.1\r\nHost: localhost\r\n\r\n")));
        EXPECT_TRUE(blocking_entered.try_acquire_for(10s));
        socket.close();
        EXPECT_TRUE(blocking_cancelled.try_acquire_for(10s));
        blocking_release.release();
    }

    // HTTP/1.1 Upgrade: the bytes behind the head already belong to the
    // tunnel; the 101 names the offered protocol.
    {
        asio::ip::tcp::socket socket(io);
        socket.connect(plain_endpoint);
        asio::write(socket,
            asio::buffer(std::string_view("GET /chat HTTP/1.1\r\nHost: localhost\r\n"
                                          "Connection: Upgrade\r\nUpgrade: echo/1\r\n\r\nhello")));
        std::string rest;
        const auto head = lowercase(read_head(socket, rest));
        EXPECT_TRUE(head.starts_with("http/1.1 101 switching protocols\r\n")) << head;
        EXPECT_NE(head.find("\r\nupgrade: echo/1\r\n"), std::string::npos) << head;
        EXPECT_NE(head.find("\r\nconnection: upgrade\r\n"), std::string::npos) << head;
        if (rest.size() < 5) {
            std::string more(5 - rest.size(), '\0');
            asio::read(socket, asio::buffer(more));
            rest += more;
        }
        EXPECT_EQ(rest, "hello");
        asio::write(socket, asio::buffer(std::string_view("world")));
        std::string echoed(5, '\0');
        asio::read(socket, asio::buffer(echoed));
        EXPECT_EQ(echoed, "world");
        socket.shutdown(asio::ip::tcp::socket::shutdown_send);
        EXPECT_EQ(ruvia::test::read_to_end(socket), "");
    }

    const auto pong = lowercase(ruvia::test::exchange(io, routes_endpoint,
        "GET /ping HTTP/1.1\r\nHost: localhost\r\nOrigin: https://site.test\r\nAccept-Encoding: gzip\r\n"
        "Connection: close\r\n\r\n"));
    const auto pong_head = pong.substr(0, pong.find("\r\n\r\n") + 2);
    EXPECT_TRUE(pong_head.starts_with("http/1.1 200 ")) << pong_head;
    EXPECT_NE(pong_head.find("\r\nx-middleware: ran\r\n"), std::string::npos) << pong_head;
    EXPECT_NE(pong_head.find("\r\naccess-control-allow-origin: *\r\n"), std::string::npos) << pong_head;
    EXPECT_NE(pong_head.find("\r\ncontent-encoding: gzip\r\n"), std::string::npos) << pong_head;

    // An http_error answers with its status and is not reported.
    ruvia::test::wait_until([&targets] {
        return failures_with(failure_message) + failures_with(silent_message) + failures_with(abort_message) + failures_with(reset_failure) == 4 * targets.size();
    }, 10s);
    app.request_stop();
    runner.join();
    app.set_callbacks({.request_stream_ = &serve});
    EXPECT_EQ(middleware_runs().load(), 5 * targets.size() + 1);
    EXPECT_EQ(error_handler_runs().load(), 0);
    EXPECT_EQ(failures_with(failure_message), targets.size());
    EXPECT_EQ(failures_with(silent_message), targets.size());
    EXPECT_EQ(failures_with(abort_message), targets.size());
    EXPECT_EQ(failures_with(reset_failure), targets.size());
    std::lock_guard lock(failures_mutex());
    EXPECT_EQ(failures().size(), 4 * targets.size());
}

TEST(Ruvia, standalone_streamed_tunnel_refusals_propagate_upstream_disconnect) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation source_port(io), plain_port(io), tls_port(io);
    ruvia::test::udp_port_reservation udp_port(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    bool release_source = false;
    unsigned source_aborted = 0;
    unsigned forwarding_retired = 0;
    const auto run = [&]() -> ruvia::task<void> {
        ruvia::http_server source(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            (void)co_await request.stream({.status_ = ruvia::http_status::forbidden}).commit();
            co_await request.stream().write("denied");
            for (int attempt = 0; attempt != 5000 && !release_source; ++attempt) {
                (void)co_await ruvia::sleep_for(request.worker(), 1ms, request.stop_token());
            }
            EXPECT_TRUE(release_source);
            ++source_aborted;
            request.abort_connection();
        }});
        source.append_listener({.address_ = "127.0.0.1", .http_ = source_port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        const auto upstream_origin = "http://127.0.0.1:" + std::to_string(source_port.endpoint().port());
        ruvia::http_client upstream(attachment.loop(), {.base_url_ = upstream_origin, .versions_ = ruvia::http_client_versions{.http2_ = false}});
        ruvia::http_server proxy(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            struct retirement final {
                unsigned& count_;
                ~retirement() {
                    ++count_;
                }
            } retired{forwarding_retired};
            auto response = unwrap_client(co_await upstream.executor().get("/source").send());
            const auto committed = co_await request.stream({.status_ = response.status()}).commit();
            EXPECT_EQ(committed, ruvia::stream_commit_result::body);
            if (committed != ruvia::stream_commit_result::body) {
                co_return;
            }
            check_client(co_await response.body().pipe_to(request.stream()));
        }});
        proxy.append_listener({.address_ = "127.0.0.1", .http_ = plain_port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config secure{.address_ = "127.0.0.1", .https_ = tls_port.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        secure.http3_ = udp_port.endpoint().port();
#endif
        proxy.append_listener(std::move(secure));
        std::exception_ptr failure;
        try {
            co_await source.start();
            co_await proxy.start();
            std::vector<client_target> targets{{"http://127.0.0.1:" + std::to_string(plain_port.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1"}};
#if defined(RUVIA_ENABLE_HTTP2)
            targets.push_back({"https://127.0.0.1:" + std::to_string(tls_port.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "HTTP/2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            targets.push_back({"https://127.0.0.1:" + std::to_string(udp_port.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
            for (const auto& target : targets) {
                release_source = false;
                const auto prior_retired = forwarding_retired;
                ruvia::http_client_config config{.base_url_ = target.base_url_, .versions_ = target.versions_};
                config.tls_.ca_file_ = identity.ca_file_;
                config.request_timeout_ = 10s;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr exchange_failure;
                try {
                    auto refused = unwrap_client(co_await client.executor().connect("upstream-denied.test:443").open());
                    auto* response = refused.response();
                    EXPECT_NE(response, nullptr) << target.label_;
                    if (response != nullptr) {
                        EXPECT_EQ(response->status(), ruvia::http_status::forbidden) << target.label_;
                        EXPECT_EQ(unwrap_client(co_await response->body().read_text()).value_or(""), "denied") << target.label_;
                        EXPECT_EQ(forwarding_retired, prior_retired) << target.label_;
                        release_source = true;
                        bool truncated = false;
                        try {
                            while (unwrap_client(co_await response->body().read_text())) {
                            }
                        } catch (const ruvia::http_client_error&) {
                            truncated = true;
                        }
                        EXPECT_TRUE(truncated) << target.label_;
                    }
                } catch (...) {
                    release_source = true;
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) std::rethrow_exception(exchange_failure);
            }
            EXPECT_EQ(source_aborted, targets.size());
            EXPECT_EQ(forwarding_retired, targets.size());
        } catch (...) {
            failure = std::current_exception();
        }
        co_await proxy.shutdown();
        co_await source.shutdown();
        co_await upstream.shutdown();
        EXPECT_EQ(proxy.stats().active_connections_, 0U);
        EXPECT_EQ(source.stats().active_connections_, 0U);
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, request_stream_body_wait_cancellation_and_reset_are_isolated) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        std::optional<ruvia::stop_source> stop;
        ruvia::request_stream* pending = nullptr;
        std::uint64_t pending_connection = 0;
        unsigned cancelled = 0;
        unsigned reset_failures = 0;
        bool throw_after_reset = false;
        bool reset_requested = false;
        bool resume_body = false;
        bool survivor_pending = false;
        std::optional<ruvia::task<std::optional<std::span<const std::byte>>>> cold;
        const auto loop_for_worker = attachment.loop();
        const auto worker = loop_for_worker.worker();
        ruvia::worker_signal retirement(worker);
        std::uint64_t retiring_connection = 0;
        bool connection_retired = false;
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            const auto initial = request.body_state();
            const bool multiplexed = request.request().protocol_version() == ruvia::http_protocol_version::http2 || request.request().protocol_version() == ruvia::http_protocol_version::http3;
            std::optional<ruvia::http_status_code> status;
            if (request.request().path() == "/survivor") {
                survivor_pending = true;
                std::string received;
                while (auto chunk = co_await request.body_stream().read_text()) {
                    received.append(*chunk);
                }
                EXPECT_EQ(received, "alive");
            } else if (request.request().path() == "/pending") {
                EXPECT_EQ(initial.framing_, multiplexed ? ruvia::request_body_framing::multiplexed : ruvia::request_body_framing::chunked);
                EXPECT_FALSE(initial.content_length_.has_value());
                EXPECT_EQ(initial.initial_end_stream_, multiplexed ? std::optional(false) : std::nullopt);
                pending = &request;
                pending_connection = request.connection().connection_id();
                try {
                    (void)co_await request.body_stream().read({.stop_token_ = stop->token()});
                    ADD_FAILURE() << "read unexpectedly completed without content or cancellation";
                } catch (const std::system_error& error) {
                    if (!reset_requested) {
                        EXPECT_EQ(error.code(), std::errc::operation_canceled);
                        ++cancelled;
                    }
                } catch (...) {
                    if (!reset_requested) {
                        throw;
                    }
                }
                pending = nullptr;
                EXPECT_EQ(request.body_state().framing_, initial.framing_);
                EXPECT_EQ(request.body_state().initial_end_stream_, initial.initial_end_stream_);
                if (reset_requested) {
                    if (throw_after_reset) {
                        throw std::runtime_error("failure after explicit stream reset");
                    }
                    co_return;
                }
                if (resume_body) {
                    std::string received;
                    while (auto chunk = co_await request.body_stream().read_text()) {
                        received.append(*chunk);
                    }
                    EXPECT_EQ(received, "resumed");
                }
                status = ruvia::http_status::forbidden;
            } else {
                EXPECT_EQ(initial.initial_end_stream_, multiplexed ? std::optional(true) : std::nullopt);
                if (request.request().path() == "/cold") {
                    cold.emplace(request.body_stream().read());
                }
            }
            const std::string connection_id = std::to_string(request.connection().connection_id());
            const std::array headers{ruvia::http_header_view{"x-connection-id", connection_id}};
            (void)co_await request.stream({.status_ = status, .headers_ = headers}).commit();
            co_await request.stream().finish();
        }, .connection_failure_ = [&](const ruvia::connection_failure_record& record) noexcept {
            try {
                std::rethrow_exception(record.exception());
            } catch (const std::runtime_error& error) {
                EXPECT_EQ(std::string_view(error.what()), "failure after explicit stream reset");
                ++reset_failures;
            }
        }, .connection_close_ = [&](const ruvia::connection_event& event, const std::shared_ptr<void>&, const ruvia::connection_close_info&) noexcept {
            if (event.connection_id() == retiring_connection) {
                connection_retired = true;
                retirement.notify();
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = plain.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config tls{.address_ = "127.0.0.1", .https_ = secure.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        tls.http3_ = udp.endpoint().port();
#endif
        server.append_listener(std::move(tls));
        std::exception_ptr failure;
        try {
            co_await server.start();
            std::vector<client_target> targets{{"http://127.0.0.1:" + std::to_string(plain.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1"}, {"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "TLS HTTP/1"}};
#if defined(RUVIA_ENABLE_HTTP2)
            targets.push_back({"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "HTTP/2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            targets.push_back({"https://127.0.0.1:" + std::to_string(udp.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
            for (const auto& target : targets) {
                ruvia::http_client_config config{.base_url_ = target.base_url_, .versions_ = target.versions_};
                config.tls_.ca_file_ = identity.ca_file_;
                config.request_timeout_ = 5s;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr exchange_failure;
                try {
                    const bool multiplexed = target.version_ != ruvia::http_protocol_version::http11;
                    for (unsigned mode = 0; mode != 3; ++mode) {
                        const bool reset = mode == 2;
                        reset_requested = false;
                        resume_body = mode == 1;
                        stop.emplace();
                        throw_after_reset = false;
                        auto exchange = unwrap_client(co_await client.executor().post("/pending").upload({}));
                        for (unsigned count = 0; pending == nullptr && count != 5000; ++count) {
                            (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                        }
                        if (pending == nullptr) throw std::runtime_error("pending read did not start");
                        const auto connection = pending_connection;
                        std::optional<ruvia::http_client_exchange> survivor;
                        if (multiplexed) {
                            survivor_pending = false;
                            survivor.emplace(unwrap_client(co_await client.executor().post("/survivor").upload({})));
                            for (unsigned count = 0; !survivor_pending && count != 5000; ++count) {
                                (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                            }
                            EXPECT_TRUE(survivor_pending);
                            EXPECT_NE(pending, nullptr);
                        }
                        if (reset) {
                            reset_requested = true;
                            pending->reset_stream();
                        } else {
                            // 跨线程取消必须经控制通道转投，而不是等下一个网络字节。
                            std::thread cancel([&] {
                                stop->request_stop();
                            });
                            cancel.join();
                        }
                        if (resume_body) {
                            check_client(co_await exchange.body().write("resumed"));
                            check_client(co_await exchange.body().finish());
                        }
                        bool reset_seen = false;
                        try {
                            auto response = unwrap_client(co_await exchange.response());
                            EXPECT_FALSE(reset);
                            EXPECT_EQ(response.status(), ruvia::http_status::forbidden);
                            (void)unwrap_client(co_await response.bytes());
                        } catch (const ruvia::http_client_error&) {
                            reset_seen = true;
                        }
                        EXPECT_EQ(reset_seen, reset);
                        if (survivor) {
                            check_client(co_await survivor->body().write("alive"));
                            check_client(co_await survivor->body().finish());
                            auto response = unwrap_client(co_await survivor->response());
                            EXPECT_EQ(response.header("x-connection-id").value_or(""), std::to_string(connection));
                            (void)unwrap_client(co_await response.bytes());
                        }
                        auto next = unwrap_client(co_await client.executor().get("/other").send());
                        const auto next_id = std::string(next.header("x-connection-id").value_or(""));
                        // An HTTP/1 body left incomplete closes its connection; a resumed one keeps it.
                        EXPECT_EQ(next_id == std::to_string(connection), multiplexed || resume_body);
                        (void)unwrap_client(co_await next.bytes());
                    }
                    if (multiplexed) {
                        stop.emplace();
                        throw_after_reset = true;
                        auto exchange = unwrap_client(co_await client.executor().post("/pending").upload({}));
                        for (unsigned count = 0; pending == nullptr && count != 5000; ++count) {
                            (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                        }
                        if (pending == nullptr) throw std::runtime_error("reset exception read did not start");
                        reset_requested = true;
#if defined(RUVIA_ENABLE_HTTP2)
                        if (target.version_ == ruvia::http_protocol_version::http2) {
                            EXPECT_THROW(pending->reset_stream(static_cast<ruvia::http3_error_code>(0x010c)), std::invalid_argument);
                            pending->reset_stream(ruvia::http2_error_code::internal_error);
                        }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
                        if (target.version_ == ruvia::http_protocol_version::http3) {
                            EXPECT_THROW(pending->reset_stream(static_cast<ruvia::http2_error_code>(8)), std::invalid_argument);
                            pending->reset_stream(ruvia::http3_error_code::internal_error);
                        }
#endif
                        try {
                            (void)unwrap_client(co_await exchange.response());
                            ADD_FAILURE() << "reset produced a response";
                        } catch (const ruvia::http_client_error&) {
                        }
                    }
                    {
                        auto response = unwrap_client(co_await client.executor().get("/cold").send());
                        (void)unwrap_client(co_await response.bytes());
                        // 收到响应EOF不意味着服务端已完成协程/正文facade的清理。
                        // 等待真实连接退休通知，确定冷任务的宿主已销毁，不靠延时。
                        retiring_connection = std::stoull(std::string(response.header("x-connection-id").value_or("0")));
                        connection_retired = false;
                        if (co_await server.close_connection(retiring_connection)) {
                            while (!connection_retired) {
                                co_await retirement.wait();
                            }
                        }
                        bool expired = false;
                        try {
                            (void)co_await std::move(*cold);
                        } catch (const std::logic_error&) {
                            expired = true;
                        }
                        cold.reset();
                        EXPECT_TRUE(expired);
                    }
                } catch (...) {
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) std::rethrow_exception(exchange_failure);
            }
            EXPECT_EQ(cancelled, 2 * targets.size());
            EXPECT_EQ(reset_failures, targets.size() - 2);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

// Each operation's operation_options bound only that wait, on every protocol.
// A body read that times out or is stopped from another thread keeps the
// bytes already received and reading resumes; a response write that times out
// or is stopped resets the request; a stop requested before commit, write,
// end or inform starts sends nothing; non-positive timeouts are rejected.
TEST(Ruvia, request_stream_operation_options_bound_each_wait) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        unsigned phase = 0;
        unsigned read_interruptions = 0;
        unsigned write_interruptions = 0;
        unsigned rejected = 0;
        unsigned prestopped = 0;
        const auto stop_from_another_thread = [](ruvia::stop_source& stop) {
            std::thread([&stop] {
                stop.request_stop();
            }).join();
        };
        const auto expect_interrupted = [](std::exception_ptr failure, std::errc expected) {
            if (failure == nullptr) {
                return false;
            }
            try {
                std::rethrow_exception(failure);
            } catch (const std::system_error& error) {
                return error.code() == expected;
            } catch (...) {
            }
            return false;
        };
        const auto handle = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            const auto path = request.request().path();
            auto& response = request.stream();
            if (path == "/read") {
                auto& body = request.body_stream();
                try {
                    (void)body.read({.timeout_ = 0ms});
                } catch (const std::invalid_argument&) {
                    ++rejected;
                }
                try {
                    (void)body.read_text({.timeout_ = -1ms});
                } catch (const std::invalid_argument&) {
                    ++rejected;
                }
                std::exception_ptr failure;
                try {
                    (void)co_await body.read({.timeout_ = 50ms});
                } catch (...) {
                    failure = std::current_exception();
                }
                read_interruptions += expect_interrupted(failure, std::errc::timed_out);
                phase = 1;
                std::string received;
                while (received.size() < 3) {
                    const auto chunk = co_await body.read_text();
                    if (!chunk) {
                        break;
                    }
                    received.append(*chunk);
                }
                ruvia::stop_source stop;
                ruvia::task_group reads(request.worker());
                const auto stopped_read = [&]() -> ruvia::task<void> {
                    try {
                        (void)co_await body.read({.stop_token_ = stop.token()});
                    } catch (...) {
                        failure = std::current_exception();
                    }
                };
                failure = nullptr;
                reads.spawn(stopped_read());
                (void)co_await ruvia::sleep_for(request.worker(), 50ms);
                stop_from_another_thread(stop);
                co_await reads.join();
                read_interruptions += expect_interrupted(failure, std::errc::operation_canceled);
                phase = 2;
                while (const auto chunk = co_await body.read_text()) {
                    received.append(*chunk);
                }
                EXPECT_EQ((co_await response.commit()), ruvia::stream_commit_result::body);
                co_await response.write(received);
                co_await response.finish();
                co_return;
            }
            if (path == "/prestopped") {
                ruvia::stop_source stop;
                stop.request_stop();
                const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints);
                for (const auto attempt : {0, 1, 2, 3}) {
                    try {
                        switch (attempt) {
                            case 0:
                                (void)response.commit({.timeout_ = 0ms});
                                break;
                            case 1:
                                (void)response.write(std::string_view("x"), {.timeout_ = 0ms});
                                break;
                            case 2:
                                (void)response.finish({}, {.timeout_ = -1ms});
                                break;
                            default:
                                (void)request.inform(hints, {.timeout_ = 0ms});
                                break;
                        }
                    } catch (const std::invalid_argument&) {
                        ++rejected;
                    }
                }
                const ruvia::operation_options stopped{.stop_token_ = stop.token()};
                std::exception_ptr failure;
                try {
                    co_await request.inform(hints, stopped);
                } catch (...) {
                    failure = std::current_exception();
                }
                prestopped += expect_interrupted(failure, std::errc::operation_canceled);
                try {
                    (void)co_await response.commit(stopped);
                } catch (...) {
                    failure = std::current_exception();
                }
                prestopped += expect_interrupted(failure, std::errc::operation_canceled);
                EXPECT_EQ((co_await response.commit()), ruvia::stream_commit_result::body);
                EXPECT_EQ((co_await response.sleep(10s, stop.token())), ruvia::sleep_status::cancelled);
                auto cold_sleep = response.sleep(1ms);
                EXPECT_EQ((co_await std::move(cold_sleep)), ruvia::sleep_status::elapsed);
                try {
                    co_await response.write(std::string_view("must-not-be-sent"), stopped);
                } catch (...) {
                    failure = std::current_exception();
                }
                prestopped += expect_interrupted(failure, std::errc::operation_canceled);
                co_await response.write(std::string_view("ok"));
                try {
                    co_await response.finish({}, stopped);
                } catch (...) {
                    failure = std::current_exception();
                }
                prestopped += expect_interrupted(failure, std::errc::operation_canceled);
                EXPECT_FALSE(response.aborted());
                co_await response.finish();
                co_return;
            }
            // /write/timeout and /write/stop: the client reads nothing, so the
            // write stalls once flow control or the socket buffers are full.
            EXPECT_EQ((co_await response.commit()), ruvia::stream_commit_result::body);
            const std::string payload(64 * 1024 * 1024, 'x');
            std::exception_ptr failure;
            const bool timeout = path == "/write/timeout";
            ruvia::stop_source stop;
            ruvia::task_group writes(request.worker());
            const auto stalled_write = [&]() -> ruvia::task<void> {
                try {
                    co_await response.write(std::string_view(payload), timeout ? ruvia::operation_options{.timeout_ = 200ms} : ruvia::operation_options{.stop_token_ = stop.token()});
                } catch (...) {
                    failure = std::current_exception();
                }
            };
            writes.spawn(stalled_write());
            if (!timeout) {
                (void)co_await ruvia::sleep_for(request.worker(), 200ms);
                stop_from_another_thread(stop);
            }
            co_await writes.join();
            write_interruptions += expect_interrupted(failure, timeout ? std::errc::timed_out : std::errc::operation_canceled);
            EXPECT_TRUE(response.aborted());
            phase = 3;
        };
        ruvia::http_server server(attachment.loop(), {.request_stream_ = handle});
        server.append_listener({.address_ = "127.0.0.1", .http_ = plain.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config tls{.address_ = "127.0.0.1", .https_ = secure.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        tls.http3_ = udp.endpoint().port();
#endif
        server.append_listener(std::move(tls));
        std::exception_ptr failure;
        try {
            co_await server.start();
            std::vector<client_target> targets{{"http://127.0.0.1:" + std::to_string(plain.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1"}, {"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "TLS HTTP/1"}};
#if defined(RUVIA_ENABLE_HTTP2)
            targets.push_back({"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "HTTP/2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            targets.push_back({"https://127.0.0.1:" + std::to_string(udp.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
            for (const auto& target : targets) {
                ruvia::http_client_config config{.base_url_ = target.base_url_, .versions_ = target.versions_};
                config.tls_.ca_file_ = identity.ca_file_;
                config.request_timeout_ = 10s;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr exchange_failure;
                const auto await_phase = [&](unsigned expected) -> ruvia::task<void> {
                    for (unsigned count = 0; phase != expected && count != 5000; ++count) {
                        (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                    }
                    EXPECT_EQ(phase, expected) << target.label_;
                };
                try {
                    phase = 0;
                    auto exchange = unwrap_client(co_await client.executor().post("/read").upload({}));
                    co_await await_phase(1);
                    check_client(co_await exchange.body().write("abc"));
                    co_await await_phase(2);
                    check_client(co_await exchange.body().write("def"));
                    check_client(co_await exchange.body().finish());
                    auto read_response = unwrap_client(co_await exchange.response());
                    EXPECT_EQ(read_response.status(), ruvia::http_status::ok) << target.label_;
                    const auto read_bytes = unwrap_client(co_await read_response.bytes());
                    EXPECT_EQ(read_bytes.text(), "abcdef") << target.label_;

                    auto prestopped_response = unwrap_client(co_await client.executor().get("/prestopped").send());
                    EXPECT_EQ(prestopped_response.status(), ruvia::http_status::ok) << target.label_;
                    EXPECT_TRUE(prestopped_response.informational_responses().empty()) << target.label_;
                    const auto prestopped_bytes = unwrap_client(co_await prestopped_response.bytes());
                    EXPECT_EQ(prestopped_bytes.text(), "ok") << target.label_;

                    for (const std::string_view write_path : {"/write/timeout", "/write/stop"}) {
                        phase = 0;
                        auto stalled = unwrap_client(co_await client.executor().get(write_path).send());
                        EXPECT_EQ(stalled.status(), ruvia::http_status::ok) << target.label_;
                        co_await await_phase(3);
                        bool truncated = false;
                        try {
                            for (;;) {
                                if (!unwrap_client(co_await stalled.body().read())) {
                                    break;
                                }
                            }
                        } catch (const ruvia::http_client_error&) {
                            truncated = true;
                        }
                        EXPECT_TRUE(truncated) << target.label_ << " " << write_path;
                    }
                } catch (...) {
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) std::rethrow_exception(exchange_failure);
            }
            EXPECT_EQ(read_interruptions, 2 * targets.size());
            EXPECT_EQ(write_interruptions, 2 * targets.size());
            EXPECT_EQ(rejected, 6 * targets.size());
            EXPECT_EQ(prestopped, 4 * targets.size());
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

// The same per-operation contract on established tunnels and their Capsule
// and HTTP Datagram adapters. A tunnel or capsule read that times out or is
// stopped keeps unread input, including a partly received capsule; a stop
// requested before a write, send or finish starts sends nothing; a stalled
// tunnel write that times out or is stopped aborts the tunnel.
TEST(Ruvia, tunnel_operation_options_bound_each_wait) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        unsigned phase = 0;
        unsigned rejected = 0;
        unsigned read_interruptions = 0;
        unsigned prestopped = 0;
        unsigned write_interruptions = 0;
        const auto interrupted = [](std::exception_ptr failure, std::errc expected) {
            if (failure == nullptr) {
                return false;
            }
            try {
                std::rethrow_exception(failure);
            } catch (const std::system_error& error) {
                return error.code() == expected;
            } catch (...) {
            }
            return false;
        };
        // Runs `operation` and reports whether it failed with `expected`.
        const auto fails_with = [interrupted](ruvia::task<void> operation, std::errc expected) -> ruvia::task<bool> {
            try {
                co_await std::move(operation);
            } catch (...) {
                co_return interrupted(std::current_exception(), expected);
            }
            co_return false;
        };
        const auto stopped_options = [](ruvia::stop_source& stop) {
            stop.request_stop();
            return ruvia::operation_options{.stop_token_ = stop.token()};
        };
        // A read stopped from another thread while it waits.
        const auto stop_pending_read = [&](const ruvia::worker_ref& worker, auto read) -> ruvia::task<void> {
            ruvia::stop_source stop;
            std::exception_ptr failure;
            ruvia::task_group reads(worker);
            const auto pending = [&]() -> ruvia::task<void> {
                try {
                    (void)co_await read({.stop_token_ = stop.token()});
                } catch (...) {
                    failure = std::current_exception();
                }
            };
            reads.spawn(pending());
            (void)co_await ruvia::sleep_for(worker, 50ms);
            std::thread([&stop] {
                stop.request_stop();
            }).join();
            co_await reads.join();
            read_interruptions += interrupted(failure, std::errc::operation_canceled);
        };
        const auto handle = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            const auto& request = stream.request();
            const auto& worker = stream.worker();
            if (request.path() == "/op-capsules") {
                auto* tunnel = co_await stream.accept_tunnel(ruvia::http_status::ok, {.datagrams_ = true});
                auto channel = tunnel->capsules();
                try {
                    (void)channel.read({.timeout_ = 0ms});
                } catch (const std::invalid_argument&) {
                    ++rejected;
                }
                try {
                    (void)co_await channel.read({.timeout_ = 50ms});
                } catch (...) {
                    read_interruptions += interrupted(std::current_exception(), std::errc::timed_out);
                }
                phase = 4;
                const auto capsule = co_await channel.read();
                EXPECT_TRUE(capsule.has_value());
                co_await stop_pending_read(worker, [&](ruvia::operation_options operation) {
                    return channel.read(std::move(operation));
                });
                ruvia::stop_source stop;
                prestopped += co_await fails_with(channel.write(99, "must-not-be-sent", stopped_options(stop)), std::errc::operation_canceled);
                if (capsule) {
                    co_await channel.write(capsule->type(), capsule->text());
                }
                co_await channel.finish();
                co_return;
            }
            if (request.protocol() == "connect-udp" || request.path().starts_with("/.well-known/masque/udp/")) {
                auto* tunnel = co_await stream.accept_tunnel(request.known_method() == ruvia::http_known_method::connect ? ruvia::http_status::ok : ruvia::http_status::switching_protocols);
                auto channel = tunnel->udp();
                try {
                    (void)channel.write(std::string_view("x"), {.timeout_ = 0ms});
                } catch (const std::invalid_argument&) {
                    ++rejected;
                }
                try {
                    (void)co_await channel.read({.timeout_ = 50ms});
                } catch (...) {
                    read_interruptions += interrupted(std::current_exception(), std::errc::timed_out);
                }
                phase = 6;
                const auto datagram = co_await channel.read();
                EXPECT_TRUE(datagram.has_value());
                ruvia::stop_source stop;
                prestopped += co_await fails_with(channel.write(std::string_view("must-not-be-sent"), stopped_options(stop)), std::errc::operation_canceled);
                if (datagram) {
                    co_await channel.write(datagram->bytes());
                }
                co_await channel.finish();
                co_return;
            }
            auto* tunnel = co_await stream.accept_tunnel();
            if (request.target() == "read.test:443") {
                for (const auto attempt : {0, 1, 2}) {
                    try {
                        if (attempt == 0) {
                            (void)tunnel->read({.timeout_ = 0ms});
                        } else if (attempt == 1) {
                            (void)tunnel->write(std::string_view("x"), {.timeout_ = -1ms});
                        } else {
                            (void)tunnel->finish({.timeout_ = 0ms});
                        }
                    } catch (const std::invalid_argument&) {
                        ++rejected;
                    }
                }
                try {
                    (void)co_await tunnel->read({.timeout_ = 50ms});
                } catch (...) {
                    read_interruptions += interrupted(std::current_exception(), std::errc::timed_out);
                }
                phase = 1;
                std::string received;
                while (received.size() < 3) {
                    const auto chunk = co_await tunnel->read();
                    if (!chunk) {
                        break;
                    }
                    received.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
                }
                co_await stop_pending_read(worker, [&](ruvia::operation_options operation) {
                    return tunnel->read(std::move(operation));
                });
                ruvia::stop_source stop;
                prestopped += co_await fails_with(tunnel->write(std::string_view("must-not-be-sent"), stopped_options(stop)), std::errc::operation_canceled);
                prestopped += co_await fails_with(tunnel->finish(stopped_options(stop)), std::errc::operation_canceled);
                phase = 2;
                while (const auto chunk = co_await tunnel->read()) {
                    received.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
                }
                co_await tunnel->write(std::string_view(received));
                co_await tunnel->finish();
                co_return;
            }
            // write-timeout.test / write-stop.test: the peer reads nothing.
            const bool timeout = request.target() == "write-timeout.test:443";
            const std::string payload(64 * 1024 * 1024, 'x');
            ruvia::stop_source stop;
            std::exception_ptr failure;
            ruvia::task_group writes(worker);
            const auto stalled_write = [&]() -> ruvia::task<void> {
                try {
                    co_await tunnel->write(std::string_view(payload), timeout ? ruvia::operation_options{.timeout_ = 200ms} : ruvia::operation_options{.stop_token_ = stop.token()});
                } catch (...) {
                    failure = std::current_exception();
                }
            };
            writes.spawn(stalled_write());
            if (!timeout) {
                (void)co_await ruvia::sleep_for(worker, 200ms);
                std::thread([&stop] {
                    stop.request_stop();
                }).join();
            }
            co_await writes.join();
            write_interruptions += interrupted(failure, timeout ? std::errc::timed_out : std::errc::operation_canceled);
            bool aborted = false;
            try {
                co_await tunnel->write(std::string_view("after"));
            } catch (const std::exception&) {
                aborted = true;
            }
            EXPECT_TRUE(aborted);
            phase = 3;
        };
        ruvia::http_server server(attachment.loop(), {.request_stream_ = handle});
        server.append_listener({.address_ = "127.0.0.1", .http_ = plain.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config tls{.address_ = "127.0.0.1", .https_ = secure.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        tls.http3_ = udp.endpoint().port();
#endif
        server.append_listener(std::move(tls));
        std::exception_ptr failure;
        std::size_t multiplexed_targets = 0;
        std::size_t target_count = 0;
        try {
            co_await server.start();
            std::vector<client_target> targets{{"http://127.0.0.1:" + std::to_string(plain.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1"}, {"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "TLS HTTP/1"}};
#if defined(RUVIA_ENABLE_HTTP2)
            targets.push_back({"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "HTTP/2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            targets.push_back({"https://127.0.0.1:" + std::to_string(udp.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
            target_count = targets.size();
            for (const auto& target : targets) {
                const bool multiplexed = target.version_ != ruvia::http_protocol_version::http11;
                multiplexed_targets += multiplexed;
                ruvia::http_client_config config{.base_url_ = target.base_url_, .versions_ = target.versions_};
                config.tls_.ca_file_ = identity.ca_file_;
                config.request_timeout_ = 10s;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr exchange_failure;
                const auto await_phase = [&](unsigned expected) -> ruvia::task<void> {
                    for (unsigned count = 0; phase != expected && count != 5000; ++count) {
                        (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                    }
                    EXPECT_EQ(phase, expected) << target.label_;
                };
                try {
                    {
                        phase = 0;
                        auto opened = unwrap_client(co_await client.executor().connect("read.test:443").open());
                        auto* tunnel = opened.tunnel();
                        EXPECT_TRUE(tunnel != nullptr) << target.label_;
                        if (tunnel != nullptr) {
                            co_await await_phase(1);
                            co_await tunnel->stream().write("abc");
                            co_await await_phase(2);
                            co_await tunnel->stream().write("def");
                            co_await tunnel->stream().finish();
                            std::string echoed;
                            while (auto chunk = co_await tunnel->stream().read_text()) {
                                echoed.append(*chunk);
                            }
                            EXPECT_EQ(echoed, "abcdef") << target.label_;
                        }
                    }
                    for (const std::string_view authority : {"write-timeout.test:443", "write-stop.test:443"}) {
                        phase = 0;
                        auto opened = unwrap_client(co_await client.executor().connect(authority).open());
                        EXPECT_TRUE(opened.tunnel() != nullptr) << target.label_;
                        co_await await_phase(3);
                        if (auto* tunnel = opened.tunnel()) {
                            tunnel->stream().abort();
                        }
                    }
                    {
                        phase = 0;
                        auto opened = unwrap_client(co_await client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open());
                        auto* tunnel = opened.tunnel();
                        EXPECT_TRUE(tunnel != nullptr) << target.label_;
                        if (tunnel != nullptr) {
                            auto channel = tunnel->stream().udp();
                            // The client adapter keeps the contract in the client's error family.
                            const auto client_failure = [](auto operation) -> ruvia::task<std::optional<std::error_code>> {
                                try {
                                    (void)co_await std::move(operation);
                                } catch (const ruvia::http_client_error& error) {
                                    co_return error.code();
                                }
                                co_return std::nullopt;
                            };
                            EXPECT_THROW((void)channel.read({.timeout_ = 0ms}), std::invalid_argument);
                            EXPECT_TRUE((co_await client_failure(channel.read({.timeout_ = 30ms}))) == std::make_error_code(std::errc::timed_out)) << target.label_;
                            ruvia::stop_source stop;
                            stop.request_stop();
                            EXPECT_TRUE((co_await client_failure(channel.write(std::string_view("lost"), {.stop_token_ = stop.token()}))) == std::make_error_code(std::errc::operation_canceled)) << target.label_;
                            co_await await_phase(6);
                            co_await channel.write(std::string_view("dgram"));
                            const auto echoed = co_await channel.read();
                            EXPECT_TRUE(echoed.has_value()) << target.label_;
                            if (echoed) {
                                EXPECT_EQ(echoed->text(), "dgram") << target.label_;
                            }
                            EXPECT_FALSE((co_await channel.read()).has_value()) << target.label_;
                            co_await channel.finish();
                        }
                    }
                    if (multiplexed) {
                        phase = 0;
                        auto opened = unwrap_client(co_await client.executor().connect("localhost").protocol("op-capsules").target("/op-capsules").open());
                        auto* tunnel = opened.tunnel();
                        EXPECT_TRUE(tunnel != nullptr) << target.label_;
                        if (tunnel != nullptr) {
                            // A capsule of type 17 with a 15-byte payload, sent in two
                            // writes so a read can time out holding its first half.
                            co_await tunnel->stream().write(
                                std::string_view("\x11\x0f"
                                                 "capsule"));
                            co_await await_phase(4);
                            co_await tunnel->stream().write(std::string_view("-payload"));
                            std::string echoed;
                            while (auto chunk = co_await tunnel->stream().read_text()) {
                                echoed.append(*chunk);
                            }
                            co_await tunnel->stream().finish();
                            EXPECT_EQ(echoed,
                                std::string_view("\x11\x0f"
                                                 "capsule-payload"))
                                << target.label_;
                        }
                    }
                } catch (...) {
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) std::rethrow_exception(exchange_failure);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
        // Per target: tunnel 3 + udp 1 rejections, plus capsules 1 when multiplexed.
        EXPECT_EQ(rejected, 4 * target_count + multiplexed_targets);
        // Tunnel timeout and stop, udp timeout; capsule timeout and stop.
        EXPECT_EQ(read_interruptions, 3 * target_count + 2 * multiplexed_targets);
        EXPECT_EQ(prestopped, 3 * target_count + multiplexed_targets);
        EXPECT_EQ(write_interruptions, 2 * target_count);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

// pipe_to(response_stream_writer&) is one client operation bounding both its
// upstream reads and its downstream writes. A forward stopped (from another
// thread) or timed out while its upstream stalls keeps the unread body, so a
// later forward completes it; a stalled downstream write that times out
// resets the downstream request and reports the client's timeout; an
// already-stopped token forwards nothing. The upstream stalls until its
// proxy has run the interrupted forwards, and the stop waits for the client
// to receive the forwarded prefix, so neither interruption races the upstream
// or a downstream write.
TEST(Ruvia, response_pipe_bounds_upstream_reads_and_downstream_writes) {
    asio::io_context io;
    ruvia::blocking_pool preparation({.thread_count_ = 1});
    auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &preparation});
    ruvia::test::tcp_port_reservation plain(io), secure(io);
    ruvia::test::udp_port_reservation udp(io);
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    const auto run = [&]() -> ruvia::task<void> {
        std::optional<ruvia::http_client> upstream;
        unsigned phase = 0;
        std::vector<std::optional<std::error_code>> outcomes;
        // The current /stalled upstream stalls until its proxy requests this.
        ruvia::stop_token upstream_release;
        // Stops the running /proxy/upstream-stalled forward; the client
        // requests it once the forwarded prefix arrived.
        ruvia::stop_source* forward_stop = nullptr;
        const auto failure_of = [](ruvia::task<tl::expected<void, ruvia::http_client_failure>> forward) -> ruvia::task<std::optional<std::error_code>> {
            const auto result = co_await std::move(forward);
            if (!result) {
                co_return result.error().code();
            }
            co_return std::nullopt;
        };
        const auto handle = [&](ruvia::request_stream& stream) -> ruvia::task<void> {
            const auto path = stream.request().path();
            auto& output = stream.stream();
            if (path == "/stalled") {
                const auto release = upstream_release;
                (void)co_await output.commit();
                co_await output.write(std::string_view("first-"));
                // Only a hang ends the stall by time.
                (void)co_await output.sleep(10s, release);
                co_await output.write(std::string_view("second"));
                co_await output.finish();
                co_return;
            }
            if (path == "/large") {
                (void)co_await output.commit();
                const std::string chunk(64 * 1024, 'x');
                for (unsigned index = 0; index != 1024; ++index) {
                    co_await output.write(std::string_view(chunk));
                }
                co_await output.finish();
                co_return;
            }
            const bool downstream = path == "/proxy/downstream-timeout";
            ruvia::stop_source release;
            upstream_release = release.token();
            auto source = unwrap_client(co_await upstream->executor().get(downstream ? "/large" : "/stalled").send());
            (void)co_await output.commit();
            EXPECT_THROW((void)source.body().pipe_to(output, {.timeout_ = 0ms}), std::invalid_argument);
            if (downstream) {
                // Only a stalled downstream write may meet the timeout, so it
                // far exceeds the work of filling what the client buffers.
                outcomes.push_back(co_await failure_of(source.body().pipe_to(output, {.timeout_ = 1s})));
                EXPECT_TRUE(output.aborted());
                phase = 1;
                co_return;
            }
            ruvia::stop_source stop;
            if (path == "/proxy/upstream-stalled") {
                // Forwards "first-", then waits on the stalled upstream until
                // the client stops it.
                forward_stop = &stop;
                outcomes.push_back(co_await failure_of(source.body().pipe_to(output, {.stop_token_ = stop.token()})));
                forward_stop = nullptr;
                // Nothing is left to forward, so only the stalled upstream
                // read can time out.
                outcomes.push_back(co_await failure_of(source.body().pipe_to(output, {.timeout_ = 100ms})));
            } else {
                stop.request_stop();
                outcomes.push_back(co_await failure_of(source.body().pipe_to(output, {.stop_token_ = stop.token()})));
            }
            release.request_stop();
            check_client(co_await source.body().pipe_to(output));
            co_await output.finish();
        };
        ruvia::http_server server(attachment.loop(), {.request_stream_ = handle});
        server.append_listener({.address_ = "127.0.0.1", .http_ = plain.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::listen_config tls{.address_ = "127.0.0.1", .https_ = secure.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}, .dispatch_ = ruvia::listener_dispatch::request_stream};
#if defined(RUVIA_ENABLE_HTTP3)
        tls.http3_ = udp.endpoint().port();
#endif
        server.append_listener(std::move(tls));
        std::exception_ptr failure;
        std::size_t target_count = 0;
        try {
            co_await server.start();
            const std::string upstream_url = "http://127.0.0.1:" + std::to_string(plain.endpoint().port());
            upstream.emplace(attachment.loop(), ruvia::http_client_config{.base_url_ = upstream_url, .versions_ = ruvia::http_client_versions{.http2_ = false}});
            std::vector<client_target> targets{{"http://127.0.0.1:" + std::to_string(plain.endpoint().port()), ruvia::http_client_versions{.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1"}};
#if defined(RUVIA_ENABLE_HTTP2)
            targets.push_back({"https://127.0.0.1:" + std::to_string(secure.endpoint().port()), ruvia::http_client_versions{.http1_ = false}, ruvia::http_protocol_version::http2, "HTTP/2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            targets.push_back({"https://127.0.0.1:" + std::to_string(udp.endpoint().port()), ruvia::http_client_versions{.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
            target_count = targets.size();
            for (const auto& target : targets) {
                ruvia::http_client_config config{.base_url_ = target.base_url_, .versions_ = target.versions_};
                config.tls_.ca_file_ = identity.ca_file_;
                config.request_timeout_ = 10s;
                ruvia::http_client client(attachment.loop(), config);
                std::exception_ptr exchange_failure;
                try {
                    {
                        auto response = unwrap_client(co_await client.executor().get("/proxy/upstream-stalled").send());
                        std::string body;
                        while (body.size() < std::string_view("first-").size()) {
                            const auto chunk = unwrap_client(co_await response.body().read_text());
                            if (!chunk) {
                                break;
                            }
                            body.append(*chunk);
                        }
                        EXPECT_EQ(body, "first-") << target.label_;
                        if (forward_stop != nullptr) {
                            std::thread([stop = forward_stop] {
                                stop->request_stop();
                            }).join();
                        }
                        for (;;) {
                            const auto chunk = unwrap_client(co_await response.body().read_text());
                            if (!chunk) {
                                break;
                            }
                            body.append(*chunk);
                        }
                        EXPECT_EQ(body, "first-second") << target.label_;
                    }
                    auto prestopped = unwrap_client(co_await client.executor().get("/proxy/prestopped").send());
                    const auto prestopped_body = unwrap_client(co_await prestopped.bytes());
                    EXPECT_EQ(prestopped_body.text(), "first-second") << target.label_;
                    phase = 0;
                    auto stalled = unwrap_client(co_await client.executor().get("/proxy/downstream-timeout").send());
                    for (unsigned count = 0; phase != 1 && count != 5000; ++count) {
                        (void)co_await ruvia::sleep_for(client.worker(), 1ms);
                    }
                    EXPECT_EQ(phase, 1U) << target.label_;
                    bool truncated = false;
                    try {
                        while (unwrap_client(co_await stalled.body().read())) {
                        }
                    } catch (const ruvia::http_client_error&) {
                        truncated = true;
                    }
                    EXPECT_TRUE(truncated) << target.label_;
                } catch (...) {
                    exchange_failure = std::current_exception();
                }
                co_await client.shutdown();
                if (exchange_failure) std::rethrow_exception(exchange_failure);
            }
        } catch (...) {
            failure = std::current_exception();
        }
        if (upstream) {
            co_await upstream->shutdown();
        }
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
        EXPECT_EQ(outcomes.size(), 4 * target_count);
        // Per target: stalled upstream stopped, then timed out; prestopped;
        // stalled downstream timed out.
        for (std::size_t index = 0; index + 3 < outcomes.size(); index += 4) {
            EXPECT_TRUE(outcomes[index] == std::make_error_code(std::errc::operation_canceled)) << index / 4;
            EXPECT_TRUE(outcomes[index + 1] == std::make_error_code(std::errc::timed_out)) << index / 4;
            EXPECT_TRUE(outcomes[index + 2] == std::make_error_code(std::errc::operation_canceled)) << index / 4;
            EXPECT_TRUE(outcomes[index + 3] == std::make_error_code(std::errc::timed_out)) << index / 4;
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, response_pipe_upstream_truncation_never_finishes_a_committed_destination) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client upstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        ruvia::http_client downstream(attachment.loop(), {.base_url_ = origin});
        ruvia::stop_token break_source;
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            const auto path = request.request().path();
            auto& writer = request.stream();
            if (path == "/source") {
                const auto stop = break_source;
                (void)co_await writer.commit();
                co_await writer.write("prefix");
                (void)co_await writer.sleep(3s, stop);
                request.reset_stream();
            } else if (path == "/ping") {
                co_await writer.finish();
            } else {
                ruvia::stop_source stop;
                if (path == "/preflight") {
                    break_source = stop.token();
                }
                auto response = unwrap_client(co_await upstream.executor().get("/source").send());
                if (path == "/preflight") {
                    stop.request_stop();
                    for (;;) {
                        const auto part = co_await response.body().read();
                        if (!part) {
                            break;
                        }
                        if (!*part) {
                            throw std::runtime_error("broken source ended cleanly");
                        }
                    }
                    const auto result = co_await response.pipe_to(request);
                    EXPECT_FALSE(result.has_value());
                    EXPECT_FALSE(writer.committed());
                    EXPECT_FALSE(writer.aborted());
                    (void)co_await writer.commit();
                    co_await writer.write("fallback");
                    co_await writer.finish();
                    co_return;
                }
                if (path == "/body") {
                    (void)co_await writer.commit();
                    const auto result = co_await response.body().pipe_to(writer);
                    EXPECT_FALSE(result);
                } else {
                    const auto result = co_await response.pipe_to(request);
                    EXPECT_FALSE(result);
                }
                // Return normally: the framework must not end the body for us.
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        std::exception_ptr failure;
        try {
            co_await server.start();
            std::vector<ruvia::http_client_versions> versions{{.http2_ = false}};
#ifdef RUVIA_ENABLE_HTTP2
            versions.push_back({.http1_ = false, .http2_ = true});
#endif
            for (const auto version : versions) {
                auto fallback = unwrap_client(co_await downstream.executor().get("/preflight").configure({.versions_ = version}).send());
                const auto answer = unwrap_client(co_await fallback.bytes());
                EXPECT_EQ(answer.text(), "fallback");
                for (const auto path : {"/body", "/full"}) {
                    ruvia::stop_source stop;
                    break_source = stop.token();
                    auto response = unwrap_client(co_await downstream.executor().get(path).configure({.versions_ = version}).send());
                    EXPECT_EQ(response.protocol_version(), version.http2_ ? ruvia::http_protocol_version::http2 : ruvia::http_protocol_version::http11);
                    if (version.http1_) {
                        EXPECT_EQ(response.framing(), ruvia::http_client_response_framing::chunked);
                    }
                    std::string prefix;
                    while (prefix.size() < 6) {
                        const auto part = unwrap_client(co_await response.body().read_text());
                        if (!part) break;
                        prefix.append(*part);
                    }
                    EXPECT_EQ(prefix, "prefix");
                    stop.request_stop();
                    const auto end = co_await response.body().read_text({.timeout_ = 2s});
                    EXPECT_FALSE(end.has_value());
                    if (!end) {
                        EXPECT_NE(end.error().code(), std::errc::timed_out);
                    }
                    auto ping = unwrap_client(co_await downstream.executor().get("/ping").configure({.versions_ = version}).send());
                    EXPECT_EQ(ping.connection_info().id_ == response.connection_info().id_, version.http2_);
                    EXPECT_TRUE(unwrap_client(co_await ping.bytes()).empty());
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await downstream.shutdown();
        co_await upstream.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) std::rethrow_exception(failure);
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, response_pipe_to_request_stream_forwards_status_headers_body_and_trailers) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client upstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
#ifdef RUVIA_ENABLE_HTTP2
        ruvia::http_client multiplexed(attachment.loop(), {.base_url_ = origin, .versions_ = {.http1_ = false, .http2_ = true}});
#endif
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            const auto path = request.request().path();
            if (path == "/source" || path == "/source-fixed" || path == "/source-fixed-trailers") {
                const bool fixed = path != "/source";
                const bool trailing_fixed = path == "/source-fixed-trailers";
                static const std::array headers{
                    ruvia::http_header_view{"x-end-to-end", "retained"},
                    ruvia::http_header_view{"connection", "x-private"},
                    ruvia::http_header_view{"x-private", "removed"},
                    ruvia::http_header_view{"content-length", "14"},
                };
                static const std::array multiplexed_headers{ruvia::http_header_view{"content-length", "14"}, ruvia::http_header_view{"trailer", "x-checksum"}};
                const auto fields = trailing_fixed ? std::span<const ruvia::http_header_view>(multiplexed_headers) : std::span(headers).first(fixed ? 4 : 3);
                if (!fixed) {
                    request.response_overrides().header("trailer", "x-checksum, x-private, x-complete");
                }
                const auto committed = co_await request.stream({.status_ = ruvia::http_status::created, .headers_ = fields}).commit();
                if (committed == ruvia::stream_commit_result::body) {
                    co_await request.stream().write("forwarded-body");
                    const std::array trailers{
                        ruvia::http_header_view{"x-checksum", "complete"},
                        ruvia::http_header_view{"x-private", "internal-trailer"},
                        ruvia::http_header_view{"x-complete", "yes"},
                    };
                    const auto trailer_count = fixed ? static_cast<std::size_t>(trailing_fixed) : trailers.size();
                    co_await request.stream().finish(std::span(trailers).first(trailer_count));
                }
            } else if (path == "/source-empty" || path == "/source-conditional") {
                request.response_overrides().header("cache-control", "no-transform");
                if (path == "/source-empty") {
                    (void)co_await request.stream({.status_ = ruvia::http_status::no_content}).commit();
                } else {
                    const std::array fields{ruvia::http_header_view{"etag", "\"fixed\""}, ruvia::http_header_view{"content-length", "14"}};
                    if (request.request().header("if-none-match") == "\"fixed\"") {
                        (void)co_await request.stream({.status_ = ruvia::http_status::not_modified, .headers_ = fields}).commit();
                    } else {
                        (void)co_await request.stream({.headers_ = fields}).commit();
                        co_await request.stream().write("forwarded-body");
                        co_await request.stream().finish();
                    }
                }
            } else {
#ifdef RUVIA_ENABLE_HTTP2
                if (path == "/proxy-multiplexed") {
                    auto response = unwrap_client(co_await multiplexed.executor().get("/source-fixed-trailers").send());
                    EXPECT_EQ(response.protocol_version(), ruvia::http_protocol_version::http2);
                    check_client(co_await response.pipe_to(request));
                    co_return;
                }
#endif
                std::string_view source_path = "/source";
                if (path == "/proxy-fixed") {
                    source_path = "/source-fixed";
                } else if (path == "/proxy-empty") {
                    source_path = "/source-empty";
                } else if (path == "/proxy-conditional") {
                    source_path = "/source-conditional";
                }
                auto source = request.request().known_method() == ruvia::http_known_method::head ? upstream.executor().head("/source-fixed") : upstream.executor().get(source_path);
                if (auto condition = request.request().header("if-none-match")) {
                    source.set_header("if-none-match", *condition);
                }
                auto response = unwrap_client(co_await std::move(source).send());
                if (path != "/proxy") {
                    EXPECT_TRUE(response.connection_info().reused_);
                }
                if (path == "/proxy") {
                    EXPECT_EQ(response.header("trailer"), "x-checksum, x-private, x-complete");
                }
                check_client(co_await response.pipe_to(request));
                EXPECT_FALSE(unwrap_client(co_await response.body().read()));
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::http_client downstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto response = unwrap_client(co_await downstream.executor().get("/proxy").send());
            EXPECT_EQ(response.status(), ruvia::http_status::created);
            EXPECT_EQ(response.header("x-end-to-end").value_or(""), "retained");
            EXPECT_FALSE(response.header("x-private").has_value());
            EXPECT_EQ(response.header("trailer"), "x-checksum, x-complete");
            const auto body = unwrap_client(co_await response.bytes());
            EXPECT_EQ(body.text(), "forwarded-body");
            EXPECT_EQ(response.trailers().size(), 2U);
            EXPECT_EQ(response.trailer("x-checksum"), "complete");
            EXPECT_EQ(response.trailer("x-complete"), "yes");
            EXPECT_FALSE(response.trailer("x-private"));
            auto fixed = unwrap_client(co_await downstream.executor().get("/proxy-fixed").send());
            EXPECT_EQ(fixed.status(), ruvia::http_status::created);
            EXPECT_EQ(fixed.content_length(), 14U);
            EXPECT_EQ(fixed.framing(), ruvia::http_client_response_framing::fixed_length);
            EXPECT_FALSE(fixed.header("transfer-encoding"));
            EXPECT_FALSE(fixed.header("x-private"));
            const auto fixed_body = unwrap_client(co_await fixed.bytes());
            EXPECT_EQ(fixed_body.text(), "forwarded-body");
            EXPECT_TRUE(fixed.trailers().empty());
            auto head = unwrap_client(co_await downstream.executor().head("/proxy-fixed").send());
            EXPECT_EQ(head.status(), ruvia::http_status::created);
            EXPECT_EQ(head.content_length(), 14U);
            EXPECT_FALSE(head.header("transfer-encoding"));
            EXPECT_TRUE(unwrap_client(co_await head.bytes()).empty());
            EXPECT_TRUE(head.trailers().empty());
            auto empty = unwrap_client(co_await downstream.executor().get("/proxy-empty").send());
            EXPECT_EQ(empty.status(), ruvia::http_status::no_content);
            EXPECT_EQ(empty.header("cache-control"), "no-transform");
            EXPECT_FALSE(empty.header("content-length"));
            EXPECT_FALSE(empty.header("transfer-encoding"));
            EXPECT_TRUE(unwrap_client(co_await empty.bytes()).empty());
            EXPECT_TRUE(empty.trailers().empty());
            auto conditional = unwrap_client(co_await downstream.executor().get("/proxy-conditional").set_header("if-none-match", "\"fixed\"").send());
            EXPECT_EQ(conditional.status(), ruvia::http_status::not_modified);
            EXPECT_EQ(conditional.header("cache-control"), "no-transform");
            EXPECT_EQ(conditional.header("etag"), "\"fixed\"");
            EXPECT_EQ(conditional.content_length(), 14U);
            EXPECT_FALSE(conditional.header("transfer-encoding"));
            EXPECT_TRUE(unwrap_client(co_await conditional.bytes()).empty());
            EXPECT_TRUE(conditional.trailers().empty());
#ifdef RUVIA_ENABLE_HTTP2
            auto trailing = unwrap_client(co_await downstream.executor().get("/proxy-multiplexed").send());
            EXPECT_FALSE(trailing.content_length());
            EXPECT_EQ(trailing.header("trailer"), "x-checksum");
            EXPECT_EQ(trailing.framing(), ruvia::http_client_response_framing::chunked);
            const auto trailing_body = unwrap_client(co_await trailing.bytes());
            EXPECT_EQ(trailing_body.text(), "forwarded-body");
            EXPECT_EQ(trailing.trailer("x-checksum"), "complete");
#endif
        } catch (...) {
            failure = std::current_exception();
        }
        co_await downstream.shutdown();
        co_await upstream.shutdown();
#ifdef RUVIA_ENABLE_HTTP2
        co_await multiplexed.shutdown();
#endif
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

TEST(Ruvia, response_pipe_to_request_stream_respects_no_transform) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    constexpr std::string_view gzip_body("\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x2b\xc8\x49\xcc\xcc\x53\x28\x4a\x2d\x28\x4a\x2d\x4e\xcd\x2b\x49\x2c\xc9\xcc\xcf\x03\x00\x67\x92\xf0\x38\x14\x00\x00\x00", 40);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_client upstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        ruvia::http_client downstream(attachment.loop(), {.base_url_ = origin, .decode_content_ = false, .versions_ = {.http2_ = false}});
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            const auto path = request.request().path();
            if (path == "/source") {
                auto response = request.response_body(gzip_body);
                response.header("cache-control", "public, no-transform");
                response.header("content-encoding", "gzip");
                request.respond(std::move(response));
                co_return;
            }
            auto source = upstream.executor().get("/source").set_header("accept-encoding", "gzip");
            if (path == "/proxy-raw") {
                source.configure({.decode_content_ = false});
            }
            auto response = unwrap_client(co_await std::move(source).send());
            if (path == "/proxy-after-taking-headers") {
                (void)std::move(response).take_headers();
            }
            try {
                check_client(co_await response.pipe_to(request));
            } catch (const std::logic_error& error) {
                EXPECT_NE(std::string_view(error.what()).find("decode_content_ = false"), std::string_view::npos);
                auto fallback = request.text("upstream data unavailable without transformation");
                fallback.status(ruvia::http_status::bad_gateway);
                request.respond(std::move(fallback));
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        std::exception_ptr failure;
        try {
            co_await server.start();
            for (const auto path : {"/proxy", "/proxy-after-taking-headers"}) {
                auto rejected = unwrap_client(co_await downstream.executor().get(path).set_header("accept-encoding", "gzip").send());
                EXPECT_EQ(rejected.status(), ruvia::http_status::bad_gateway);
                const auto body = unwrap_client(co_await rejected.bytes());
                EXPECT_EQ(body.text(), "upstream data unavailable without transformation");
            }
            auto raw = unwrap_client(co_await downstream.executor().get("/proxy-raw").set_header("accept-encoding", "gzip").send());
            EXPECT_EQ(raw.status(), ruvia::http_status::ok);
            EXPECT_EQ(raw.header("cache-control"), "public, no-transform");
            EXPECT_EQ(raw.header("content-encoding"), "gzip");
            const auto raw_body = unwrap_client(co_await raw.bytes());
            EXPECT_EQ(raw_body.text(), gzip_body);
            auto head = unwrap_client(co_await downstream.executor().head("/proxy").set_header("accept-encoding", "gzip").send());
            EXPECT_EQ(head.status(), ruvia::http_status::ok);
            EXPECT_EQ(head.header("cache-control"), "public, no-transform");
            EXPECT_TRUE(unwrap_client(co_await head.bytes()).empty());
            auto endpoint = unwrap_client(co_await upstream.executor().get("/source").set_header("accept-encoding", "gzip").send());
            EXPECT_FALSE(endpoint.header("content-encoding"));
            const auto decoded = unwrap_client(co_await endpoint.bytes());
            EXPECT_EQ(decoded.text(), "plain representation");
        } catch (...) {
            failure = std::current_exception();
        }
        co_await downstream.shutdown();
        co_await upstream.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

// policy() fields reach the CONNECT 2xx head committed by accept_tunnel().
TEST(Ruvia, request_stream_policy_reaches_accepted_tunnel_head) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
            request.response_overrides().header("x-tunnel-policy", "applied");
            auto* tunnel = co_await request.accept_tunnel(ruvia::http_status::ok);
            co_await echo_tunnel(*tunnel);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto opened = unwrap_client(co_await client.executor().connect("policy.test:443").open());
            auto* tunnel = opened.tunnel();
            EXPECT_TRUE(tunnel != nullptr);
            if (tunnel != nullptr) {
                EXPECT_EQ(tunnel->status().value(), 200);
                EXPECT_EQ(tunnel->header("x-tunnel-policy").value_or(""), "applied");
                co_await tunnel->stream().write(std::string_view("policy"));
                co_await tunnel->stream().finish();
                std::string echoed;
                while (auto chunk = co_await tunnel->stream().read_text()) {
                    echoed.append(*chunk);
                }
                EXPECT_EQ(echoed, "policy");
            }
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

// The response builders a request_stream callback shares with context: the
// answer is built from the request and handed to respond(), and policy()
// fields join whichever response is delivered.
TEST(Ruvia, request_stream_builders_answer_from_request_state) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [](ruvia::request_stream& request) -> ruvia::task<void> {
            request.response_overrides().header("x-policy", "applied");
            const auto tenant = request.request().header("x-tenant");
            if (!tenant) {
                request.respond(request.error_response({.status_ = ruvia::http_status::unprocessable_content, .code_ = "tenant_required", .message_ = "x-tenant is required"}));
                co_return;
            }
            request_stream_builder_reply reply;
            reply.set<"path">(request.request().path());
            reply.set<"tenant">(*tenant);
            request.respond(request.json(reply, {.status_ = ruvia::http_status::created}));
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto created = unwrap_client(co_await client.executor().get("/items/7").set_header("x-tenant", "acme").send());
            EXPECT_EQ(created.status(), ruvia::http_status::created);
            EXPECT_EQ(created.header("content-type").value_or(""), "application/json");
            EXPECT_EQ(created.header("x-policy").value_or(""), "applied");
            const auto created_body = unwrap_client(co_await created.bytes());
            EXPECT_EQ(created_body.text(), std::string_view(R"({"path":"/items/7","tenant":"acme"})"));

            auto refused = unwrap_client(co_await client.executor().get("/items/7").send());
            EXPECT_EQ(refused.status(), ruvia::http_status::unprocessable_content);
            EXPECT_EQ(refused.header("content-type").value_or(""), "application/problem+json");
            EXPECT_EQ(refused.header("x-policy").value_or(""), "applied");
            const auto refused_body = unwrap_client(co_await refused.bytes());
            EXPECT_NE(refused_body.text().find(R"("status":422)"), std::string_view::npos);
            EXPECT_NE(refused_body.text().find(R"("detail":"x-tenant is required","code":"tenant_required")"), std::string_view::npos);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

// stream_text() and stream_sse() stage the same default head for a
// request_stream callback as for a route, and the caller's status is kept.
TEST(Ruvia, request_stream_text_and_event_streams_stage_their_default_head) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto run = [&]() -> ruvia::task<void> {
        const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [](ruvia::request_stream& request) -> ruvia::task<void> {
            if (request.request().path() == "/events") {
                auto events = request.stream_sse();
                if (co_await events.commit() == ruvia::stream_commit_result::body) {
                    co_await request.stream().write(": keep-alive\n\n");
                    co_await events.write({.data_ = " caf\xc3\xa9\r\n\xf0\x9f\x98\x80\r", .event_ = "update", .id_ = "\xe2\x82\xac", .retry_ = std::chrono::milliseconds{25}});
                    auto resumed = request.stream_sse();
                    co_await resumed.write({.id_ = std::string_view{}, .retry_ = std::chrono::milliseconds{0}});
                    co_await resumed.write({.data_ = ""});
                    co_await resumed.finish();
                }
                co_return;
            }
            if (request.request().path() == "/events-params") {
                request.response_overrides().header("Content-Type", "Text/Event-Stream; charset=UTF-8");
                auto& raw = request.stream();
                if (co_await raw.commit() == ruvia::stream_commit_result::body) {
                    auto events = request.stream_sse();
                    co_await events.write({.data_ = "tick"});
                    co_await events.finish();
                }
                co_return;
            }
            if (request.request().path() == "/events-end") {
                auto events = request.stream_sse({.status_ = ruvia::http_status::no_content});
                EXPECT_EQ(co_await events.commit(), ruvia::stream_commit_result::completed);
                co_return;
            }
            auto& text = request.stream_text({.status_ = ruvia::http_status::accepted});
            if (co_await text.commit() == ruvia::stream_commit_result::body) {
                EXPECT_THROW((void)request.stream_sse(), std::logic_error);
                co_await text.write("streamed-text");
                co_await text.finish();
            }
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        ruvia::http_client client(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        try {
            co_await server.start();
            auto text = unwrap_client(co_await client.executor().get("/text").send());
            EXPECT_EQ(text.status(), ruvia::http_status::accepted);
            EXPECT_EQ(text.header("content-type").value_or(""), "text/plain; charset=UTF-8");
            EXPECT_EQ(text.header("x-content-type-options").value_or(""), "nosniff");
            const auto text_body = unwrap_client(co_await text.bytes());
            EXPECT_EQ(text_body.text(), "streamed-text");

            auto events = unwrap_client(co_await client.executor().get("/events").send());
            EXPECT_EQ(events.status(), ruvia::http_status::ok);
            EXPECT_EQ(events.header("content-type").value_or(""), "text/event-stream");
            EXPECT_EQ(events.header("cache-control").value_or(""), "no-cache");
            const auto events_body = unwrap_client(co_await events.bytes());
            EXPECT_EQ(events_body.text(),
                ": keep-alive\n\n"
                "event: update\nid: \xe2\x82\xac\nretry: 25\n"
                "data:  caf\xc3\xa9\ndata: \xf0\x9f\x98\x80\ndata: \n\n"
                "id:\nretry: 0\n\n"
                "data: \n\n");

            auto parameterized = unwrap_client(co_await client.executor().get("/events-params").send());
            EXPECT_EQ(parameterized.status(), ruvia::http_status::ok);
            EXPECT_EQ(parameterized.header("content-type").value_or(""), "Text/Event-Stream; charset=UTF-8");
            const auto parameterized_body = unwrap_client(co_await parameterized.bytes());
            EXPECT_EQ(parameterized_body.text(), "data: tick\n\n");

            auto end = unwrap_client(co_await client.executor().get("/events-end").send());
            EXPECT_EQ(end.status(), ruvia::http_status::no_content);
            const auto end_body = unwrap_client(co_await end.bytes());
            EXPECT_TRUE(end_body.empty());
        } catch (...) {
            failure = std::current_exception();
        }
        co_await client.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    std::move(root).take_value();
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, response_pipe_retains_blocked_body_when_upstream_pool_shuts_down) {
    asio::io_context io;
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::test::tcp_port_reservation port(io);
    const auto loop_for_worker = attachment.loop();
    const auto worker = loop_for_worker.worker();
    ruvia::worker_signal head_seen(worker), peer_done(worker);
    std::binary_semaphore ready(0), pool_stopped(0);
    std::exception_ptr peer_failure;
    std::string payload(65536, '\0');
    for (std::size_t index = 0; index < payload.size(); ++index) {
        payload[index] = static_cast<char>('A' + (index / 257) % 23);
    }
    const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
    ruvia::http_client upstream(attachment.loop(), {.base_url_ = origin, .versions_ = {.http2_ = false}});
    ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& request) -> ruvia::task<void> {
        if (request.request().path() == "/source") {
            const auto length = std::to_string(payload.size());
            const std::array fields{ruvia::http_header_view{"content-length", length}};
            (void)co_await request.stream({.headers_ = fields}).commit();
            co_await request.stream().write(payload);
            co_await request.stream().finish();
        } else {
            auto response = unwrap_client(co_await upstream.executor().get("/source").send());
            check_client(co_await response.pipe_to(request));
        }
    }});
    server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
    std::thread peer([&] {
        ready.acquire();
        try {
            asio::io_context peer_io;
            asio::ip::tcp::socket socket(peer_io);
            socket.connect(port.endpoint());
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            std::string wire = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            // Zero stream credit holds the forwarded input across pool retirement.
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\0", 6));
            constexpr std::string_view request_headers = "\x82\x86\x01\x09localhost\x04\x06/proxy";
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 5, 1, request_headers);
            asio::write(socket, asio::buffer(wire));
            for (;;) {
                const auto frame = ruvia::test::read_frame(socket, deadline);
                if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::settings) && (frame.header_.flags_ & 1U) == 0) {
                    wire.clear();
                    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 1, 0, {});
                    asio::write(socket, asio::buffer(wire));
                }
                if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers) && frame.header_.stream_id_ == 1) {
                    EXPECT_EQ(frame.header_.flags_ & 1U, 0U);
                    break;
                }
            }
            asio::post(io, [&] {
                head_seen.notify();
            });
            pool_stopped.acquire();
            wire.clear();
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::window_update, 0, 0, std::string_view("\0\1\0\1", 4));
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::window_update, 0, 1, std::string_view("\0\1\0\1", 4));
            asio::write(socket, asio::buffer(wire));
            std::string received;
            bool reset = false;
            for (;;) {
                const auto frame = ruvia::test::read_frame(socket, deadline);
                if (frame.header_.stream_id_ != 1) {
                    continue;
                }
                if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) {
                    auto content = std::string_view(frame.payload_);
                    if ((frame.header_.flags_ & 8U) != 0) {
                        if (content.empty() || static_cast<unsigned char>(content.front()) >= content.size()) {
                            throw std::runtime_error("invalid padded HTTP/2 DATA");
                        }
                        const auto padding = static_cast<unsigned char>(content.front());
                        content.remove_prefix(1);
                        content.remove_suffix(padding);
                    }
                    received.append(content);
                    if ((frame.header_.flags_ & 1U) != 0) {
                        break;
                    }
                } else if (frame.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream)) {
                    reset = true;
                    break;
                }
            }
            EXPECT_FALSE(received.empty());
            EXPECT_LE(received.size(), payload.size());
            EXPECT_EQ(received, payload.substr(0, received.size()));
            if (!reset) {
                EXPECT_EQ(received, payload);
            }
        } catch (...) {
            peer_failure = std::current_exception();
        }
        asio::post(io, [&] {
            head_seen.notify();
            peer_done.notify();
        });
    });
    const auto run = [&]() -> ruvia::task<void> {
        std::exception_ptr failure;
        bool ready_sent = false, stopped_sent = false;
        try {
            co_await server.start();
            ready.release();
            ready_sent = true;
            co_await head_seen.wait();
            co_await upstream.shutdown();
            pool_stopped.release();
            stopped_sent = true;
            co_await peer_done.wait();
        } catch (...) {
            failure = std::current_exception();
        }
        if (!ready_sent) {
            ready.release();
        }
        if (!stopped_sent) {
            pool_stopped.release();
        }
        co_await upstream.shutdown();
        co_await server.shutdown();
        attachment.request_stop();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    auto root = attachment.loop().submit(run()).take_value();
    attachment.run();
    peer.join();
    std::move(root).take_value();
    if (peer_failure) {
        std::rethrow_exception(peer_failure);
    }
}
#endif

}  // namespace request_stream_test
