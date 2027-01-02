#include <array>
#include <ctime>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <utility>
#include <vector>

#include <asio/post.hpp>
#include <tl/expected.hpp>

#include "http_client_result.h"
#include "request_stream_fixture.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_server_sent_events.h"
#include "ruvia/model_json.h"
#include "ruvia/request_stream.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif
#include "web/client/http_client_fixture.h"

RUVIA_MODEL(request_stream_builder_reply, RUVIA_REQUIRED_FIELD(path, std::string), RUVIA_REQUIRED_FIELD(tenant, std::string));

namespace request_stream_pipe_test {
using namespace std::chrono_literals;
using namespace request_stream_test;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

std::vector<std::string_view> via_chain(const auto& message) {
    std::vector<std::string_view> values;
    for (const auto& field : message.headers()) {
        if (ruvia::http_ascii_equals_ignore_case(field.name(), "via")) {
            values.push_back(field.value());
        }
    }
    return values;
}

template <typename read_fn>
ruvia::task<void> run_captured_read(read_fn fn, ruvia::stop_token tok, std::exception_ptr& out) {
    try {
        const auto res = co_await fn(ruvia::operation_options{.stop_token_ = tok});
        if constexpr (requires { res.has_value(); res.error(); }) {
            if (!res) {
                throw std::system_error(res.error());
            }
        }
    } catch (...) {
        out = std::current_exception();
    }
}

template <typename read_fn>
ruvia::task<bool> stop_pending_read(const ruvia::worker_ref& w, read_fn fn) {
    ruvia::stop_source stop;
    std::exception_ptr err;
    ruvia::task_group scope(w);
    scope.spawn(run_captured_read(fn, stop.token(), err));
    (void)co_await ruvia::sleep_for(w, 50ms);
    stop_on_foreign_thread(stop);
    co_await scope.join();
    co_return is_errc(err, std::errc::operation_canceled);
}

template <typename writer_t>
ruvia::task<void> run_stalled_write(writer_t& writer, const std::string& payload, ruvia::operation_options op, std::exception_ptr& err) {
    try {
        if constexpr (std::is_same_v<decltype(writer.write(std::string_view(payload), std::move(op))), ruvia::task<void>>) {
            co_await writer.write(std::string_view(payload), std::move(op));
        } else {
            const auto res = co_await writer.write(std::string_view(payload), std::move(op));
            if (!res) {
                throw std::system_error(res.error());
            }
        }
    } catch (...) {
        err = std::current_exception();
    }
}

template <typename writer_t>
ruvia::task<bool> exercise_stalled_write(const ruvia::worker_ref& w, writer_t& writer, bool timeout) {
    const std::string payload(64 * 1024 * 1024, 'x');
    ruvia::stop_source stop;
    std::exception_ptr err;
    ruvia::task_group scope(w);
    scope.spawn(run_stalled_write(writer, payload, timeout ? ruvia::operation_options{.timeout_ = 200ms} : ruvia::operation_options{.stop_token_ = stop.token()}, err));
    if (!timeout) {
        (void)co_await ruvia::sleep_for(w, 200ms);
        stop_on_foreign_thread(stop);
    }
    co_await scope.join();
    co_return is_errc(err, timeout ? std::errc::timed_out : std::errc::operation_canceled);
}

ruvia::task<std::optional<std::error_code>> pipe_error_code(ruvia::task<tl::expected<void, ruvia::http_client_failure>> fwd) {
    const auto res = co_await std::move(fwd);
    co_return res ? std::nullopt : std::optional(res.error().code());
}

ruvia::task<std::string> exercise_read_bounds(auto& reader, const ruvia::worker_ref& w, unsigned& phase, unsigned& read_int) {
    read_int += co_await fails_with_errc(reader.read({.timeout_ = 50ms}), std::errc::timed_out);
    phase = 1;
    auto recv = co_await read_stream_at_least(reader, 3);
    read_int += co_await stop_pending_read(w, [&reader](ruvia::operation_options o) {
        return reader.read(std::move(o));
    });
    co_return recv;
}

ruvia::task<void> run_stream_tunnel_and_pipe_bounds(asio::io_context& io, const ruvia::worker_ref& loop) {
    unsigned phase = 0, read_int = 0, write_int = 0, rejected = 0, prestopped = 0;
    std::size_t mux_count = 0, target_count = 0;
    std::optional<ruvia::http_client> upstream;
    std::vector<std::optional<std::error_code>> pipe_outcomes;
    ruvia::stop_token up_release;
    ruvia::stop_source* fwd_stop = nullptr;
    std::exception_ptr err;

    try {
        target_count = co_await with_multi_proto_server(
            io,
            loop,
            {.request_stream_ = [&](ruvia::request_stream& req) -> ruvia::task<void> {
            const auto& head = req.request();
            const auto path = head.path();
            const auto& w = req.worker();
            ruvia::stop_source pre_stop;
            pre_stop.request_stop();
            const ruvia::operation_options stopped{.stop_token_ = pre_stop.token()};

            if (path == "/read") {
                auto& body = req.body().stream();
                rejected += throws_invalid_arg([&] {
                    (void)body.read({.timeout_ = 0ms});
                }) + throws_invalid_arg([&] {
                    (void)body.read_text({.timeout_ = -1ms});
                });
                auto recv = co_await exercise_read_bounds(body, w, phase, read_int);
                phase = 2;
                recv += co_await read_all_text(body);
                auto resp = co_await req.response().stream().commit();
                EXPECT_TRUE(resp);
                co_await resp.value().write(recv);
                co_await std::move(*resp).finish();
            } else if (path == "/prestopped") {
                const ruvia::http_interim_response_head hints(ruvia::http_status::early_hints);
                rejected += throws_invalid_arg([&] {
                    (void)req.response().stream().commit({.timeout_ = 0ms});
                }) + throws_invalid_arg([&] {
                    (void)req.transport().inform(hints, {.timeout_ = 0ms});
                });
                prestopped += co_await fails_with_errc(req.transport().inform(hints, stopped), std::errc::operation_canceled);
                prestopped += co_await fails_with_errc(req.response().stream().commit(stopped), std::errc::operation_canceled);
                auto resp = co_await req.response().stream().commit();
                EXPECT_TRUE(resp);
                auto& writer = resp.value();
                rejected += throws_invalid_arg([&] {
                    (void)writer.write(std::string_view("x"), {.timeout_ = 0ms});
                }) + throws_invalid_arg([&] {
                    (void)std::move(writer).finish({}, {.timeout_ = -1ms});
                });
                auto cold_sleep = writer.sleep(1ms);
                EXPECT_TRUE(co_await writer.sleep(10s, pre_stop.token()) == ruvia::sleep_status::cancelled && co_await std::move(cold_sleep) == ruvia::sleep_status::elapsed);
                prestopped += co_await fails_with_errc(writer.write(std::string_view("x"), stopped), std::errc::operation_canceled);
                co_await writer.write(std::string_view("ok"));
                EXPECT_FALSE(writer.aborted());
                prestopped += co_await fails_with_errc(std::move(writer).finish({}, stopped), std::errc::operation_canceled);
                EXPECT_THROW((void)writer.write("consumed"), std::logic_error);
            } else if (path == "/write/timeout" || path == "/write/stop") {
                auto resp = co_await req.response().stream().commit();
                EXPECT_TRUE(resp);
                write_int += co_await exercise_stalled_write(w, resp.value(), path == "/write/timeout");
                EXPECT_TRUE(resp->aborted());
                phase = 3;
            } else if (path == "/pipe-stalled" || path == "/pipe-large") {
                auto out = co_await req.response().stream().commit();
                if (!out) {
                    co_return;
                }
                if (path == "/pipe-stalled") {
                    const auto rel = up_release;
                    co_await out->write("first-");
                    (void)co_await out->sleep(10s, rel);
                    co_await out->write("second");
                } else {
                    const std::string chunk(64 * 1024, 'x');
                    for (unsigned i = 0; i != 1024; ++i) {
                        co_await out->write(std::string_view(chunk));
                    }
                }
                co_await std::move(*out).finish();
            } else if (path.starts_with("/proxy/")) {
                const bool downstream = path == "/proxy/downstream-timeout";
                ruvia::stop_source rel;
                up_release = rel.token();
                auto src = unwrap_client(co_await upstream->executor().get(downstream ? "/pipe-large" : "/pipe-stalled").send());
                auto out = co_await req.response().stream().commit();
                if (!out) {
                    co_return;
                }
                EXPECT_THROW((void)src.body().pipe_to(*out, {.timeout_ = 0ms}), std::invalid_argument);
                if (downstream) {
                    pipe_outcomes.push_back(co_await pipe_error_code(src.body().pipe_to(*out, {.timeout_ = 1s})));
                    EXPECT_TRUE(out->aborted());
                    phase = 5;
                    co_return;
                }
                ruvia::stop_source stop;
                if (path == "/proxy/upstream-stalled") {
                    fwd_stop = &stop;
                    pipe_outcomes.push_back(co_await pipe_error_code(src.body().pipe_to(*out, {.stop_token_ = stop.token()})));
                    fwd_stop = nullptr;
                    pipe_outcomes.push_back(co_await pipe_error_code(src.body().pipe_to(*out, {.timeout_ = 100ms})));
                } else {
                    stop.request_stop();
                    pipe_outcomes.push_back(co_await pipe_error_code(src.body().pipe_to(*out, {.stop_token_ = stop.token()})));
                }
                rel.request_stop();
                check_client(co_await src.body().pipe_to(*out));
                co_await std::move(*out).finish();
            } else if (path == "/op-capsules") {
                auto ch = (co_await req.accept_tunnel(ruvia::http_status::ok, {.datagrams_ = true})).tunnel().capsules();
                rejected += throws_invalid_arg([&] {
                    (void)ch.read({.timeout_ = 0ms});
                });
                read_int += co_await fails_with_errc(ch.read({.timeout_ = 50ms}), std::errc::timed_out);
                phase = 4;
                const auto cap = unwrap_client(co_await ch.read());
                EXPECT_TRUE(cap.has_value());
                read_int += co_await stop_pending_read(w, [&ch](ruvia::operation_options o) {
                    return ch.read(std::move(o));
                });
                prestopped += co_await fails_with_errc(ch.write(99, "x", stopped), std::errc::operation_canceled);
                if (cap) {
                    check_client(co_await ch.write(cap->type(), cap->text()));
                }
                check_client(co_await ch.finish());
            } else if (head.protocol() == "connect-udp" || path.starts_with("/.well-known/masque/udp/")) {
                auto ch = (co_await req.accept_tunnel(head.known_method() == ruvia::http_known_method::connect ? ruvia::http_status::ok : ruvia::http_status::switching_protocols)).tunnel().udp();
                rejected += throws_invalid_arg([&] {
                    (void)ch.write(std::string_view("x"), {.timeout_ = 0ms});
                });
                read_int += co_await fails_with_errc(ch.read({.timeout_ = 50ms}), std::errc::timed_out);
                phase = 6;
                const auto dg = unwrap_client(co_await ch.read());
                EXPECT_TRUE(dg.has_value());
                prestopped += co_await fails_with_errc(ch.write(std::string_view("x"), stopped), std::errc::operation_canceled);
                if (dg) {
                    check_client(co_await ch.write(dg->bytes()));
                }
                check_client(co_await ch.finish());
            } else {
                auto accepted_tun = co_await req.accept_tunnel();
                auto& tun = accepted_tun.tunnel();
                if (head.target() == "read.test:443") {
                    rejected += throws_invalid_arg([&] {
                        (void)tun.read({.timeout_ = 0ms});
                    }) + throws_invalid_arg([&] {
                        (void)tun.write(std::string_view("x"), {.timeout_ = -1ms});
                    }) + throws_invalid_arg([&] {
                        (void)tun.finish({.timeout_ = 0ms});
                    });
                    auto recv = co_await exercise_read_bounds(tun, w, phase, read_int);
                    prestopped += co_await fails_with_errc(tun.write(std::string_view("x"), stopped), std::errc::operation_canceled);
                    prestopped += co_await fails_with_errc(tun.finish(stopped), std::errc::operation_canceled);
                    phase = 2;
                    recv += co_await read_all_text(tun);
                    check_client(co_await tun.write(std::string_view(recv)));
                    check_client(co_await tun.finish());
                } else {
                    write_int += co_await exercise_stalled_write(w, tun, head.target() == "write-timeout.test:443");
                    EXPECT_FALSE((co_await tun.write(std::string_view("after"))).has_value());
                    phase = 3;
                }
            }
        }},
            true,
            10s,
            [&](ruvia::http_server&, std::uint16_t plain_port, ruvia::http_client& client, const client_target& tgt) -> ruvia::task<void> {
            const bool mux = tgt.version_ != ruvia::http_protocol_version::http11;
            mux_count += mux;
            if (!upstream) {
                const std::string up_url = "http://127.0.0.1:" + std::to_string(plain_port);
                upstream.emplace(loop, ruvia::http_client_config{.base_url_ = up_url, .versions_ = {.http2_ = false}});
            }
            const auto wait_phase = [&](unsigned expected) {
                return await_condition(client.worker(), [&phase, expected] {
                    return phase == expected;
                });
            };
            // 1) Request body read timeout/stop + response prestopped + stalled write timeout/stop.
            phase = 0;
            auto ex = unwrap_client(co_await client.executor().post("/read").upload({}));
            EXPECT_TRUE(co_await wait_phase(1)) << tgt.label_;
            check_client(co_await ex.body().write("abc"));
            EXPECT_TRUE(co_await wait_phase(2)) << tgt.label_;
            check_client(co_await ex.body().write("def"));
            check_client(co_await ex.body().finish());
            auto rr = unwrap_client(co_await ex.response());
            auto pr = unwrap_client(co_await client.executor().get("/prestopped").send());
            EXPECT_TRUE(co_await read_response_text(rr) == "abcdef" && pr.informational_responses().empty() && co_await read_response_text(pr) == "ok") << tgt.label_;
            for (const std::string_view wp : {"/write/timeout", "/write/stop"}) {
                phase = 0;
                auto st = unwrap_client(co_await client.executor().get(wp).send());
                EXPECT_TRUE(co_await wait_phase(3) && co_await expect_client_body_truncated(st.body())) << tgt.label_;
            }
            // 2) Pipe upstream read & downstream write bounds.
            {
                auto r = unwrap_client(co_await client.executor().get("/proxy/upstream-stalled").send());
                auto body = co_await read_stream_at_least(r.body(), 6);
                EXPECT_EQ(body, "first-") << tgt.label_;
                if (fwd_stop != nullptr) {
                    stop_on_foreign_thread(*fwd_stop);
                }
                while (const auto c = unwrap_client(co_await r.body().read_text())) {
                    body.append(*c);
                }
                auto pre = unwrap_client(co_await client.executor().get("/proxy/prestopped").send());
                EXPECT_TRUE(body == "first-second" && co_await read_response_text(pre) == "first-second") << tgt.label_;
                phase = 0;
                auto stalled = unwrap_client(co_await client.executor().get("/proxy/downstream-timeout").send());
                EXPECT_TRUE(co_await wait_phase(5) && co_await expect_client_body_truncated(stalled.body())) << tgt.label_;
            }
            // 3) Tunnel read/write/UDP/Capsule op options.
            phase = 0;
            if (auto op = unwrap_client(co_await client.executor().connect("read.test:443").open()); auto* t = op.tunnel()) {
                EXPECT_TRUE(co_await wait_phase(1)) << tgt.label_;
                check_client(co_await t->stream().write("abc"));
                EXPECT_TRUE(co_await wait_phase(2)) << tgt.label_;
                check_client(co_await t->stream().write("def"));
                check_client(co_await t->stream().finish());
                EXPECT_EQ(co_await read_all_text(t->stream()), "abcdef") << tgt.label_;
            } else {
                ADD_FAILURE() << tgt.label_;
            }
            for (const std::string_view auth : {"write-timeout.test:443", "write-stop.test:443"}) {
                phase = 0;
                auto op = unwrap_client(co_await client.executor().connect(auth).open());
                EXPECT_TRUE(op.tunnel() != nullptr && co_await wait_phase(3)) << tgt.label_;
                if (auto* t = op.tunnel()) {
                    t->stream().abort();
                }
            }
            phase = 0;
            if (auto op = unwrap_client(co_await client.executor().connect_udp("/.well-known/masque/udp/echo.test/53/").open()); auto* t = op.tunnel()) {
                auto ch = t->stream().udp();
                EXPECT_THROW((void)ch.read({.timeout_ = 0ms}), std::invalid_argument);
                EXPECT_TRUE(co_await fails_with_errc(ch.read({.timeout_ = 30ms}), std::errc::timed_out));
                ruvia::stop_source stop;
                stop.request_stop();
                EXPECT_TRUE(co_await fails_with_errc(ch.write(std::string_view("lost"), {.stop_token_ = stop.token()}), std::errc::operation_canceled) && co_await wait_phase(6)) << tgt.label_;
                check_client(co_await ch.write(std::string_view("dgram")));
                const auto echoed = unwrap_client(co_await ch.read());
                EXPECT_TRUE(echoed && echoed->text() == "dgram" && !unwrap_client(co_await ch.read()).has_value()) << tgt.label_;
                check_client(co_await ch.finish());
            } else {
                ADD_FAILURE() << tgt.label_;
            }
            if (mux) {
                phase = 0;
                if (auto op = unwrap_client(co_await client.executor().connect("localhost").protocol("op-capsules").target("/op-capsules").open()); auto* t = op.tunnel()) {
                    check_client(co_await t->stream().write(std::string_view(
                        "\x11\x0f"
                        "capsule")));
                    EXPECT_TRUE(co_await wait_phase(4)) << tgt.label_;
                    check_client(co_await t->stream().write(std::string_view("-payload")));
                    const auto echoed = co_await read_all_text(t->stream());
                    check_client(co_await t->stream().finish());
                    EXPECT_EQ(echoed, std::string_view("\x11\x0f"
                                                       "capsule-payload"))
                        << tgt.label_;
                } else {
                    ADD_FAILURE() << tgt.label_;
                }
            }
        });
    } catch (...) {
        err = std::current_exception();
    }
    if (upstream) {
        co_await upstream->shutdown();
    }
    if (err) {
        std::rethrow_exception(err);
    }
    EXPECT_TRUE(rejected == 10U * target_count + mux_count && read_int == 5U * target_count + 2U * mux_count && prestopped == 7U * target_count + mux_count && write_int == 4U * target_count && pipe_outcomes.size() == 4 * target_count);
    for (std::size_t i = 0; i + 3 < pipe_outcomes.size(); i += 4) {
        EXPECT_TRUE(pipe_outcomes[i] == std::make_error_code(std::errc::operation_canceled) && pipe_outcomes[i + 1] == std::make_error_code(std::errc::timed_out) && pipe_outcomes[i + 2] == std::make_error_code(std::errc::operation_canceled) && pipe_outcomes[i + 3] == std::make_error_code(std::errc::timed_out));
    }
}

struct proxy_scenario final {
    ruvia::stop_source cancel_;
    ruvia::stop_source cut_;
    bool rejected_{false};
    bool resumed_{false};
    bool interrupted_{false};
    std::optional<ruvia::task<tl::expected<void, ruvia::http_client_failure>>> cold_;

