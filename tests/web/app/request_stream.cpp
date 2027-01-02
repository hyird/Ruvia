#include "ruvia/request_stream.h"

#include <algorithm>
#include <memory>
#include <semaphore>
#include <utility>
#include <variant>

#include <asio/read_until.hpp>

#include "request_stream_fixture.h"
#include "ruvia/connection_info.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/routes.h"
#include "ruvia/security_middleware.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include "http3_test_client.h"
#include "ruvia/http3_connection.h"
#endif
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "support/http2_hpack_fixture.h"
#endif

namespace request_stream_test {
using namespace std::chrono_literals;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

template <typename T>
concept can_borrow_trailers = requires(T&& x) { std::forward<T>(x).body().trailers(); } || requires(T&& x) { std::forward<T>(x).body().trailer("x-upload-checksum"); };
static_assert(can_borrow_trailers<ruvia::context&> && can_borrow_trailers<ruvia::request_stream&> && !can_borrow_trailers<ruvia::context> && !can_borrow_trailers<ruvia::request_stream>);

template <typename T>
concept exposes_route_response = requires(T& x) { x.response().edit(); } || requires(T& x) { x.response().current(); } || requires(T& x) { x.response().invoke_not_found(); };
static_assert(!exposes_route_response<ruvia::request_stream>);

constexpr unsigned proxy_chunk_count = 512;
constexpr std::string_view refused_authority = "deny.test:443";
constexpr std::string_view failure_message = "request stream failed before commit";
constexpr std::string_view silent_message = "request stream callback completed without a response";
constexpr std::string_view abort_message = "request stream failed after commit";
constexpr std::string_view reset_failure = "streamed refusal cancelled by peer";

std::atomic<int> middleware_runs{0}, error_handler_runs{0};
std::atomic<bool> refusal_read{false}, refusal_returned{false};
std::atomic<unsigned> proxy_chunks_written{0}, reset_chunks_written{0}, reset_finished{0}, abort_src_aborted{0};
std::binary_semaphore started_sem{0}, blocking_entered{0}, blocking_release{0}, blocking_cancelled{0};
std::mutex failures_mutex;
std::vector<std::string> recorded_failures;

struct runtime_state final {
    unsigned requests_{};
};

ruvia::task<ruvia::http_response> answer_error(ruvia::context&, ruvia::http_error_view) {
    ++error_handler_runs;
    auto r = ruvia::response::text("handled");
    r.status(ruvia::http_status::service_unavailable);
    co_return r;
}

class marking_middleware final {
public:
    ruvia::task<void> invoke(ruvia::context& c, ruvia::next& next) {
        ++middleware_runs;
        c.response().overrides().header("x-middleware", "ran");
        co_await next();
    }
};

class ping_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.get("/ping", &ping_controller::ping);
        r.get("/refusal-source", &ping_controller::refusal_source);
        r.get("/abort-refusal-source", &ping_controller::abort_refusal_source);
        r.post("/relay-route", &ping_controller::relay_route);
        r.post("/relay-target", &ping_controller::relay_target);
        r.post("/relay-stalled", &ping_controller::relay_stalled);
    }

private:
    ruvia::task<ruvia::http_response> ping(ruvia::buffered_context&) {
        std::string body;
        body.reserve(2048);
        for (int i = 0; i < 512; ++i) {
            body.append("pong");
        }
        co_return ruvia::response::text(body);
    }
    ruvia::task<void> refusal_source(ruvia::stream_context& c) {
        auto writer = co_await c.response().stream({.status_ = ruvia::http_status::forbidden}).commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("denied");
        EXPECT_TRUE(co_await await_condition(c.worker(), [] {
            return refusal_read.load();
        }, c.stop_token()));
        const std::string chunk(64 * 1024, 'r');
        for (unsigned i = 0; i != proxy_chunk_count; ++i) {
            co_await writer->write(std::string_view(chunk));
            ++proxy_chunks_written;
        }
        co_await std::move(*writer).finish();
    }
    ruvia::task<void> abort_refusal_source(ruvia::stream_context& c) {
        auto writer = co_await c.response().stream({.status_ = ruvia::http_status::forbidden}).commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("denied");
        EXPECT_TRUE(co_await await_condition(c.worker(), [] {
            return refusal_read.load();
        }, c.stop_token()));
        ++abort_src_aborted;
        c.transport().abort();
    }
    ruvia::task<void> relay_route(ruvia::stream_context& c) {
        check_client(co_await ruvia::http(c).post("/relay-target").proxy_to(c, {.max_chunk_bytes_ = 1024}, {.timeout_ = 5s}));
    }
    ruvia::task<ruvia::http_response> relay_target(ruvia::buffered_context& c) {
        co_return ruvia::response::body(co_await read_all_text(c.body().stream()));
    }
    ruvia::task<ruvia::http_response> relay_stalled(ruvia::buffered_context& c) {
        (void)co_await ruvia::sleep_for(c.worker(), 2s, c.stop_token());
        co_return ruvia::response::body();
    }
};

void record_failure(const ruvia::connection_failure_record& rec) noexcept {
    std::string msg;
    try {
        std::rethrow_exception(rec.exception());
    } catch (const std::exception& e) {
        msg = e.what();
    } catch (...) {
    }
    std::lock_guard lock(failures_mutex);
    recorded_failures.push_back(std::move(msg));
}

std::size_t failures_with(std::string_view msg) {
    std::lock_guard lock(failures_mutex);
    return static_cast<std::size_t>(std::count(recorded_failures.begin(), recorded_failures.end(), msg));
}

