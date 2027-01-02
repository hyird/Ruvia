#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio.hpp>
#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "content_decoding_fixture.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_client.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/operation_options.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "web/client/http_client_fixture.h"
#include "worker_task_fixture.h"

namespace client_tunnel_stream_tests {
using namespace std::chrono_literals;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

struct tunnel_obs final {
    std::mutex mutex_;
    std::string bytes_{};
    std::atomic<bool> finish_first_{}, eof_{}, reset_seen_{};
    [[nodiscard]] std::string received() {
        std::lock_guard lock(mutex_);
        return bytes_;
    }
};

class client_tunnel_routes final {
public:
    static void routes(ruvia::routes& r) {
        r.connect("client-target.test:443", &client_tunnel_routes::echo);
        r.connect_protocol("test-protocol", "/tunnel", &client_tunnel_routes::echo);
        const ruvia::http_tunnel_route_config capsule_route{.datagrams_ = true};
        r.connect_protocol("test-capsules", "/capsules", &client_tunnel_routes::capsules, capsule_route);
        r.connect_protocol("test-no-datagrams", "/no-datagrams", &client_tunnel_routes::no_datagrams);
        r.get("/sibling", &client_tunnel_routes::sibling);
    }

private:
    ruvia::task<void> echo(ruvia::upgraded_context& c, ruvia::http_tunnel& tunnel) {
        auto& o = c.worker_state<tunnel_obs>();
        {
            std::lock_guard lock(o.mutex_);
            o.bytes_.clear();
        }
        o.eof_ = false;
        if (o.finish_first_) {
            check_client(co_await tunnel.write("greeting"));
            check_client(co_await tunnel.finish());
            ruvia::stop_source stop;
            auto pending = tunnel.finish({.stop_token_ = stop.token()});
            stop.request_stop();
            const auto cancelled = co_await std::move(pending);
            EXPECT_TRUE(!cancelled && cancelled.error() == std::errc::operation_canceled);
            const auto expired = co_await tunnel.finish({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})});
            EXPECT_TRUE(!expired && expired.error() == std::errc::timed_out);
            check_client(co_await tunnel.finish());
        }
        for (;;) {
            const auto chunk = co_await tunnel.read();
            if (!chunk) {
                // The client aborts one stream after receiving our FIN.
                EXPECT_TRUE(o.finish_first_ && chunk.error() == std::errc::connection_reset) << chunk.error();
                o.reset_seen_ = tunnel.aborted() && !tunnel.connected();
                const auto finished = co_await tunnel.finish();
                EXPECT_TRUE(!finished && finished.error() == std::errc::operation_canceled);
                co_return;
            }
            if (!*chunk) {
                o.eof_ = true;
                if (!o.finish_first_) {
                    check_client(co_await tunnel.finish());
                }
                co_return;
            }
            {
                std::lock_guard lock(o.mutex_);
                o.bytes_.append(reinterpret_cast<const char*>((*chunk)->data()), (*chunk)->size());
            }
            if (!o.finish_first_) {
                check_client(co_await tunnel.write(**chunk));
            }
        }
    }
    ruvia::task<void> capsules(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
        auto stream = tunnel.capsules();
        for (;;) {
            const auto cap = co_await stream.read();
            if (!cap) {
                // The client can drop an open capsule stream or shut down its owner.
                EXPECT_TRUE(cap.error() == std::errc::connection_reset || cap.error() == asio::error::eof) << cap.error();
                co_return;
            }
            if (!*cap) {
                check_client(co_await stream.finish());
                co_return;
            }
            check_client(co_await stream.write((*cap)->type(), (*cap)->text()));
        }
    }
    ruvia::task<void> no_datagrams(ruvia::upgraded_context&, ruvia::http_tunnel& tunnel) {
        unsigned rejected = 0;
        const auto check = [&](auto fn) {
            try {
                (void)fn();
            } catch (const std::logic_error&) {
                ++rejected;
            }
        };
        check([&] {
            return tunnel.datagrams();
        });
        check([&] {
            return tunnel.udp();
        });
        check([&] {
            return tunnel.capsules();
        });
        check_client(co_await tunnel.write(rejected == 3 ? std::string_view("rejected") : std::string_view("accepted")));
        check_client(co_await tunnel.finish());
    }
    ruvia::task<ruvia::http_response> sibling(ruvia::buffered_context&) {
        co_return ruvia::response::text("sibling");
    }
};

