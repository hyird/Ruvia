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
#include "support/http2_hpack_fixture.h"
#endif
#include "request_stream_fixture.h"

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
            ruvia::test::hpack_encoder::encode_header(block, ":method", "POST");
            ruvia::test::hpack_encoder::encode_header(block, ":scheme", "http");
            ruvia::test::hpack_encoder::encode_header(block, ":authority", "localhost");
            ruvia::test::hpack_encoder::encode_header(block, ":path", path);
            if (std::string_view(path) == "/state-zero") {
                ruvia::test::hpack_encoder::encode_header(block, "content-length", "0");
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

}  // namespace request_stream_test
