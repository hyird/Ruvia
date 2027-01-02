#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <gtest/gtest.h>

#include "controller_fixture.h"
#include "http3_test_client.h"
#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/context.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/router.h"
#include "ruvia/streaming.h"
#include "ruvia/worker_timer.h"

namespace http3_stream_limits_test {
using namespace std::chrono_literals;

constexpr auto client_timeout = 5s;
constexpr std::size_t inbound_budget_bytes = 64 * 1024;
constexpr std::size_t oversized_body_bytes = 4 * inbound_budget_bytes;
constexpr std::size_t datagram_payload_bytes = 1100;
constexpr std::size_t datagram_count = 60;
constexpr std::size_t slow_stream_window_bytes = 64 * 1024;
constexpr std::size_t slow_connection_window_bytes = 1024 * 1024;
constexpr std::size_t slow_content_bytes = 3 * slow_connection_window_bytes + 7;
constexpr std::size_t large_response_bytes = 2 * 1024 * 1024;

struct observation final {
    std::atomic<int> buffered_bodies_{}, streamed_bodies_{}, uploads_{};
    std::atomic<bool> release_held_{}, held_view_intact_{};
    std::atomic<bool> handler_cancelled_{};
    std::atomic<bool> send_completed_{}, send_failed_{};
    std::atomic<std::size_t> held_view_bytes_{}, datagrams_{}, datagram_bytes_{}, uploaded_bytes_{};
};

[[nodiscard]] const ruvia::test::tls_identity& shared_identity() {
    static const ruvia::test::tls_identity identity("localhost");
    return identity;
}

[[nodiscard]] std::span<const std::byte> byte_view(std::string_view v) {
    return std::as_bytes(std::span(v.data(), v.size()));
}

ruvia::task<void> await_release(const auto& ctx, const observation& state) {
    const auto deadline = std::chrono::steady_clock::now() + client_timeout;
    while (!state.release_held_.load()) {
        if (std::chrono::steady_clock::now() >= deadline || co_await ruvia::sleep_for(ctx.worker(), 1ms, ctx.stop_token()) != ruvia::sleep_status::elapsed) {
            throw std::runtime_error("held handler not released");
        }
    }
}

void register_routes(ruvia::router& router_val, observation& state) {
    {
        const ruvia::test::controller_fixture fixture([&state](ruvia::routes& routes) {
            routes.post("/inbound-buffered", [&state](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
                const auto body = co_await c.body().read_text();
                ++state.buffered_bodies_;
                co_return ruvia::response::text(std::to_string(body.size()));
            });
            routes.post("/inbound-stream", [&state](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
                co_await await_release(c, state);
                std::size_t n = 0;
                while (const auto chunk = co_await c.body().stream().read()) {
                    n += chunk->size();
                }
                ++state.streamed_bodies_;
                co_return ruvia::response::text(std::to_string(n));
            });
            routes.post("/inbound-held-view", [&state](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
                auto& reader = c.body().stream();
                const auto first = co_await reader.read();
                if (!first || first->empty()) {
                    throw std::runtime_error("empty held view");
                }
                const std::string_view view(reinterpret_cast<const char*>(first->data()), first->size());
                const std::string copy(view);
                state.held_view_bytes_ = view.size();
                co_await await_release(c, state);
                state.held_view_intact_ = view == copy;
                (void)co_await reader.read();
                co_return ruvia::response::text("unreachable");
            });
            routes.connect("held-tunnel.test:443", [&state](ruvia::upgraded_context& c, ruvia::http_tunnel&) -> ruvia::task<void> {
                for (const auto deadline = std::chrono::steady_clock::now() + client_timeout; !state.release_held_.load() && std::chrono::steady_clock::now() < deadline;) {
                    if (co_await ruvia::sleep_for(c.worker(), 1ms) != ruvia::sleep_status::elapsed) {
                        break;
                    }
                }
            });
            routes.connect_protocol("connect-udp", "/.well-known/masque/udp/held.test/53/", [&state](ruvia::upgraded_context& c, ruvia::http_tunnel& raw) -> ruvia::task<void> {
                auto tunnel = raw.udp();
                co_await await_release(c, state);
                std::size_t pkts = 0, bytes = 0;
                while (const auto p = ruvia::http_client_test::unwrap_client(co_await tunnel.read())) {
                    ++pkts;
                    bytes += p->text().size();
                }
                state.datagram_bytes_ = bytes;
                state.datagrams_ = pkts;
                ruvia::http_client_test::check_client(co_await tunnel.finish());
            });
            routes.post("/slow-upload", [](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
                (void)co_await ruvia::sleep_for(c.worker(), 200ms);
                std::size_t n = 0;
                while (const auto chunk = co_await c.body().stream().read()) {
                    n += chunk->size();
                }
                co_return ruvia::response::text(std::to_string(n));
            });
            routes.connect("slow-tunnel.test:443", [](ruvia::upgraded_context& c, ruvia::http_tunnel& tunnel) -> ruvia::task<void> {
                (void)co_await ruvia::sleep_for(c.worker(), 200ms);
                std::size_t n = 0;
                while (const auto chunk = ruvia::http_client_test::unwrap_client(co_await tunnel.read())) {
                    n += chunk->size();
                }
                ruvia::http_client_test::check_client(co_await tunnel.write(std::to_string(n)));
                ruvia::http_client_test::check_client(co_await tunnel.finish());
            });
            const auto upload = [&state](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
                state.uploaded_bytes_ = (co_await c.body().read_text()).size();
                ++state.uploads_;
                co_return ruvia::response::text("uploaded");
            };
            routes.post("/upload", upload);
            routes.post("/bounded-upload", upload, ruvia::body_limit{16});
            routes.get("/held", [&state](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
                state.handler_cancelled_ = co_await ruvia::sleep_for(c.worker(), 3s, c.stop_token()) == ruvia::sleep_status::cancelled;
                co_return ruvia::response::text("held");
            });
            routes.get("/brief", [](ruvia::buffered_context&) -> ruvia::task<ruvia::http_response> {
                co_return ruvia::response::text("brief");
            });
            routes.get("/await-fin", [&state](ruvia::stream_context& c) -> ruvia::task<void> {
                // Fits the peer's receive window plus the codec budget, but the
                // peer must consume DATA before the last packet can leave.
                auto body = std::make_shared<const std::string>(slow_connection_window_bytes + 1, 's');
                try {
                    const auto sent = co_await c.response().send(ruvia::response::body(std::move(body)));
                    EXPECT_EQ(sent.body_bytes_, slow_connection_window_bytes + 1);
                    state.send_completed_ = true;
                } catch (const std::system_error&) {
                    const auto progress = c.response().send_progress();
                    EXPECT_TRUE(progress.state_ == ruvia::response_send_state::failed && progress.first_body_micros_ && progress.body_bytes_ > 0 && progress.body_bytes_ < slow_connection_window_bytes + 1);
                    state.send_failed_ = true;
                }
            });
            routes.get("/large", [](ruvia::buffered_context&) -> ruvia::task<ruvia::http_response> {
                co_return ruvia::response::text(std::string(large_response_bytes, 'x'));
            });
        });
        router_val.controller<decltype(fixture)::controller>();
    }
}

class served_case final {
public:
    explicit served_case(ruvia::server_config config) :
        tcp_(io_),
        udp_(io_),
        server_(
            [this](ruvia::router& routes) {
                register_routes(routes, state_);
            },
            {.server_ = std::move(config),
                .listener_ = ruvia::listen_config{
                    .address_ = "127.0.0.1",
                    .service_ = ruvia::https_service{.port_ = tcp_.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = shared_identity().ca_file_, .private_key_file_ = shared_identity().private_key_file()}}}}}, .transport_ = ruvia::http3_service{.port_ = udp_.endpoint().port()}}
                }}) {}

    served_case(const served_case&) = delete;
    served_case& operator=(const served_case&) = delete;

    [[nodiscard]] observation& state() noexcept {
        return state_;
    }
    [[nodiscard]] ruvia::test::http3_test_client connect() {
        return ruvia::test::http3_test_client(udp_.endpoint(), shared_identity().ca_file_, "localhost", client_timeout);
    }
    [[nodiscard]] ruvia::test::http3_raw_request_client connect_raw() {
        return ruvia::test::http3_raw_request_client(udp_.endpoint(), shared_identity().ca_file_, "localhost", client_timeout);
    }