ruvia::task<void> serve(ruvia::request_stream& stream) {
    const auto& req = stream.request();
    const auto path = req.path();
    const auto init_body = stream.body().state();

    if (path == "/relay" || path == "/relay-timeout") {
        const bool stalled = path == "/relay-timeout";
        auto ex = unwrap_client(co_await ruvia::http(stream).post(stalled ? "/relay-stalled" : "/relay-route").upload({.expectation_ = stalled ? ruvia::http_client_request_expectation::continue_ : ruvia::http_client_request_expectation::none, .max_chunk_bytes_ = 1024, .continue_timeout_ = 1s}));
        try {
            co_await stream.body().stream().pipe_to(ex.body(), {.timeout_ = stalled ? 100ms : 5s});
        } catch (const std::system_error& e) {
            if (!stalled || e.code() != std::errc::timed_out) {
                throw;
            }
            stream.response().set(ruvia::response::text("relay timed out"));
            co_return;
        }
        check_client(co_await ex.body().finish());
        auto resp = unwrap_client(co_await ex.response());
        check_client(co_await resp.pipe_to(stream));
        co_return;
    }
    if (path == "/interim-forward") {
        ruvia::response_headers fields;
        fields.forward("set-cookie", "id=old; Max-Age=0");
        fields.append("set-cookie", "id=local; Path=/");
        fields.forward("set-cookie", "id=remote; Expires=Sunday, 06-Nov-94 08:49:37 GMT");
        fields.append("expires", "@");
        const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints, fields);
        const auto rejected = co_await stream.transport().try_inform(hints);
        EXPECT_TRUE(!rejected && rejected.error() == ruvia::http_response_head_error::invalid_message);
        fields.erase("expires");
        fields.forward("expires", "@");
        auto retry = stream.transport().try_inform(hints);
        fields.clear();
        EXPECT_TRUE(co_await std::move(retry));
        stream.response().set(ruvia::response::text("final"));
        co_return;
    }
    if (path.starts_with("/state-")) {
        if (req.protocol_version() == ruvia::http_protocol_version::http11) {
            EXPECT_TRUE(!init_body.initial_end_stream_.has_value() && init_body.framing_ == (path == "/state-zero" ? ruvia::request_body_framing::known_length : (path == "/state-chunked" ? ruvia::request_body_framing::chunked : ruvia::request_body_framing::none)));
        } else {
            EXPECT_TRUE(init_body.initial_end_stream_ == (path == "/state-none") && init_body.framing_ == (path == "/state-none" ? ruvia::request_body_framing::none : ruvia::request_body_framing::multiplexed));
        }
        EXPECT_EQ(init_body.content_length_, path == "/state-zero" ? std::optional<std::uint64_t>(0) : std::nullopt);
    }
    EXPECT_TRUE(stream.transport().connection().local().address() != ruvia::ip_address{} && stream.transport().connection().local().port() != 0);
    if (path == "/runtime-cancel") {
        (void)co_await read_all_text(stream.body().stream());
        (void)co_await stream.response().stream().commit();
        if ((co_await stream.run_blocking([] {
            blocking_entered.release();
            blocking_release.acquire();
        }, {.stop_token_ = stream.stop_token()}))
                .status() == ruvia::blocking_status::cancelled) {
            blocking_cancelled.release();
        }
        co_return;
    }
    if (path == "/runtime") {
        EXPECT_TRUE(stream.worker().is_current() && co_await ruvia::sleep_for(stream.worker(), 1ms, stream.stop_token()) == ruvia::sleep_status::elapsed);
        EXPECT_EQ((co_await stream.run_blocking([] {
            return 42;
        })).take_value(),
            42);
        EXPECT_EQ((co_await stream.run_blocking_joined([] {
            return 84;
        })).take_value(),
            84);
        EXPECT_THROW((void)stream.run_blocking([] {
            return 1;
        }, {.timeout_ = 0ms}),
            std::invalid_argument);
        const auto cnt = std::to_string(++stream.worker_state<runtime_state>().requests_), wid = std::to_string(stream.worker().id());
        const std::array hdrs{ruvia::http_header_view{"x-runtime-count", cnt}, ruvia::http_header_view{"x-worker", wid}};
        auto up = unwrap_client(co_await ruvia::http(stream).get("/ping").send());
        EXPECT_EQ(unwrap_client(co_await up.bytes()).size(), 2048U);
        auto writer = co_await stream.response().stream({.headers_ = hdrs}).commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("runtime-ready");
        co_await std::move(*writer).finish();
        co_return;
    }
    if (stream.tunnel_requested()) {
        if (path == "/.well-known/masque/udp/denied.test/53/") {
            const std::array headers{ruvia::http_header_view{"x-denied", "yes"}};
            stream.response().set(ruvia::response::text("refused", {.status_ = ruvia::http_status::forbidden, .headers_ = headers}));
            co_return;
        }
        if (req.target() == "reset-deny.test:443") {
            auto writer = co_await stream.response().stream({.status_ = ruvia::http_status::forbidden}).commit();
            if (!writer) {
                co_return;
            }
            const std::string chunk(64 * 1024, 'c');
            try {
                while (!stream.stop_token().stop_requested()) {
                    co_await writer->write(std::string_view(chunk));
                    ++reset_chunks_written;
                }
            } catch (...) {
                EXPECT_TRUE(stream.stop_token().stop_requested());
            }
            ++reset_finished;
            throw std::runtime_error(std::string(reset_failure));
        }
        if (req.target() == "abort-deny.test:443") {
            auto up = unwrap_client(co_await ruvia::http(stream).get("/abort-refusal-source").set_header("accept-encoding", "identity").send());
            if (auto writer = co_await stream.response().stream({.status_ = up.status()}).commit()) {
                const auto result = co_await up.body().pipe_to(*writer);
                EXPECT_FALSE(result.has_value());
                if (!result && !is_truncation(result.error())) {
                    check_client(result);
                }
            }
            refusal_returned = true;
            co_return;
        }
        if (req.target() == refused_authority || path == "/deny-stream" || req.target() == "pipe-deny.test:443") {
            stream.response().overrides().header("x-denied", "yes");
            EXPECT_THROW((void)stream.body().stream(), std::logic_error);
            if (req.target() == "pipe-deny.test:443") {
                auto up = unwrap_client(co_await ruvia::http(stream).get("/refusal-source").set_header("accept-encoding", "identity").send());
                EXPECT_EQ(up.status(), ruvia::http_status::forbidden);
                check_client(co_await up.pipe_to(stream));
                refusal_returned = true;
                co_return;
            }
            auto writer = co_await stream.response().stream({.status_ = ruvia::http_status::forbidden}).commit();
            if (!writer) {
                co_return;
            }
            EXPECT_TRUE(co_await throws_as<std::logic_error>([&] {
                return stream.accept_tunnel();
            }));
            co_await writer->write("denied");
            EXPECT_TRUE(co_await await_condition(stream.worker(), [] {
                return refusal_read.load();
            }, stream.stop_token()));
            const std::array fields{ruvia::http_header_view{"x-denial-finished", "yes"}};
            co_await std::move(*writer).finish(req.protocol_version() == ruvia::http_protocol_version::http11 ? std::span<const ruvia::http_header_view>{} : std::span(fields));
            refusal_returned = true;
            co_return;
        }
        const bool capsules = path == "/capsules", udp = req.protocol() == "connect-udp" || path.starts_with("/.well-known/masque/udp/");
        const auto ok_st = req.known_method() == ruvia::http_known_method::connect ? ruvia::http_status::ok : ruvia::http_status::switching_protocols;
        if (capsules || udp) {
            auto accepted = co_await stream.accept_tunnel(ok_st, {.datagrams_ = capsules});
            auto& tun = accepted.tunnel();
            if (capsules) {
                auto ch = tun.capsules();
                while (auto cap = unwrap_client(co_await ch.read())) {
                    check_client(co_await ch.write(cap->type(), cap->text()));
                }
                check_client(co_await ch.finish());
            } else {
                auto ch = tun.udp();
                while (auto dg = unwrap_client(co_await ch.read())) {
                    check_client(co_await ch.write(dg->bytes()));
                }
                check_client(co_await ch.finish());
            }
            co_return;
        }
        if (req.known_method() == ruvia::http_known_method::connect && req.protocol().empty()) {
            EXPECT_THROW(stream.response().set(ruvia::response::body({.status_ = ruvia::http_status::ok})), std::logic_error);
            EXPECT_TRUE(co_await throws_as<std::invalid_argument>([&] {
                return stream.accept_tunnel(ruvia::http_status::ok, {.datagrams_ = true});
            }));
        }
        auto accepted = co_await stream.accept_tunnel(ok_st);
        co_await echo_tunnel(accepted.tunnel());
        co_return;
    }
    if (path == "/build-error") {
        const std::array headers{
            ruvia::http_header_view{"allow", "RETRY-ITEM"},
            ruvia::http_header_view{"x-explanation", "this operation requires a different method"},
        };
        auto response = ruvia::response::json_raw(R"({"code":"wrong_method","detail":"this operation requires a different method"})", {.status_ = ruvia::http_status::method_not_allowed, .headers_ = headers});
        auto late_send = stream.response().send(ruvia::response::text("too late"));
        auto late_commit = stream.response().stream().commit();
        auto late_finish = stream.response().stream().finish();
        stream.response().set(std::move(response));
        EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(late_send)));
        EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(late_commit)));
        EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(late_finish)));
        co_return;
    }
    if (path == "/select-error") {
        EXPECT_THROW(stream.response().set(ruvia::response::body({.status_ = ruvia::http_status::switching_protocols})), std::logic_error);
        const std::array headers{ruvia::http_header_view{"accept-encoding", "gzip"}};
        (void)co_await stream.response().send(ruvia::response::json_raw(R"({"code":"wrong_coding"})", {.status_ = ruvia::http_status::unsupported_media_type, .headers_ = headers}));
        EXPECT_THROW(stream.response().set(ruvia::response::text("replacement")), std::logic_error);
        EXPECT_THROW((void)stream.response().stream(), std::logic_error);
        co_return;
    }
    if (path == "/file-error") {
        (void)co_await stream.response().send_file({.path_ = ""});
        co_return;
    }
    if (path == "/fail") {
        throw std::runtime_error(std::string(failure_message));
    }
    if (path == "/conflict") {
        throw ruvia::http_protocol_error(ruvia::http_status::conflict, ruvia::static_text{"conflict"}, "conflict");
    }
    if (path == "/silent") {
        co_return;
    }
    if (path == "/abort" || path == "/pushed") {
        auto writer = co_await stream.response().stream().commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write(path == "/abort" ? "partial" : "pushed-body");
        if (path == "/abort") {
            throw std::runtime_error(std::string(abort_message));
        }
        co_await std::move(*writer).finish();
        co_return;
    }

    std::vector<ruvia::http_header_view> hdrs;
    std::string adv_origin, tr_count;
    if (path == "/push") {
        hdrs.emplace_back("x-push", stream.transport().push({.scheme_ = req.scheme(), .authority_ = req.authority(), .target_ = "/pushed"}) ? "yes" : "no");
    }
    if (path == "/advertise") {
        adv_origin = "https://" + std::string(req.authority());
        const std::array<std::string_view, 1> origins{adv_origin};
        (void)stream.transport().advertise_origins(origins);
        if (req.protocol_version() == ruvia::http_protocol_version::http2) {
            (void)stream.transport().advertise_alternative_service("h2=\":8443\"; ma=60");
        }
        hdrs.emplace_back("x-advertised-origin", adv_origin);
    }
    if (path == "/upload-trailer") {
        EXPECT_TRUE(stream.body().trailers().empty());
        const std::array hints{ruvia::http_header_view{"link", "</style.css>; rel=preload"}};
        co_await stream.transport().inform(ruvia::http_interim_response_head(ruvia::http_status::early_hints, hints));
    }
    const bool not_tunnel = co_await throws_as<std::logic_error>([&] {
        return stream.accept_tunnel();
    });
    std::string body;
    while (auto ch = co_await stream.body().stream().read()) {
        if (path == "/upload-trailer") {
            EXPECT_TRUE(stream.body().trailers().empty());
        }
        body.append(reinterpret_cast<const char*>(ch->data()), ch->size());
    }
    EXPECT_TRUE(stream.body().state().framing_ == init_body.framing_ && stream.body().state().content_length_ == init_body.content_length_ && stream.body().state().initial_end_stream_ == init_body.initial_end_stream_);
    if (path == "/upload-trailer") {
        tr_count = std::to_string(stream.body().trailers().size());
        hdrs.emplace_back("x-upload-checksum", stream.body().trailer("x-upload-checksum").value_or("missing"));
        hdrs.emplace_back("x-upload-trailers", tr_count);
    }
    const auto cid = std::to_string(stream.transport().connection().connection_id());
    hdrs.emplace_back("x-early-data", stream.transport().early_data() ? "yes" : "no");
    hdrs.emplace_back("x-connection-id", cid);
    hdrs.emplace_back("x-not-a-tunnel", not_tunnel ? "yes" : "no");
    hdrs.emplace_back("content-type", "text/plain");
    auto writer = co_await stream.response().stream({.headers_ = hdrs}).commit();
    if (!writer) {
        co_return;
    }
    for (std::size_t off = 0; off < body.size(); off += 64 * 1024) {
        co_await writer->write(bytes_of(std::string_view(body).substr(off, 64 * 1024)));
    }
    const auto len = std::to_string(body.size());
    const std::array trailers{ruvia::http_header_view{"x-body-bytes", len}};
    co_await std::move(*writer).finish(trailers);
}