    ruvia::task<void> origin(ruvia::request_stream& req) {
        const auto path = req.request().path();
        if (path == "/reject") {
            EXPECT_EQ(via_chain(req.request().raw()), (std::vector<std::string_view>{"1.0 previous", "1.1 ruvia"}));
            EXPECT_EQ(co_await read_stream_at_least(req.body().stream(), 5), "first");
            req.response().set(ruvia::response::text("refused", {.status_ = ruvia::http_status::forbidden}));
        } else if (path == "/duplex") {
            EXPECT_EQ(req.request().header("Via"), "2.0 ruvia");
            EXPECT_EQ(co_await read_stream_at_least(req.body().stream(), 5), "first");
            auto writer = co_await req.response().stream().commit();
            co_await writer.value().write("ready");
            EXPECT_EQ(co_await read_all_text(req.body().stream()), "last");
            const std::array trailers{ruvia::http_header_view{"x-accepted", "9"}};
            co_await std::move(*writer).finish(trailers);
        } else if (path == "/cut") {
            (void)co_await read_all_text(req.body().stream());
            auto writer = co_await req.response().stream().commit();
            co_await writer.value().write("prefix");
            (void)co_await writer->sleep(5s);
        } else {
            if (path == "/cancel") {
                cancel_.request_stop();
            }
            (void)co_await read_all_text(req.body().stream());
            ADD_FAILURE() << "cancelled upstream request ended cleanly";
        }
    }