private:
    observation state_;
    asio::io_context io_;
    ruvia::test::tcp_port_reservation tcp_;
    ruvia::test::udp_port_reservation udp_;
    ruvia::test::standalone_server_runner server_;
    struct release_guard final {
        observation& s_;
        ~release_guard() {
            s_.release_held_ = true;
        }
    } release_{state_};
};

void deliver_held_udp_datagrams(ruvia::test::http3_test_client& client, observation& state, std::size_t count, std::size_t payload_bytes) {
    constexpr std::array udp_fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
    const auto tunnel = client.start_tunnel({.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "localhost", .target_ = "/.well-known/masque/udp/held.test/53/", .headers_ = udp_fields});
    ASSERT_EQ(client.wait_for_response_head(tunnel).status_, 200);
    std::string pkt(1 + payload_bytes, 'd');
    pkt.front() = '\0';
    for (std::size_t i = 0; i != count; ++i) {
        client.send_datagram(tunnel, byte_view(pkt));
        (void)client.request("GET", "/brief");
    }
    state.release_held_ = true;
    client.send_stream_data(tunnel, {}, true);
    EXPECT_FALSE(client.finish_response(tunnel).reset_error_.has_value());
}

TEST(Ruvia, http3_inbound_budgets_bodies_held_views_tunnels_and_datagrams) {
    // 1. Per-worker budget: buffered/streamed 503, held-view preservation, tunnel cancel + recovery, heap datagram cap.
    {
        served_case server({.max_inbound_buffer_bytes_per_worker_ = inbound_budget_bytes});
        auto client = server.connect();
        const auto buffered = client.request("POST", "/inbound-buffered", {}, std::string(oversized_body_bytes, 'h'));
        EXPECT_TRUE(buffered.status_ == 503 && buffered.body_.find("inbound_buffer_limit") != std::string::npos && server.state().buffered_bodies_.load() == 0);

        const auto streamed = client.start_request("POST", "/inbound-stream", {}, std::string(oversized_body_bytes, 's'));
        const bool delivered = client.wait_until([&] {
            return client.unacknowledged_data_bytes(streamed) == 0;
        }, client_timeout);
        server.state().release_held_ = true;
        EXPECT_TRUE(delivered);
        const auto stream_resp = client.finish_response(streamed);
        EXPECT_TRUE(stream_resp.status_ == 503 && stream_resp.body_.find("inbound_buffer_limit") != std::string::npos && server.state().streamed_bodies_.load() == 0);
        EXPECT_EQ(client.request("GET", "/brief").status_, 200);

        server.state().release_held_ = false;
        const auto hv = client.start_streaming_request("POST", "/inbound-held-view");
        client.send_stream_data(hv, byte_view(std::string(1024, 'v')));
        EXPECT_TRUE(client.wait_until([&] {
            return server.state().held_view_bytes_.load() != 0;
        }, 3s));
        client.send_stream_data(hv, byte_view(std::string(oversized_body_bytes, 'r')), true);
        EXPECT_TRUE(client.wait_until([&] {
            return client.unacknowledged_data_bytes(hv) == 0;
        }, client_timeout));
        server.state().release_held_ = true;
        const auto hv_resp = client.finish_response(hv);
        EXPECT_TRUE(hv_resp.status_ == 503 && hv_resp.body_.find("inbound_buffer_limit") != std::string::npos && server.state().held_view_intact_.load());

        server.state().release_held_ = false;
        const auto tun = client.start_tunnel({.method_ = "CONNECT", .authority_ = "held-tunnel.test:443"});
        EXPECT_EQ(client.wait_for_response_head(tun).status_, 200);
        client.send_stream_data(tun, byte_view(std::string(2 * inbound_budget_bytes, 't')));
        EXPECT_EQ(client.finish_response(tun).reset_error_, std::optional(ruvia::http3_error_code::request_cancelled));
        const std::string ok_body(inbound_budget_bytes / 4, 'b');
        const auto recovered = client.request("POST", "/inbound-buffered", {}, ok_body);
        EXPECT_TRUE(recovered.status_ == 200 && recovered.body_ == std::to_string(ok_body.size()));
        server.state().release_held_ = true;

        server.state().release_held_ = false;
        deliver_held_udp_datagrams(client, server.state(), datagram_count, datagram_payload_bytes);
        EXPECT_TRUE(server.state().datagrams_.load() > 0U && server.state().datagrams_.load() < datagram_count && server.state().datagram_bytes_.load() <= inbound_budget_bytes);
    }
    // 2. Per-connection budget & inline-datagram bypass.
    {
        served_case server({.max_inbound_buffer_bytes_per_connection_ = inbound_budget_bytes});
        auto client = server.connect();
        const auto refused = client.request("POST", "/inbound-buffered", {}, std::string(oversized_body_bytes, 'h'));
        EXPECT_TRUE(refused.status_ == 503 && refused.body_.find("inbound_buffer_limit") != std::string::npos && server.state().buffered_bodies_.load() == 0);
        EXPECT_EQ(client.request("GET", "/brief").status_, 200);
    }
    {
        served_case server({.max_inbound_buffer_bytes_per_worker_ = 16});
        auto client = server.connect();
        deliver_held_udp_datagrams(client, server.state(), 8, 8);
        EXPECT_TRUE(server.state().datagrams_.load() == 8U && server.state().datagram_bytes_.load() == 64U);
    }
}