[[nodiscard]] ruvia::http_client_config h2_cfg(std::string_view url) {
    return {.base_url_ = std::string(url), .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = 5s, .max_response_bytes_ = 16384, .versions_ = {.http1_ = false}};
}

ruvia::task<std::string> get_text(ruvia::http_executor origin, std::string_view path) {
    auto resp = unwrap_client(co_await origin.get(path).send());
    const auto b = unwrap_client(co_await resp.bytes());
    co_return std::string(b.text());
}

[[nodiscard]] ruvia::http_client_tunnel require_tunnel(ruvia::http_client_tunnel_result result) {
    if (!result.tunnel()) {
        throw std::runtime_error("CONNECT rejected");
    }
    return std::move(*result.tunnel());
}

using ruvia::http_client_test::http_client_pool_test::scripted_origin;

template <typename cb_type>
asio::awaitable<void> serve_h2_connect_peer(scripted_origin& origin, cb_type on_event) {
    auto socket = co_await origin.acceptor().async_accept(asio::use_awaitable);
    auto watch = origin.watch_scoped(socket);
    auto conn = ruvia::http2_connection::server();
    std::array<char, 16384> in{};
    std::string out;
    bool done = false;
    for (;;) {
        if (conn.wants_write()) {
            ruvia::test::drain_output(conn, out);
            co_await asio::async_write(socket, asio::buffer(out), asio::use_awaitable);
        }
        if (done) {
            co_return;
        }
        const auto count = co_await socket.async_read_some(asio::buffer(in), asio::use_awaitable);
        if (conn.feed(std::string_view(in.data(), count)) != ruvia::http2_feed_status::accepted) {
            throw std::runtime_error("HTTP/2 CONNECT peer rejected input");
        }
        while (auto ev = conn.next_event()) {
            if (auto* head = ev->request_head()) {
                ruvia::http_response ok;
                ok.status(ruvia::http_status::ok);
                ok.header("capsule-protocol", "?1");
                if (!conn.submit_connect_response_head(head->stream_id(), ok)) {
                    throw std::runtime_error("HTTP/2 CONNECT response rejected");
                }
            }
            done = on_event(conn, *ev) || done;
        }
    }
}