    ruvia::task<void> relay(ruvia::http_client& upstream, ruvia::request_stream& req) {
        const auto path = req.request().path();
        auto request = upstream.executor().post(path);
        if (path == "/cold") {
            cold_.emplace(std::move(request).proxy_to(req));
            req.response().set(ruvia::response::text("unused"));
            co_return;
        }
        if (path == "/duplex") {
            request.configure({.versions_ = ruvia::http_client_versions{.http1_ = false}});
        } else if (path == "/reject") {
            request.append_header("via", "1.0 previous");
        }
        const bool timeout = path == "/timeout";
        ruvia::operation_options operation{.timeout_ = timeout ? 100ms : 5s};
        if (path == "/cancel") {
            operation.stop_token_ = cancel_.token();
        } else if (path == "/cut") {
            operation.stop_token_ = cut_.token();
        }
        const auto result = co_await std::move(request).proxy_to(req, {.max_chunk_bytes_ = 2}, operation);
        const auto stats = upstream.executor().stats();
        EXPECT_EQ(stats.in_flight_requests_, 0U);
        EXPECT_EQ(stats.buffered_requests_, 0U);
        if (path == "/reject" || path == "/duplex") {
            EXPECT_TRUE(result);
            if (path == "/reject") {
                rejected_ = true;
            }
            co_return;
        }
        EXPECT_FALSE(result);
        if (!result) {
            EXPECT_EQ(result.error().code(), timeout ? std::errc::timed_out : std::errc::operation_canceled);
        }
        if (path == "/cut") {
            interrupted_ = true;
            co_return;
        }
        // Once proxy_to returns, nobody else can be reading this lane.
        resumed_ = true;
        EXPECT_EQ(co_await read_all_text(req.body().stream()), "tail");
        req.response().set(ruvia::response::text("recovered"));
    }

    ruvia::task<void> exercise(ruvia::http_client& downstream) {
        const auto client = downstream.executor().with_options({.timeout_ = 5s});
        auto unused = unwrap_client(co_await client.get("/cold").send());
        EXPECT_EQ(co_await read_response_text(unused), "unused");
        EXPECT_TRUE(co_await throws_as<std::logic_error>(std::move(cold_.value())));
        {
            auto ex = unwrap_client(co_await client.post("/reject").upload());
            check_client(co_await ex.body().write("first"));
            auto reply = unwrap_client(co_await ex.response());
            EXPECT_EQ(reply.status(), ruvia::http_status::forbidden);
            EXPECT_EQ(co_await read_response_text(reply), "refused");
            EXPECT_TRUE(co_await await_condition(downstream.worker(), [this] {
                return rejected_;
            }));
        }
        for (const auto path : {"/timeout", "/cancel"}) {
            resumed_ = false;
            auto ex = unwrap_client(co_await client.post(path).upload());
            EXPECT_TRUE(co_await await_condition(downstream.worker(), [this] {
                return resumed_;
            }));
            check_client(co_await ex.body().write("tail"));
            check_client(co_await ex.body().finish());
            auto reply = unwrap_client(co_await ex.response());
            EXPECT_EQ(co_await read_response_text(reply), "recovered");
        }
        {
            auto reply = unwrap_client(co_await client.post("/cut").send());
            EXPECT_EQ(co_await read_stream_at_least(reply.body(), 6), "prefix");
            cut_.request_stop();
            EXPECT_TRUE(co_await expect_client_body_truncated(reply.body()));
            EXPECT_TRUE(co_await await_condition(downstream.worker(), [this] {
                return interrupted_;
            }));
        }
#if defined(RUVIA_ENABLE_HTTP2)
        auto ex = unwrap_client(co_await client.post("/duplex").configure({.versions_ = ruvia::http_client_versions{.http1_ = false}}).upload());
        check_client(co_await ex.body().write("first"));
        auto reply = unwrap_client(co_await ex.response());
        EXPECT_EQ(co_await read_stream_at_least(reply.body(), 5), "ready");
        check_client(co_await ex.body().write("last"));
        check_client(co_await ex.body().finish());
        EXPECT_EQ(co_await read_response_text(reply), "");
        EXPECT_EQ(reply.trailer("x-accepted"), "9");
#endif
    }
};

ruvia::task<void> run_duplex_proxy(asio::io_context& io, const ruvia::worker_ref& loop) {
    proxy_scenario scenario;
    co_await with_h1_server(io, loop, {.request_stream_ = [&scenario](ruvia::request_stream& req) {
        return scenario.origin(req);
    }},
        {}, [&io, &loop, &scenario](ruvia::http_client& upstream, const asio::ip::tcp::endpoint&, ruvia::http_server&) {
        return with_h1_server(io, loop, {.request_stream_ = [&scenario, &upstream](ruvia::request_stream& req) {
            return scenario.relay(upstream, req);
        }},
            {}, [&scenario](ruvia::http_client& downstream, const asio::ip::tcp::endpoint&, ruvia::http_server&) {
            return scenario.exercise(downstream);
        });
    });
}

ruvia::task<void> run_pipe_forwarding_builders_and_sse(asio::io_context& io, const ruvia::worker_ref& loop) {
    ruvia::test::tcp_port_reservation port(io);
    const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
    constexpr std::string_view gzip_body("\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x2b\xc8\x49\xcc\xcc\x53\x28\x4a\x2d\x28\x4a\x2d\x4e\xcd\x2b\x49\x2c\xc9\xcc\xcf\x03\x00\x67\x92\xf0\x38\x14\x00\x00\x00", 40);
    ruvia::http_client upstream(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}}), downstream(loop, {.base_url_ = origin}), raw_down(loop, {.base_url_ = origin, .decode_content_ = false, .versions_ = {.http2_ = false}});