TEST(Ruvia, http3_slow_consumers_return_receive_credit_without_peer_input) {
    served_case server({.max_buffered_body_bytes_ = slow_stream_window_bytes, .max_inbound_buffer_bytes_per_connection_ = slow_connection_window_bytes});
    auto client = server.connect();
    const std::string payload(slow_content_bytes, 'w');
    const auto expected = std::to_string(payload.size());
    const auto tunnel = client.start_tunnel({.method_ = "CONNECT", .authority_ = "slow-tunnel.test:443"});
    EXPECT_EQ(client.wait_for_response_head(tunnel).status_, 200);
    client.send_stream_data(tunnel, byte_view(payload), true);
    const auto tr = client.finish_response(tunnel);
    EXPECT_TRUE(tr.body_ == expected && !tr.reset_error_);
    const auto ur = client.request("POST", "/slow-upload", {}, payload);
    EXPECT_TRUE(ur.status_ == 200 && ur.body_ == expected && !ur.reset_error_);
}

TEST(Ruvia, http3_handler_timeout_resets_only_the_stalled_stream) {
    served_case server({.connection_scan_interval_ = 5ms, .handler_timeout_ = 100ms});
    auto client = server.connect();
    const auto reset = client.request("GET", "/held");
    EXPECT_EQ(reset.status_, 0);
    EXPECT_EQ(reset.reset_error_, ruvia::http3_error_code::request_cancelled);
    ruvia::test::wait_until([&] {
        return server.state().handler_cancelled_.load();
    }, 3s);

    const auto served = client.request("GET", "/brief");
    EXPECT_FALSE(served.reset_error_);
    EXPECT_EQ(served.status_, 200);
    EXPECT_EQ(served.body_, "brief");
}