// The final head and EOF may arrive while the 103 callback is still using
// its fields. Neither cancellation nor a total timeout may publish that head.
ruvia::task<void> exercise_interim_interruption(ruvia::http_executor client, ruvia::worker_ref worker, bool cancel) {
    struct delivery final {
        ruvia::stop_source cancel_;
        ruvia::stop_source release_;
        ruvia::stop_source finished_;
        bool entered_{};
    };
    auto callback = std::make_shared<delivery>();
    auto request = client.with_options({.timeout_ = cancel ? 3s : 250ms, .stop_token_ = callback->cancel_.token()}).get("/upload-trailer");
    request.configure({.informational_ = [callback, worker, cancel](ruvia::http_status_code status, const ruvia::http_header_block& fields, ruvia::stop_token stop) -> ruvia::task<void> {
        callback->entered_ = true;
        if (cancel) {
            callback->cancel_.request_stop();
        }
        EXPECT_EQ(co_await ruvia::sleep_for(worker, 3s, stop), ruvia::sleep_status::cancelled);
        EXPECT_EQ(co_await ruvia::sleep_for(worker, 3s, callback->release_.token()), ruvia::sleep_status::cancelled);
        EXPECT_EQ(status, ruvia::http_status::early_hints);
        EXPECT_EQ(ruvia::find_unique_http_header(fields, "link").value_, "</style.css>; rel=preload");
        callback->finished_.request_stop();
    }});
    auto result = co_await std::move(request).send();
    EXPECT_TRUE(callback->entered_);
    EXPECT_FALSE(callback->finished_.stop_requested());
    EXPECT_FALSE(result);
    if (!result) {
        EXPECT_EQ(result.error().code(), cancel ? std::errc::operation_canceled : std::errc::timed_out);
        auto next = unwrap_client(co_await client.get("/echo").send());
        const auto* original = result.error().connection_info();
        EXPECT_TRUE(original && next.connection_info().id_ == original->id_ && next.connection_info().reused_);
        EXPECT_TRUE((co_await read_response_text(next)).empty());
    }
    callback->release_.request_stop();
    EXPECT_EQ(co_await ruvia::sleep_for(worker, 3s, callback->finished_.token()), ruvia::sleep_status::cancelled);
}