#if defined(RUVIA_ENABLE_HTTP2)
    ruvia::http_client mux_up(loop, {.base_url_ = origin, .versions_ = {.http1_ = false, .http2_ = true}});
#endif
    ruvia::stop_token break_src;

    ruvia::http_server server(loop, {.request_stream_ = [&](ruvia::request_stream& req) -> ruvia::task<void> {
        if (req.tunnel_requested()) {
            req.response().overrides().header("x-tunnel-policy", "applied");
            auto accepted = co_await req.accept_tunnel(ruvia::http_status::ok);
            co_await echo_tunnel(accepted.tunnel());
            co_return;
        }
        const auto path = req.request().path();
        if (path == "/trunc-src") {
            const auto stop = break_src;
            if (auto w = co_await req.response().stream().commit()) {
                co_await w->write("prefix");
                (void)co_await w->sleep(3s, stop);
            }
            req.transport().reset_stream();
        } else if (path == "/ping") {
            co_await req.response().stream().finish();
        } else if (path == "/preflight" || path == "/body" || path == "/full") {
            ruvia::stop_source stop;
            if (path == "/preflight") {
                break_src = stop.token();
            }
            auto resp = unwrap_client(co_await upstream.executor().get("/trunc-src").send());
            if (path == "/preflight") {
                stop.request_stop();
                if (!(co_await expect_client_body_truncated(resp.body()))) {
                    ADD_FAILURE() << "truncated upstream response ended with clean EOF";
                    co_return;
                }
                EXPECT_FALSE(co_await resp.pipe_to(req));
                if (auto w = co_await req.response().stream().commit()) {
                    EXPECT_FALSE(w->aborted());
                    co_await w->write("fallback");
                    co_await std::move(*w).finish();
                }
            } else if (path == "/body") {
                if (auto w = co_await req.response().stream().commit()) {
                    EXPECT_FALSE(co_await resp.body().pipe_to(*w));
                    EXPECT_TRUE(w->aborted());
                }
            } else {
                EXPECT_FALSE(co_await resp.pipe_to(req));
            }
        } else if (path == "/fwd-src" || path == "/fwd-fixed" || path == "/fwd-fixed-trailers") {
            const bool fixed = path != "/fwd-src", tf = path == "/fwd-fixed-trailers";
            static const std::array hdrs{ruvia::http_header_view{"x-end-to-end", "retained"}, ruvia::http_header_view{"connection", "x-private"}, ruvia::http_header_view{"x-private", "removed"}, ruvia::http_header_view{"content-length", "14"}};
            static const std::array mhdrs{ruvia::http_header_view{"content-length", "14"}, ruvia::http_header_view{"trailer", "x-checksum"}};
            if (!fixed) {
                req.response().overrides().header("trailer", "x-checksum, x-private, x-complete");
            }
            if (auto writer = co_await req.response().stream({.status_ = ruvia::http_status::created, .headers_ = tf ? std::span<const ruvia::http_header_view>(mhdrs) : std::span(hdrs).first(fixed ? 4 : 3)}).commit()) {
                co_await writer->write("forwarded-body");
                const std::array trailers{ruvia::http_header_view{"x-checksum", "complete"}, ruvia::http_header_view{"x-private", "internal-trailer"}, ruvia::http_header_view{"x-complete", "yes"}};
                co_await std::move(*writer).finish(std::span(trailers).first(fixed ? static_cast<std::size_t>(tf) : trailers.size()));
            }
        } else if (path == "/fwd-empty" || path == "/fwd-cond") {
            req.response().overrides().header("cache-control", "no-transform");
            if (path == "/fwd-empty") {
                (void)co_await req.response().stream({.status_ = ruvia::http_status::no_content}).commit();
            } else {
                const std::array fields{ruvia::http_header_view{"etag", "\"fixed\""}, ruvia::http_header_view{"content-length", "14"}};
                if (req.request().header("if-none-match") == "\"fixed\"") {
                    (void)co_await req.response().stream({.status_ = ruvia::http_status::not_modified, .headers_ = fields}).commit();
                } else {
                    auto writer = co_await req.response().stream({.headers_ = fields}).commit();
                    if (!writer) {
                        co_return;
                    }
                    co_await writer->write("forwarded-body");
                    co_await std::move(*writer).finish();
                }
            }
        } else if (path.starts_with("/proxy-fwd")) {
#if defined(RUVIA_ENABLE_HTTP2)
            if (path == "/proxy-fwd-mux") {
                auto r = unwrap_client(co_await mux_up.executor().get("/fwd-fixed-trailers").send());
                EXPECT_EQ(r.protocol_version(), ruvia::http_protocol_version::http2);
                check_client(co_await r.pipe_to(req));
                co_return;
            }
#endif
            const std::string_view sp = path == "/proxy-fwd-fixed" ? "/fwd-fixed" : path == "/proxy-fwd-empty" ? "/fwd-empty"
                : path == "/proxy-fwd-cond"                                                                    ? "/fwd-cond"
                                                                                                               : "/fwd-src";
            auto src = req.request().known_method() == ruvia::http_known_method::head ? upstream.executor().head("/fwd-fixed") : upstream.executor().get(sp);
            if (auto cond = req.request().header("if-none-match")) {
                src.set_header("if-none-match", *cond);
            }
            auto r = unwrap_client(co_await std::move(src).send());
            if (path == "/proxy-fwd") {
                EXPECT_EQ(r.header("trailer"), "x-checksum, x-private, x-complete");
            }
            check_client(co_await r.pipe_to(req));
            EXPECT_FALSE(unwrap_client(co_await r.body().read()));
        } else if (path == "/gz-src") {
            auto r = ruvia::response::body(gzip_body);
            r.header("cache-control", "public, no-transform");
            r.header("content-encoding", "gzip");
            req.response().set(std::move(r));
        } else if (path.starts_with("/gz-")) {
            auto src = upstream.executor().get("/gz-src").set_header("accept-encoding", "gzip");
            if (path == "/gz-raw") {
                src.configure({.decode_content_ = false});
            }
            auto r = unwrap_client(co_await std::move(src).send());
            if (path == "/gz-taken") {
                (void)std::move(r).take_headers();
            }
            try {
                check_client(co_await r.pipe_to(req));
            } catch (const std::logic_error& e) {
                EXPECT_NE(std::string_view(e.what()).find("decode_content_ = false"), std::string_view::npos);
                auto fb = ruvia::response::text("upstream data unavailable without transformation");
                fb.status(ruvia::http_status::bad_gateway);
                req.response().set(std::move(fb));
            }
        } else if (path == "/items/7") {
            req.response().overrides().header("x-policy", "applied");
            if (const auto tenant = req.request().header("x-tenant")) {
                request_stream_builder_reply reply;
                reply.set<"path">(path);
                reply.set<"tenant">(*tenant);
                req.response().set(ruvia::response::json(reply, {.status_ = ruvia::http_status::created}));
            } else {
                req.response().set(ruvia::response::error({.status_ = ruvia::http_status::unprocessable_content, .code_ = "tenant_required", .message_ = "x-tenant is required"}));
            }
        } else if (path == "/events") {
            if (auto ev = co_await req.response().stream_sse().commit()) {
                co_await ev->write({.data_ = " caf\xc3\xa9\r\n\xf0\x9f\x98\x80\r", .event_ = "update", .id_ = "\xe2\x82\xac", .retry_ = 25ms});
                auto resumed = std::move(*ev);
                EXPECT_THROW((void)ev->write({.data_ = "moved"}), std::logic_error);
                EXPECT_THROW((void)req.response().stream_sse(), std::logic_error);
                co_await resumed.write({.id_ = std::string_view{}, .retry_ = 0ms});
                co_await std::move(resumed).finish();
            }
        } else if (path == "/events-params") {
            req.response().overrides().header("Content-Type", "Text/Event-Stream; charset=UTF-8");
            if (auto w = co_await req.response().stream().commit()) {
                co_await w->write(": keep-alive\n\n");
                co_await w->write(ruvia::format_sse_message({.data_ = "tick"}));
                co_await std::move(*w).finish();
            }
        } else if (path == "/events-end") {
            EXPECT_FALSE(co_await req.response().stream_sse({.status_ = ruvia::http_status::no_content}).commit());
        } else {
            if (auto text = co_await req.response().stream_text({.status_ = ruvia::http_status::accepted}).commit()) {
                EXPECT_THROW((void)req.response().stream_sse(), std::logic_error);
                co_await text->write("streamed-text");
                co_await std::move(*text).finish();
            }
        }
    }});
    server.append_listener(plain_cfg(port.endpoint().port()));

    std::exception_ptr err;
    try {
        co_await server.start();
        std::vector<ruvia::http_client_versions> vers{{.http2_ = false}};
#if defined(RUVIA_ENABLE_HTTP2)
        vers.push_back({.http1_ = false, .http2_ = true});
#endif
        for (const auto v : vers) {
            auto fb = unwrap_client(co_await downstream.executor().get("/preflight").configure({.versions_ = v}).send());
            EXPECT_EQ(co_await read_response_text(fb), "fallback");
            for (const auto p : {"/body", "/full"}) {
                ruvia::stop_source stop;
                break_src = stop.token();
                auto r = unwrap_client(co_await downstream.executor().get(p).configure({.versions_ = v}).send());
                EXPECT_TRUE(r.protocol_version() == (v.http2_ ? ruvia::http_protocol_version::http2 : ruvia::http_protocol_version::http11) && (!v.http1_ || r.framing() == ruvia::http_client_response_framing::chunked));
                EXPECT_EQ(co_await read_stream_at_least(r.body(), 6), "prefix");
                stop.request_stop();
                const auto end = co_await r.body().read_text({.timeout_ = 2s});
                auto ping = unwrap_client(co_await downstream.executor().get("/ping").configure({.versions_ = v}).send());
                EXPECT_TRUE(!end && is_truncation(end.error()));
                EXPECT_EQ(ping.connection_info().id_ == r.connection_info().id_, v.http2_);
                EXPECT_TRUE(unwrap_client(co_await ping.bytes()).empty());
            }
        }
        constexpr ruvia::http_client_versions h1{.http2_ = false};
        {
            auto r = unwrap_client(co_await downstream.executor().get("/proxy-fwd").configure({.versions_ = h1}).send());
            EXPECT_TRUE(r.status() == ruvia::http_status::created && r.header("x-end-to-end") == "retained" && !r.header("x-private") && r.header("trailer") == "x-checksum, x-complete" && co_await read_response_text(r) == "forwarded-body" && r.trailers().size() == 2U && r.trailer("x-checksum") == "complete" && r.trailer("x-complete") == "yes" && !r.trailer("x-private"));
            auto fixed = unwrap_client(co_await downstream.executor().get("/proxy-fwd-fixed").configure({.versions_ = h1}).send());
            EXPECT_TRUE(fixed.content_length() == 14U && fixed.framing() == ruvia::http_client_response_framing::fixed_length && !fixed.header("transfer-encoding") && !fixed.header("x-private") && co_await read_response_text(fixed) == "forwarded-body" && fixed.trailers().empty());
            auto head = unwrap_client(co_await downstream.executor().head("/proxy-fwd-fixed").configure({.versions_ = h1}).send());
            EXPECT_TRUE(head.status() == ruvia::http_status::created && head.content_length() == 14U && unwrap_client(co_await head.bytes()).empty());
            auto empty = unwrap_client(co_await downstream.executor().get("/proxy-fwd-empty").configure({.versions_ = h1}).send());
            EXPECT_TRUE(empty.status() == ruvia::http_status::no_content && empty.header("cache-control") == "no-transform" && !empty.header("content-length") && !empty.header("transfer-encoding") && unwrap_client(co_await empty.bytes()).empty());
            auto cond = unwrap_client(co_await downstream.executor().get("/proxy-fwd-cond").configure({.versions_ = h1}).set_header("if-none-match", "\"fixed\"").send());
            EXPECT_TRUE(cond.status() == ruvia::http_status::not_modified && cond.header("etag") == "\"fixed\"" && cond.content_length() == 14U && unwrap_client(co_await cond.bytes()).empty());
#if defined(RUVIA_ENABLE_HTTP2)
            auto mux = unwrap_client(co_await downstream.executor().get("/proxy-fwd-mux").configure({.versions_ = h1}).send());
            EXPECT_EQ(mux.header("Via"), "2.0 ruvia");
            EXPECT_TRUE(!mux.content_length() && mux.header("trailer") == "x-checksum" && mux.framing() == ruvia::http_client_response_framing::chunked && co_await read_response_text(mux) == "forwarded-body" && mux.trailer("x-checksum") == "complete");
#endif
        }
        for (const auto p : {"/gz-proxy", "/gz-taken"}) {
            auto rej = unwrap_client(co_await raw_down.executor().get(p).set_header("accept-encoding", "gzip").send());
            EXPECT_TRUE(rej.status() == ruvia::http_status::bad_gateway && co_await read_response_text(rej) == "upstream data unavailable without transformation");
        }
        auto raw = unwrap_client(co_await raw_down.executor().get("/gz-raw").set_header("accept-encoding", "gzip").send());
        EXPECT_TRUE(raw.status() == ruvia::http_status::ok && raw.header("cache-control") == "public, no-transform" && raw.header("content-encoding") == "gzip" && co_await read_response_text(raw) == gzip_body);
        auto gz_head = unwrap_client(co_await raw_down.executor().head("/gz-proxy").set_header("accept-encoding", "gzip").send());
        auto dec = unwrap_client(co_await upstream.executor().get("/gz-src").set_header("accept-encoding", "gzip").send());
        EXPECT_TRUE(gz_head.status() == ruvia::http_status::ok && unwrap_client(co_await gz_head.bytes()).empty() && !dec.header("content-encoding").has_value() && co_await read_response_text(dec) == "plain representation");

        if (auto op = unwrap_client(co_await upstream.executor().connect("policy.test:443").open()); auto* t = op.tunnel()) {
            check_client(co_await t->stream().write("policy"));
            check_client(co_await t->stream().finish());
            EXPECT_TRUE(t->status().value() == 200 && t->header("x-tunnel-policy") == "applied" && co_await read_all_text(t->stream()) == "policy");
        } else {
            ADD_FAILURE();
        }
        auto created = unwrap_client(co_await upstream.executor().get("/items/7").set_header("x-tenant", "acme").send());
        EXPECT_TRUE(created.status() == ruvia::http_status::created && created.header("content-type") == "application/json" && created.header("x-policy") == "applied" && co_await read_response_text(created) == R"({"path":"/items/7","tenant":"acme"})");
        auto refused = unwrap_client(co_await upstream.executor().get("/items/7").send());
        const auto rb = co_await read_response_text(refused);
        EXPECT_TRUE(refused.status() == ruvia::http_status::unprocessable_content && refused.header("content-type") == "application/problem+json" && refused.header("x-policy") == "applied" && rb.find(R"("status":422)") != std::string::npos && rb.find(R"("detail":"x-tenant is required","code":"tenant_required")") != std::string::npos);

        auto text = unwrap_client(co_await upstream.executor().get("/text").send());
        EXPECT_TRUE(text.status() == ruvia::http_status::accepted && text.header("content-type") == "text/plain; charset=UTF-8" && text.header("x-content-type-options") == "nosniff" && co_await read_response_text(text) == "streamed-text");
        auto ev = unwrap_client(co_await upstream.executor().get("/events").send());
        EXPECT_TRUE(ev.header("content-type") == "text/event-stream" && ev.header("cache-control") == "no-cache" && co_await read_response_text(ev) == "event: update\nid: \xe2\x82\xac\nretry: 25\ndata:  caf\xc3\xa9\ndata: \xf0\x9f\x98\x80\ndata: \n\nid:\nretry: 0\n\n");
        auto param = unwrap_client(co_await upstream.executor().get("/events-params").send());
        auto end = unwrap_client(co_await upstream.executor().get("/events-end").send());
        EXPECT_TRUE(param.header("content-type") == "Text/Event-Stream; charset=UTF-8" && co_await read_response_text(param) == ": keep-alive\n\ndata: tick\n\n" && end.status() == ruvia::http_status::no_content && unwrap_client(co_await end.bytes()).empty());
    } catch (...) {
        err = std::current_exception();
    }
    co_await raw_down.shutdown();
    co_await downstream.shutdown();
    co_await upstream.shutdown();
