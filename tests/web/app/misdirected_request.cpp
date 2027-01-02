#include <initializer_list>
#include <map>

#include "request_stream_fixture.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif

namespace misdirected_request_test {

using namespace std::chrono_literals;
using namespace request_stream_test;

[[nodiscard]] std::string status_line(std::string_view response) {
    return std::string(response.substr(0, response.find("\r\n")));
}
[[nodiscard]] std::string make_get(std::string_view target, std::string_view host) {
    return "GET " + std::string(target) + " HTTP/1.1\r\nHost: " + std::string(host) + "\r\nConnection: close\r\n\r\n";
}
std::string http_status_line(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view req) {
    asio::ip::tcp::socket sock(io);
    asio::error_code ec;
    sock.connect(ep, ec);
    if (!ec) {
        asio::write(sock, asio::buffer(req), ec);
    }
    return ec ? std::string{} : status_line(ruvia::test::read_to_end(sock, ec));
}
std::string https_status_line(asio::io_context& io, const asio::ip::tcp::endpoint& ep, const char* sni, std::string_view req) {
    auto client = make_tls_client_ctx();
    asio::error_code ec;
    auto stream = dial_tls_client(io, client, ep, sni, {}, &ec);
    if (!ec) {
        asio::write(stream, asio::buffer(req), ec);
    }
    return ec ? std::string{} : status_line(ruvia::test::read_to_end(stream, ec));
}

#if defined(RUVIA_ENABLE_HTTP2)
struct http2_target final {
    std::string_view scheme_;
    std::string_view authority_;
};

template <typename stream_type>
std::vector<unsigned> http2_statuses(stream_type& stream, std::initializer_list<http2_target> targets) {
    auto peer = ruvia::http2_connection::client();
    std::map<ruvia::http_stream_id, std::size_t> pending;
    std::vector<unsigned> statuses(targets.size(), 0);
    std::size_t index = 0;
    for (const auto& t : targets) {
        const auto id = peer.submit_request_head({.scheme_ = t.scheme_, .authority_ = t.authority_, .target_ = "/origin"});
        if (!id) {
            throw std::runtime_error("HTTP/2 test request rejected locally");
        }
        pending.emplace(*id, index++);
    }
    std::string output;
    std::array<char, 16384> input{};
    while (!pending.empty()) {
        while (peer.wants_write()) {
            output.clear();
            (void)peer.drain_output_batch(16384, output);
            asio::write(stream, asio::buffer(output));
        }
        asio::error_code ec;
        const auto n = stream.read_some(asio::buffer(input), ec);
        if (ec || peer.feed(std::string_view(input.data(), n)) == ruvia::http2_feed_status::protocol_failure) {
            break;
        }
        while (auto ev = peer.next_event()) {
            if (const auto* head = ev->response_head()) {
                if (const auto it = pending.find(head->stream_id()); it != pending.end()) {
                    statuses[it->second] = head->head().status().value();
                    pending.erase(it);
                }
            }
        }
        if (peer.connection_error()) {
            break;
        }
    }
    return statuses;
}

std::vector<unsigned> h2_exchange(asio::io_context& io, const asio::ip::tcp::endpoint& ep, bool tls, std::initializer_list<http2_target> targets) {
    if (!tls) {
        asio::ip::tcp::socket sock(io);
        sock.connect(ep);
        return http2_statuses(sock, targets);
    }
    auto client = make_tls_client_ctx();
    auto stream = dial_tls_client(io, client, ep, "localhost", "\x02h2");
    return http2_statuses(stream, targets);
}
#endif

TEST(Ruvia, requests_the_connection_cannot_carry_are_answered_421) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,DNS:*.wild.test,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation http_res(io);
    ruvia::test::tcp_port_reservation https_res(io);
    const auto http_ep = http_res.endpoint();
    const auto https_ep = https_res.endpoint();
    const auto ip_host = "127.0.0.1:" + std::to_string(https_ep.port());