TEST(Ruvia, http2_client_tunnel_and_capsule_lifecycle) {
    tunnel_obs obs;
    ruvia::test::standalone_server_runner server([&](ruvia::router& router) {
        router.bind_worker_state(obs);
        router.controller<client_tunnel_routes>();
    });
    ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
        std::optional<ruvia::http_client_tunnel> retained_tunnel;
        std::optional<ruvia::http_capsule> retained_capsule;
        std::unique_ptr<ruvia::task<tl::expected<void, std::error_code>>> cold_write;
        std::exception_ptr err;
        {
            const std::string url = "http://127.0.0.1:" + std::to_string(server.endpoint().port());
            ruvia::http_client client(loop, h2_cfg(url));
            const auto origin = client.executor();
            try {
                // 1. CONNECT & extended CONNECT: cold input ownership, duplex, half-close, abort, sibling survival.
                for (unsigned round = 0; round != 4; ++round) {
                    obs.finish_first_ = round >= 2;
                    std::string auth(round == 1 ? "proxy.test" : "client-target.test:443");
                    auto cold = origin.connect(auth).protocol(round == 1 ? "test-protocol" : "").target(round == 1 ? "/tunnel" : "").open();
                    auth.assign("mutated");
                    auto tunnel = require_tunnel(unwrap_client(co_await std::move(cold)));
                    EXPECT_TRUE(tunnel.status() == ruvia::http_status::ok && !tunnel.header("content-length"));
                    EXPECT_TRUE(tunnel.stream().connected() && !tunnel.stream().aborted() && tunnel.stream().worker().id() == worker.id());
                    std::string echoed;
                    const auto read_all = [](ruvia::http_client_tunnel& t, std::string& out) -> ruvia::task<void> {
                        while (auto b = unwrap_client(co_await t.stream().read())) {
                            out.append(reinterpret_cast<const char*>(b->data()), b->size());
                        }
                    };
                    if (obs.finish_first_) {
                        co_await read_all(tunnel, echoed);
                        EXPECT_EQ(echoed, "greeting");
                    }
                    if (round == 3) {
                        auto late_read = tunnel.stream().read();
                        tunnel.stream().abort();
                        EXPECT_TRUE(tunnel.stream().aborted() && !tunnel.stream().connected());
                        const auto aborted = co_await std::move(late_read);
                        EXPECT_TRUE(!aborted && aborted.error() == std::errc::operation_canceled);
                        EXPECT_FALSE((co_await tunnel.stream().write("late")).has_value());
                        EXPECT_EQ(co_await get_text(origin, "/sibling"), "sibling");
                        retained_tunnel.emplace(std::move(tunnel));
                        continue;
                    }
                    const std::string payload(100003, 't');
                    ruvia::task_group readers(worker);
                    if (!obs.finish_first_) {
                        readers.spawn(read_all(tunnel, echoed));
                    }
                    std::exception_ptr write_failure;
                    try {
                        for (std::size_t off = 0; off != payload.size();) {
                            const auto n = (std::min<std::size_t>)(16384, payload.size() - off);
                            auto out = off == 0 ? tunnel.stream().write(std::vector<std::byte>(n, std::byte{'t'})) : tunnel.stream().write(std::string_view(payload).substr(off, n));
                            (void)tunnel.stream().finish();
                            check_client(co_await std::move(out));
                            off += n;
                        }
                        check_client(co_await tunnel.stream().finish());
                    } catch (...) {
                        write_failure = std::current_exception();
                        tunnel.stream().abort();
                    }
                    co_await readers.join();
                    if (write_failure) {
                        std::rethrow_exception(write_failure);
                    }
                    if (!obs.finish_first_) {
                        EXPECT_EQ(echoed, payload);
                        EXPECT_EQ(tunnel.stream().bytes_sent(), payload.size());
                        EXPECT_EQ(tunnel.stream().bytes_received(), payload.size());
                    }
                    EXPECT_TRUE(co_await get_text(origin, "/sibling") == "sibling" && obs.received() == payload && obs.eof_);
                }
                // 2. Capsule stream binary/empty/cold-copy + non-datagram route rejection + owner destruction.
                {
                    auto tunnel = require_tunnel(unwrap_client(co_await origin.connect("proxy.test").protocol("test-capsules").target("/capsules").open({.max_chunk_bytes_ = 1024})));
                    EXPECT_EQ(tunnel.header("Capsule-Protocol"), std::string_view("?1"));
                    {
                        [[maybe_unused]] auto pending = tunnel.stream().write("raw");
                        EXPECT_THROW((void)tunnel.stream().capsules(), std::logic_error);
                    }
                    auto stream = tunnel.stream().capsules();
                    std::string bytes(4099, 'c');
                    auto w = stream.write(0x123456789ULL, bytes);
                    bytes.assign("mutated");
                    check_client(co_await std::move(w));
                    retained_capsule = unwrap_client(co_await stream.read());
                    EXPECT_TRUE(retained_capsule && retained_capsule->type() == 0x123456789ULL && retained_capsule->text() == std::string(4099, 'c'));
                    check_client(co_await stream.write(0, ""));
                    const auto empty = unwrap_client(co_await stream.read());
                    EXPECT_TRUE(empty && empty->type() == 0 && empty->text().empty());
                    check_client(co_await stream.finish());
                    EXPECT_FALSE(unwrap_client(co_await stream.read()).has_value());
                    auto late_read = stream.read();
                    stream.abort();
                    const auto aborted = co_await std::move(late_read);
                    EXPECT_TRUE(!aborted && aborted.error() == std::errc::operation_canceled);
                    const auto finished = co_await stream.finish();
                    EXPECT_TRUE(!finished && finished.error() == std::errc::operation_canceled);
                }
                {
                    auto plain = require_tunnel(unwrap_client(co_await origin.connect("proxy.test").protocol("test-no-datagrams").target("/no-datagrams").open()));
                    EXPECT_FALSE(plain.header("Capsule-Protocol"));
                    std::string ans;
                    while (auto c = unwrap_client(co_await plain.stream().read_text())) {
                        ans.append(*c);
                    }
                    EXPECT_EQ(ans, "rejected");
                    check_client(co_await plain.stream().finish());
                }
                {
                    std::optional opened{require_tunnel(unwrap_client(co_await origin.connect("proxy.test").protocol("test-capsules").target("/capsules").open()))};
                    auto stream = opened->stream().capsules();
                    check_client(co_await stream.write(7, "kept"));
                    const auto kept = unwrap_client(co_await stream.read());
                    auto cr = stream.read();
                    auto cw = stream.write(8, "late");
                    auto expired_finish = stream.finish({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})});
                    opened.reset();
                    EXPECT_TRUE(kept && kept->text() == "kept");
                    EXPECT_THROW((void)stream.read(), std::logic_error);
                    EXPECT_THROW((void)stream.write(9, "lost"), std::logic_error);
                    EXPECT_THROW((void)stream.finish(), std::logic_error);
                    using ruvia::http_client_test::throws_on_await;
                    EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(cr)));
                    EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(cw)));
                    EXPECT_TRUE(co_await throws_on_await<std::logic_error>(std::move(expired_finish)));
                    stream.abort();
                    EXPECT_EQ(co_await get_text(origin, "/sibling"), "sibling");
                }
                auto second = require_tunnel(unwrap_client(co_await origin.connect("proxy.test").protocol("test-capsules").target("/capsules").open()));
                auto stream2 = second.stream().capsules();
                cold_write.reset(new ruvia::task<tl::expected<void, std::error_code>>(stream2.write(12, std::string(4099, 'x'))));
            } catch (...) {
                err = std::current_exception();
            }
            co_await client.shutdown();
        }
        if (retained_tunnel) {
            retained_tunnel->stream().abort();
            EXPECT_FALSE((co_await retained_tunnel->stream().write("late")).has_value());
            retained_tunnel.reset();
        }
        EXPECT_TRUE(retained_capsule && retained_capsule->text() == std::string(4099, 'c'));
        cold_write.reset();
        retained_capsule.reset();
        if (err) {
            std::rethrow_exception(err);
        }
    });
    server.finish();
    EXPECT_TRUE(obs.reset_seen_);
}