#if defined(RUVIA_ENABLE_HTTP2)
    co_await mux_up.shutdown();
#endif
    co_await server.shutdown();
    if (err) {
        std::rethrow_exception(err);
    }
}

#if defined(RUVIA_ENABLE_HTTP2)
ruvia::task<void> run_blocked_pipe_shutdown(asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) {
    std::string payload(65536, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>('A' + (i / 257) % 23);
    }
    ruvia::test::tcp_port_reservation port(io);
    ruvia::worker_signal head_seen(worker), peer_done(worker);
    std::binary_semaphore ready(0), pool_stopped(0);
    std::exception_ptr peer_err, err;
    const auto origin = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
    ruvia::http_client upstream(loop, {.base_url_ = origin, .versions_ = {.http2_ = false}});
    ruvia::http_server server(loop, {.request_stream_ = [&upstream, &payload](ruvia::request_stream& req) -> ruvia::task<void> {
        if (req.request().path() == "/source") {
            const auto len = std::to_string(payload.size());
            const std::array fields{ruvia::http_header_view{"content-length", len}};
            auto writer = co_await req.response().stream({.headers_ = fields}).commit();
            if (!writer) {
                co_return;
            }
            co_await writer->write(payload);
            co_await std::move(*writer).finish();
        } else {
            auto r = unwrap_client(co_await upstream.executor().get("/source").send());
            check_client(co_await r.pipe_to(req));
        }
    }});
    server.append_listener(plain_cfg(port.endpoint().port()));
    const auto ep = port.endpoint();
    std::thread peer([&, ep] {
        ready.acquire();
        try {
            asio::io_context pio;
            asio::ip::tcp::socket sock(pio);
            sock.connect(ep);
            const auto dl = std::chrono::steady_clock::now() + 5s;
            std::string wire = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 0, 0, std::string_view("\0\4\0\0\0\0", 6));
            ruvia::test::append_frame(wire, ruvia::http2_frame_type::headers, 5, 1, "\x82\x86\x01\x09localhost\x04\x06/proxy");
            asio::write(sock, asio::buffer(wire));
            for (;;) {
                const auto f = ruvia::test::read_frame(sock, dl);
                if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::settings) && (f.header_.flags_ & 1U) == 0) {
                    wire.clear();
                    ruvia::test::append_frame(wire, ruvia::http2_frame_type::settings, 1, 0, {});
                    asio::write(sock, asio::buffer(wire));
                }
                if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::headers) && f.header_.stream_id_ == 1) {
                    EXPECT_EQ(f.header_.flags_ & 1U, 0U);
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
            asio::write(sock, asio::buffer(wire));
            std::string recv;
            bool reset = false;
            for (;;) {
                const auto f = ruvia::test::read_frame(sock, dl);
                if (f.header_.stream_id_ != 1) {
                    continue;
                }
                if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::data)) {
                    auto c = std::string_view(f.payload_);
                    if ((f.header_.flags_ & 8U) != 0) {
                        const auto pad = static_cast<unsigned char>(c.front());
                        c.remove_prefix(1);
                        c.remove_suffix(pad);
                    }
                    recv.append(c);
                    if ((f.header_.flags_ & 1U) != 0) {
                        break;
                    }
                } else if (f.header_.type_ == static_cast<std::uint8_t>(ruvia::http2_frame_type::rst_stream)) {
                    reset = true;
                    break;
                }
            }
            EXPECT_TRUE(!recv.empty() && recv.size() <= payload.size() && recv == payload.substr(0, recv.size()) && (reset || recv == payload));
        } catch (...) {
            peer_err = std::current_exception();
        }
        asio::post(io, [&] {
            head_seen.notify();
            peer_done.notify();
        });
    });
    bool r_sent = false, s_sent = false;
    try {
        co_await server.start();
        ready.release();
        r_sent = true;
        co_await head_seen.wait();
        co_await upstream.shutdown();
        pool_stopped.release();
        s_sent = true;
        co_await peer_done.wait();
    } catch (...) {
        err = std::current_exception();
    }
    if (!r_sent) {
        ready.release();
    }
    if (!s_sent) {
        pool_stopped.release();
    }
    co_await upstream.shutdown();
    co_await server.shutdown();
    peer.join();
    if (err) {
        std::rethrow_exception(err);
    }
    if (peer_err) {
        std::rethrow_exception(peer_err);
    }
}
#endif