    constexpr std::string_view kOk = "HTTP/1.1 200 OK";
    constexpr std::string_view k421 = "HTTP/1.1 421 Misdirected Request";
    struct https_case final {
        const char* sni_;
        std::string_view target_;
        std::string_view host_;
        std::string_view expected_;
    };
    const std::array https_cases{https_case{"localhost", "/origin", "localhost", kOk}, https_case{"localhost", "/origin", "LOCALHOST.", kOk}, https_case{nullptr, "/origin", "a.wild.test", kOk}, https_case{nullptr, "/origin", ip_host, kOk}, https_case{"localhost", "/origin", "%6Cocalhost", kOk}, https_case{"localhost", "https://%6Cocalhost/origin", "localhost", kOk}, https_case{"localhost", "/origin", "localhost%2E%2E", k421}, https_case{nullptr, "/origin", ".wild.test", k421}, https_case{nullptr, "/origin", "%2Ewild.test", k421}, https_case{nullptr, "/origin", "*.wild.test", k421}, https_case{nullptr, "/origin", "127.0.0.1.", k421}, https_case{"localhost", "/origin", "attacker.example", k421}, https_case{"attacker.example", "/origin", "attacker.example", k421}, https_case{nullptr, "/origin", "attacker.example", k421}, https_case{nullptr, "/origin", "a.b.wild.test", k421}, https_case{nullptr, "/origin", "wild.test", k421}, https_case{nullptr, "/origin", "[::1]", k421}, https_case{nullptr, "https://attacker.example/origin", "localhost", k421}};
    const std::array http_cases{std::tuple{"https://a.example/origin", "x", k421}, std::tuple{"HTTPS://localhost:443/origin", "x", k421}, std::tuple{"http://a.example/origin", "x", kOk}, std::tuple{"/origin", "attacker.example", kOk}};

    for (const bool trusted : {false, true}) {
        ruvia::test::standalone_server_options options{
            .server_ = {.connection_scan_interval_ = 5ms},
            .listener_ = ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = http_ep.port(), .https_ = {.port_ = https_ep.port(), .tls_ = tls_cfg(identity)}}},
        };
        if (trusted) {
            options.trusted_proxies_ = ruvia::trusted_proxy_config{.cidrs_ = {"127.0.0.1/32"}};
        }
        ruvia::test::standalone_server_runner server(
            [](ruvia::router& routes) {
            class origin_controller final {
            public:
                static void routes(ruvia::routes& r) {
                    r.get("/origin", &origin_controller::origin);
                }

            private:
                ruvia::task<ruvia::http_response> origin(ruvia::buffered_context&) {
                    co_return ruvia::response::text(std::string_view("served"));
                }
            };
            routes.controller<origin_controller>();
        },
            std::move(options));

        if (!trusted) {
            for (const auto& tc : https_cases) {
                EXPECT_EQ(https_status_line(io, https_ep, tc.sni_, make_get(tc.target_, tc.host_)), tc.expected_);
            }
            for (const auto& [target, host, expected] : http_cases) {
                EXPECT_EQ(http_status_line(io, http_ep, make_get(target, host)), expected);
            }
#if defined(RUVIA_ENABLE_HTTP2)
            EXPECT_EQ(h2_exchange(io, https_ep, true, {{"https", "attacker.example"}, {"https", "localhost"}, {"https", "x.wild.test:443"}}), (std::vector<unsigned>{421U, 200U, 200U}));
            EXPECT_EQ(h2_exchange(io, http_ep, false, {{"https", "localhost"}, {"http", "localhost"}}), (std::vector<unsigned>{421U, 200U}));
#endif
        } else {
            EXPECT_EQ(https_status_line(io, https_ep, "localhost", make_get("/origin", "attacker.example")), kOk);
            EXPECT_EQ(http_status_line(io, http_ep, make_get("https://a.example/origin", "x")), kOk);
#if defined(RUVIA_ENABLE_HTTP2)
            EXPECT_EQ(h2_exchange(io, https_ep, true, {{"https", "attacker.example"}}), (std::vector<unsigned>{200U}));
#endif
        }
        server.shutdown();
    }
}

}  // namespace misdirected_request_test