TEST(Ruvia, http2_client_udp_tunnel_malformed_capsules_and_stale_session) {
    using ruvia::http_client_test::run_scripted;
    const auto configure = [](ruvia::http_client_config& cfg, const scripted_origin& origin) {
        cfg = h2_cfg(origin.url());
    };
    const auto open = [](ruvia::http_client& client) -> ruvia::task<ruvia::http_client_tunnel> {
        co_return require_tunnel(unwrap_client(co_await client.executor().connect_udp("/.well-known/masque/udp/target.test/53/").open()));
    };
    run_scripted(
        [](scripted_origin& origin) {
        return serve_h2_connect_peer(origin, [](ruvia::http2_connection& c, const ruvia::http2_event& ev) {
            if (const auto* head = ev.request_head()) {
                // Ignore unknown type and context, deliver one valid datagram, then reject a missing context.
                std::string caps;
                caps.append("\x17\x40\xc8", 3).append(200, 'u').append("\x00\x40\xc9\x03", 4).append(200, 'c');
                caps.append("\0\x06\0after", 8).append("\0\0", 2);
                EXPECT_EQ(c.submit_data(head->stream_id(), caps, ruvia::http_stream_end::keep_open, 65535).status_, ruvia::http_data_submit_status::complete);
            } else if (const auto* cl = ev.stream_closed(); cl && cl->source() == ruvia::http_stream_close_source::peer) {
                EXPECT_EQ(cl->error(), ruvia::http2_error_code::protocol_error);
                return true;
            }
            return false;
        });
    },
        configure,
        [&open](ruvia::http_client& client, scripted_origin& origin) -> ruvia::task<void> {
        auto tunnel = co_await open(client);
        auto udp = tunnel.stream().udp({.max_capsule_bytes_ = 100});
        const auto first = unwrap_client(co_await udp.read());
        EXPECT_TRUE(first && first->text() == "after");
        const auto bad = co_await udp.read();
        EXPECT_TRUE(!bad && bad.error() == std::errc::protocol_error);
        co_await origin.join();
    });

    run_scripted(
        [](scripted_origin& origin) -> asio::awaitable<void> {
        co_await serve_h2_connect_peer(origin, [](ruvia::http2_connection& c, const ruvia::http2_event& ev) {
            if (const auto* end = ev.tunnel_end()) {
                // The valid datagram follows GOAWAY, so receiving it is a barrier
                // before opening the replacement session. Leave a truncated capsule.
                EXPECT_EQ(c.finish_drain(), ruvia::http_submit_status::accepted);
                const std::string_view caps("\0\x02\0x\0\nab", 8);
                EXPECT_EQ(c.submit_data(end->stream_id(), caps, ruvia::http_stream_end::end_stream, 65535).status_, ruvia::http_data_submit_status::complete);
                return true;
            }
            return false;
        });
        co_await serve_h2_connect_peer(origin, [](ruvia::http2_connection& c, const ruvia::http2_event& ev) {
            if (const auto* cl = ev.stream_closed(); cl && cl->source() == ruvia::http_stream_close_source::peer) {
                throw std::runtime_error("stale capsule reset the replacement tunnel");
            }
            if (const auto* end = ev.tunnel_end()) {
                EXPECT_EQ(c.submit_data(end->stream_id(), {}, ruvia::http_stream_end::end_stream, 65535).status_, ruvia::http_data_submit_status::complete);
                return true;
            }
            return false;
        });
    },
        configure,
        [&open](ruvia::http_client& client) -> ruvia::task<void> {
        auto old = co_await open(client);
        auto stale = old.stream().udp({.max_capsule_bytes_ = 100});
        check_client(co_await stale.finish());
        const auto first = unwrap_client(co_await stale.read());
        EXPECT_TRUE(first && first->text() == "x");
        auto replacement = co_await open(client);
        auto active = replacement.stream().udp({.max_capsule_bytes_ = 100});
        const auto truncated = co_await stale.read();
        EXPECT_TRUE(!truncated && truncated.error() == std::errc::protocol_error);
        check_client(co_await active.finish());
        EXPECT_FALSE(unwrap_client(co_await active.read()).has_value());
    });
}

}  // namespace client_tunnel_stream_tests