TEST(Ruvia, request_stream_tunnel_and_response_pipe_operation_options_bound_each_wait) {
    run_with_prep<&run_stream_tunnel_and_pipe_bounds>();
}
TEST(Ruvia, duplex_proxy_forwards_early_responses_and_joins_interrupted_uploads) {
    run_io_loop<&run_duplex_proxy>();
}
TEST(Ruvia, proxy_max_forwards_is_controlled_by_the_received_request) {
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref&) -> ruvia::task<void> {
        unsigned forwarded = 0;
        co_await with_h1_server(io, loop, {.request_stream_ = [&forwarded](ruvia::request_stream& req) -> ruvia::task<void> {
            ++forwarded;
            const auto& received = req.request();
            EXPECT_NE(received.unique_header("Max-Forwards").status_, ruvia::unique_lookup_status::repeated);
            req.response().set(ruvia::response::text(std::string(received.method()) + ":" + std::string(received.header("Max-Forwards").value_or("absent"))));
            co_return;
        }},
            {}, [&io, &loop, &forwarded](ruvia::http_client& upstream, const asio::ip::tcp::endpoint&, ruvia::http_server&) {
            return with_h1_server(io, loop, {.request_stream_ = [&upstream](ruvia::request_stream& req) -> ruvia::task<void> {
                auto outgoing = upstream.executor().request(req.request().path() == "/rewrite" ? "GET" : req.request().method(), "/");
                outgoing.set_header("mAx-fOrWaRdS", "17");
                check_client(co_await std::move(outgoing).proxy_to(req, {.content_length_ = ruvia::http_content_length(0)}));
            }},
                {}, [&io, &forwarded](ruvia::http_client& client, const asio::ip::tcp::endpoint& endpoint, ruvia::http_server&) -> ruvia::task<void> {
                const auto send = client.executor().with_options({.timeout_ = 5s});
                auto options = unwrap_client(co_await send.options("/").set_header("Max-Forwards", "000").send());
                EXPECT_EQ(options.status(), ruvia::http_status::no_content);
                auto trace = unwrap_client(co_await send.request("TRACE", "/").set_header("Max-Forwards", "0").send());
                EXPECT_EQ(trace.status(), ruvia::http_status::forbidden);
                EXPECT_EQ(co_await read_response_text(trace), "");
                for (const auto fields : {"+1", "1, 2", "1\r\nmax-forwards: 2"}) {
                    const auto wire = std::string("OPTIONS / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nMax-Forwards: ") + fields + "\r\n\r\n";
                    const auto reply = co_await raw_tcp_exchange(io, endpoint, wire);
                    EXPECT_TRUE(reply.starts_with("HTTP/1.1 400 ")) << reply;
                }
                // A gateway with no knowledge of origin support must not forward
                // early data. Even invalid and repeated markers count as "1".
                for (const auto fields : {"1", "0", "", "invalid\r\neArLy-DaTa: 0"}) {
                    const auto wire = std::string("GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nEarly-Data: ") + fields + "\r\n\r\n";
                    const auto reply = co_await raw_tcp_exchange(io, endpoint, wire);
                    EXPECT_TRUE(reply.starts_with("HTTP/1.1 425 ")) << reply;
                }
                const auto rejected = co_await raw_tcp_exchange(io, endpoint, "POST / HTTP/1.1\r\nHost: localhost\r\nConnection: Early-Data\r\nEarly-Data: 1\r\nExpect: 100-continue\r\nContent-Length: 5\r\n\r\n");
                EXPECT_TRUE(rejected.starts_with("HTTP/1.1 425 ")) << rejected;
                EXPECT_NE(rejected.find("Connection: close\r\n"), std::string::npos);
                EXPECT_EQ(forwarded, 0U);

                auto last = unwrap_client(co_await send.options("/").set_header("Max-Forwards", "1").send());
                EXPECT_EQ(co_await read_response_text(last), "OPTIONS:0");
                auto next = unwrap_client(co_await send.request("TRACE", "/").set_header("Max-Forwards", "0005").send());
                EXPECT_EQ(co_await read_response_text(next), "TRACE:4");
                auto huge = unwrap_client(co_await send.options("/").set_header("Max-Forwards", "18446744073709551616").send());
                EXPECT_EQ(co_await read_response_text(huge), "OPTIONS:18446744073709551615");
                auto absent = unwrap_client(co_await send.options("/").send());
                EXPECT_EQ(co_await read_response_text(absent), "OPTIONS:absent");
                auto rewritten = unwrap_client(co_await send.options("/rewrite").set_header("Max-Forwards", "3").send());
                EXPECT_EQ(co_await read_response_text(rewritten), "GET:2");
                auto other = unwrap_client(co_await send.get("/").set_header("Max-Forwards", "0").send());
                EXPECT_EQ(co_await read_response_text(other), "GET:17");
                EXPECT_EQ(forwarded, 6U);
            });
        });
    });
}