ruvia::task<void> exercise_target(ruvia::http_executor client, ruvia::http_protocol_version ver, std::string label, ruvia::worker_ref worker) {
    std::string payload(1536 * 1024, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>('a' + i % 26);
    }
    const std::string_view relayed(payload.data(), 32 * 1024);
    {
        auto resp = unwrap_client(co_await client.get("/interim-forward").send());
        const auto interim = resp.informational_responses();
        EXPECT_TRUE(interim.size() == 1 && interim.front().status() == ruvia::http_status::early_hints) << label;
        if (!interim.empty()) {
            const auto& fields = interim.front().headers();
            EXPECT_TRUE(fields.size() == 4 && fields[0].value() == "id=old; Max-Age=0" && fields[1].value() == "id=local; Path=/" && fields[2].value() == "id=remote; Expires=Sunday, 06-Nov-94 08:49:37 GMT" && fields.find("expires") == "@") << label;
        }
        EXPECT_EQ(co_await read_response_text(resp), "final") << label;
    }
    {
        auto early = unwrap_client(co_await client.get("/echo").set_header("Early-Data", "1").send());
        EXPECT_TRUE(early.status() == ruvia::http_status::ok && early.header("x-early-data") == "yes") << label;
        EXPECT_EQ(co_await read_response_text(early), "");
        auto unsafe = unwrap_client(co_await client.post("/echo").set_header("Early-Data", "1").send());
        EXPECT_TRUE(unsafe.status() == ruvia::http_status::too_early && !unsafe.header("x-connection-id")) << label;
        (void)co_await read_response_text(unsafe);
    }
    {
        auto r1 = unwrap_client(co_await client.post("/relay").body(relayed).send());
        auto r2 = unwrap_client(co_await client.post("/relay-timeout").body(relayed).send());
        EXPECT_TRUE(co_await read_response_text(r1) == relayed && co_await read_response_text(r2) == "relay timed out") << label;
    }
    {
        auto resp = unwrap_client(co_await client.post("/echo").set_header("origin", "https://site.test").set_header("accept-encoding", "identity").body(payload).send());
        EXPECT_TRUE(resp.status().value() == 200 && resp.protocol_version() == ver && !resp.header("x-middleware") && !resp.header("access-control-allow-origin") && !resp.header("content-encoding") && resp.header("x-not-a-tunnel") == "yes" && resp.header("x-connection-id") && resp.header("x-connection-id") != "0" && resp.header("x-early-data") == "no") << label;
        std::string echoed;
        while (auto c = unwrap_client(co_await resp.body().read_text())) {
            echoed.append(*c);
        }
        EXPECT_TRUE(echoed == payload && resp.trailer("x-body-bytes") == std::to_string(payload.size())) << label;
    }
    {
        auto ex = unwrap_client(co_await client.post("/upload-trailer").set_header("trailer", "x-upload-checksum, x-upload-extra").upload({}));
        check_client(co_await ex.body().write("uploaded:"));
        check_client(co_await ex.body().write("content"));
        std::array<ruvia::http_header_view, 12> fields;
        fields.fill({"x-upload-extra", "retained"});
        fields.front() = {"x-upload-checksum", "verified"};
        check_client(co_await ex.body().finish(fields));
        auto resp = unwrap_client(co_await ex.response());
        const auto interim = resp.informational_responses();
        EXPECT_TRUE(resp.status() == ruvia::http_status::ok && interim.size() == 1U && interim.front().status() == ruvia::http_status::early_hints && interim.front().headers().front().value() == "</style.css>; rel=preload" && resp.header("x-upload-checksum") == "verified" && resp.header("x-upload-trailers") == std::to_string(fields.size()) && co_await read_response_text(resp) == "uploaded:content") << label;
    }
    {
        unsigned prev = 0;
        std::string prev_w;
        for (int rep = 0; rep != 2; ++rep) {
            auto r = unwrap_client(co_await client.get("/runtime").send());
            const auto cnt = static_cast<unsigned>(std::stoul(std::string(r.header("x-runtime-count").value_or("0"))));
            const std::string cur_w(r.header("x-worker").value_or(""));
            EXPECT_TRUE((rep == 0 || (cnt == prev + 1 && cur_w == prev_w)) && co_await read_response_text(r) == "runtime-ready") << label;
            prev = cnt;
            prev_w = cur_w;
        }
    }
#if defined(RUVIA_ENABLE_HTTP2)
    if (ver == ruvia::http_protocol_version::http2) {
        auto r = unwrap_client(co_await client.get("/push").send());
        EXPECT_EQ(r.header("x-push").value_or(""), "yes") << label;
        (void)unwrap_client(co_await r.bytes());
        std::optional<ruvia::http_client_push> pushed;
        EXPECT_TRUE(co_await await_condition(worker, [&] {
            return (pushed = client.next_push()).has_value();
        })) << label;
        if (pushed) {
            auto pr = unwrap_client(co_await pushed->response());
            EXPECT_TRUE(pushed->request().target_ == "/pushed" && co_await read_response_text(pr) == "pushed-body") << label;
        }
    }
#endif
    if (ver != ruvia::http_protocol_version::http11 && client.scheme() == ruvia::http_scheme::https) {
        for (const bool cancel : {false, true}) {
            co_await exercise_interim_interruption(client, worker, cancel);
        }
        auto r = unwrap_client(co_await client.get("/advertise").send());
        const std::string orig(r.header("x-advertised-origin").value_or(""));
        (void)unwrap_client(co_await r.bytes());
        bool orig_ok = false, alt_ok = ver != ruvia::http_protocol_version::http2;
        EXPECT_TRUE(co_await await_condition(worker, [&] {
            while (auto adv = client.next_advertisement()) {
                if (const auto* o = adv->origins()) {
                    orig_ok = o->origins_.size() == 1U && o->origins_.front() == orig;
                }
                if (const auto* a = adv->alternative_service()) {
                    alt_ok = a->field_value_ == "h2=\":8443\"; ma=60";
                }
            }
            return orig_ok && alt_ok;
        })) << label;
    }
    {
        auto denied = unwrap_client(co_await client.connect_udp("/.well-known/masque/udp/denied.test/53/").open());
        auto* response = denied.response();
        EXPECT_NE(response, nullptr) << label;
        if (response) {
            EXPECT_EQ(response->status(), ruvia::http_status::forbidden) << label;
            EXPECT_EQ(response->header("x-denied"), "yes") << label;
            if (ver == ruvia::http_protocol_version::http11) {
                EXPECT_EQ(co_await read_response_text(*response), "refused") << label;
            } else {
                EXPECT_FALSE(co_await response->bytes()) << label;
            }
        }
    }
    if (auto op = unwrap_client(co_await client.connect_udp("/.well-known/masque/udp/echo.test/53/").open()); auto* t = op.tunnel()) {
        auto ch = t->stream().udp();
        for (const auto msg : {std::string_view{}, std::string_view("reliable-udp")}) {
            check_client(co_await ch.write(msg));
            auto pkt = unwrap_client(co_await ch.read());
            EXPECT_TRUE(pkt && pkt->text() == msg) << label;
        }
        check_client(co_await ch.finish());
        EXPECT_FALSE(unwrap_client(co_await ch.read()).has_value()) << label;
    } else {
        ADD_FAILURE() << label;
    }
    if (ver != ruvia::http_protocol_version::http11) {
        if (auto op = unwrap_client(co_await client.connect("localhost").protocol("echo-capsules").target("/capsules").open()); auto* t = op.tunnel()) {
            auto ch = t->stream().capsules();
            check_client(co_await ch.write(17, "capsule-payload"));
            auto cap = unwrap_client(co_await ch.read());
            EXPECT_TRUE(cap && cap->type() == 17 && cap->text() == "capsule-payload") << label;
            check_client(co_await ch.finish());
            EXPECT_FALSE(unwrap_client(co_await ch.read()).has_value()) << label;
        } else {
            ADD_FAILURE() << label;
        }
    }
    {
        auto r = unwrap_client(co_await client.get("/build-error").send());
        EXPECT_EQ(r.status(), ruvia::http_status::method_not_allowed) << label;
        EXPECT_EQ(r.header("allow"), "RETRY-ITEM") << label;
        EXPECT_EQ(r.header("x-explanation"), "this operation requires a different method") << label;
        const auto body = co_await read_response_text(r);
        EXPECT_NE(body.find(R"("code":"wrong_method")"), std::string::npos) << label;
        EXPECT_NE(body.find(R"("detail":"this operation requires a different method")"), std::string::npos) << label;
    }
    {
        auto r = unwrap_client(co_await client.get("/select-error").send());
        EXPECT_EQ(r.status(), ruvia::http_status::unsupported_media_type) << label;
        EXPECT_EQ(r.header("accept-encoding"), "gzip") << label;
        EXPECT_NE((co_await read_response_text(r)).find(R"("code":"wrong_coding")"), std::string::npos) << label;
    }
    {
        auto r = unwrap_client(co_await client.get("/file-error").send());
        EXPECT_EQ(r.status(), ruvia::http_status::not_found) << label;
        EXPECT_NE((co_await read_response_text(r)).find(R"("code":"not_found")"), std::string::npos) << label;
    }
    for (const auto& [p, st] : std::array<std::pair<std::string_view, unsigned>, 3>{{{"/fail", 500}, {"/silent", 500}, {"/conflict", 409}}}) {
        auto r = unwrap_client(co_await client.get(p).send());
        EXPECT_EQ(r.status().value(), st) << label << ' ' << p;
        (void)unwrap_client(co_await r.bytes());
    }
    {
        auto r = co_await client.get("/abort").send();
        if (!r) {
            EXPECT_TRUE(is_truncation(r.error())) << label << ' ' << r.error().code() << ' ' << r.error().message();
        } else {
            EXPECT_TRUE(co_await expect_client_body_truncated(r->body())) << label;
        }
    }
    if (auto op = unwrap_client(co_await client.connect("echo.test:443").open()); auto* t = op.tunnel()) {
        const std::string msg = "tunnel bytes over " + label;
        check_client(co_await t->stream().write(msg));
        check_client(co_await t->stream().finish());
        EXPECT_TRUE(t->status().value() == 200 && co_await read_all_text(t->stream()) == msg) << label;
    } else {
        ADD_FAILURE() << label;
    }
    const auto check_refusal = [&](ruvia::http_client_tunnel_result refused, bool proxy, bool check_trailer) -> ruvia::task<void> {
        auto* r = refused.response();
        EXPECT_NE(r, nullptr) << label;
        if (r != nullptr) {
            EXPECT_TRUE(r->status().value() == 403 && r->header("x-denied") == "yes") << label;
            auto first = unwrap_client(co_await r->body().read_text());
            EXPECT_TRUE(first == "denied" && !refusal_returned.load()) << label;
            std::size_t total = first ? first->size() : 0;
            refusal_read = true;
            if (proxy) {
                (void)co_await ruvia::sleep_for(worker, 50ms);
                EXPECT_LT(proxy_chunks_written.load(), proxy_chunk_count) << label;
            }
            while (auto c = unwrap_client(co_await r->body().read_text())) {
                total += c->size();
            }
            EXPECT_TRUE(total == (proxy ? 6 + proxy_chunk_count * 64 * 1024 : 6) && (!check_trailer || r->trailer("x-denial-finished") == "yes") && co_await await_condition(worker, [] {
                return refusal_returned.load();
            })) << label;
        }
    };
    for (const bool proxy : {false, true}) {
        refusal_read = refusal_returned = false;
        proxy_chunks_written = 0;
        co_await check_refusal(unwrap_client(co_await client.connect(proxy ? "pipe-deny.test:443" : refused_authority).open()), proxy, !proxy && ver != ruvia::http_protocol_version::http11);
    }
    if (ver != ruvia::http_protocol_version::http11) {
        refusal_read = refusal_returned = false;
        co_await check_refusal(unwrap_client(co_await client.connect("localhost").protocol("echo").target("/deny-stream").open()), false, true);
    }
    // Upstream disconnect propagates truncation on streamed tunnel refusal.
    {
        refusal_read = refusal_returned = false;
        auto ref = unwrap_client(co_await client.connect("abort-deny.test:443").open());
        if (auto* r = ref.response()) {
            EXPECT_TRUE(r->status() == ruvia::http_status::forbidden && unwrap_client(co_await r->body().read_text()) == "denied" && !refusal_returned.load()) << label;
            refusal_read = true;
            EXPECT_TRUE(co_await expect_client_body_truncated(r->body()) && co_await await_condition(worker, [] {
                return refusal_returned.load();
            })) << label;
        } else {
            ADD_FAILURE() << label;
        }
    }
    const auto prev_reset = reset_finished.load();
    reset_chunks_written = 0;
    {
        auto ref = unwrap_client(co_await client.connect("reset-deny.test:443").open());
        if (auto* r = ref.response()) {
            EXPECT_TRUE(unwrap_client(co_await r->body().read_text()).has_value()) << label;
            (void)co_await ruvia::sleep_for(worker, 50ms);
            EXPECT_LT(reset_chunks_written.load(), 512U) << label;
        } else {
            ADD_FAILURE() << label;
        }
    }
    EXPECT_TRUE(co_await await_condition(worker, [&] {
        return reset_finished.load() == prev_reset + 1;
    })) << label;
}