namespace client_tunnel_budget_tests {
using namespace std::chrono_literals;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

TEST(Ruvia, http2_tunnel_held_read_views_count_against_inbound_budgets) {
    for (const bool worker_budget : {false, true}) {
        ruvia::test::run_on_loop([worker_budget](asio::io_context& io, const ruvia::worker_ref& loop, const ruvia::worker_ref& worker) -> ruvia::task<void> {
            ruvia::test::tcp_port_reservation port(io);
            std::deque<std::pair<std::size_t, bool>> reads;
            std::exception_ptr handler_failure;
            ruvia::worker_signal read_ready(worker), exit_ready(worker), permit(worker), release(worker);
            bool releasing = false, stopping = false;
            unsigned entered = 0, retired = 0, intact = 0;
            constexpr std::size_t payload_bytes = 8192, budget = 40000;
            ruvia::http_server server(
                loop,
                {.request_stream_ = [&](ruvia::request_stream& req) -> ruvia::task<void> {
                if (!req.tunnel_requested()) {
                    req.response().set(ruvia::response::text("barrier"));
                    co_return;
                }
                ++entered;
                try {
                    auto accepted = co_await req.accept_tunnel();
                    auto& t = accepted.tunnel();
                    co_await permit.wait();
                    if (!stopping) {
                        std::optional<std::span<const std::byte>> view;
                        bool limited = false;
                        try {
                            view = unwrap_client(co_await t.read({.timeout_ = 5s}));
                        } catch (const std::bad_alloc&) {
                            limited = true;
                        }
                        reads.emplace_back(view ? view->size() : 0, limited);
                        read_ready.notify();
                        if (limited) {
                            req.transport().reset_stream();
                        } else if (view) {
                            check_client(co_await t.write("held", {.timeout_ = 5s}));
                            if (!releasing) {
                                co_await release.wait();
                            }
                            const std::string_view text(reinterpret_cast<const char*>(view->data()), view->size());
                            EXPECT_TRUE(std::ranges::all_of(text, [](char b) {
                                return b == 'v';
                            }));
                            ++intact;
                            check_client(co_await t.finish({.timeout_ = 5s}));
                        }
                    }
                } catch (...) {
                    if (!handler_failure) {
                        handler_failure = std::current_exception();
                    }
                    read_ready.notify();
                    req.transport().reset_stream();
                }
                ++retired;
                exit_ready.notify();
            }},
                {.connection_scan_interval_ = 5ms,
                    .max_inbound_buffer_bytes_per_worker_ = worker_budget ? budget : 1024 * 1024,
                    .max_inbound_buffer_bytes_per_connection_ = worker_budget ? 1024 * 1024 : budget});
            server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
            const std::string url = "http://127.0.0.1:" + std::to_string(port.endpoint().port());
            ruvia::http_client client(loop, {.base_url_ = url, .connection_limits_ = {.max_open_ = 1}, .request_timeout_ = 5s, .versions_ = {.http1_ = false}});
            std::vector<ruvia::http_client_tunnel> tunnels;
            tunnels.reserve(7);
            std::exception_ptr err;
            try {
                co_await server.start();
                const auto origin = client.executor();
                const auto queue_and_read = [&](std::size_t bytes) -> ruvia::task<std::pair<std::size_t, bool>> {
                    tunnels.emplace_back(client_tunnel_stream_tests::require_tunnel(unwrap_client(co_await origin.connect("held-budget.test:443").open())));
                    check_client(co_await tunnels.back().stream().write(std::string(bytes, 'v'), {.timeout_ = 5s}));
                    auto barrier = unwrap_client(co_await origin.get("/held-budget-barrier").send());
                    const auto bb = unwrap_client(co_await barrier.bytes());
                    EXPECT_EQ(bb.text(), "barrier");
                    permit.notify();
                    while (reads.empty() && !handler_failure) {
                        co_await read_ready.wait();
                    }
                    if (handler_failure) {
                        std::rethrow_exception(handler_failure);
                    }
                    auto r = reads.front();
                    reads.pop_front();
                    co_return r;
                };
                unsigned held = 0;
                bool limited = false;
                for (unsigned i = 0; i != 6; ++i) {
                    const auto [sz, lim] = co_await queue_and_read(payload_bytes);
                    if (lim) {
                        EXPECT_EQ(sz, 0U);
                        limited = true;
                        break;
                    }
                    EXPECT_EQ(sz, payload_bytes);
                    EXPECT_EQ(unwrap_client(co_await tunnels.back().stream().read_text({.timeout_ = 5s})), std::optional<std::string_view>("held"));
                    ++held;
                }
                EXPECT_TRUE(held >= 2U && limited);
                const auto reset_read = co_await tunnels.back().stream().read({.timeout_ = 5s});
                EXPECT_TRUE(!reset_read && reset_read.error() == ruvia::http_client_errc::protocol_error);
                for (unsigned i = 0; i != held; ++i) {
                    check_client(co_await tunnels[i].stream().finish({.timeout_ = 5s}));
                }
                releasing = true;
                release.notify();
                while (retired < tunnels.size()) {
                    co_await exit_ready.wait();
                }
                EXPECT_EQ(intact, held);
                for (unsigned i = 0; i != held; ++i) {
                    EXPECT_FALSE(unwrap_client(co_await tunnels[i].stream().read({.timeout_ = 5s})).has_value());
                }
                const auto [rsz, rlim] = co_await queue_and_read(64);
                const auto rtext = unwrap_client(co_await tunnels.back().stream().read_text({.timeout_ = 5s}));
                EXPECT_TRUE(!rlim && rsz == 64U && rtext == std::optional<std::string_view>("held"));
                check_client(co_await tunnels.back().stream().finish({.timeout_ = 5s}));
                EXPECT_FALSE(unwrap_client(co_await tunnels.back().stream().read({.timeout_ = 5s})).has_value());
                while (retired < tunnels.size()) {
                    co_await exit_ready.wait();
                }
                EXPECT_EQ(intact, held + 1);
            } catch (...) {
                err = std::current_exception();
            }
            stopping = releasing = true;
            permit.notify();
            release.notify();
            for (auto& t : tunnels) {
                t.stream().abort();
            }
            co_await client.shutdown();
            co_await server.shutdown();
            EXPECT_TRUE(entered == retired && server.stats().active_connections_ == 0U);
            if (err) {
                std::rethrow_exception(err);
            }
            if (handler_failure) {
                std::rethrow_exception(handler_failure);
            }
        });
    }
}

}  // namespace client_tunnel_budget_tests