TEST(Ruvia, response_pipe_strips_request_only_fields_and_preserves_received_products) {
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        constexpr std::string_view wire = "HTTP/1.1 200 OK\r\nFoRwArDeD: for=192.0.2.1\r\nEarly-Data: 1\r\nVia: 2.0 [2001:db8::7]:8080 (build, 7)\r\nCache-Control: max-age=\"60\"\r\nServer: legacy/\r\nAuthentication-Info: nextnonce = \"one,two\"\r\nProxy-Authentication-Info: qop=auth\r\nTransfer-Encoding: chunked\r\nTrailer: Forwarded, Early-Data, X-Checksum, Authentication-Info\r\nConnection: close\r\n\r\n2\r\nok\r\n0\r\nForwarded: for=unknown\r\nearly-data: 1\r\nX-Checksum: verified\r\nAuthentication-Info: , qop = auth,,\r\n\r\n";
        constexpr std::string_view challenge = "HTTP/1.1 401 Unauthorized\r\ndAtE: Sun, 06 Nov 1994 08:49:37 GMT\r\nWWW-Authenticate: , Basic realm = \"one,two\",,\r\nAllow: , GET,, HEAD,\r\nContent-Encoding: , example,,\r\nVary: , Origin,,\r\nContent-Length: 3\r\nConnection: close\r\n\r\nraw";
        ruvia::http_client_test::scripted_head_peer peer(io, worker, {wire, challenge});
        const auto url = peer.url();
        ruvia::http_client upstream(loop, {.base_url_ = url, .decode_content_ = false, .versions_ = {.http2_ = false}});
        std::exception_ptr failure;
        peer.start();
        try {
            co_await with_h1_server(io, loop, {.request_stream_ = [&upstream](ruvia::request_stream& req) -> ruvia::task<void> {
                auto response = unwrap_client(co_await upstream.executor().get("/").send());
                const std::array stale{ruvia::http_header_view{"Date", "Thu, 01 Jan 1970 00:00:00 GMT"}};
                (void)req.response().stream({.headers_ = stale});
                check_client(co_await response.pipe_to(req));
            }},
                {}, [](ruvia::http_client& client, const asio::ip::tcp::endpoint&, ruvia::http_server&) -> ruvia::task<void> {
                const auto before = std::time(nullptr);
                auto response = unwrap_client(co_await client.executor().get("/").send());
                const auto date = ruvia::parse_http_date(response.unique_header("Date").value_);
                EXPECT_TRUE(date && *date >= before && *date <= std::time(nullptr));
                EXPECT_FALSE(response.header("Forwarded"));
                EXPECT_FALSE(response.header("Early-Data"));
                EXPECT_EQ(via_chain(response), (std::vector<std::string_view>{"2.0 [2001:db8::7]:8080 (build, 7)", "1.1 ruvia"}));
                EXPECT_EQ(response.header("Cache-Control"), R"(max-age="60")");
                EXPECT_EQ(response.header("Server"), "legacy/");
                EXPECT_EQ(response.header("Authentication-Info"), R"(nextnonce = "one,two")");
                EXPECT_FALSE(response.header("Proxy-Authentication-Info"));
                EXPECT_EQ(response.header("Trailer"), "X-Checksum, Authentication-Info");
                EXPECT_EQ(co_await read_response_text(response), "ok");
                EXPECT_FALSE(response.trailer("Forwarded"));
                EXPECT_FALSE(response.trailer("Early-Data"));
                EXPECT_EQ(response.trailer("X-Checksum"), "verified");
                EXPECT_EQ(response.trailer("Authentication-Info"), ", qop = auth,,");

                auto auth = unwrap_client(co_await client.executor().get("/").set_header("Accept-Encoding", "example").configure({.decode_content_ = false}).send());
                EXPECT_EQ(auth.status(), ruvia::http_status::unauthorized);
                EXPECT_EQ(auth.unique_header("Date").value_, "Sun, 06 Nov 1994 08:49:37 GMT");
                EXPECT_EQ(auth.header("WWW-Authenticate"), ", Basic realm = \"one,two\",,");
                EXPECT_EQ(auth.header("Allow"), ", GET,, HEAD,");
                EXPECT_EQ(auth.header("Content-Encoding"), ", example,,");
                EXPECT_EQ(auth.header("Vary"), "Origin, Accept-Encoding");
                EXPECT_EQ(co_await read_response_text(auth), "raw");
            });
        } catch (...) {
            failure = std::current_exception();
            peer.stop();
        }
        co_await upstream.shutdown();
        co_await peer.wait();
        if (failure) {
            std::rethrow_exception(failure);
        }
        for (const auto& request : peer.requests_) {
            EXPECT_EQ(request.find("Via:"), std::string::npos);
        }
    });
}

TEST(Ruvia, prepared_responses_cannot_be_submitted_by_a_later_request) {
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref&) -> ruvia::task<void> {
        std::optional<ruvia::prepared_response<false>> buffered;
        std::optional<ruvia::prepared_response<true>> streamed;
        (void)co_await with_multi_proto_server(io, loop, {.request_stream_ = [&buffered, &streamed](ruvia::request_stream& req) -> ruvia::task<void> {
            auto output = req.response();
            if (req.request().path() == "/prepare") {
                auto body = output.prepare("previous");
                auto head = output.prepare_stream();
                if (!body || !head) {
                    throw std::runtime_error("valid response preparation failed");
                }
                buffered.emplace(std::move(*body));
                streamed.emplace(std::move(*head));
                output.set(ruvia::response::text("prepared"));
                co_return;
            }
            if (!buffered || !streamed) {
                throw std::logic_error("missing previous request candidates");
            }
            EXPECT_THROW((void)output.send(std::move(*buffered)), std::logic_error);
            EXPECT_THROW((void)output.commit(std::move(*streamed)), std::logic_error);
            output.set(ruvia::response::text("current"));
        }},
            false, 3s, [](ruvia::http_server&, auto, ruvia::http_client& client, const client_target& target) -> ruvia::task<void> {
            SCOPED_TRACE(target.label_);
            auto first = unwrap_client(co_await client.executor().get("/prepare").send());
            EXPECT_EQ(co_await read_response_text(first), "prepared");
            auto second = unwrap_client(co_await client.executor().get("/submit").send());
            EXPECT_EQ(co_await read_response_text(second), "current");
        });
    });
}