ruvia::task<void> exercise_all_targets(const ruvia::worker_ref& loop, std::vector<client_target> targets, std::filesystem::path ca_file) {
    for (const auto& t : targets) {
        ruvia::http_client_config cfg{.base_url_ = t.base_url_, .versions_ = t.versions_};
        cfg.connect_timeout_ = 5s;
        cfg.request_timeout_ = 20s;
        cfg.max_response_bytes_ = 64 * 1024;
        cfg.push_.enabled_ = true;
        cfg.advertisements_.receive_origins_ = t.base_url_.starts_with("https://");
        cfg.advertisements_.receive_alternative_services_ = true;
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = ca_file};
        ruvia::http_client owner(loop, cfg);
        std::exception_ptr err;
        try {
            co_await exercise_target(owner.executor(), t.version_, t.label_, loop);
        } catch (...) {
            err = std::current_exception();
        }
        co_await owner.shutdown();
        if (err) {
            std::rethrow_exception(err);
        }
    }
}

std::string read_head(asio::ip::tcp::socket& sock, std::string& rest) {
    std::string buf;
    const auto end = asio::read_until(sock, asio::dynamic_buffer(buf), "\r\n\r\n");
    rest = buf.substr(end);
    return buf.substr(0, end);
}

std::string lowercase(std::string_view src) {
    std::string out(src);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    });
    return out;
}