TEST(Ruvia, http3_timeouts_rejections_and_refused_connect_discard) {
    // 1. Stalled request body timeout resets only stalled stream; sibling completes; write timeout bounds withheld output.
    {
        served_case server({.connection_scan_interval_ = 5ms, .request_body_timeout_ = 300ms, .write_timeout_ = 300ms});
        auto client = server.connect();
        const auto stalled = client.start_streaming_request("POST", "/upload");
        client.send_stream_data(stalled, byte_view("a"));
        const auto busy = client.start_streaming_request("POST", "/upload");
        std::size_t busy_bytes = 0;
        for (const auto deadline = std::chrono::steady_clock::now() + 3s; !client.request_closed(stalled);) {
            ASSERT_TRUE(!client.closed() && std::chrono::steady_clock::now() < deadline);
            client.send_stream_data(busy, byte_view("b"));
            ++busy_bytes;
            (void)client.wait_until([&] {
                return client.request_closed(stalled);
            }, 50ms);
        }
        const auto reset = client.finish_response(stalled);
        EXPECT_TRUE(reset.status_ == 0 && reset.reset_error_ == std::optional(ruvia::http3_error_code::request_cancelled));
        client.send_stream_data(busy, {}, true);
        const auto served = client.finish_response(busy);
        EXPECT_TRUE(served.status_ == 200 && served.body_ == "uploaded" && server.state().uploads_.load() == 1 && server.state().uploaded_bytes_.load() == busy_bytes);

        const auto withheld = client.start_request("GET", "/large");
        EXPECT_TRUE(client.wait_until([&] {
            return client.request_closed(withheld);
        }, 3s));
        const auto wres = client.finish_response(withheld);
        EXPECT_TRUE(wres.status_ == 200 && wres.reset_error_ == std::optional(ruvia::http3_error_code::request_cancelled) && wres.body_.size() < large_response_bytes);
        const auto pending = client.start_request("GET", "/await-fin");
        EXPECT_EQ(client.wait_for_response_head(pending).status_, 200);
        EXPECT_TRUE(client.wait_until([&] {
            return client.request_closed(pending);
        }, 3s));
        const auto partial = client.finish_response(pending);
        EXPECT_TRUE(partial.reset_error_ == ruvia::http3_error_code::request_cancelled && partial.body_.size() <= slow_connection_window_bytes);
        ruvia::test::wait_until([&] {
            return server.state().send_failed_ || server.state().send_completed_;
        }, client_timeout);
        EXPECT_TRUE(server.state().send_failed_ && !server.state().send_completed_);
        EXPECT_EQ(client.request("GET", "/brief").body_, "brief");
    }
    // 2. 413 / 417 complete error text on standalone HTTP/3 server.
    {
        served_case server({.max_inbound_buffer_bytes_per_connection_ = inbound_budget_bytes});
        auto raw = server.connect_raw();
        raw.start_request({{":method", "POST"}, {":scheme", "https"}, {":authority", "localhost"}, {":path", "/bounded-upload"}}, std::string(64, 'b'));
        const auto r413 = raw.finish_response();
        EXPECT_TRUE(r413.status_ == 413 && r413.body_.find(R"("code":"request_body_too_large")") != std::string::npos);

        raw.start_request({{":method", "POST"}, {":scheme", "https"}, {":authority", "localhost"}, {":path", "/upload"}, {"expect", "unknown-extension"}}, "four");
        const auto r417 = raw.finish_response();
        EXPECT_TRUE(r417.status_ == 417 && r417.body_.find(R"("code":"unsupported_expectation")") != std::string::npos && server.state().uploads_.load() == 0);
        EXPECT_EQ(raw.request({{":method", "GET"}, {":scheme", "https"}, {":authority", "localhost"}, {":path", "/brief"}}).body_, "brief");
    }
}

TEST(Ruvia, http3_idle_timeout_drain_ends_with_final_goaway) {
    for (const bool send_pings : {true, false}) {
        SCOPED_TRACE(send_pings);
        served_case server({.idle_timeout_ = 300ms, .connection_scan_interval_ = 5ms});
        auto client = server.connect();
        if (send_pings) {
            client.keep_alive(50ms);
        }
        const auto last = client.start_request("GET", "/brief");
        EXPECT_TRUE(client.finish_response(last).status_ == 200 && client.goaway_ids().empty());
        EXPECT_TRUE(client.wait_until([&] {
            return client.closed();
        }, 3s));
        const auto& goaways = client.goaway_ids();
        ASSERT_EQ(goaways.size(), 2U);
        EXPECT_TRUE(!goaways.front() && goaways.back() && *goaways.back() > last && client.application_error() == std::optional(ruvia::http3_error_code::no_error) && !client.transport_error());
    }
}

}  // namespace http3_stream_limits_test