TEST(Ruvia, response_options_preserve_forwarded_expiry_and_cookie_fields) {
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref&) -> ruvia::task<void> {
        static constexpr std::string_view first = "id=; Path=/; Max-Age=0";
        static constexpr std::string_view last = "id=; Path=/app; Expires=Thu, 01-Jan-1970 00:00:00 GMT";
        (void)co_await with_multi_proto_server(io, loop, {.request_stream_ = [](ruvia::request_stream& req) -> ruvia::task<void> {
            auto output = req.response();
            ruvia::response_headers fields;
            fields.forward("Expires", "@");
            fields.forward("Set-Cookie", first);
            fields.forward("Set-Cookie", "id=; Path=/old; Max-Age=0");
            fields.forward("Set-Cookie", last);
            const auto cookie = ruvia::parse_set_cookie(fields[2].value());
            if (!cookie) {
                ADD_FAILURE() << "Invalid upstream Set-Cookie field";
                co_return;
            }
            const auto rewritten = cookie->rewrite({.path_ = "/new"});
            if (!rewritten) {
                ADD_FAILURE() << "Set-Cookie rewrite failed: " << testing::PrintToString(rewritten.error());
                co_return;
            }
            fields.replace_at(2, "Set-Cookie", *rewritten);
            fields.forward("X-Source", "upstream");
            if (req.tunnel_requested()) {
                fields.append("Connection", "close");
                auto rejected = co_await req.try_accept_tunnel({.headers_ = fields});
                EXPECT_FALSE(rejected);
                EXPECT_FALSE(output.committed());
                fields.erase("Connection");
                auto accepted = co_await req.try_accept_tunnel({.headers_ = fields});
                if (!accepted) {
                    ADD_FAILURE() << "Tunnel response rejected: " << testing::PrintToString(accepted.error());
                    co_return;
                }
                co_await echo_tunnel(accepted->tunnel());
                co_return;
            }
            if (req.request().path() == "/invalid") {
                fields.set("Expires", "@");
                const auto rejected = output.prepare_stream({.headers_ = fields});
                EXPECT_TRUE(!rejected && rejected.error() == ruvia::http_response_head_error::invalid_message);
                EXPECT_FALSE(output.prepare({.status_ = ruvia::http_status::method_not_allowed}));
                EXPECT_FALSE(output.prepare_stream({.status_ = ruvia::http_status::partial_content}));
                fields.clear();
                fields.forward("X-Large", std::string(ruvia::max_http_header_bytes, 'x'));
                EXPECT_FALSE(output.prepare({.headers_ = fields}));
                EXPECT_FALSE(output.prepare_stream({.headers_ = fields}));
                EXPECT_FALSE(output.committed());
                (void)co_await output.send(ruvia::response::text("fallback", {.status_ = ruvia::http_status::bad_gateway}));
                co_return;
            }
            if (req.request().path() == "/buffered") {
                fields.set("x-source", "gateway");
                auto prepared = output.prepare("buffered body", {.headers_ = fields});
                fields.clear();
                if (!prepared) {
                    ADD_FAILURE() << "Buffered response rejected: " << testing::PrintToString(prepared.error());
                    co_return;
                }
                EXPECT_TRUE(co_await output.send(std::move(*prepared)));
                co_return;
            }
            auto prepared = output.prepare_stream({.headers_ = fields});
            fields.clear();
            if (!prepared) {
                ADD_FAILURE() << "Stream response rejected: " << testing::PrintToString(prepared.error());
                co_return;
            }
            auto committed = co_await output.commit(std::move(*prepared));
            if (!committed) {
                ADD_FAILURE() << "Stream commit failed: " << testing::PrintToString(committed.error());
                co_return;
            }
            if (!*committed) {
                ADD_FAILURE() << "Stream closed before writing the body";
                co_return;
            }
            auto& writer = **committed;
            co_await writer.write("streamed body");
            co_await std::move(writer).finish();
        }},
            false, 3s, [](ruvia::http_server&, auto, ruvia::http_client& client, const client_target& target) -> ruvia::task<void> {
            for (const bool buffered : {false, true}) {
                SCOPED_TRACE(target.label_);
                SCOPED_TRACE(buffered);
                auto response = unwrap_client(co_await client.executor().get(buffered ? "/buffered" : "/streamed").send());
                EXPECT_EQ(response.status(), ruvia::http_status::ok);
                EXPECT_EQ(response.header("Expires"), "@");
                EXPECT_EQ(response.header("X-Source"), buffered ? "gateway" : "upstream");
                std::vector<std::string_view> cookies;
                for (const auto& field : response.headers()) {
                    if (ruvia::http_ascii_equals_ignore_case(field.name(), "Set-Cookie")) {
                        cookies.push_back(field.value());
                    }
                }
                EXPECT_EQ(cookies, (std::vector<std::string_view>{first, "id=; Path=/new; Expires=Thu, 01 Jan 1970 00:00:00 GMT", last}));
                EXPECT_EQ(co_await read_response_text(response), buffered ? "buffered body" : "streamed body");
            }
            auto fallback = unwrap_client(co_await client.executor().get("/invalid").send());
            EXPECT_EQ(fallback.status(), ruvia::http_status::bad_gateway);
            EXPECT_FALSE(fallback.header("Set-Cookie"));
            EXPECT_EQ(co_await read_response_text(fallback), "fallback");
            auto connected = unwrap_client(co_await client.executor().connect("headers.test:443").open());
            if (auto* tunnel = connected.tunnel()) {
                EXPECT_EQ(tunnel->header("Expires"), "@");
                check_client(co_await tunnel->stream().write("echo"));
                check_client(co_await tunnel->stream().finish());
                EXPECT_EQ(co_await read_all_text(tunnel->stream()), "echo");
            } else {
                ADD_FAILURE() << target.label_;
            }
        });
    });
}

TEST(Ruvia, forwarded_response_options_preserve_validation_boundaries) {
    for (const auto field : {
             ruvia::http_header_view{"Connection", "close"},
             ruvia::http_header_view{"Transfer-Encoding", "chunked"},
             ruvia::http_header_view{"Bad Name", "value"},
             ruvia::http_header_view{"X-Invalid", "bad\rvalue"},
         }) {
        SCOPED_TRACE(field.name());
        ruvia::response_headers fields;
        fields.forward(field.name(), field.value());
        EXPECT_THROW((void)ruvia::response::body({.headers_ = fields}), std::invalid_argument);
    }
    ruvia::response_headers fields;
    fields.forward("Content-Length", "5");
    fields.append("content-length", "6");
    EXPECT_THROW((void)ruvia::response::body({.headers_ = fields}), std::invalid_argument);
    fields.clear();
    fields.forward("Expires", "@");
    fields.append("Set-Cookie", "local=; Max-Age=0");
    EXPECT_THROW((void)ruvia::response::body({.headers_ = fields}), std::invalid_argument);
    fields.erase("set-cookie");
    fields.forward("Location", "/upstream");
    EXPECT_THROW((void)ruvia::response::redirect({.location_ = "/local"}, {.headers_ = fields}), std::invalid_argument);
}

TEST(Ruvia, response_pipe_truncation_forwarding_builders_and_sse) {
    run_io_loop<&run_pipe_forwarding_builders_and_sse>();
}
#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, response_pipe_retains_blocked_body_when_upstream_pool_shuts_down) {
    ruvia::test::run_on_loop([](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& w) {
        return run_blocked_pipe_shutdown(io, loop, w);
    });
}
#endif

}  // namespace request_stream_pipe_test