TEST(Ruvia, request_stream_listeners_serve_every_protocol_beside_routes) {
    ruvia::test::tls_identity id("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation plain_r(io), tls_r(io), routes_r(io);
    const auto plain_ep = plain_r.endpoint(), routes_ep = routes_r.endpoint();
    const auto tls_port = tls_r.endpoint().port();
    auto& app = ruvia::app();
    app.clear_listeners().set_workers({.worker_count_ = 1}).set_listeners({plain_cfg(plain_ep.port())}).clear_start_hooks().set_callbacks({});
    EXPECT_THROW(app.run(), std::invalid_argument);
    ruvia::listen_config sl = tls_listener_cfg("127.0.0.1", tls_port, 0, id, plain_ep.port());
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation h3_r(io);
    const auto h3_port = h3_r.endpoint().port();
    std::get<ruvia::mixed_http_service>(sl.service_).https_.transport_ = ruvia::http3_service{.port_ = h3_port, .early_data_ = true};
#endif
    const auto reg_url = "http://127.0.0.1:" + std::to_string(routes_ep.port());
    {
        std::lock_guard lock(failures_mutex);
        recorded_failures.clear();
    }
    abort_src_aborted = 0;
    app.clear_routes().controller<ping_controller>().set_workers({.worker_count_ = 2}).set_server_config({.compression_ = ruvia::compression_config{}}).set_listeners({sl, {.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = routes_ep.port()}}}).set_blocking_pool({.thread_count_ = 2}).use_worker_state<runtime_state>().install(ruvia::use_http_client({.base_url_ = reg_url})).use<ruvia::cors_middleware>(ruvia::http_cors_policy_options{.allowed_origins_ = ruvia::cors_origins{}.any(), .allowed_headers_ = ruvia::cors_request_headers::reflect()}).use<marking_middleware>().on_error(&answer_error).clear_start_hooks().add_start_hook([] {
        started_sem.release();
    }).set_callbacks({.request_stream_ = &serve, .connection_failure_ = &record_failure});

    ruvia::test::app_run runner(app);
    ASSERT_TRUE(started_sem.try_acquire_for(10s));
    EXPECT_THROW(app.set_callbacks({}), std::logic_error);

    const auto plain_url = "http://127.0.0.1:" + std::to_string(plain_ep.port()), tls_url = "https://localhost:" + std::to_string(tls_port);
    std::vector<client_target> targets{{plain_url, {.http2_ = false}, ruvia::http_protocol_version::http11, "HTTP/1.1"}, {tls_url, {.http2_ = false}, ruvia::http_protocol_version::http11, "TLS HTTP/1.1"}};
#if defined(RUVIA_ENABLE_HTTP2)
    targets.push_back({plain_url, {.http1_ = false}, ruvia::http_protocol_version::http2, "h2c"});
    targets.push_back({tls_url, {.http1_ = false}, ruvia::http_protocol_version::http2, "h2"});
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    targets.push_back({"https://localhost:" + std::to_string(h3_port), {.http1_ = false, .http2_ = false, .http3_ = true}, ruvia::http_protocol_version::http3, "HTTP/3"});
#endif
    ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop) {
        return exercise_all_targets(loop, targets, id.ca_file_);
    });
    EXPECT_EQ(abort_src_aborted.load(), targets.size());

#if defined(RUVIA_ENABLE_HTTP3)
    {
        const asio::ip::udp::endpoint ep(asio::ip::address_v4::loopback(), h3_port);
        ruvia::test::http3_test_client init(ep, id.ca_file_, "localhost", 10s);
        EXPECT_EQ(init.request("GET", "/early").header("x-early-data").value_or(std::string{}), "no");
        for (const auto p : {"/state-none", "/state-zero", "/state-unknown"}) {
            const bool ended = std::string_view(p) == "/state-none";
            const auto sid = ended ? init.start_request("POST", p) : init.start_streaming_request("POST", p, std::string_view(p) == "/state-zero" ? std::optional<ruvia::http_content_length>(0) : std::nullopt);
            if (!ended) {
                init.send_stream_data(sid, bytes_of(std::string_view(p) == "/state-zero" ? "" : "x"), true);
            }
            EXPECT_EQ(init.finish_response(sid).status_, 200);
        }
        const auto ticket = init.capture_resumption();
        ASSERT_TRUE(ticket.permits_early_data());
        ruvia::test::http3_test_client resumed(ep, id.ca_file_, "localhost", 10s, &ticket, true);
        const auto resp = resumed.finish_response(resumed.start_early_request("GET", "/early"));
        EXPECT_TRUE(resp.status_ == 200 && resp.header("x-early-data").value_or("") == "yes" && resumed.early_data_accepted());

        constexpr std::array fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
        const ruvia::http_request_head_view udp{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "localhost", .target_ = "/.well-known/masque/udp/echo.test/53/", .headers_ = fields};
        const auto sid = init.start_tunnel(udp);
        const std::string native("\0native", 7);
        EXPECT_EQ(init.wait_for_response_head(sid).status_, 200);
        init.send_datagram(sid, bytes_of(native));
        EXPECT_EQ(std::string_view(init.receive_datagram(sid)), std::string_view(native));
        init.send_stream_data(sid, {}, true);
        EXPECT_FALSE(init.finish_response(sid).reset_error_.has_value());

        ruvia::test::http3_test_client rel(ep, id.ca_file_, "localhost", 10s, nullptr, false, false);
        const auto fb = rel.start_tunnel(udp);
        const std::string cap("\0\x09\0reliable", 11);
        EXPECT_EQ(rel.wait_for_response_head(fb).status_, 200);
        rel.send_stream_data(fb, bytes_of(cap), true);
        const auto echoed = rel.finish_response(fb);
        EXPECT_TRUE(std::string_view(echoed.body_) == std::string_view(cap) && !echoed.reset_error_.has_value());
    }
#endif
    for (const auto [p, tail] : std::array<std::pair<std::string_view, std::string_view>, 3>{{{"/state-none", "\r\n"}, {"/state-zero", "Content-Length: 0\r\n\r\n"}, {"/state-chunked", "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n"}}}) {
        EXPECT_TRUE(ruvia::test::exchange(io, plain_ep, "POST " + std::string(p) + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n" + std::string(tail)).starts_with("HTTP/1.1 200 "));
    }
    {
        asio::ip::tcp::socket s(io);
        s.connect(plain_ep);
        asio::write(s, asio::buffer(std::string_view("\nPOST /state-none HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
        asio::error_code ec;
        const auto r = ruvia::test::read_to_end(s, ec);
        EXPECT_TRUE((r.empty() || r.starts_with("HTTP/1.1 400 ")) && (ec == asio::error::eof || ec == asio::error::connection_reset));
    }
#if defined(RUVIA_ENABLE_HTTP2)
    {
        asio::ip::tcp::socket s(io);
        s.connect(plain_ep);
        std::string wire(ruvia::http2_client_preface);
        ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, {});
        std::uint32_t sid = 1;
        for (const auto p : {"/state-none", "/state-zero", "/state-unknown"}) {
            std::string blk;
            for (const auto& [k, v] : std::array<std::pair<std::string_view, std::string_view>, 4>{{{":method", "POST"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", p}}}) {
                ruvia::test::hpack_encoder::encode_header(blk, k, v);
            }
            if (std::string_view(p) == "/state-zero") {
                ruvia::test::hpack_encoder::encode_header(blk, "content-length", "0");
            }
            const bool ended = std::string_view(p) == "/state-none";
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, ended ? 5 : 4, sid, blk);
            if (!ended) {
                ruvia::test::append_frame(wire, ruvia::http2_frame_type::data, 1, sid, std::string_view(p) == "/state-zero" ? "" : "x");
            }
            sid += 2;
        }
        asio::write(s, asio::buffer(wire));
        for (unsigned ended = 0; ended != 3;) {
            const auto f = ruvia::test::read_frame(s, std::chrono::steady_clock::now() + 5s);
            EXPECT_TRUE(f.header_.type_ != static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream) && f.header_.type_ != static_cast<std::uint8_t>(ruvia::http2_frame_type::goaway));
            ended += f.header_.stream_id_ != 0 && (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers) || f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) && (f.header_.flags_ & 1) != 0;
        }
    }
#endif
    const auto send_raw = [&](std::string_view req, std::string& rest) {
        asio::ip::tcp::socket s(io);
        s.connect(plain_ep);
        asio::write(s, asio::buffer(req));
        return std::pair(std::move(s), lowercase(read_head(s, rest)));
    };
    {
        refusal_read = refusal_returned = false;
        std::string rest;
        auto [s, head] = send_raw("GET /deny-stream HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: echo/1\r\n\r\npending", rest);
        EXPECT_TRUE(head.starts_with("http/1.1 403 "));
        while (rest.find("denied") == std::string::npos) {
            std::array<char, 128> b{};
            rest.append(b.data(), s.read_some(asio::buffer(b)));
        }
        EXPECT_FALSE(refusal_returned.load());
        refusal_read = true;
        rest += ruvia::test::read_to_end(s);
        EXPECT_TRUE(rest.find("6\r\ndenied\r\n") != std::string::npos && rest.ends_with("0\r\n\r\n"));
    }
    {
        std::string rest;
        auto [s, head] = send_raw("GET /capsules HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: echo-capsules\r\n\r\n", rest);
        const std::string cap("\x11\x07payload", 9);
        asio::write(s, asio::buffer(cap));
        s.shutdown(asio::ip::tcp::socket::shutdown_send);
        EXPECT_TRUE(head.starts_with("http/1.1 101 ") && head.find("\r\ncapsule-protocol: ?1\r\n") != std::string::npos && rest + ruvia::test::read_to_end(s) == cap);
    }
    {
        asio::ip::tcp::socket s(io);
        s.connect(plain_ep);
        asio::write(s, asio::buffer(std::string_view("GET /runtime-cancel HTTP/1.1\r\nHost: localhost\r\n\r\n")));
        EXPECT_TRUE(blocking_entered.try_acquire_for(10s));
        s.close();
        EXPECT_TRUE(blocking_cancelled.try_acquire_for(10s));
        blocking_release.release();
    }
    {
        std::string rest, echoed(5, '\0');
        auto [s, head] = send_raw("GET /chat HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: echo/1\r\n\r\nhello", rest);
        EXPECT_TRUE(head.starts_with("http/1.1 101 switching protocols\r\n") && head.find("\r\nupgrade: echo/1\r\n") != std::string::npos && head.find("\r\nconnection: upgrade\r\n") != std::string::npos);
        if (rest.size() < 5) {
            std::string more(5 - rest.size(), '\0');
            asio::read(s, asio::buffer(more));
            rest += more;
        }
        asio::write(s, asio::buffer(std::string_view("world")));
        asio::read(s, asio::buffer(echoed));
        s.shutdown(asio::ip::tcp::socket::shutdown_send);
        EXPECT_TRUE(rest == "hello" && echoed == "world" && ruvia::test::read_to_end(s).empty());
    }
    const auto pong = lowercase(ruvia::test::exchange(io, routes_ep, "GET /ping HTTP/1.1\r\nHost: localhost\r\nOrigin: https://site.test\r\nAccept-Encoding: gzip\r\nConnection: close\r\n\r\n"));
    const auto pong_head = pong.substr(0, pong.find("\r\n\r\n") + 2);
    EXPECT_TRUE(pong_head.starts_with("http/1.1 200 ") && pong_head.find("\r\nx-middleware: ran\r\n") != std::string::npos && pong_head.find("\r\naccess-control-allow-origin: *\r\n") != std::string::npos && pong_head.find("\r\ncontent-encoding: gzip\r\n") != std::string::npos);

    ruvia::test::wait_until([&targets] {
        return failures_with(failure_message) + failures_with(silent_message) + failures_with(abort_message) + failures_with(reset_failure) == 4 * targets.size();
    }, 10s);
    app.request_stop();
    runner.join();
    app.set_callbacks({.request_stream_ = &serve});
    EXPECT_TRUE(middleware_runs.load() == static_cast<int>(7 * targets.size() + 1) && error_handler_runs.load() == 0);
    EXPECT_TRUE(failures_with(failure_message) == targets.size() && failures_with(silent_message) == targets.size() && failures_with(abort_message) == targets.size() && failures_with(reset_failure) == targets.size());
    std::lock_guard lock(failures_mutex);
    EXPECT_EQ(recorded_failures.size(), 4 * targets.size());
}

ruvia::task<void> run_body_wait_cancel_and_reset(asio::io_context& io, const ruvia::worker_ref& loop) {
    std::optional<ruvia::stop_source> stop;
    ruvia::request_stream* pending = nullptr;
    std::uint64_t pending_conn = 0, retiring_conn = 0;
    unsigned cancelled = 0, reset_failures = 0;
    bool throw_after_reset = false, reset_req = false, resume_body = false, survivor_pending = false, conn_retired = false;
    std::optional<ruvia::task<std::optional<std::span<const std::byte>>>> cold;
    std::optional<ruvia::task<ruvia::http_response>> cold_error;
    ruvia::worker_signal retirement(loop);

    const auto target_count = co_await with_multi_proto_server(
        io,
        loop,
        {.request_stream_ = [&](ruvia::request_stream& req) -> ruvia::task<void> {
        const auto init = req.body().state();
        const bool mux = req.request().protocol_version() != ruvia::http_protocol_version::http11;
        std::optional<ruvia::http_status_code> st;
        if (req.request().path() == "/survivor") {
            survivor_pending = true;
            EXPECT_EQ(co_await read_all_text(req.body().stream()), "alive");
        } else if (req.request().path() == "/pending") {
            EXPECT_TRUE(init.framing_ == (mux ? ruvia::request_body_framing::multiplexed : ruvia::request_body_framing::chunked) && !init.content_length_ && init.initial_end_stream_ == (mux ? std::optional(false) : std::nullopt));
            pending = &req;
            pending_conn = req.transport().connection().connection_id();
            try {
                (void)co_await req.body().stream().read({.stop_token_ = stop->token()});
                ADD_FAILURE();
            } catch (const std::system_error& e) {
                if (!reset_req) {
                    EXPECT_EQ(e.code(), std::errc::operation_canceled);
                    ++cancelled;
                }
            } catch (...) {
                if (!reset_req) {
                    throw;
                }
            }
            pending = nullptr;
            EXPECT_TRUE(req.body().state().framing_ == init.framing_ && req.body().state().initial_end_stream_ == init.initial_end_stream_);
            if (reset_req) {
                if (throw_after_reset) {
                    throw std::runtime_error("failure after explicit stream reset");
                }
                co_return;
            }
            if (resume_body) {
                EXPECT_EQ(co_await read_all_text(req.body().stream()), "resumed");
            }
            st = ruvia::http_status::forbidden;
        } else {
            EXPECT_EQ(init.initial_end_stream_, mux ? std::optional(true) : std::nullopt);
            if (req.request().path() == "/cold") {
                cold.emplace(req.body().stream().read());
                cold_error.emplace(req.response().file({.path_ = ""}));
            }
        }
        const auto cid = std::to_string(req.transport().connection().connection_id());
        const std::array hdrs{ruvia::http_header_view{"x-connection-id", cid}};
        co_await req.response().stream({.status_ = st, .headers_ = hdrs}).finish();
    },
            .connection_failure_ = [&](const ruvia::connection_failure_record& rec) noexcept {
        try {
            std::rethrow_exception(rec.exception());
        } catch (const std::runtime_error& e) {
            EXPECT_EQ(std::string_view(e.what()), "failure after explicit stream reset");
            ++reset_failures;
        }
    },
            .connection_close_ = [&](const ruvia::connection_event& ev, const std::shared_ptr<void>&, const ruvia::connection_close_info&) noexcept {
        if (ev.connection_id() == retiring_conn) {
            conn_retired = true;
            retirement.notify();
        }
    }},
        true, 5s, [&](ruvia::http_server& server, std::uint16_t, ruvia::http_client& client, const client_target& tgt) -> ruvia::task<void> {
        const bool mux = tgt.version_ != ruvia::http_protocol_version::http11;
        for (unsigned mode = 0; mode != 3; ++mode) {
            const bool reset = mode == 2;
            reset_req = throw_after_reset = false;
            resume_body = mode == 1;
            stop.emplace();
            auto ex = unwrap_client(co_await client.executor().post("/pending").upload({}));
            EXPECT_TRUE(co_await await_condition(client.worker(), [&] {
                return pending != nullptr;
            }));
            const auto conn = pending_conn;
            std::optional<ruvia::http_client_exchange> surv;
            if (mux) {
                survivor_pending = false;
                surv.emplace(unwrap_client(co_await client.executor().post("/survivor").upload({})));
                EXPECT_TRUE(co_await await_condition(client.worker(), [&] {
                    return survivor_pending;
                }) &&
                    pending != nullptr);
            }
            if (reset) {
                reset_req = true;
                pending->transport().reset_stream();
            } else {
                stop_on_foreign_thread(*stop);
            }
            if (resume_body) {
                check_client(co_await ex.body().write("resumed"));
                check_client(co_await ex.body().finish());
            }
            auto resp = co_await ex.response();
            EXPECT_EQ(!resp.has_value(), reset);
            if (resp) {
                EXPECT_EQ(resp->status(), ruvia::http_status::forbidden);
                (void)unwrap_client(co_await resp->bytes());
            }
            if (surv) {
                check_client(co_await surv->body().write("alive"));
                check_client(co_await surv->body().finish());
                auto sr = unwrap_client(co_await surv->response());
                EXPECT_EQ(sr.header("x-connection-id").value_or(""), std::to_string(conn));
                (void)unwrap_client(co_await sr.bytes());
            }
            auto next = unwrap_client(co_await client.executor().get("/other").send());
            EXPECT_EQ(next.header("x-connection-id").value_or("") == std::to_string(conn), mux || resume_body);
            (void)unwrap_client(co_await next.bytes());
        }
        if (mux) {
            stop.emplace();
            throw_after_reset = true;
            auto ex = unwrap_client(co_await client.executor().post("/pending").upload({}));
            EXPECT_TRUE(co_await await_condition(client.worker(), [&] {
                return pending != nullptr;
            }));
            reset_req = true;
#if defined(RUVIA_ENABLE_HTTP2)
            if (tgt.version_ == ruvia::http_protocol_version::http2) {
                EXPECT_THROW(pending->transport().reset_stream(static_cast<ruvia::http3_error_code>(0x010c)), std::invalid_argument);
                pending->transport().reset_stream(ruvia::http2_error_code::internal_error);
            }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
            if (tgt.version_ == ruvia::http_protocol_version::http3) {
                EXPECT_THROW(pending->transport().reset_stream(static_cast<ruvia::http2_error_code>(8)), std::invalid_argument);
                pending->transport().reset_stream(ruvia::http3_error_code::internal_error);
            }
#endif
            EXPECT_FALSE((co_await ex.response()).has_value());
        }
        auto r = unwrap_client(co_await client.executor().get("/cold").send());
        (void)unwrap_client(co_await r.bytes());
        retiring_conn = std::stoull(std::string(r.header("x-connection-id").value_or("0")));
        conn_retired = false;
        if (co_await server.close_connection(retiring_conn)) {
            while (!conn_retired) {
                co_await retirement.wait();
            }
        }
        EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(*cold)));
        cold.reset();
        EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(*cold_error)));
        cold_error.reset();
    });
    EXPECT_TRUE(cancelled == 2U * target_count && reset_failures == target_count - 2);
}

TEST(Ruvia, request_stream_body_wait_cancellation_and_reset_are_isolated) {
    run_with_prep<&run_body_wait_cancel_and_reset>();
}

}  // namespace request_stream_test
